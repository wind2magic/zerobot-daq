/**
 * 归属差异审计与人工纠正（Phase 4/5，懒加载 compact section）。
 *
 * - 列表：`GET .../assignment-differences`，带 limit/cursor/expected_watermark；
 *   水位 stale 时丢弃当前页并重读第一页，不把旧行拼入新 scope。
 * - 审计写入：`POST .../assignment-differences`，只接受 hold / no_credit。
 * - 纠正写入：`POST .../attribution-corrections`；
 *   - `attribution_resolve_enabled !== true`：不展示 resolve/撤销入口；
 *   - 显式开启：resolve 的原始任务/执行单 + 当前生效修订三枚引用全部必填；
 *     已 resolved 覆盖的 hold/no_credit 也走该端点以撤销实际投影。
 * - 最新 resolved 覆盖仅从服务端显式 `attribution_overlay`/`credit_record_id`
 *   读取；未知时阻塞，不按列表顺序/时间推断。
 * - 两种情况都不改写原执行单/原始声明，也不由本页决定实际 QC 或计数；
 *   `affects_counts` 只按 POST 响应原值展示。
 * - subject：已登记 episode pin（从任务详情已知行选择）或真实返回回执 item
 *   （按 transfer_id GET 已存回执）；不伪造 identity。
 */

import { useCallback, useEffect, useId, useRef, useState, type ReactNode } from "react";
import { ApiClient, describeApiError, SpApiError } from "../api/client";
import { useConfirmAction } from "../components/ConfirmDialog";
import { CopyableId } from "../components/CopyableId";
import {
  buildDeclineCorrectionBody, buildDifferenceRecordBody, buildResolveCorrectionBody,
  decisionLabel, decisionTone, isAttributionRecordId, isStaleWatermarkFailure,
  readAssignmentDifferencePage, readExactOrderRef, readExactTaskRef,
  readOriginalRefsFromRecord, readOriginalRefsFromRevisionDetail,
  readReceiptCandidateRefsFromRevisionDetail, readReceiptEpisodeOrderId,
  readRecordDifferenceResponse, receiptItemSubject, registeredEpisodeSubject,
  selectLatestOverlay, selectRequiredSupersedes,
  selectDifferenceWriteRoute, subjectSummary, validateAttributionSubject,
  validateDifferenceRecordForm, validateResolveDifferenceForm,
  type AssignmentDifference, type AssignmentDifferencePage, type AttributionSubject,
  type AttributionCorrectionInput, type DifferenceRecordForm, type DifferenceWriteRoute,
  type LatestAttributionOverlay, type RecordDifferenceInput, type RecordDifferenceResponse,
  type ResolveDifferenceForm,
} from "./attribution";
import { readReturnReceipt, type ReturnReceipt } from "./handover";
import { readRevisionList, revisionStatusLabel, type CollectionRevisionList } from "./revisions";
import { defaultTransferId, isTransferId } from "./transferId";
import { CollectionTaskApi } from "./taskApi";
import styles from "../pages/collectionTask.module.css";
import {
  formatOrderRef, formatTaskRef, formatTime, intentKey, num, obj, refJson, text,
  type CollectionEpisode, type CollectionTaskDetail, type FixedRef,
} from "./model";

const kCodeHint: Record<string, string> = {
  version_conflict: "任务已被他人改动。重新读取后再记录。",
  state_version_conflict: "任务已被他人改动。重新读取后再记录。",
  watermark_mismatch: "列表水位已变化。已重新读取第一页，不保留旧页。",
  watermark_missing: "缺少列表水位。请重新读取第一页。",
  stale: "列表水位已变化。已重新读取第一页，不保留旧页。",
  invalid_review: "评审决定或原因无效。",
  invalid_review_field: "评审字段不完整。",
  invalid_subject: "subject 不是真实的已登记 episode 或回执 item。",
  subject_not_found: "subject 不存在或不属于当前任务。",
  subject_missing: "回执或登记 Episode 不存在；不能凭外层上报构造身份。",
  invalid_evidence: "归属证据缺少不可变固定引用；不能安全 resolve。",
  evidence_unavailable: "归属证据暂时不可读；稍后重新读取再试。",
  attribution_resolve_not_enabled: "服务端尚未开放 resolve/credit；仍可记录 hold/no_credit 审计。",
  attribution_receipt_resolve_not_enabled: "服务端尚未开放回执 item resolve；仍可记录 hold/no_credit 审计。",
  resolved_unavailable: "原始执行任务/执行单不可用。重新读取任务详情或回执。",
  credit_unavailable: "当前生效修订固定引用不可用。重新读取任务。",
  reference_mismatch: "原始执行/当前生效固定引用与证据不一致。重新读取后再试。",
  evidence_not_qualified: "subject 证据未交付或未通过当前质检，不能生成 resolve credit。",
  cross_task: "resolve/credit 引用不能跨当前认证任务。",
  credit_mismatch: "credit 目标不是服务端认可的更晚同任务等效修订。",
  equivalence_basis_missing: "服务端无法确认两个任务范围的等效依据。",
  equivalence_basis_unknown: "服务端无法确认等效依据。",
  support_pin_missing: "服务端缺少与真实执行单匹配的已核验支撑 pin。",
  invalid_support_pin: "服务端支撑 pin 无效或与真实执行单不匹配。",
  actual_scope_mismatch: "已核验实际身份与所选真实任务/执行单不一致。",
  operator_mismatch: "实际操作员与所选执行单不一致。",
  robot_mismatch: "实际机器人与所选执行单不一致。",
  invalid_original_attribution: "原始归属不可用；请重新读取。",
  record_conflict: "同一 record_id 已有不同内容。",
  predecessor_conflict: "supersedes_record_id 没有精确指向当前记录。",
  not_found: "任务或记录不存在，或无权查看。",
  forbidden: "当前项目没有此权限，或登录状态已改变。",
  idempotency_conflict: "同一幂等键的请求内容不同。",
  database_unavailable: "元数据尚未跟上主节点，请稍后重试。",
  cluster_version_too_old: "集群尚未全部支持该能力。",
};

type Failure = { message: string; hint: string };

function describeFailure(err: unknown): Failure {
  if (err instanceof SpApiError) {
    return {
      message: `${err.status} ${err.code}：${err.message}${err.requestId ? `（请求 ${err.requestId.slice(0, 8)}）` : ""}`,
      hint: kCodeHint[err.code] ?? "",
    };
  }
  return { message: describeApiError(err), hint: "" };
}

function isStaleListError(err: unknown): boolean {
  if (!(err instanceof SpApiError)) return false;
  return isStaleWatermarkFailure(err.status) ||
    /watermark|stale|水位|过期/i.test(`${err.code} ${err.message}`);
}

function ErrorBlock({ failure }: { failure: Failure | null }) {
  if (failure === null) return null;
  return (
    <div className={styles.errorBox} role="alert">
      <p className={styles.errorText}>{failure.message}</p>
      {failure.hint !== "" && <p className={styles.errorHint}>{failure.hint}</p>}
    </div>
  );
}

function BadgeTone({ children, tone }: { children: ReactNode; tone: "gray" | "blue" | "orange" | "green" | "red" }) {
  return <span className={`${styles.badge} ${styles[`badge_${tone}`]}`}>{children}</span>;
}

function FieldError({ id, strError }: { id: string; strError: string | undefined }) {
  if (strError === undefined) return null;
  return <span id={id} className={styles.fieldError}>{strError}</span>;
}

function emptyForm(): DifferenceRecordForm {
  return {
    record_id: defaultTransferId(),
    supersedes_record_id: "",
    decision: "hold",
    reason: "",
  };
}

/** 固定引用只显示服务端给的身份与摘要前缀；不提供手填或重建入口。 */
function fixedRefLabel(ref: FixedRef | null, strKind: "task" | "order"): string {
  if (ref === null) return "未选择";
  if (strKind === "task") {
    return formatTaskRef(text(ref.collection_task_id), ref.revision);
  }
  return formatOrderRef(text(ref.execution_order_id), ref.revision);
}

export interface AttributionDifferencesSectionProps {
  api: ApiClient;
  strTaskId: string;
  activeDetail: CollectionTaskDetail;
  nStateVersion: number | null;
  /** 已包含项目写权限与 attribution_enabled。 */
  bCanWrite: boolean;
  /** 服务器能力；父页面只在 attribution_enabled === true 时渲染。 */
  bEnabled: boolean;
  /** 服务端 attribution_resolve_enabled；false 时保持 hold/no_credit 审计流不变。 */
  bResolveEnabled: boolean;
  /**
   * 服务端 attribution_receipt_resolve_enabled；只影响回执 item 的 resolve。
   *
   * 缺省时回执仍可记录 hold/no_credit，但不会出现 resolve 入口，也不按外层
   * 回执引用推断。
   */
  bReceiptResolveEnabled: boolean;
  /** 写入成功后回读活动详情。 */
  fnReloadTask: () => void | Promise<void>;
}

/**
 * 归属差异列表 + hold/no_credit 审计；能力开启时再提供窄 resolve / 撤销流。
 *
 * - 审计写入：`POST .../assignment-differences`，仅 hold/no_credit。
 * - 纠正写入：`POST .../attribution-corrections`；resolve 的原始任务/执行单与当前
 *   生效修订三枚引用全部必填；已 resolved 覆盖的 hold/no_credit 也走该端点。
 * - 最新覆盖未知时阻塞写入，不用列表顺序/时间等间接字段推断。
 * - 不提供自填 actual/support pin；`affects_counts` 按服务端返回值展示。
 */
export function AttributionDifferencesSection({
  api, strTaskId, activeDetail, nStateVersion, bCanWrite, bEnabled, bResolveEnabled,
  bReceiptResolveEnabled, fnReloadTask,
}: AttributionDifferencesSectionProps) {
  const idPrefix = useId();
  const { elConfirm, request: requestConfirm } = useConfirmAction();

  const [arrItems, setArrItems] = useState<AssignmentDifference[]>([]);
  const [strNextCursor, setStrNextCursor] = useState("");
  const [bHasMore, setBHasMore] = useState(false);
  const [strWatermark, setStrWatermark] = useState("");
  const [strIssuer, setStrIssuer] = useState("");
  const [bListLoading, setBListLoading] = useState(false);
  const [strListError, setStrListError] = useState<Failure | null>(null);
  const [strListNote, setStrListNote] = useState<string | null>(null);

  const [bFormOpen, setBFormOpen] = useState(false);
  const [form, setForm] = useState<DifferenceRecordForm>(emptyForm);
  const [jsFieldErrors, setJsFieldErrors] = useState<Record<string, string>>({});
  const [strSubjectMode, setStrSubjectMode] = useState<"registered" | "receipt">("registered");
  const [strRegisteredEpisodeId, setStrRegisteredEpisodeId] = useState("");
  const [strReceiptTransferId, setStrReceiptTransferId] = useState("");
  const [optReceipt, setOptReceipt] = useState<ReturnReceipt | null>(null);
  const [bReceiptLoading, setBReceiptLoading] = useState(false);
  const [strReceiptError, setStrReceiptError] = useState<string | null>(null);
  const [strReceiptEpisodeId, setStrReceiptEpisodeId] = useState("");
  const [strReceiptItemSha, setStrReceiptItemSha] = useState("");

  // r1 original refs from GET ?revision=N; only for display, never edited.
  const [optRevisionList, setOptRevisionList] = useState<CollectionRevisionList | null>(null);
  const [bRevisionLoading, setBRevisionLoading] = useState(false);
  const [strRevisionError, setStrRevisionError] = useState<string | null>(null);
  const [strOriginalRevision, setStrOriginalRevision] = useState("");
  const [optOriginalDetail, setOptOriginalDetail] = useState<Record<string, unknown> | null>(null);
  const [strOriginalRefsError, setStrOriginalRefsError] = useState<string | null>(null);
  const [bOriginalRefsLoading, setBOriginalRefsLoading] = useState(false);

  // Receipt item resolve: the outer transfer/return refs are only reported
  // metadata and may be wrong; real pins come from the authorized revision GET.
  const [strReceiptRevision, setStrReceiptRevision] = useState("");
  const [strReceiptOrderId, setStrReceiptOrderId] = useState("");
  const [optReceiptRevisionDetail, setOptReceiptRevisionDetail] =
    useState<Record<string, unknown> | null>(null);
  const [strReceiptRefsError, setStrReceiptRefsError] = useState<string | null>(null);
  const [bReceiptRefsLoading, setBReceiptRefsLoading] = useState(false);
  // Latest resolved record explicitly returned by this session's resolve response,
  // keyed by episode. Used only for the subsequent no_credit correction.
  const [mapResolvedRecordIds, setMapResolvedRecordIds] = useState<Record<string, string>>({});

  const [optRecordResponse, setOptRecordResponse] = useState<RecordDifferenceResponse | null>(null);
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
  const nReceiptDetailTokenRef = useRef(0);
  const nOriginalDetailTokenRef = useRef(0);
  const mapIntentKeyRef = useRef(new Map<string, string>());

  useEffect(() => {
    bMountedRef.current = true;
    return () => { bMountedRef.current = false; };
  }, []);

  const applyFirstPage = useCallback((page: AssignmentDifferencePage) => {
    setArrItems(page.items);
    setStrNextCursor(page.next_cursor);
    setBHasMore(page.has_more && page.next_cursor !== "");
    setStrWatermark(page.authoritative_watermark);
    setStrIssuer(page.issuer);
  }, []);

  const loadFirstPage = useCallback(async () => {
    const strTask = strTaskId;
    const nToken = ++nListTokenRef.current;
    setBListLoading(true);
    setStrListError(null);
    setStrListNote(null);
    setArrItems([]);
    setStrNextCursor("");
    setBHasMore(false);
    try {
      const jsRaw = await new CollectionTaskApi(api).listAssignmentDifferences(strTask, { limit: 50 });
      if (!bMountedRef.current || taskIdRef.current !== strTask ||
          apiRef.current !== api || nListTokenRef.current !== nToken) return;
      applyFirstPage(readAssignmentDifferencePage(jsRaw));
    } catch (err) {
      if (bMountedRef.current && taskIdRef.current === strTask &&
          apiRef.current === api && nListTokenRef.current === nToken) {
        setStrListError(describeFailure(err));
      }
    } finally {
      if (bMountedRef.current && taskIdRef.current === strTask &&
          nListTokenRef.current === nToken) {
        setBListLoading(false);
      }
    }
  }, [api, strTaskId, applyFirstPage]);

  useEffect(() => {
    void loadFirstPage();
  }, [loadFirstPage]);

  const loadMore = useCallback(async () => {
    if (!bHasMore || strNextCursor === "" || strWatermark === "" || bListLoading) return;
    const strTask = strTaskId;
    const strExpected = strWatermark;
    const nToken = ++nListTokenRef.current;
    setBListLoading(true);
    setStrListError(null);
    setStrListNote(null);
    try {
      const jsRaw = await new CollectionTaskApi(api).listAssignmentDifferences(strTask, {
        limit: 50,
        cursor: strNextCursor,
        expectedWatermark: strExpected,
      });
      if (!bMountedRef.current || taskIdRef.current !== strTask ||
          apiRef.current !== api || nListTokenRef.current !== nToken) return;
      const page = readAssignmentDifferencePage(jsRaw);
      if (page.authoritative_watermark !== strExpected) {
        await loadFirstPage();
        if (bMountedRef.current && taskIdRef.current === strTask) {
          setStrListNote("列表水位已变化，已重新读取第一页；未保留或拼接旧页行。");
        }
        return;
      }
      setArrItems((prev) => [...prev, ...page.items]);
      setStrNextCursor(page.next_cursor);
      setBHasMore(page.has_more && page.next_cursor !== "");
      setStrWatermark(page.authoritative_watermark);
      setStrIssuer(page.issuer);
    } catch (err) {
      if (bMountedRef.current && taskIdRef.current === strTask &&
          apiRef.current === api && nListTokenRef.current === nToken) {
        if (isStaleListError(err)) {
          await loadFirstPage();
          if (bMountedRef.current && taskIdRef.current === strTask) {
            setStrListNote("列表水位已变化，已重新读取第一页；未保留或拼接旧页行。");
          }
        } else {
          setStrListError(describeFailure(err));
        }
      }
    } finally {
      if (bMountedRef.current && taskIdRef.current === strTask && nListTokenRef.current === nToken) {
        setBListLoading(false);
      }
    }
  }, [api, strTaskId, bHasMore, strNextCursor, strWatermark, bListLoading, loadFirstPage]);

  const arrEpisodes = activeDetail.episodes ?? [];
  const strReceiptTransfer = optReceipt?.transfer_id || strReceiptTransferId.trim();
  const subject: AttributionSubject | null = strSubjectMode === "registered"
    ? registeredEpisodeSubject(strRegisteredEpisodeId)
    : receiptItemSubject(strReceiptTransfer, {
      episode_id: strReceiptEpisodeId,
      sha256: strReceiptItemSha,
    });
  const strSubjectError = validateAttributionSubject(subject);
  const bCanRecord = bCanWrite && nStateVersion !== null;
  const bReceiptResolve = bReceiptResolveEnabled && strSubjectMode === "receipt";
  const bResolveAvailable = bResolveEnabled || bReceiptResolve;
  const bAnyResolveEnabled = bResolveEnabled || bReceiptResolveEnabled;
  const bResolve = bResolveAvailable && form.decision === "resolve";
  const currentTaskRef = readExactTaskRef(activeDetail.ref ?? null);
  const nActiveRevision = num(activeDetail.revision);
  const arrHistoricalEpisodes: CollectionEpisode[] = [];
  if (bResolveEnabled && optOriginalDetail !== null) {
    const arrRaw = Array.isArray(optOriginalDetail.episodes) ? optOriginalDetail.episodes : [];
    for (const rawEpisode of arrRaw) {
      const jsEpisode = obj(rawEpisode);
      if (text(jsEpisode.episode_id) !== "") {
        arrHistoricalEpisodes.push(jsEpisode as unknown as CollectionEpisode);
      }
    }
  }
  const arrReceiptRevisionEpisodes: CollectionEpisode[] = [];
  if (bReceiptResolveEnabled && optReceiptRevisionDetail !== null) {
    const arrRaw = Array.isArray(optReceiptRevisionDetail.episodes)
      ? optReceiptRevisionDetail.episodes : [];
    for (const rawEpisode of arrRaw) {
      const jsEpisode = obj(rawEpisode);
      if (text(jsEpisode.episode_id) !== "") {
        arrReceiptRevisionEpisodes.push(jsEpisode as unknown as CollectionEpisode);
      }
    }
  }
  const arrSubjectEpisodes = strSubjectMode === "registered"
    ? (bResolveEnabled ? arrHistoricalEpisodes : arrEpisodes)
    : (bReceiptResolveEnabled ? arrReceiptRevisionEpisodes : arrEpisodes);
  const strSubjectEpisodeId = subject?.episode_id ?? "";
  const optSubjectEpisode = arrSubjectEpisodes.find(
    (ep) => text(ep.episode_id) === strSubjectEpisodeId) ?? null;
  const nSelectedOriginalRevision = Number(strOriginalRevision);
  const nSelectedReceiptRevision = Number(strReceiptRevision);
  const nSubjectRevision = strSubjectMode === "receipt"
    ? (Number.isSafeInteger(nSelectedReceiptRevision) && nSelectedReceiptRevision >= 1
      ? nSelectedReceiptRevision
      : (num(optReceiptRevisionDetail?.revision) ?? nActiveRevision))
    : Number.isSafeInteger(nSelectedOriginalRevision) && nSelectedOriginalRevision >= 1
      ? nSelectedOriginalRevision
      : (num(optSubjectEpisode?.task_revision) ?? nActiveRevision);
  const strSubjectOrderId = text(optSubjectEpisode?.execution_order_id);
  const rowOriginalRefs = readOriginalRefsFromRecord(optSubjectEpisode);
  const receiptReportedRefs = readOriginalRefsFromRecord(optReceipt?.raw);
  const arrReceiptOrders = Array.isArray(optReceiptRevisionDetail?.orders)
    ? optReceiptRevisionDetail.orders : [];
  const arrReceiptOrderOptions = arrReceiptOrders.map((rawOrder) => {
    const jsOrder = obj(rawOrder);
    return {
      strOrderId: text(jsOrder.execution_order_id),
      ref: readExactOrderRef(jsOrder.ref),
    };
  }).filter((option) => option.strOrderId !== "");
  const strReceiptPreselectedOrderId = bReceiptResolve
    ? readReceiptEpisodeOrderId(optReceiptRevisionDetail, strReceiptEpisodeId)
    : "";
  const receiptCandidateRefs = bReceiptResolveEnabled
    ? readReceiptCandidateRefsFromRevisionDetail(
      optReceiptRevisionDetail, strReceiptOrderId)
    : { task_ref: null, order_ref: null };
  const originalRefs = strSubjectMode === "registered"
    ? (rowOriginalRefs.task_ref !== null && rowOriginalRefs.order_ref !== null
      ? rowOriginalRefs
      : readOriginalRefsFromRevisionDetail(optOriginalDetail, strSubjectOrderId))
    : bReceiptResolveEnabled
      ? receiptCandidateRefs
      : readOriginalRefsFromRecord(optReceipt?.raw);
  const strSessionResolvedRecordId = mapResolvedRecordIds[strSubjectEpisodeId] ?? "";
  // Revocation must use the server's current projection/refetch. The active
  // detail wins over a historical revision row and the differences list order
  // is never consulted for the overlay.
  const optProjectionEpisode = arrEpisodes.find(
    (ep) => text(ep.episode_id) === strSubjectEpisodeId) ?? optSubjectEpisode;
  // Server-known current wins over this session's last write; session fallback is
  // only for the window where active detail has no projection row yet.
  const latestOverlay: LatestAttributionOverlay =
    selectLatestOverlay(optProjectionEpisode, strSessionResolvedRecordId);
  // Any prior decision (hold/no_credit/resolve) writes a current pointer; a new
  // append must supersede it explicitly. Never infer a predecessor from list order.
  const strRequiredSupersedes = bReceiptResolve
    ? selectRequiredSupersedes(optProjectionEpisode, strSessionResolvedRecordId)
    : "";
  const strReceiptEvidenceError = !bReceiptResolve
    ? ""
    : strReceiptEpisodeId === ""
      ? "选择一个真实回执 item。"
      : strReceiptRevision === ""
        ? "选择回执证据所在 revision；外层回执上报不作为固定引用。"
        : bReceiptRefsLoading
          ? ""
          : optReceiptRevisionDetail === null
            ? (strReceiptRefsError ?? "回执证据 revision 详情尚未读取。")
            : strReceiptOrderId === ""
              ? (arrReceiptOrders.length === 0
                ? "该 revision 没有可选执行单，不能安全解析证据固定引用。"
                : "选择候选原始执行单；错误上报的迟到 attempt 可能没有登记行。")
              : receiptCandidateRefs.task_ref === null || receiptCandidateRefs.order_ref === null
                ? "所选执行单没有服务端签发的完整固定引用。"
                : "";
  const resolveForm: ResolveDifferenceForm = {
    record_id: form.record_id,
    supersedes_record_id: strRequiredSupersedes !== ""
      ? strRequiredSupersedes : form.supersedes_record_id,
    reason: form.reason,
    resolved_task_ref: originalRefs.task_ref,
    resolved_order_ref: originalRefs.order_ref,
    credit_task_ref: currentTaskRef,
  };
  const writeRoute: DifferenceWriteRoute = bResolveAvailable
    ? selectDifferenceWriteRoute(form.decision, latestOverlay, bReceiptResolve)
    : { route: "audit", prior_resolved_record_id: "" };
  const bResolveReady = !bResolve ||
    (originalRefs.task_ref !== null && originalRefs.order_ref !== null && currentTaskRef !== null);
  const bRouteReady = writeRoute.route !== "blocked";
  const bCanSubmit = bCanRecord && bRouteReady && bResolveReady;

  function setFormField(patch: Partial<DifferenceRecordForm>) {
    setForm((prev) => ({ ...prev, ...patch }));
  }

  function setReceiptTransferInput(strValue: string) {
    nReceiptTokenRef.current += 1;
    nReceiptDetailTokenRef.current += 1;
    setStrReceiptTransferId(strValue);
    setOptReceipt(null);
    setStrReceiptError(null);
    setStrReceiptEpisodeId("");
    setStrReceiptItemSha("");
    setStrReceiptRevision("");
    setStrReceiptOrderId("");
    setOptReceiptRevisionDetail(null);
    setStrReceiptRefsError(null);
  }

  async function loadReceipt() {
    const strTransfer = strReceiptTransferId.trim();
    if (!isTransferId(strTransfer)) {
      setStrReceiptError("transfer_id 格式无效。");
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
        setStrReceiptError("服务端返回的返回回执无法识别。");
        return;
      }
      setOptReceipt(receipt);
      setStrReceiptEpisodeId("");
      setStrReceiptItemSha("");
      setStrReceiptRevision("");
      setStrReceiptOrderId("");
      setOptReceiptRevisionDetail(null);
      setStrReceiptRefsError(null);
      if (bReceiptResolveEnabled) {
        // Default to the receipt's reported fixed ref when it is usable, but
        // only the authorized revision GET supplies the submitted pins.
        const reported = readOriginalRefsFromRecord(receipt.raw);
        const nReportedRevision = num(reported.task_ref?.revision);
        if (nReportedRevision !== null && Number.isSafeInteger(nReportedRevision) &&
            nReportedRevision >= 1) {
          await selectReceiptRevision(String(nReportedRevision));
        }
      }
    } catch (err) {
      if (bMountedRef.current && taskIdRef.current === strTask &&
          apiRef.current === api && nReceiptTokenRef.current === nToken) {
        setStrReceiptError(describeApiError(err));
      }
    } finally {
      if (bMountedRef.current && taskIdRef.current === strTask) setBReceiptLoading(false);
    }
  }

  async function loadOriginalRevisions() {
    const strTask = strTaskId;
    const nToken = ++nOriginalDetailTokenRef.current;
    setBRevisionLoading(true);
    setStrRevisionError(null);
    try {
      const jsRaw = await new CollectionTaskApi(api).listRevisions(strTask);
      if (!bMountedRef.current || taskIdRef.current !== strTask ||
          apiRef.current !== api || nOriginalDetailTokenRef.current !== nToken) return;
      setOptRevisionList(readRevisionList(jsRaw));
    } catch (err) {
      if (bMountedRef.current && taskIdRef.current === strTask &&
          apiRef.current === api && nOriginalDetailTokenRef.current === nToken) {
        setStrRevisionError(describeApiError(err));
      }
    } finally {
      if (bMountedRef.current && taskIdRef.current === strTask &&
          nOriginalDetailTokenRef.current === nToken) {
        setBRevisionLoading(false);
      }
    }
  }

  async function selectOriginalRevision(strRevision: string) {
    setStrOriginalRevision(strRevision);
    setStrRegisteredEpisodeId("");
    setOptOriginalDetail(null);
    setStrOriginalRefsError(null);
    const nRevision = Number(strRevision);
    if (!Number.isSafeInteger(nRevision) || nRevision < 1) return;
    if (num(activeDetail.revision) === nRevision) {
      setOptOriginalDetail(activeDetail as unknown as Record<string, unknown>);
      return;
    }
    const strTask = strTaskId;
    const nToken = ++nOriginalDetailTokenRef.current;
    setBOriginalRefsLoading(true);
    try {
      const jsRaw = await new CollectionTaskApi(api).get(strTask, nRevision);
      if (!bMountedRef.current || taskIdRef.current !== strTask ||
          apiRef.current !== api || nOriginalDetailTokenRef.current !== nToken) return;
      const jsDetail = obj(jsRaw);
      const nReturned = num(jsDetail.revision);
      if (nReturned !== nRevision) {
        setStrOriginalRefsError(
          `服务端返回 r${nReturned ?? "未知"}，与所选原始 revision r${nRevision} 不一致；不展示错误版本。`,
        );
        return;
      }
      setOptOriginalDetail(jsDetail);
    } catch (err) {
      if (bMountedRef.current && taskIdRef.current === strTask &&
          apiRef.current === api && nOriginalDetailTokenRef.current === nToken) {
        setStrOriginalRefsError(describeApiError(err));
      }
    } finally {
      if (bMountedRef.current && taskIdRef.current === strTask &&
          nOriginalDetailTokenRef.current === nToken) {
        setBOriginalRefsLoading(false);
      }
    }
  }

  /**
   * 回执 item 的证据 revision：只读 GET，不用外层 transfer/return 的 reported refs
   * 直接构造 resolved 引用。选中的详情只用于展示/校验固定引用，不改变原始证据。
   */
  async function selectReceiptRevision(strRevision: string) {
    setStrReceiptRevision(strRevision);
    setStrReceiptOrderId("");
    setOptReceiptRevisionDetail(null);
    setStrReceiptRefsError(null);
    const nRevision = Number(strRevision);
    if (!Number.isSafeInteger(nRevision) || nRevision < 1) return;
    if (num(activeDetail.revision) === nRevision) {
      const jsDetail = activeDetail as unknown as Record<string, unknown>;
      setOptReceiptRevisionDetail(jsDetail);
      setStrReceiptOrderId(readReceiptEpisodeOrderId(jsDetail, strReceiptEpisodeId));
      return;
    }
    const strTask = strTaskId;
    const nToken = ++nReceiptDetailTokenRef.current;
    setBReceiptRefsLoading(true);
    try {
      const jsRaw = await new CollectionTaskApi(api).get(strTask, nRevision);
      if (!bMountedRef.current || taskIdRef.current !== strTask ||
          apiRef.current !== api || nReceiptDetailTokenRef.current !== nToken) return;
      const jsDetail = obj(jsRaw);
      const nReturned = num(jsDetail.revision);
      if (nReturned !== nRevision) {
        setStrReceiptRefsError(
          `服务端返回 r${nReturned ?? "未知"}，与所选回执证据 revision r${nRevision} 不一致；不展示错误版本。`,
        );
        return;
      }
      setOptReceiptRevisionDetail(jsDetail);
      setStrReceiptOrderId(readReceiptEpisodeOrderId(jsDetail, strReceiptEpisodeId));
    } catch (err) {
      if (bMountedRef.current && taskIdRef.current === strTask &&
          apiRef.current === api && nReceiptDetailTokenRef.current === nToken) {
        setStrReceiptRefsError(describeApiError(err));
      }
    } finally {
      if (bMountedRef.current && taskIdRef.current === strTask &&
          nReceiptDetailTokenRef.current === nToken) {
        setBReceiptRefsLoading(false);
      }
    }
  }

  useEffect(() => {
    if (bResolveEnabled) return;
    if (strSubjectMode === "receipt" && bReceiptResolveEnabled) return;
    setForm((prev) => (prev.decision === "resolve" ? { ...prev, decision: "hold" } : prev));
  }, [bResolveEnabled, bReceiptResolveEnabled, strSubjectMode]);

  function openForm() {
    if (!bCanWrite) return;
    setBFormOpen(true);
    setForm(emptyForm());
    setJsFieldErrors({});
    setStrError(null);
    setStrNote(null);
    setOptRecordResponse(null);
    setStrSubjectMode(bResolveEnabled || arrEpisodes.length > 0 ? "registered" : "receipt");
    setStrRegisteredEpisodeId(bResolveEnabled ? "" : text(arrEpisodes[0]?.episode_id));
    setStrReceiptTransferId("");
    setOptReceipt(null);
    setStrReceiptError(null);
    setStrReceiptEpisodeId("");
    setStrReceiptItemSha("");
    setStrReceiptRevision("");
    setStrReceiptOrderId("");
    setOptReceiptRevisionDetail(null);
    setStrReceiptRefsError(null);
    setStrOriginalRevision("");
    setOptOriginalDetail(null);
    setStrOriginalRefsError(null);
    if (bResolveEnabled || bReceiptResolveEnabled) void loadOriginalRevisions();
  }

  async function submitRecord() {
    if (!bCanRecord || bBusyRef.current || nStateVersion === null) return;
    if (subject === null) {
      setStrError({ message: "归属差异记录还不完整。", hint: "选择已登记 episode 或真实返回回执条目。" });
      return;
    }
    if (bResolveAvailable && writeRoute.route === "blocked") {
      setStrError({
        message: "无法安全选择归属写入端点。",
        hint: writeRoute.reason,
      });
      return;
    }
    if (bResolve && bReceiptResolve && strReceiptEvidenceError !== "") {
      setStrError({
        message: "回执证据固定引用不可用。",
        hint: strReceiptEvidenceError,
      });
      return;
    }
    const strTask = strTaskId;
    let jsBody: RecordDifferenceInput | AttributionCorrectionInput;
    let bCorrection = false;
    let bResolveDecision = false;
    let strSupersedes = "";
    // Receipt append must point at the server current pointer when one exists,
    // including a prior hold/no_credit audit. Never guess a predecessor.
    const effectiveForm = bReceiptResolve && strRequiredSupersedes !== ""
      ? { ...form, supersedes_record_id: strRequiredSupersedes }
      : form;

    if (bResolve) {
      const check = validateResolveDifferenceForm(
        resolveForm, subject, strTaskId, currentTaskRef);
      setJsFieldErrors(check.fields);
      if (!check.ok) {
        setStrError({
          message: "人工归属纠正还不完整。",
          hint: check.fields._subject ?? "",
        });
        return;
      }
      const body = buildResolveCorrectionBody(resolveForm, subject, nStateVersion);
      if (body === null) {
        setStrError({
          message: "缺少完整的原始执行/当前生效固定引用。",
          hint: "页面不提供自填摘要或任意修订选择；等服务端返回显式引用后再提交。",
        });
        return;
      }
      jsBody = body;
      bCorrection = true;
      bResolveDecision = true;
      strSupersedes = body.supersedes_record_id ?? "";
    } else if (bResolveAvailable && writeRoute.route === "correction") {
      if (form.decision !== "hold" && form.decision !== "no_credit") {
        setStrError({ message: "纠正端点只接受 hold / no_credit 撤销决定。", hint: "" });
        return;
      }
      const check = validateDifferenceRecordForm(
        { ...form, supersedes_record_id: "" }, subject);
      setJsFieldErrors(check.fields);
      if (!check.ok) {
        setStrError({
          message: "归属纠正还不完整。",
          hint: check.fields._subject ?? "",
        });
        return;
      }
      const body = buildDeclineCorrectionBody(
        { record_id: form.record_id, decision: form.decision, reason: form.reason },
        subject, nStateVersion, writeRoute.prior_resolved_record_id);
      if (body === null) {
        setStrError({
          message: "缺少最新的 resolved 覆盖记录 ID。",
          hint: "不能推断最新决定；服务端必须显式给出 attribution_overlay + credit_record_id。",
        });
        return;
      }
      jsBody = body;
      bCorrection = true;
      strSupersedes = body.supersedes_record_id;
    } else {
      const check = validateDifferenceRecordForm(effectiveForm, subject);
      setJsFieldErrors(check.fields);
      if (!check.ok) {
        setStrError({
          message: "归属差异记录还不完整。",
          hint: check.fields._subject ?? "",
        });
        return;
      }
      jsBody = buildDifferenceRecordBody(effectiveForm, subject, nStateVersion);
      strSupersedes = jsBody.supersedes_record_id ?? "";
    }

    const bOk = await requestConfirm({
      strTitle: bResolveDecision
        ? "记录人工归属纠正？"
        : bCorrection
          ? "撤销已 resolved 的归属投影？"
          : "记录归属差异？",
      strMessage: bResolveDecision ? (
        <p>
          只追加人工归属纠正记录；resolved 使用**原始执行**固定引用，credit 使用
          **当前生效修订**固定引用。不改写原始采集声明或原执行单，也不由本页决定
          实际 QC/合格结论。affects_counts 以服务端返回为准。
        </p>
      ) : bCorrection ? (
        <p>
          将替代该 episode 最新的 resolved 覆盖记录，使实际投影可按服务端结果下降。
          历史归属记录不改写，也不由本页决定实际 QC 或合格结论。
        </p>
      ) : (
        <p>
          {bAnyResolveEnabled
            ? "本页记录 hold/no_credit 审计事实；不推断或覆盖未知归属投影，"
              + "服务端会按 current pointer 核对前置记录。是否影响计数以服务端返回为准。"
            : "本页只记录 hold / no_credit 审计事实；不提供 resolve/credit 入口，"
              + "也不改变任务计数、合格结论或执行单建议。服务端会核对 subject 与前置版本。"}
        </p>
      ),
      strConfirmLabel: bResolveDecision ? "记录纠正" : bCorrection ? "撤销投影" : "记录差异",
      strCancelLabel: "返回核对",
      arrDetails: [
        { strLabel: "record_id", strValue: jsBody.record_id },
        { strLabel: "决定", strValue: decisionLabel(jsBody.review.decision) },
        { strLabel: "subject", strValue: subjectSummary(subject) },
        ...(strSupersedes !== ""
          ? [{ strLabel: "替代记录", strValue: strSupersedes }]
          : []),
        ...(bResolveDecision
          ? [
            {
              strLabel: bReceiptResolve ? "候选原始执行任务（待服务端复核）" : "原始执行任务",
              strValue: fixedRefLabel(originalRefs.task_ref, "task"),
            },
            {
              strLabel: bReceiptResolve ? "候选原始执行单（待服务端复核）" : "原始执行单",
              strValue: fixedRefLabel(originalRefs.order_ref, "order"),
            },
            {
              strLabel: "当前生效修订",
              strValue: fixedRefLabel(currentTaskRef, "task"),
            },
          ]
          : []),
        ...(bCorrection && !bResolveDecision
          ? [{
            strLabel: "最新 resolved 覆盖",
            strValue: writeRoute.prior_resolved_record_id,
          }]
          : []),
      ],
    });
    if (!bOk || !bMountedRef.current || taskIdRef.current !== strTask) return;

    const strPath = bCorrection
      ? `/v1/collection-tasks/${strTask}/attribution-corrections`
      : `/v1/collection-tasks/${strTask}/assignment-differences`;
    const intent = intentKey(mapIntentKeyRef.current, strPath, jsBody, () => crypto.randomUUID());
    bBusyRef.current = true;
    setBBusy(true);
    setStrError(null);
    setStrNote(null);
    try {
      const jsRaw = bCorrection
        ? await new CollectionTaskApi(api).recordAttributionCorrection(
          strTask, jsBody as AttributionCorrectionInput, intent.key)
        : await new CollectionTaskApi(api).recordAssignmentDifference(
          strTask, jsBody as RecordDifferenceInput, intent.key);
      if (!bMountedRef.current || taskIdRef.current !== strTask || apiRef.current !== api) return;
      mapIntentKeyRef.current.delete(intent.fingerprint);
      const response = readRecordDifferenceResponse(jsRaw);
      setOptRecordResponse(response);
      if (bResolveDecision && response.event?.review.decision === "resolve") {
        const strEpisode = response.event.episode_id || strSubjectEpisodeId;
        if (strEpisode !== "" && isAttributionRecordId(response.event.record_id)) {
          setMapResolvedRecordIds((prev) => ({
            ...prev,
            [strEpisode]: response.event!.record_id,
          }));
        }
      }
      if (bCorrection && !bResolveDecision && strSubjectEpisodeId !== "") {
        setMapResolvedRecordIds((prev) => {
          const next = { ...prev };
          delete next[strSubjectEpisodeId];
          return next;
        });
      }
      setBFormOpen(false);
      setJsFieldErrors({});
      const strCounts = response.affects_counts === null
        ? "affects_counts 未知"
        : `affects_counts=${String(response.affects_counts)}`;
      setStrNote(bResolveDecision
        ? `人工归属纠正已${response.status === "replayed" ? "重放" : "保存"}；${strCounts}。原始执行单与原始采集声明未被改写，实际 QC 不由本页决定。`
        : bCorrection
          ? `归属纠正已${response.status === "replayed" ? "重放" : "保存"}；${strCounts}。最新 resolved 投影按服务端结果撤销；历史记录不改写。`
          : `差异记录已${response.status === "replayed" ? "重放" : "保存"}；${strCounts}。`);
      await fnReloadTask();
      await loadFirstPage();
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

  const arrReceiptItems = (optReceipt?.items ?? []).filter(
    (item) => item.episode_id !== "" && /^[0-9a-f]{64}$/.test(item.sha256));
  const nSelectedReceiptIndex = arrReceiptItems.findIndex(
    (item) => item.episode_id === strReceiptEpisodeId && item.sha256 === strReceiptItemSha);
  const strSelectedRecordId = optRecordResponse?.event?.record_id ?? "";

  return (
    <div className={styles.attributionSection} aria-labelledby={`${idPrefix}-attribution`}
      data-testid="attribution-section">
      <div className={styles.sectionHead}>
        <h4 id={`${idPrefix}-attribution`} className={styles.subHead}>归属差异审计</h4>
        <div className={styles.formActions}>
          <button type="button" onClick={() => void loadFirstPage()} disabled={bListLoading || bBusy}>
            {bListLoading ? "读取中…" : "刷新第一页"}
          </button>
          {bCanWrite && (
            <button type="button" onClick={openForm} disabled={bBusy || nStateVersion === null}
              data-testid="attribution-open"
              title={nStateVersion === null ? "任务状态版本未知，先重新读取。" : undefined}>
              {bAnyResolveEnabled ? "记录归属决定" : "记录差异"}
            </button>
          )}
        </div>
      </div>
      <p className={styles.footnote}>
        {bAnyResolveEnabled
          ? "hold/no_credit 仅追加审计；resolve 只在服务端对应能力开启时提交（回执 item 需 attribution_receipt_resolve_enabled）。追加记录不改写原执行单或原始采集声明，也不由本页决定实际 QC/合格结论。"
          : "只读审计列表与 hold / no_credit 记录；resolve/credit 入口未开放。本页新增记录不改变任务计数或合格结论，也不作为补派/改派建议。"}
      </p>
      <div className={styles.handoverRow}>
        <span className={styles.muted}>issuer {strIssuer || "未知"}</span>
        <span className={styles.muted}>watermark {strWatermark || "未知"}</span>
      </div>

      <ErrorBlock failure={strListError} />
      {strListNote !== null && <p className={styles.note} role="status">{strListNote}</p>}
      {bListLoading && arrItems.length === 0 && <p className={styles.muted}>正在读取差异列表…</p>}
      {!bListLoading && arrItems.length === 0 && strListError === null && (
        <p className={styles.muted}>尚无归属差异记录。</p>
      )}

      {arrItems.length > 0 && (
        <ul className={styles.historyList}>
          {arrItems.map((item, nIndex) => (
            <li key={`${item.record_id}-${nIndex}`} className={styles.historyItem}>
              <div className={styles.historyRow}>
                <CopyableId value={item.record_id} label="record_id" head={20} />
                <BadgeTone tone={decisionTone(item.review.decision)}>
                  {decisionLabel(item.review.decision)}
                </BadgeTone>
                {item.episode_id !== "" && <CopyableId value={item.episode_id} label="episode" head={20} />}
                {item.decided_at !== "" && <span className={styles.muted}>{formatTime(item.decided_at)}</span>}
              </div>
              <p className={styles.historyReason}>{item.review.reason || "（未注明原因）"}</p>
              <p className={styles.historyCounts}>
                subject: {subjectSummary(item.subject)}
                {item.supersedes_record_id !== "" ? ` · 替代 ${item.supersedes_record_id}` : ""}
                {item.actor !== "" ? ` · actor ${item.actor}` : ""}
              </p>
              {item.review.decision === "resolve" && (
                <p className={styles.historyCounts}>
                  人工纠正：resolved 任务 {fixedRefLabel(item.review.resolved_task_ref, "task")}
                  {" · "}resolved 执行单 {fixedRefLabel(item.review.resolved_order_ref, "order")}
                  {" · "}{item.review.credit_task_ref === null
                    ? "不产生 credit"
                    : `credit ${fixedRefLabel(item.review.credit_task_ref, "task")}`}
                </p>
              )}
              {item.content_sha256 !== "" && (
                <p className={styles.historyCounts} title={item.content_sha256}>
                  content SHA {item.content_sha256.slice(0, 16)}…
                </p>
              )}
              <details className={styles.attributionRaw}>
                <summary>原始审计 JSON</summary>
                <pre>{JSON.stringify(item.raw, null, 2)}</pre>
              </details>
            </li>
          ))}
        </ul>
      )}

      {bHasMore && strNextCursor !== "" && (
        <button type="button" className={styles.moreBtn} onClick={() => void loadMore()} disabled={bListLoading || bBusy}>
          {bListLoading ? "加载中…" : "加载更多"}
        </button>
      )}

      <ErrorBlock failure={strError} />
      {strNote !== null && <p className={styles.note} role="status">{strNote}</p>}

      {optRecordResponse !== null && (
        <div className={styles.attributionResponse}>
          <div className={styles.handoverRow}>
            <BadgeTone tone={optRecordResponse.status === "replayed" ? "blue" : "green"}>
              {optRecordResponse.status || "状态未知"}
            </BadgeTone>
            {strSelectedRecordId !== "" && <CopyableId value={strSelectedRecordId} label="record_id" head={20} />}
            <span className={styles.muted}>
              affects_counts: {optRecordResponse.affects_counts === null ? "未知" : String(optRecordResponse.affects_counts)}
            </span>
            {optRecordResponse.state_version !== null && (
              <span className={styles.muted}>state_version {optRecordResponse.state_version}</span>
            )}
          </div>
          {optRecordResponse.event !== null && (
            <p className={styles.historyCounts}>
              {decisionLabel(optRecordResponse.event.review.decision)} · {optRecordResponse.event.review.reason}
            </p>
          )}
          {optRecordResponse.event?.review.decision === "resolve" && (
            <div className={styles.attributionResponse}>
              <p className={styles.historyCounts}>
                resolved 任务 {fixedRefLabel(optRecordResponse.event.review.resolved_task_ref, "task")}
                {" · "}resolved 执行单 {fixedRefLabel(optRecordResponse.event.review.resolved_order_ref, "order")}
                {" · "}{optRecordResponse.event.review.credit_task_ref === null
                  ? "不产生 credit"
                  : `credit ${fixedRefLabel(optRecordResponse.event.review.credit_task_ref, "task")}`}
              </p>
              <p className={styles.footnote}>
                人工纠正只追加归属记录；原始执行单与原始采集声明未被改写，实际 QC/合格结论不由本页决定。
                credit 等效关系由服务端按不可变范围核对。
              </p>
            </div>
          )}
          <p className={styles.footnote}>
            affects_counts 按服务端原值展示；页面不据此推断归属、资格或补派结论。
          </p>
        </div>
      )}

      {bFormOpen && (
        <div className={styles.attributionForm}>
          <div className={styles.sectionHead}>
            <h5 className={styles.subHead}>
              {bAnyResolveEnabled ? "记录 hold / no_credit / resolve" : "记录 hold / no_credit"}
            </h5>
            <button type="button" onClick={() => setBFormOpen(false)} disabled={bBusy}>收起</button>
          </div>
          <p className={styles.footnote}>
            {bAnyResolveEnabled
              ? "resolve 只在服务端对应能力开启时提交；人工纠正只追加归属记录，不改原执行单或原始声明，也不决定实际 QC。subject 必须是已知平台行或真实返回回执 item。"
              : "不提供 resolve/credit 入口；不声称资格或计数变化。subject 必须是已知平台行或真实返回回执 item。"}
          </p>
          <form className={styles.formGrid} onSubmit={(e) => { e.preventDefault(); void submitRecord(); }}>
            <div className={styles.field}>
              <label htmlFor={`${idPrefix}-record-id`}>record_id<span className={styles.req} aria-hidden="true"> *</span></label>
              <input id={`${idPrefix}-record-id`} value={form.record_id}
                data-testid="attribution-record-id"
                onChange={(e) => setFormField({ record_id: e.target.value })}
                aria-invalid={jsFieldErrors.record_id !== undefined || undefined}
                aria-describedby={`${idPrefix}-record-id-err`} autoComplete="off" spellCheck={false} />
              <div className={styles.fieldMeta}>
                <span>1–128 位字母/数字/-/_/./:；同一记录重试沿用同一 ID。</span>
                <button type="button" onClick={() => setFormField({ record_id: defaultTransferId() })} disabled={bBusy}>
                  换一个新的
                </button>
              </div>
              <FieldError id={`${idPrefix}-record-id-err`} strError={jsFieldErrors.record_id} />
            </div>
            <div className={styles.field}>
              <label htmlFor={`${idPrefix}-supersedes`}>supersedes_record_id（可选）</label>
              <input id={`${idPrefix}-supersedes`}
                value={bReceiptResolve && strRequiredSupersedes !== ""
                  ? strRequiredSupersedes : form.supersedes_record_id}
                onChange={(e) => setFormField({ supersedes_record_id: e.target.value })}
                placeholder={
                  bResolveAvailable && writeRoute.route === "correction" && !bResolve
                    ? "将由最新 resolved 覆盖记录自动替代"
                    : bReceiptResolve && strRequiredSupersedes !== ""
                      ? "由服务端 current pointer 固定"
                      : "必须精确指向该 episode 当前记录"
                }
                disabled={(bResolveAvailable && writeRoute.route === "correction" && !bResolve) ||
                  (bReceiptResolve && strRequiredSupersedes !== "")}
                aria-invalid={jsFieldErrors.supersedes_record_id !== undefined || undefined}
                aria-describedby={`${idPrefix}-supersedes-err`} autoComplete="off" spellCheck={false} />
              {bResolveAvailable && writeRoute.route === "correction" && !bResolve && (
                <div className={styles.fieldMeta}>
                  撤销既有 resolved 覆盖时，supersedes 由服务端可见的最新覆盖记录固定，不能手填。
                </div>
              )}
              {bReceiptResolve && strRequiredSupersedes !== "" && (
                <div className={styles.fieldMeta}>
                  该 episode 已有服务端 current pointer（含 prior hold/no_credit 审计）；
                  新记录必须精确替代 {strRequiredSupersedes}，不从列表顺序推断。
                </div>
              )}
              <FieldError id={`${idPrefix}-supersedes-err`} strError={jsFieldErrors.supersedes_record_id} />
            </div>
            <div className={styles.field}>
              <label htmlFor={`${idPrefix}-decision`}>评审决定<span className={styles.req} aria-hidden="true"> *</span></label>
              <select id={`${idPrefix}-decision`} data-testid="attribution-decision"
                value={form.decision}
                onChange={(e) => setFormField({ decision: e.target.value })}>
                <option value="hold">暂缓核对</option>
                <option value="no_credit">不纳入本次归因</option>
                {bResolveAvailable && <option value="resolve">人工纠正归属（不改原执行单）</option>}
              </select>
              <div className={styles.fieldMeta}>
                {bResolveAvailable
                  ? "resolve 不改原执行单或实际 QC；是否产生 credit 与 affects_counts 以服务端返回为准。"
                  : "resolve / credit 未开放。"}
              </div>
              <FieldError id={`${idPrefix}-decision-err`} strError={jsFieldErrors.decision} />
            </div>

            <div className={styles.field}>
              <label>subject 类型</label>
              <div className={styles.filterBar} role="group" aria-label="归属 subject 类型">
                <button type="button" aria-pressed={strSubjectMode === "registered"}
                  className={strSubjectMode === "registered" ? styles.linkButtonOn : styles.linkButton}
                  onClick={() => setStrSubjectMode("registered")}>
                  已登记 episode
                </button>
                <button type="button" aria-pressed={strSubjectMode === "receipt"}
                  className={strSubjectMode === "receipt" ? styles.linkButtonOn : styles.linkButton}
                  onClick={() => setStrSubjectMode("receipt")}>
                  返回回执条目
                </button>
              </div>
            </div>

            {strSubjectMode === "registered" ? (
              <div className={`${styles.field} ${styles.fieldWide}`}>
                {bResolveEnabled && (
                  <div className={styles.field}>
                    <label htmlFor={`${idPrefix}-original-revision`}>原始 episode 所在 revision（历史只读）</label>
                    <select id={`${idPrefix}-original-revision`}
                      data-testid="attribution-original-revision"
                      value={strOriginalRevision}
                      onChange={(e) => void selectOriginalRevision(e.target.value)}
                      disabled={bRevisionLoading}>
                      <option value="">{bRevisionLoading ? "读取修订列表…" : "选择原始 revision"}</option>
                      {(optRevisionList?.items ?? []).map((item) => (
                        <option key={item.revision} value={String(item.revision)}
                          disabled={item.ref === null}>
                          r{item.revision} · {revisionStatusLabel(item.status)} · {item.change_reason || "（无说明）"}
                        </option>
                      ))}
                    </select>
                    {strRevisionError !== null && (
                      <p className={styles.fieldError} role="alert">{strRevisionError}</p>
                    )}
                    {bOriginalRefsLoading && <p className={styles.muted}>正在读取原始 revision 详情…</p>}
                    <div className={styles.fieldMeta}>
                      只用于定位 original episode；credit 目标仍固定为当前生效修订，不能在这里选择。
                    </div>
                  </div>
                )}
                <label htmlFor={`${idPrefix}-episode`}>已登记 episode pin</label>
                <select id={`${idPrefix}-episode`} data-testid="attribution-episode"
                  value={strRegisteredEpisodeId}
                  onChange={(e) => setStrRegisteredEpisodeId(e.target.value)}
                  disabled={arrSubjectEpisodes.length === 0}>
                  <option value="">{arrSubjectEpisodes.length === 0 ? "当前选择没有已登记 episode" : "选择已登记 episode"}</option>
                  {arrSubjectEpisodes.map((ep: CollectionEpisode) => (
                    <option key={text(ep.episode_id)} value={text(ep.episode_id)}>
                      {text(ep.episode_id)}
                    </option>
                  ))}
                </select>
                <div className={styles.fieldMeta}>
                  只从服务端已登记行选择；不在此声明交付/资格结论。resolve 需先选择原始 revision。
                </div>
              </div>
            ) : (
              <>
                <div className={`${styles.field} ${styles.fieldWide}`}>
                  <label htmlFor={`${idPrefix}-receipt-transfer`}>返回包 transfer_id</label>
                  <div className={styles.lookupRow}>
                    <div className={styles.field}>
                      <input id={`${idPrefix}-receipt-transfer`} value={strReceiptTransferId}
                        onChange={(e) => setReceiptTransferInput(e.target.value)}
                        placeholder="读取已存储回执以选择真实 item"
                        autoComplete="off" spellCheck={false} />
                    </div>
                    <button type="button" onClick={() => void loadReceipt()}
                      disabled={bReceiptLoading || !isTransferId(strReceiptTransferId.trim())}>
                      {bReceiptLoading ? "读取中…" : "读取返回回执"}
                    </button>
                  </div>
                  {strReceiptError !== null && <p className={styles.fieldError} role="alert">{strReceiptError}</p>}
                  {optReceipt !== null && arrReceiptItems.length === 0 && (
                    <p className={styles.muted}>该回执没有可用的 item。</p>
                  )}
                  {arrReceiptItems.length > 0 && (
                    <select data-testid="attribution-receipt-item"
                      value={nSelectedReceiptIndex >= 0 ? String(nSelectedReceiptIndex) : ""}
                      onChange={(e) => {
                        const nIndex = Number(e.target.value);
                        const item = Number.isInteger(nIndex) ? arrReceiptItems[nIndex] : undefined;
                        if (item === undefined) return;
                        setStrReceiptEpisodeId(item.episode_id);
                        setStrReceiptItemSha(item.sha256);
                        setStrReceiptOrderId(
                          readReceiptEpisodeOrderId(optReceiptRevisionDetail, item.episode_id));
                      }}>
                      <option value="">选择一个真实回执 item</option>
                      {arrReceiptItems.map((item, nIndex) => (
                        <option key={`${item.episode_id}-${nIndex}`} value={String(nIndex)}>
                          {item.episode_id} · 回执状态 {item.status || "未知"} · {item.sha256.slice(0, 10)}…
                        </option>
                      ))}
                    </select>
                  )}
                  {bReceiptResolveEnabled && (
                    <>
                      <div className={styles.field}>
                        <label htmlFor={`${idPrefix}-receipt-revision`}>
                          回执证据所在 revision（只读 GET）
                        </label>
                        <select id={`${idPrefix}-receipt-revision`}
                          data-testid="attribution-receipt-revision"
                          value={strReceiptRevision}
                          onChange={(e) => void selectReceiptRevision(e.target.value)}
                          disabled={bRevisionLoading || bReceiptRefsLoading}>
                          <option value="">
                            {bRevisionLoading ? "读取修订列表…" : "选择证据 revision"}
                          </option>
                          {(optRevisionList?.items ?? []).map((item) => (
                            <option key={item.revision} value={String(item.revision)}
                              disabled={item.ref === null}>
                              r{item.revision} · {revisionStatusLabel(item.status)} · {item.change_reason || "（无说明）"}
                            </option>
                          ))}
                        </select>
                        {strRevisionError !== null && (
                          <p className={styles.fieldError} role="alert">{strRevisionError}</p>
                        )}
                        {bReceiptRefsLoading && <p className={styles.muted}>正在读取回执证据 revision…</p>}
                        {strReceiptRefsError !== null && (
                          <p className={styles.fieldError} role="alert">{strReceiptRefsError}</p>
                        )}
                        <div className={styles.fieldMeta}>
                          只使用该 revision GET 的服务端签发固定引用；外层回执上报不作为
                          resolve 依据。错误上报的迟到 attempt 可能没有登记行。
                        </div>
                      </div>
                      <div className={styles.field}>
                        <label htmlFor={`${idPrefix}-receipt-order`}>
                          候选原始执行单（服务端签发 ref）
                        </label>
                        <select id={`${idPrefix}-receipt-order`}
                          data-testid="attribution-receipt-order"
                          value={strReceiptOrderId}
                          onChange={(e) => setStrReceiptOrderId(e.target.value)}
                          disabled={optReceiptRevisionDetail === null ||
                            bReceiptRefsLoading || arrReceiptOrderOptions.length === 0}>
                          <option value="">
                            {optReceiptRevisionDetail === null
                              ? "先选择证据 revision"
                              : arrReceiptOrderOptions.length === 0
                                ? "该 revision 没有可选执行单"
                                : "选择候选原始执行单"}
                          </option>
                          {arrReceiptOrderOptions.map((option) => (
                            <option key={option.strOrderId} value={option.strOrderId}
                              disabled={option.ref === null}>
                              {formatOrderRef(option.strOrderId,
                                option.ref?.revision ?? undefined)}
                              {option.ref === null ? " · 缺少固定引用" : ""}
                            </option>
                          ))}
                        </select>
                        {strReceiptPreselectedOrderId !== "" &&
                          strReceiptPreselectedOrderId === strReceiptOrderId && (
                          <div className={styles.fieldMeta}>
                            已按所选 episode 的登记行预选执行单；仍可改选，最终由服务端按
                            nested Episode 证据复核。
                          </div>
                        )}
                        <div className={styles.fieldMeta}>
                          选择只是候选提交，不等于服务端确认；错误选择会返回
                          support_pin_missing / reference_mismatch。
                        </div>
                      </div>
                      <div className={styles.field}>
                        <label>外层回执上报（只读，可能写错）</label>
                        <p className={styles.historyCounts} data-testid="attribution-receipt-reported">
                          任务 {receiptReportedRefs.task_ref === null
                            ? "未提供"
                            : fixedRefLabel(receiptReportedRefs.task_ref, "task")}
                          {" · "}执行单 {receiptReportedRefs.order_ref === null
                            ? "未提供"
                            : fixedRefLabel(receiptReportedRefs.order_ref, "order")}
                        </p>
                        <div className={styles.fieldMeta}>
                          仅作对照；外层写错时由服务端按不可变 nested Episode 证据 pin 复核，
                          页面不把上报值直接提交。
                        </div>
                      </div>
                    </>
                  )}
                  <details className={styles.attributionRaw}>
                    <summary>无法读取回执时显式填写 item 身份</summary>
                    <div className={styles.formGrid}>
                      <div className={styles.field}>
                        <label htmlFor={`${idPrefix}-receipt-episode`}>episode_id</label>
                        <input id={`${idPrefix}-receipt-episode`} value={strReceiptEpisodeId}
                          onChange={(e) => {
                            setStrReceiptEpisodeId(e.target.value);
                            setStrReceiptOrderId(
                              readReceiptEpisodeOrderId(optReceiptRevisionDetail, e.target.value));
                          }}
                          autoComplete="off" spellCheck={false} />
                      </div>
                      <div className={styles.field}>
                        <label htmlFor={`${idPrefix}-receipt-sha`}>item_sha256</label>
                        <input id={`${idPrefix}-receipt-sha`} value={strReceiptItemSha}
                          onChange={(e) => setStrReceiptItemSha(e.target.value)}
                          placeholder="64 位小写十六进制"
                          autoComplete="off" spellCheck={false} />
                      </div>
                    </div>
                    <p className={styles.fieldMeta}>
                      显式身份仍由服务端按真实回执核对；页面不伪造条目。
                      resolve 必须有服务端已存回执与 nested Episode 证据，显式身份不能替代固定证据。
                    </p>
                  </details>
                </div>
              </>
            )}

            {bResolveAvailable && (
              <div className={`${styles.field} ${styles.fieldWide}`}>
                <h5 className={styles.subHead}>写入端点与最新覆盖</h5>
                <p className={styles.historyCounts} data-testid="attribution-route">
                  决定 {decisionLabel(form.decision)} → 写入{" "}
                  {writeRoute.route === "audit"
                    ? "审计端点 assignment-differences"
                    : writeRoute.route === "correction"
                      ? "纠正端点 attribution-corrections"
                      : "阻塞（不发送请求）"}
                </p>
                {writeRoute.route === "blocked" && (
                  <p className={styles.fieldError} role="alert" data-testid="attribution-blocked">{writeRoute.reason}</p>
                )}
                {latestOverlay.status === "resolved" && (
                  <p className={styles.historyCounts} data-testid="attribution-overlay">
                    最新 resolved 覆盖：{latestOverlay.record_id}（hold/no_credit 将走纠正端点）
                  </p>
                )}
                {latestOverlay.status === "none" && (
                  <p className={styles.muted} data-testid="attribution-overlay">最新归属覆盖：无 resolved 覆盖（hold/no_credit 走审计端点）。</p>
                )}
                {latestOverlay.status === "unknown" && (
                  <p className={styles.muted} data-testid="attribution-overlay">最新归属覆盖：未知。</p>
                )}

                {bResolve && strSubjectMode === "registered" && bOriginalRefsLoading && (
                  <p className={styles.muted}>正在读取原始 episode 的 r{nSubjectRevision ?? "?"} 固定引用…</p>
                )}
                {bResolve && strSubjectMode === "registered" && strOriginalRefsError !== null && (
                  <p className={styles.fieldError} role="alert">{strOriginalRefsError}</p>
                )}
                {bResolve && strSubjectMode === "receipt" && bReceiptRefsLoading && (
                  <p className={styles.muted}>正在读取回执证据 revision 的固定引用…</p>
                )}
                {bResolve && strSubjectMode === "receipt" && strReceiptRefsError !== null && (
                  <p className={styles.fieldError} role="alert">{strReceiptRefsError}</p>
                )}
                {bResolve && strSubjectMode === "receipt" && strReceiptEvidenceError !== "" && (
                  <p className={styles.fieldError} role="alert">{strReceiptEvidenceError}</p>
                )}

                {bResolve && (
                  <div className={styles.formGrid}>
                    <div className={styles.field}>
                      <label>
                        {strSubjectMode === "receipt"
                          ? "候选原始执行任务（proposed / 待服务端复核）"
                          : "原始执行任务"}
                        （r{nSubjectRevision ?? "?"} / resolved_task_ref）
                      </label>
                      <code data-testid="attribution-original-task-ref">{fixedRefLabel(originalRefs.task_ref, "task")}</code>
                      <div className={styles.fieldMeta}>
                        {strSubjectMode === "receipt"
                          ? "只读来自所选回执证据 revision GET 的任务固定引用；不采信外层上报，不提供任意 later/same 选择。"
                          : "只读来自该 episode 的原始执行 revision；不提供任意 later/same 修订选择。"}
                      </div>
                      <FieldError id={`${idPrefix}-resolved-task-err`} strError={jsFieldErrors.resolved_task_ref} />
                    </div>
                    <div className={styles.field}>
                      <label>
                        {strSubjectMode === "receipt"
                          ? "候选原始执行单（proposed / 待服务端复核）"
                          : "原始执行单"}
                        （resolved_order_ref）
                      </label>
                      <code data-testid="attribution-original-order-ref">{fixedRefLabel(originalRefs.order_ref, "order")}</code>
                      <div className={styles.fieldMeta}>
                        {strSubjectMode === "receipt"
                          ? "按所选 revision 中该 episode 的执行单号精确匹配；不采用外层回执上报的执行单，页面不构造摘要。"
                          : "必须等于该原始 revision 中 episode 绑定的执行单；页面不构造摘要。"}
                      </div>
                      <FieldError id={`${idPrefix}-resolved-order-err`} strError={jsFieldErrors.resolved_order_ref} />
                    </div>
                    <div className={styles.field}>
                      <label>当前生效修订（credit_task_ref）</label>
                      <code data-testid="attribution-current-credit-ref">{fixedRefLabel(currentTaskRef, "task")}</code>
                      <div className={styles.fieldMeta}>
                        必须精确等于当前生效修订引用；不能选择其他 later/same 修订，也不提供后续修订选择。
                      </div>
                      <FieldError id={`${idPrefix}-credit-ref-err`} strError={jsFieldErrors.credit_task_ref} />
                    </div>
                  </div>
                )}
                {bResolve && !bOriginalRefsLoading && !bReceiptRefsLoading &&
                  (originalRefs.task_ref === null || originalRefs.order_ref === null ||
                    currentTaskRef === null) && (
                  <p className={styles.fieldError} role="alert">
                    {originalRefs.task_ref === null || originalRefs.order_ref === null
                      ? (strSubjectMode === "receipt"
                        ? (strReceiptEvidenceError !== ""
                          ? strReceiptEvidenceError
                          : "服务端未返回回执证据固定引用，不能安全提交 resolve。")
                        : "服务端未返回原始执行固定引用，不能安全提交 resolve。")
                      : "当前生效修订固定引用缺失，不能安全提交 resolve。"}
                  </p>
                )}
                {bResolve && strSubjectMode === "receipt" && (
                  <p className={styles.footnote}>
                    所选候选引用不等于服务端确认。固定引用由服务端按不可变 nested Episode
                    证据 pin 复核；外层回执上报写错时，服务端会返回 support_pin_missing /
                    reference_mismatch 等错误，页面原样展示，不提供自填任务、执行单或摘要。
                  </p>
                )}
                {bResolve && originalRefs.task_ref !== null && originalRefs.order_ref !== null &&
                  currentTaskRef !== null && (
                  <details className={styles.attributionRaw}>
                    <summary>查看只读固定引用 JSON</summary>
                    <pre>{refJson(originalRefs.task_ref) ?? ""}</pre>
                    <pre>{refJson(originalRefs.order_ref) ?? ""}</pre>
                    <pre>{refJson(currentTaskRef) ?? ""}</pre>
                  </details>
                )}
                {!bResolve && writeRoute.route === "correction" && (
                  <p className={styles.historyCounts}>
                    hold/no_credit 将替代最新 resolved 覆盖记录{" "}
                    {writeRoute.prior_resolved_record_id}；实际投影可按服务端结果下降。
                  </p>
                )}
              </div>
            )}

            <div className={`${styles.field} ${styles.fieldWide}`}>
              <label htmlFor={`${idPrefix}-reason`}>评审原因<span className={styles.req} aria-hidden="true"> *</span></label>
              <textarea id={`${idPrefix}-reason`} rows={2} value={form.reason}
                data-testid="attribution-reason"
                onChange={(e) => setFormField({ reason: e.target.value })}
                aria-invalid={jsFieldErrors.reason !== undefined || undefined}
                aria-describedby={`${idPrefix}-reason-hint ${idPrefix}-reason-err`} />
              <div className={styles.fieldMeta} id={`${idPrefix}-reason-hint`}>
                {bResolve
                  ? "记录人工纠正依据；不声明实际执行事实、资格或计数变化；不改原执行单。"
                  : "记录人工审计依据；不声明实际执行事实或资格。"}
              </div>
              <FieldError id={`${idPrefix}-reason-err`} strError={jsFieldErrors.reason} />
            </div>

            {strSubjectError !== "" && (
              <div className={`${styles.field} ${styles.fieldWide}`}>
                <p className={styles.fieldError} role="alert">{strSubjectError}</p>
              </div>
            )}
            <div className={`${styles.field} ${styles.fieldWide}`}>
              <div className={styles.formActions}>
                <button type="submit" className="primary"
                  data-testid="attribution-submit"
                  disabled={!bCanSubmit || bBusy}>
                  {bBusy ? "记录中…" : bResolve ? "记录纠正" : writeRoute.route === "correction" ? "撤销投影" : "记录差异"}
                </button>
                <span className={styles.muted}>
                  {!bCanWrite ? "只读用户不能记录差异。" :
                    nStateVersion === null ? "任务状态版本未知，先重新读取。" :
                      writeRoute.route === "blocked" ? "最新覆盖表示不足，已阻塞写入；请先重新读取任务。"
                        : bResolve
                          ? "只追加人工纠正记录；原始/当前引用只读，不改原执行单/实际 QC。"
                          : writeRoute.route === "correction"
                            ? "将替代最新 resolved 覆盖；实际投影按服务端结果下降。"
                            : "只记录 hold/no_credit 审计；不自动提交或改变计数。"}
                </span>
              </div>
            </div>
          </form>
        </div>
      )}

      {elConfirm}
    </div>
  );
}

export default AttributionDifferencesSection;
