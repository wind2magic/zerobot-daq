/**
 * 工作台右侧的质检流转面板：问题核对、返工回应、审核判定与训练准入证据。
 *
 * - 审核类动作要求编辑租约（`bCanAct`）与 `quality.review` 权限；转交、重试、解除隔离
 *   只要求忙态与处理原因，提交时 lease_token 为空串。
 * - 动作经确认对话框提交，一次用户意图固定一个幂等键：超时或 5xx 后重试复用原键，成功后删除。
 * - 作用域（包 / 集 / 轮次）变化时清空本地输入并递增作用域号，在途响应据此丢弃。
 * - 流转历史请求带 `AbortController`，依赖变化即取消。
 * - 返工回应、审核依据与训练证据是独立草稿，未保存状态上报工作台参与离开守卫。
 */

import { useEffect, useRef, useState } from "react";
import { ApiClient, describeApiError } from "../api/client";
import { qualityLabel, qualityTone, workflowActionLabel, type QualityFlow, type QualityHistory, type QualityIssue, type TrainingEvidence } from "../api/workflow";
import { useConfirmAction } from "../components/ConfirmDialog";
import { buildQualityActionPayload, collectMustHandlePage, createMustHandleCollect,
         collectCompleteness, filterFlowActions, finishMustHandleCollect, isFlowNotRetryable,
         issuesQcRefQuery, mustHandleDecl,
         nextIssuesCursor, reviewScopeKey, selectInlineMustHandle,
         validateInlineMustRows } from "./actionPayload";

interface QcEvidenceEntry {
  evidence_id: string;
  kind: string;
  path: string;
  sha256?: string;
  size?: number;
  event_id?: string;
  streams?: string[];
  range_us?: [number, number];
}

interface QcReportView {
  evidence_index?: QcEvidenceEntry[];
  candidates_ref?: { path: string; sha256: string; size: number; count: number };
}

interface EventRow {
  event_id?: string;
  label_id?: string;
  label_name?: string;
  kind?: string;
  start_us?: number;
  end_us?: number;
  attrs?: Record<string, unknown>;
}

interface EventConfirmState {
  semantic: string; start: string; end: string; arm: string;
  evidence: string[]; reason: string;
}

const kEmptyConfirm: EventConfirmState = {
  semantic: "", start: "", end: "", arm: "", evidence: [], reason: "",
};

interface RuleDraft { status: string; reason: string }

interface LimitDraft {
  start: string; end: string; confirmed: string; unknown: string;
  evidence: string[]; impact: string;
}

const kEmptyLimit: LimitDraft = {
  start: "", end: "", confirmed: "", unknown: "", evidence: [], impact: "",
};

function splitLines(strText: string): string[] {
  return strText.split("\n").map((strLine) => strLine.trim()).filter(Boolean);
}

/**
 * 本集质检流转面板。
 *
 * Props 要点：
 * - `flow`：当前流转状态；作用域键由包 ID、集号与轮次拼成。
 * - `leaseToken`：编辑租约，缺失时所有写操作禁用。
 * - `onChanged` / `onRelease`：动作成功后回填新状态并释放租约。
 * - `onJump`：问题条目跳转视频位置（微秒）。
 * - `onSaveDraft`：返工动作前先保存标注草稿。
 * - `onUnsavedChange`：本面板草稿的未保存状态，交给工作台做离开守卫。
 */
export function WorkflowEpisodePanel({ api, flow, leaseToken, onChanged, onRelease, onJump, currentEvents, currentEpisode, onSaveDraft, onUnsavedChange }: {
  api: ApiClient; flow: QualityFlow; leaseToken: string | null;
  onChanged: (jsFlow: QualityFlow) => void; onRelease: () => void; onJump: (nUs: number) => void;
  currentEvents?: unknown; currentEpisode?: unknown; onSaveDraft?: () => Promise<unknown>;
  // 返工回应/审核依据/训练证据是独立草稿，必须让工作台把"未保存"纳入离开守卫。
  onUnsavedChange?: (bDirty: boolean) => void;
}) {
  const [strError, setStrError] = useState<string | null>(null);
  const [bBusy, setBBusy] = useState(false);
  const [strReason, setStrReason] = useState("");
  const [strAssignee, setStrAssignee] = useState("");
  const [strSummary, setStrSummary] = useState(flow.rework?.summary ?? "");
  const [mapResponses, setMapResponses] = useState<Record<string, string>>(() => Object.fromEntries((flow.rework?.responses ?? []).map((jsItem) => [jsItem.issue_id, jsItem.response])));
  const [mapReasons, setMapReasons] = useState<Record<string, string>>({});
  const [mapStatuses, setMapStatuses] = useState<Record<string, string>>({});
  const [arrManual, setArrManual] = useState<{ reason: string; event_id: string; seconds: string }[]>([{ reason: "", event_id: "", seconds: "" }]);
  const [history, setHistory] = useState<QualityHistory | null>(null);
  const [strHistoryError, setStrHistoryError] = useState<string | null>(null);
  const [jsBefore, setJsBefore] = useState<unknown>(null);
  const [jsEvidence, setJsEvidence] = useState<TrainingEvidence>(flow.training_evidence ?? {});
  const aliveRef = useRef(true);
  const nScopeRef = useRef(0);
  const busyRef = useRef(false);
  // 一次用户意图固定一个幂等键：提交超时/5xx 后重试复用原键，成功或输入变化才换键。
  const mapIntentKeysRef = useRef(new Map<string, string>());
  // schema=2 报告的证据与事件确认：报告只带索引，附件按需读取。
  const [jsQcReport, setJsQcReport] = useState<QcReportView | null>(null);
  const [strQcError, setStrQcError] = useState<string | null>(null);
  const [mapEventConf, setMapEventConf] = useState<Record<string, EventConfirmState>>({});
  const [mapLimits, setMapLimits] = useState<Record<string, LimitDraft>>({});
  const [mapRuleRes, setMapRuleRes] = useState<Record<string, RuleDraft>>({});
  const [vFetchedIssues, setVFetchedIssues] = useState<QualityIssue[]>([]);
  // 问题分页补齐的失败原因：非空时禁止确认合格（集合不齐不能提交）。
  const [strIssuePageError, setStrIssuePageError] = useState<string | null>(null);
  // 当前身份的必须处理集合是否已取全。`loading` 期间集合必然不全，不能确认合格：
  // 只看错误字段会漏掉"首屏 200 条、第 2 页还在途"的窗口（此时没有任何错误）。
  const [strIssuePageState, setStrIssuePageState] = useState<"idle" | "loading" | "complete">("idle");
  const [strEmptyBasis, setStrEmptyBasis] = useState("");
  const [jsEvidencePreview, setJsEvidencePreview] = useState<{ path: string; text: string } | null>(null);
  const [jsCandidates, setJsCandidates] = useState<{ count: number; parts: { path: string; count: number }[] } | null>(null);
  const [vFetchedEvents, setVFetchedEvents] = useState<EventRow[]>([]);
  const { elConfirm, request: requestConfirm } = useConfirmAction();
  // 身份键唯一：api 作用域（端点/项目/用户）+ 包/集/轮次/代次 + **完整 qc_ref**。
  // - 草稿清理、`nScopeRef`、分页 effect 与在途回调比对都只认这一个键；
  //   只盯报告摘要的弱键会漏掉任务号/标注摘要/配置摘要变化，旧表单与旧分页因此串到新身份。
  // - 同一身份的 revision 前移不清草稿：那是同一次审核内的进度更新，后端 CAS 仍会拒旧表单。
  // - 渲染期写入 ref，异步回调读 ref.current：旧 render 的闭包变量永远等于它自己，
  //   只有 ref 看得见新一次渲染的身份。
  const strReviewScope = reviewScopeKey(api.scopeId, flow);
  const reviewScopeRef = useRef(strReviewScope);
  reviewScopeRef.current = strReviewScope;
  const bMm = flow.quality_mode === "annotated_multimodal_v1"
    || flow.quality_report_schema_version === "2";
  const vFlowEvents: EventRow[] = Array.isArray(flow.submitted_episode?.events)
    ? flow.submitted_episode!.events as EventRow[]
    : (Array.isArray(currentEvents) ? currentEvents as EventRow[] : []);
  const vEvents = vFlowEvents.length > 0 ? vFlowEvents : vFetchedEvents;
  const strQcPackage = String(flow.qc_ref?.package_id ?? "");
  const nQcVersion = Number(flow.qc_ref?.version ?? 0);

  useEffect(() => {
    aliveRef.current = true;
    ++nScopeRef.current; busyRef.current = false; setBBusy(false); setJsBefore(null); setHistory(null); setStrError(null);
    setArrManual([{ reason: "", event_id: "", seconds: "" }]);
    setStrSummary(flow.rework?.summary ?? "");
    setMapResponses(Object.fromEntries((flow.rework?.responses ?? []).map((jsItem) => [jsItem.issue_id, jsItem.response])));
    setMapReasons({}); setMapStatuses({}); setJsEvidence(flow.training_evidence ?? {}); setStrReason("");
    setMapEventConf({}); setMapLimits({}); setMapRuleRes({}); setVFetchedIssues([]);
    setStrIssuePageError(null);
    setStrEmptyBasis(""); setJsQcReport(null); setStrQcError(null);
    setJsEvidencePreview(null); setJsCandidates(null); setVFetchedEvents([]);
    mapIntentKeysRef.current.clear();
    return () => { aliveRef.current = false; ++nScopeRef.current; };
    // 进度轮询返回的已保存草稿不得覆盖本地未保存的输入，故不把 flow 计入依赖。
  }, [strReviewScope]); // eslint-disable-line react-hooks/exhaustive-deps
  useEffect(() => {
    const controller = new AbortController();
    void api.qualityHistory(flow.package_id, flow.episode_index, controller.signal).then((jsHistory) => { if (!controller.signal.aborted) { setHistory(jsHistory); setStrHistoryError(null); } }).catch((err) => { if (!controller.signal.aborted) setStrHistoryError(describeApiError(err)); });
    return () => controller.abort();
  }, [api, flow.package_id, flow.episode_index, flow.revision]);
  // schema=2 报告：证据索引与候选引用只在当前报告身份下读取。
  useEffect(() => {
    if (!bMm || !strQcPackage || !nQcVersion) return;
    const controller = new AbortController();
    const strPath = `qc/episodes/${String(flow.episode_index).padStart(6, "0")}.json`;
    void api.readQcEntry<QcReportView>(strQcPackage, nQcVersion, strPath, controller.signal)
      .then((jsReport) => { if (!controller.signal.aborted) { setJsQcReport(jsReport); setStrQcError(null); } })
      .catch((err) => { if (!controller.signal.aborted) setStrQcError(describeApiError(err)); });
    return () => controller.abort();
  }, [api, bMm, strQcPackage, nQcVersion, flow.episode_index, flow.revision]);
  // 流转没有内嵌事件时（旧接口），按已发布标注读取本集事件。
  useEffect(() => {
    if (!bMm || vFlowEvents.length > 0 || !flow.annotation_version) return;
    const controller = new AbortController();
    void api.getAnnotationEpisode(flow.package_id, flow.annotation_version, flow.episode_index)
      .then((jsEpisode) => {
        if (controller.signal.aborted) return;
        const vEventsNow = (jsEpisode as { events?: EventRow[] }).events;
        setVFetchedEvents(Array.isArray(vEventsNow) ? vEventsNow : []);
      })
      .catch(() => { if (!controller.signal.aborted) setVFetchedEvents([]); });
    return () => controller.abort();
  }, [api, bMm, flow.package_id, flow.annotation_version, flow.episode_index, vFlowEvents.length]);
  const arrPrevious = flow.previous_review && flow.submitted_rework ? flow.previous_issues ?? [] : [];
  const jsDecl = mustHandleDecl(flow);
  // 内联"必须处理问题"的原始选择交给纯函数（与 ACCEPT 校验同一口径）：
  // - 显式声明了畸形 `must_handle_issues`（null/非数组）**不得**退回 `flow.issues`，
  //   否则源异常会被另一份恰好合法的集合洗白；此时不把任何内联行当已核对。
  // - 合法内联**原样保留全部元素**（含 null/原始值/重复编号）：过滤或去重会把
  //   "原数恰好 N 条"的坏输入洗成"校验通过"，坏行必须留给逐项校验判失败。
  // - 只有内联两份都缺才回落 `flow.issues`（旧投影）。
  const jsInlineSel = selectInlineMustHandle(flow);
  // 原始容器与原始行：**不**过滤、**不**去重，坏行留在源里供校验判失败。
  const arrRawInline: unknown[] = jsInlineSel.rows;
  // 当前 render 唯一的验形结果：分页 effect（是否允许标 complete）与 ACCEPT 共用，
  // 保证"effect 说已完整"与"ACCEPT 放行"基于同一判定，不会相互矛盾。
  const strInlineRowError = jsInlineSel.malformed
    ? (jsInlineSel.reason ?? "流转的内联待处理清单形状非法")
    : validateInlineMustRows(arrRawInline);
  const mapMust = new Map<string, QualityIssue>();
  for (const vRow of [...arrRawInline, ...vFetchedIssues]) {
    if (vRow === null || typeof vRow !== "object") continue;
    const jsRow = vRow as QualityIssue;
    if (typeof jsRow.issue_id === "string" && (jsDecl.legacy || jsRow.must_handle !== false)) {
      mapMust.set(jsRow.issue_id, jsRow);
    }
  }
  const arrMust = [...mapMust.values()];
  const arrIssues = jsDecl.legacy ? [...arrMust, ...arrPrevious] : arrMust;
  const fnIssueRule = (issue: QualityIssue) => issue.rule_id ?? issue.rule ?? "";
  const setUnboundEventIds = new Set(arrMust
    .filter((issue) => fnIssueRule(issue) === "R20" && typeof issue.event_id === "string")
    .map((issue) => issue.event_id as string));
  const bLegacyEventsAllUnbound = !bMm && vEvents.length > 0 &&
    vEvents.every((event) => typeof event.event_id === "string" &&
      setUnboundEventIds.has(event.event_id));
  const fnIsLegacyHint = (issue: QualityIssue) => !bMm &&
    (fnIssueRule(issue) === "R20" ||
      (bLegacyEventsAllUnbound && fnIssueRule(issue) === "R14"));
  const arrReviewIssues = jsDecl.legacy
    ? [...arrPrevious, ...arrMust.filter((issue) => !fnIsLegacyHint(issue))]
    : arrIssues;
  const setReviewIssueIds = new Set(arrReviewIssues.map((issue) => issue.issue_id));
  const nLegacyHintCount = arrMust.filter(fnIsLegacyHint).length;
  const vRules = Object.entries(flow.issue_summary?.by_rule ?? {});
  // 流转只内联前 200 条 must_handle；被截断时按问题分页接口补齐，审核不能靠"看不见"通过。
  // - 每页带当前 qc_ref（report_sha256）；缺摘要时客户端直接拒绝，不退回全量对象。
  // - 按 next_cursor 一路读到末页；`kMaxPages` 只兜底异常游标，不是业务截断。
  // - 重复游标、无进展、缺编号、期望数不齐一律判失败并清空补齐结果：
  //   失败即阻断 ACCEPT，但不拦退回/转交/隔离，否则问题集合异常的集永远退不出去。
  // - 作用域（包/集/轮次/代次/报告摘要）变化时取消在途分页，迟到页不得并入新流转。
  // - 完整审核身份（含任务号/标注摘要/配置摘要的 qc_ref）变化即取消在途分页并重读；
  //   只盯报告摘要时，同页集合长度不变但报告身份变了仍会把旧集合留下。
  // - 在途页返回时再与 `reviewScopeRef.current` 比对一次，防 effect 尚未重跑的空档。
  // - `issues_truncated` 缺失或误设也不能绕过：是否补齐只按"当前集合与摘要声明的 M 差多少"决定。
  useEffect(() => {
    const strPageScope = strReviewScope;
    // 声明口径与 ACCEPT/本轮划分共用同一个 mustHandleDecl（作用于 flow，身份键变化时才重跑）：
    // 畸形 `must_handle_ids`（null/非数组/非法元素）或摘要与列表不一致都不是 legacy，必须判失败。
    const jsDecl = mustHandleDecl(flow);
    if (jsDecl.legacy) {
      // 旧 schema：两份声明都缺时无集合可核对，不做补齐也不声称"已完整"；
      // ACCEPT 由 fnReview 走原有 issues 逐项逻辑（collectCompleteness 返回 applicable=false）。
      // 这里刻意**不**套用严格源校验：旧数据没有投影约束，机械套用会把合法旧流转拦死。
      setStrIssuePageError(null);
      setVFetchedIssues([]);
      setStrIssuePageState("complete");
      return;
    }
    // 现代声明且声明可核对时，入口先验**原始容器与原始行**：
    // - 原始容器由 selectInlineMustHandle 判（null/非数组即畸形，不回落 flow.issues）；
    // - 原始行含 null/原始值/缺编号/空串/重复编号都算坏项。
    // 坏项直接记失败并返回：既不发分页请求，也不能把状态标成 complete（否则 ACCEPT 会假过）。
    if (jsDecl.ok && strInlineRowError !== null) {
      setStrIssuePageError(`待处理问题清单含非法或重复编号（${strInlineRowError}），无法核对集合`);
      setVFetchedIssues([]);
      setStrIssuePageState("idle");
      return;
    }
    // 原始行可含 null/原始值：计数前先判是对象（上面的坏项分支已先行拦下）。
    const nInlineMust = arrRawInline.filter((vRow) => vRow !== null
      && typeof vRow === "object" && (vRow as QualityIssue).must_handle !== false).length;
    if (!jsDecl.ok) {
      // 集合口径不可核对（含只有 issue_summary 却没有数量）：不提交 ACCEPT，但退回/转交/隔离照常可用。
      setStrIssuePageError(jsDecl.reason ?? "流转声明的必须处理集合无法核对");
      setVFetchedIssues([]);
      setStrIssuePageState("idle");
      return;
    }
    const nExpected = jsDecl.nExpected;
    if (nExpected <= nInlineMust) {
      setStrIssuePageError(null);
      setVFetchedIssues([]);
      setStrIssuePageState("complete");
      return;
    }
    // 走到这里说明内联不足：必须补齐，否则不能确认合格。
    if (issuesQcRefQuery(flow.qc_ref) === null) {
      setStrIssuePageError("流转没有绑定质检报告摘要（qc_ref.report_sha256），无法补齐全部待处理问题，暂不能确认合格。");
      setVFetchedIssues([]);
      setStrIssuePageState("idle");
      return;
    }
    setStrIssuePageState("loading");
    let bCancelled = false;
    const fnStale = () => bCancelled || strPageScope !== reviewScopeRef.current;
    // 原始行已在上方验形通过，才会走到发请求这一步。
    const jsState = createMustHandleCollect(arrRawInline as QualityIssue[]);
    // 分页允许再次返回内联项。保留内联行，仅回填分页新增的编号。
    const setInlineIds = new Set(jsState.setSeen);
    const fnSplit = (vAll: unknown[]): QualityIssue[] => vAll.filter(
      (jsIssue): jsIssue is QualityIssue => typeof (jsIssue as QualityIssue)?.issue_id === "string"
        && !setInlineIds.has((jsIssue as QualityIssue).issue_id));
    void (async () => {
      let strCursor: string | null = null;
      for (;;) {
        const jsPage = await api.qualityIssues(flow.package_id, flow.episode_index,
          { limit: 200, qcRef: flow.qc_ref ?? {}, mustHandle: true, cursor: strCursor ?? undefined });
        if (fnStale()) return;
        const res = collectMustHandlePage(jsState, jsPage, strCursor);
        if (!res.ok) {
          setStrIssuePageError(res.reason ?? "问题分页校验失败");
          setVFetchedIssues([]);
          setStrIssuePageState("idle");
          return;
        }
        if (jsState.bDone) break;
        // 没读到末页却没有下一页游标：不能停在半截集合上当"已取全"，按失败处理。
        strCursor = nextIssuesCursor(jsPage);
        if (strCursor === null) {
          setStrIssuePageError("问题分页未结束但没有下一页游标，集合不完整，暂不能确认合格");
          setVFetchedIssues([]);
          setStrIssuePageState("idle");
          return;
        }
      }
      const res = finishMustHandleCollect(jsState, flow);
      if (fnStale()) return;
      setStrIssuePageError(res.ok ? null : res.reason ?? "问题集合未取全，暂不能确认合格");
      setVFetchedIssues(res.ok ? fnSplit(res.items) : []);
      // 取全才标 complete；失败时保持 idle，ACCEPT 由齐备门槛拦下。
      setStrIssuePageState(res.ok ? "complete" : "idle");
    })().catch((err) => {
      if (fnStale()) return;
      setStrIssuePageError(describeApiError(err));
      setVFetchedIssues([]);
      setStrIssuePageState("idle");
    });
    return () => { bCancelled = true; };
  }, [api, bMm, flow.package_id, flow.episode_index, flow.issue_summary?.must_handle_count,
      flow.must_handle_ids, strReviewScope, flow.must_handle_issues, flow.issues, strInlineRowError]);
  /**
   * 提交一个流转动作；`strExpectScope` 是发起确认时的审核身份。
   *
   * - 确认框是异步的：返回后流转可能已被推进到别的轮次/代次/报告，而调用方闭包仍是旧 render。
   *   因此只能与 `reviewScopeRef.current`（最近一次渲染的身份）比较；比较两次闭包变量恒等，
   *   会把旧表单的判断写进新一轮（误判合格）。
   * - `nScopeRef` 继续负责跨组件实例的取消：作用域 effect 重建或卸载都会递增它。
   * - 幂等键按动作体固定：超时重试复用同一键，成功后删除。
   */
  async function act(strAction: string, jsBody: Record<string, unknown> = {},
                     strExpectScope: string = strReviewScope) {
    if (busyRef.current) return;
    const nScope = nScopeRef.current;
    busyRef.current = true; setBBusy(true); setStrError(null);
    try {
      if (strAction === "rework") await onSaveDraft?.();
      if (nScope !== nScopeRef.current) return;
      if (strExpectScope !== reviewScopeRef.current) {
        setStrError("本集流转在确认期间已变化（轮次、代次或质检报告不同），本次结论未提交；"
                    + "请重新核对问题后再操作。");
        return;
      }
      const jsPayload = buildQualityActionPayload(flow, leaseToken, strReason, jsBody);
      const strIntent = `${strAction}|${flow.revision}|${JSON.stringify(jsPayload)}`;
      let strKey = mapIntentKeysRef.current.get(strIntent);
      if (strKey === undefined) {
        strKey = crypto.randomUUID();
        mapIntentKeysRef.current.set(strIntent, strKey);
      }
      const jsNext = await api.qualityAction(flow.package_id, flow.episode_index, strAction, jsPayload, strKey);
      mapIntentKeysRef.current.delete(strIntent);
      if (!aliveRef.current || nScope !== nScopeRef.current) return;
      onChanged(jsNext);
      if (["review", "assign", "rework"].includes(strAction)) {
        // 已提交的内容不再算未保存；清空临时输入，避免离开时再次提示放弃。
        setStrReason("");
        setArrManual([{ reason: "", event_id: "", seconds: "" }]);
        setMapReasons({});
        setMapStatuses({});
        setMapEventConf({});
        setMapLimits({});
        setMapRuleRes({});
        setStrEmptyBasis("");
      }
      if (strAction === "review" || strAction === "assign") onRelease();
    } catch (err) { if (aliveRef.current && nScope === nScopeRef.current) setStrError(describeApiError(err)); }
    finally { if (aliveRef.current && nScope === nScopeRef.current) { busyRef.current = false; setBBusy(false); } }
  }

  // 逐项核实结论与依据先在前端校验（服务端仍是最终边界）：把往返提前到操作前，
  // 并让确认单展示真正将被提交的决定。
  const fnIssueGaps = (): QualityIssue[] => arrReviewIssues.filter((jsIssue) =>
    !mapStatuses[jsIssue.issue_id] || !(mapReasons[jsIssue.issue_id] ?? "").trim());

  async function fnReview(strDecision: "ACCEPT" | "RETURN_FOR_EDIT" | "ESCALATE" | "REJECT_DATA") {
    if (!strReason.trim() && strDecision !== "ACCEPT") {
      setStrError("请填写处理原因／补充说明后再提交。");
      return;
    }
    const vReturnIssues = arrManual
      .filter((jsItem) => jsItem.reason.trim())
      .map((jsItem) => ({ reason: jsItem.reason, event_id: jsItem.event_id,
        t_us: Math.round(Number(jsItem.seconds || 0) * 1_000_000) }));
    if (strDecision === "RETURN_FOR_EDIT" && vReturnIssues.length === 0) {
      setStrError("退回修改至少要填写一条具体修改要求。");
      return;
    }
    if (strDecision === "ACCEPT") {
      // 问题集合必须当场齐备：不信任任何"已完成"状态，按当前 must_handle 集合重算一次。
      // - 新结构（有 must_handle_count 或 must_handle_ids 或 must_handle_issues）一律强制齐备；
      //   声明畸形或摘要与 ID 列表不一致时直接失败（不退回 legacy）。
      // - 先校验**原始**源集合再比对数量：`arrMust` 由 Map 去重而来，重复编号与坏行
      //   在源里已被抹平，只看 `arrMust` 会漏判（见下方 `validateInlineMustRows`）。
      // - 旧 schema（两份声明都缺）没有集合可核对：按原有 issues 逐项逻辑继续，
      //   不伪称已核对完整（`collectCompleteness` 返回 applicable=false）。
      // - 退回/转交/隔离不受此限制，否则问题集合异常的集永远出不了审核队列。
      if (strIssuePageError !== null) {
        setStrError(`问题集合未校验通过，不能确认合格：${strIssuePageError}`);
        return;
      }
      if (strIssuePageState === "loading") {
        setStrError("必须处理问题仍在读取中，请等待全部问题显示后再确认合格。");
        return;
      }
      // 当前 render 的验形结果就是 ACCEPT 门槛：分页 effect 与这里用同一份判定，
      // 不存在"effect 说已完整、ACCEPT 却放过坏行"的组合。
      // - 内联投影畸形（must_handle_issues / 回落的 issues 为 null/非数组）：没有可信的待处理
      //   清单，不能确认合格，也不退回另一份集合去凑"看起来齐备"。退回/转交/隔离不受影响。
      // - 原始行含 null/原始值/缺编号/重复编号：同样 fail closed（不靠去重洗白）。
      if (!jsDecl.legacy && strInlineRowError !== null) {
        setStrError(jsInlineSel.malformed
          ? `问题集合未校验通过，不能确认合格：${strInlineRowError}`
          : `待处理问题清单含非法或重复编号（${strInlineRowError}），不能确认合格；请反馈服务端问题。`);
        return;
      }
      // 声明口径必须与分页 effect/本轮划分完全一致（同一个 mustHandleDecl）：畸形声明不是 legacy。
      if (!jsDecl.legacy && !jsDecl.ok) {
        setStrError(`问题集合未校验通过，不能确认合格：${jsDecl.reason ?? "流转声明无法核对"}`);
        return;
      }
      // 复核此刻用于审核的完整集合，同时保留源列表供验形及查重。
      const jsFull = collectCompleteness([...arrRawInline, ...vFetchedIssues], flow);
      if (jsFull.applicable && !jsFull.ok) {
        setStrError(`问题集合未校验通过，不能确认合格：${jsFull.reason ?? "集合不齐"}`);
        return;
      }
      const vGaps = fnIssueGaps();
      if (vGaps.length > 0) {
        setStrError(`还有 ${vGaps.length} 项问题未填写"已核实/误报"与依据，不能确认合格。`);
        return;
      }
      if (vEvents.length === 0 && !strEmptyBasis.trim()) {
        setStrError("空事件集必须填写“确认其为空”的依据。");
        return;
      }
      const vMissing = vEvents.filter((jsEvent) => {
        const jsConf = fnEventConf(String(jsEvent.event_id ?? ""));
        return !jsConf.semantic.trim() || !jsConf.start.trim() || !jsConf.end.trim()
          || !jsConf.arm.trim() || !jsConf.reason.trim();
      });
      if (vMissing.length > 0) {
        setStrError(`还有 ${vMissing.length} 个事件未完成语义/起止/手臂确认或缺少依据。`);
        return;
      }
      if (bMm) {
        const vLimitGaps = arrReviewIssues.filter(fnLimitMissing);
        if (vLimitGaps.length > 0) {
          setStrError(`还有 ${vLimitGaps.length} 项"接受限制"缺少区间/事实/证据/训练影响。`);
          return;
        }
        const vRuleGaps = vRules.filter(([strRule]) =>
          !mapRuleRes[strRule]?.status || !(mapRuleRes[strRule]?.reason ?? "").trim());
        if (vRuleGaps.length > 0) {
          setStrError(`还有 ${vRuleGaps.length} 类其余问题未批量处置（已核实/误报与依据）。`);
          return;
        }
      }
    }
    const bConfirmed = await requestConfirm({
      strTitle: strDecision === "ACCEPT" ? "确认本集质量合格？"
        : strDecision === "RETURN_FOR_EDIT" ? "退回修改？"
        : strDecision === "ESCALATE" ? "转为进一步确认？" : "确认源数据不可用并隔离？",
      strMessage: strDecision === "REJECT_DATA"
        ? <p>隔离会阻断该集返工与训练选数，需人工解除后重新检查；用于已确认原始数据不可用的情况。</p>
        : strDecision === "ACCEPT"
          ? <p>确认后本集进入合格状态；机器意见与逐项核实依据会一并写入不可变记录。</p>
          : <p>决定会写入第 {flow.round} 轮流转记录，并通过服务端逐项校验。</p>,
      strConfirmLabel: strDecision === "ACCEPT" ? "确认合格"
        : strDecision === "RETURN_FOR_EDIT" ? "确认退回"
        : strDecision === "ESCALATE" ? "确认转交" : "确认隔离",
      strCancelLabel: "返回检查",
      bDanger: strDecision !== "ACCEPT",
      arrDetails: [
        { strLabel: "数据", strValue: `${flow.package_id.slice(0, 8)} · 第 ${flow.episode_index} 集` },
        { strLabel: "轮次", strValue: `第 ${flow.round} 轮` },
        { strLabel: "机器意见", strValue: flow.machine_decision === "PASS" ? "通过" : flow.machine_decision === "REJECT" ? "原始数据可能不可用" : "需人工核实" },
        { strLabel: "待人工处理提示", strValue: `${arrReviewIssues.length} 项` },
        { strLabel: "处理原因", strValue: strReason.trim() || "（未填写）" },
      ],
    });
    if (!bConfirmed) return;
    const vConfirmations = vEvents.map((jsEvent) => {
      const strId = String(jsEvent.event_id ?? "");
      const jsConf = fnEventConf(strId);
      return { event_id: strId, semantic_status: jsConf.semantic,
               start_status: jsConf.start, end_status: jsConf.end,
               arm_status: jsConf.arm, evidence_ids: jsConf.evidence,
               reason: jsConf.reason.trim() };
    });
    const vResolutions = arrReviewIssues.map((jsIssue) => {
      const strStatus = mapStatuses[jsIssue.issue_id];
      const jsBase: Record<string, unknown> = {
        issue_id: jsIssue.issue_id, status: strStatus,
        reason: mapReasons[jsIssue.issue_id],
      };
      if (strStatus === "accepted_limitation") {
        const d = fnLimit(jsIssue.issue_id);
        const vEvidence = (jsQcReport?.evidence_index ?? [])
          .filter((jsEntry) => d.evidence.includes(jsEntry.evidence_id))
          .map((jsEntry) => ({ path: jsEntry.path, sha256: jsEntry.sha256,
                               size: jsEntry.size }));
        jsBase.window_us = [Math.round(Number(d.start) * 1_000_000),
                            Math.round(Number(d.end) * 1_000_000)];
        jsBase.confirmed_facts = splitLines(d.confirmed);
        jsBase.unknown_facts = splitLines(d.unknown);
        jsBase.evidence = vEvidence;
        jsBase.training_impact = d.impact.trim();
      }
      return jsBase;
    });
    const vRuleResolutions = vRules.map(([strRule]) => ({
      rule: strRule,
      status: mapRuleRes[strRule]?.status,
      reason: (mapRuleRes[strRule]?.reason ?? "").trim(),
    }));
    const jsReviewInput = {
      decision: strDecision,
      event_confirmations: vConfirmations,
      empty_event_basis: vEvents.length === 0 ? strEmptyBasis.trim() : "",
    };
    const jsBody = strDecision === "ACCEPT"
      ? { ...jsReviewInput, issue_resolutions: vResolutions,
          ...(bMm && vRuleResolutions.length > 0 ? { rule_resolutions: vRuleResolutions } : {}) }
      : strDecision === "RETURN_FOR_EDIT"
        ? { ...jsReviewInput, return_issues: vReturnIssues }
        : jsReviewInput;
    // 确认期间流转可能已换轮次/代次/报告：act 用发起时的身份比对，不一致就不提交。
    await act("review", jsBody, strReviewScope);
  }
  async function showBefore() {
    const nScope = nScopeRef.current;
    try {
      const jsEntry = await api.getAnnotationEpisode(flow.package_id, flow.previous_annotation_version || flow.annotation_version || 1, flow.episode_index);
      if (aliveRef.current && nScope === nScopeRef.current) setJsBefore(jsEntry);
    } catch (err) { if (aliveRef.current) setStrError(describeApiError(err)); }
  }
  async function fnShowEvidence(strPath: string) {
    if (!strQcPackage || !nQcVersion) return;
    try {
      const jsEntry = await api.readQcEntry<unknown>(strQcPackage, nQcVersion, strPath);
      if (aliveRef.current) setJsEvidencePreview({ path: strPath, text: JSON.stringify(jsEntry, null, 2) });
    } catch (err) {
      if (aliveRef.current) setStrQcError(describeApiError(err));
    }
  }
  async function fnLoadCandidates() {
    const ref = jsQcReport?.candidates_ref;
    if (!ref || !strQcPackage || !nQcVersion) return;
    try {
      const jsIndex = await api.readQcEntry<{ count?: number; parts?: { path: string; count: number }[] }>(
        strQcPackage, nQcVersion, ref.path);
      if (aliveRef.current) {
        setJsCandidates({ count: Number(jsIndex.count ?? 0),
                          parts: Array.isArray(jsIndex.parts) ? jsIndex.parts : [] });
      }
    } catch (err) {
      if (aliveRef.current) setStrQcError(describeApiError(err));
    }
  }
  function fnEventConf(strId: string): EventConfirmState {
    return mapEventConf[strId] ?? kEmptyConfirm;
  }
  function fnSetEventConf(strId: string, jsPatch: Partial<EventConfirmState>) {
    setMapEventConf({ ...mapEventConf, [strId]: { ...fnEventConf(strId), ...jsPatch } });
  }
  function fnLimit(id: string): LimitDraft {
    return mapLimits[id] ?? kEmptyLimit;
  }
  function fnSetLimit(id: string, jsPatch: Partial<LimitDraft>) {
    setMapLimits({ ...mapLimits, [id]: { ...fnLimit(id), ...jsPatch } });
  }
  function fnLimitMissing(jsIssue: QualityIssue): boolean {
    if (mapStatuses[jsIssue.issue_id] !== "accepted_limitation") return false;
    const d = fnLimit(jsIssue.issue_id);
    const nStart = Number(d.start);
    const nEnd = Number(d.end);
    return !Number.isFinite(nStart) || !Number.isFinite(nEnd) || nStart < 0 || nEnd <= nStart
      || splitLines(d.confirmed).length === 0 || splitLines(d.unknown).length === 0
      || d.evidence.length === 0 || !d.impact.trim();
  }
  // 问题集合超过审核上限时服务端一律 409 拒绝 retry/restore：前端只隐藏这两个动作，
  // 其它动作的可见性与权限判定不变，也不会因此多出任何新入口。
  const vActions = filterFlowActions(flow.actions, isFlowNotRetryable(flow));
  const bCanReview = api.hasPermission("quality.review") && vActions.includes("review");
  const bCanEdit = api.hasPermission("annotation.edit");
  const bCanAct = !bBusy && leaseToken !== null;
  // 未保存的返工回应、审核依据、训练证据与补充问题：交给工作台纳入离开守卫。
  const bUnsaved = strReason.trim() !== ""
    || strSummary !== (flow.rework?.summary ?? "")
    || (flow.return_issues ?? []).some((jsIssue) =>
      (mapResponses[jsIssue.issue_id] ?? "") !==
      ((flow.rework?.responses ?? []).find((jsItem) => jsItem.issue_id === jsIssue.issue_id)?.response ?? ""))
    || arrManual.some((jsItem) => jsItem.reason.trim() !== "" || jsItem.event_id.trim() !== "" || jsItem.seconds.trim() !== "")
    || Object.keys(mapStatuses).some((strKey) => (mapStatuses[strKey] ?? "") !== "")
    || Object.keys(mapReasons).some((strKey) => (mapReasons[strKey] ?? "").trim() !== "")
    || strEmptyBasis.trim() !== ""
    || Object.keys(mapEventConf).some((strKey) => {
      const jsConf = mapEventConf[strKey];
      return jsConf.semantic !== "" || jsConf.start !== "" || jsConf.end !== ""
        || jsConf.arm !== "" || jsConf.evidence.length > 0 || jsConf.reason.trim() !== "";
    })
    || Object.keys(mapRuleRes).some((strKey) => {
      const jsRule = mapRuleRes[strKey];
      return jsRule.status !== "" || jsRule.reason.trim() !== "";
    })
    || Object.keys(mapLimits).some((strKey) => {
      const d = mapLimits[strKey];
      return d.start !== "" || d.end !== "" || d.confirmed.trim() !== ""
        || d.unknown.trim() !== "" || d.evidence.length > 0 || d.impact.trim() !== "";
    })
    || JSON.stringify(jsEvidence) !== JSON.stringify(flow.training_evidence ?? {});
  const refOnUnsaved = useRef(onUnsavedChange);
  refOnUnsaved.current = onUnsavedChange;
  useEffect(() => {
    refOnUnsaved.current?.(bUnsaved);
  }, [bUnsaved]);
  useEffect(() => () => { refOnUnsaved.current?.(false); }, []);

  async function fnRestore() {
    const bConfirmed = await requestConfirm({
      strTitle: "解除隔离并重新检查？",
      strMessage: <p>解除后该集会重新进入自动检查与人工确认，期间仍不能进入训练选数。</p>,
      strConfirmLabel: "解除隔离",
      strCancelLabel: "取消",
      bDanger: true,
      arrDetails: [
        { strLabel: "数据", strValue: `${flow.package_id.slice(0, 8)} · 第 ${flow.episode_index} 集` },
        { strLabel: "原因", strValue: strReason.trim() || "（未填写）" },
      ],
    });
    if (bConfirmed) await act("restore");
  }

  async function fnConfirmEvidence() {
    const bConfirmed = await requestConfirm({
      strTitle: "确认训练证据？",
      strMessage: <p>确认后会记录你的身份、时间与当前标注/QC 绑定，作为训练准入依据。</p>,
      strConfirmLabel: "核实并确认",
      strCancelLabel: "返回检查",
      arrDetails: [
        { strLabel: "数据", strValue: `${flow.package_id.slice(0, 8)} · 第 ${flow.episode_index} 集` },
        { strLabel: "证据引用", strValue: `${jsEvidence.control_evidence?.length ?? 0} 项` },
        { strLabel: "结果", strValue: jsEvidence.outcome ?? "未确认" },
      ],
    });
    if (bConfirmed) await act("evidence-confirm", { evidence: jsEvidence });
  }
  return <section className="card quality-panel" aria-label="标注质检流转">
    <div className="row"><h2>本集进度</h2><span className={`badge ${qualityTone(flow.state)}`}>{qualityLabel(flow)}</span></div>
    <p>已提交标注 v{flow.annotation_version ?? "—"} · 检查第{flow.round}轮 · 第{flow.attempt ?? 0}次执行</p>
    {(flow.state === "QC_QUEUED" || flow.state === "QC_RUNNING") && <p role="status">{flow.round > 1 ? "上一轮问题：已提交修改，等待复核。" : "已提交，等待自动检查和人工确认。"} 当前进度 {flow.progress ?? 0}%</p>}
    {flow.state === "QC_FAILED" && <p className="error">检查没有完成，不代表数据不合格。{typeof flow.error === "string" ? flow.error : JSON.stringify(flow.error)}</p>}
    {flow.machine_decision && <p>机器意见：{flow.machine_decision === "PASS" ? "检查通过，仍需人工确认" : flow.machine_decision === "REJECT" ? "原始数据可能不可用，不能直接批准" : "需要人工核实"}</p>}
    {(flow.review || flow.previous_review) && <div className="banner"><strong>{flow.state === "RETURNED" ? "退回说明" : "最近处理"}</strong><span> · 被检标注 v{flow.previous_annotation_version && flow.state !== "RETURNED" ? flow.previous_annotation_version : flow.annotation_version}</span><p>{(flow.review ?? flow.previous_review)?.reason}</p><small>处理人 {(flow.review ?? flow.previous_review)?.reviewer_id} · {(flow.review ?? flow.previous_review)?.created_at} · 第{(flow.review ?? flow.previous_review)?.round}轮</small></div>}
    {flow.state === "QUARANTINED" && <p className="error">源数据已隔离，不能继续普通返工或训练选数。解除后必须重新检查和人工确认。</p>}
    <details className="quality-auto-findings">
      <summary>查看自动检查提示（{arrIssues.length} 条；{nLegacyHintCount} 条仅提示；{arrReviewIssues.length} 条需处置）</summary>
      <p className="muted">以下内容由自动检查生成，不是人工审核结论。先按上面的逐段标注审核核对事件，再决定是否需要处置其它提示。</p>
      {!bMm && bLegacyEventsAllUnbound && arrIssues.some((issue) => fnIssueRule(issue) === "R14") && (
        <p className="banner" role="note">所有已提交事件都未绑定 event_type，因此旧规则无法识别阶段类型。随之产生的六阶段缺失提示没有判定依据；请按逐段审核结果判断，不要将它当成标注不合格结论。</p>
      )}
    {arrReviewIssues.length === 0 && strIssuePageState !== "loading" && strIssuePageError === null
      && <p className="muted">当前没有需要单独处置的自动提示；请先逐段核实标注内容。</p>}
    {arrIssues.map((jsIssue, nIndex) => <div className="quality-issue" key={jsIssue.issue_id}>
      <p>{nIndex + 1}. {fnIsLegacyHint(jsIssue) && <strong>自动提示 · </strong>}{jsIssue.reason ?? jsIssue.message ?? jsIssue.rule_id ?? "需要核实的问题"} {(jsIssue.rule_id ?? jsIssue.rule) && <code> · {jsIssue.rule_id ?? jsIssue.rule}</code>} {jsIssue.event_id && `· 事件 ${jsIssue.event_id}`}</p>
      <button onClick={() => onJump(Number(jsIssue.t_us ?? jsIssue.jump_to_us ?? jsIssue.start_us ?? 0))}>定位视频</button>
      {bCanReview && setReviewIssueIds.has(jsIssue.issue_id) && <div className="row">
        <select disabled={!bCanAct} aria-label={`问题${nIndex + 1}处理结论`}
                value={mapStatuses[jsIssue.issue_id] ?? ""}
                onChange={(e) => setMapStatuses({ ...mapStatuses, [jsIssue.issue_id]: e.target.value })}>
          <option value="">请选择</option>
          <option value="verified">已核实解决</option>
          <option value="false_positive">检查误报</option>
          {jsIssue.acceptable_limitation === true && jsIssue.hard_reject !== true
            ? <option value="accepted_limitation">接受限制</option> : null}
        </select>
        <input disabled={!bCanAct} aria-label={`问题${nIndex + 1}处理依据`} placeholder="填写确认依据"
               value={mapReasons[jsIssue.issue_id] ?? ""}
               onChange={(e) => setMapReasons({ ...mapReasons, [jsIssue.issue_id]: e.target.value })} />
      </div>}
      {bCanReview && bCanAct && setReviewIssueIds.has(jsIssue.issue_id) && mapStatuses[jsIssue.issue_id] === "accepted_limitation" && <div className="quality-limitation">
        <p className="muted">接受限制必须记录区间、已确认事实、仍未知事实、证据与训练影响；它不会解除报告给出的训练阻断。</p>
        <div className="row">
          <label>起（秒）<input disabled={!bCanAct} aria-label={`问题${nIndex + 1}限制起`} type="number" min="0" step="0.001"
                value={fnLimit(jsIssue.issue_id).start}
                onChange={(e) => fnSetLimit(jsIssue.issue_id, { start: e.target.value })} /></label>
          <label>止（秒）<input disabled={!bCanAct} aria-label={`问题${nIndex + 1}限制止`} type="number" min="0" step="0.001"
                value={fnLimit(jsIssue.issue_id).end}
                onChange={(e) => fnSetLimit(jsIssue.issue_id, { end: e.target.value })} /></label>
        </div>
        <label className="field"><span>已确认事实（每行一条）</span>
          <textarea disabled={!bCanAct} aria-label={`问题${nIndex + 1}已确认事实`} value={fnLimit(jsIssue.issue_id).confirmed}
                    onChange={(e) => fnSetLimit(jsIssue.issue_id, { confirmed: e.target.value })} /></label>
        <label className="field"><span>仍未知事实（每行一条）</span>
          <textarea disabled={!bCanAct} aria-label={`问题${nIndex + 1}未知事实`} value={fnLimit(jsIssue.issue_id).unknown}
                    onChange={(e) => fnSetLimit(jsIssue.issue_id, { unknown: e.target.value })} /></label>
        <label className="field"><span>对训练用途的影响</span>
          <input disabled={!bCanAct} aria-label={`问题${nIndex + 1}训练影响`} value={fnLimit(jsIssue.issue_id).impact}
                 onChange={(e) => fnSetLimit(jsIssue.issue_id, { impact: e.target.value })} /></label>
        {(jsQcReport?.evidence_index?.length ?? 0) > 0 && <div className="row">
          {jsQcReport!.evidence_index!.map((jsEntry) => <label key={jsEntry.evidence_id}>
            <input type="checkbox" disabled={!bCanAct} aria-label={`问题${nIndex + 1}证据${jsEntry.evidence_id}`}
                   checked={fnLimit(jsIssue.issue_id).evidence.includes(jsEntry.evidence_id)}
                   onChange={(e) => {
                     const vNow = fnLimit(jsIssue.issue_id).evidence;
                     fnSetLimit(jsIssue.issue_id, { evidence: e.target.checked
                       ? [...vNow, jsEntry.evidence_id]
                       : vNow.filter((strItem) => strItem !== jsEntry.evidence_id) });
                   }} />
            {jsEntry.evidence_id}
          </label>)}
        </div>}
      </div>}
    </div>)}
    {flow.issue_summary && <p className="muted">本轮共 {flow.issue_summary.count} 条自动提示，{flow.issue_summary.must_handle_count} 条需人工处置。
      {flow.issues_truncated && " 当前仅内联前一批，其余按分页读取。"}</p>}
    {bCanReview && vRules.length > 0 && <div className="quality-rule-resolutions">
      <h3>其余问题按规则批量处置</h3>
      {vRules.map(([strRule, nCount]) => <div className="row" key={strRule}>
        <span><code>{strRule}</code> · {nCount} 条</span>
        <select aria-label={`规则${strRule}处置结论`} disabled={!bCanAct}
                value={mapRuleRes[strRule]?.status ?? ""}
                onChange={(e) => setMapRuleRes({ ...mapRuleRes,
                  [strRule]: { status: e.target.value, reason: mapRuleRes[strRule]?.reason ?? "" } })}>
          <option value="">请选择</option>
          <option value="verified">已核实或不适用</option>
          <option value="false_positive">检查误报</option>
        </select>
        <input disabled={!bCanAct} aria-label={`规则${strRule}处置依据`} placeholder="人工核对依据"
               value={mapRuleRes[strRule]?.reason ?? ""}
               onChange={(e) => setMapRuleRes({ ...mapRuleRes,
                 [strRule]: { status: mapRuleRes[strRule]?.status ?? "", reason: e.target.value } })} />
      </div>)}
      <p className="muted">批量处置只允许已核实或误报；需要接受限制时必须逐条处理。</p>
    </div>}
    </details>
    {strIssuePageError !== null && <p className="error" role="alert">
      待处理问题集合未校验通过：{strIssuePageError}
      此时不能确认合格；可退回修改、转交或隔离，并请反馈服务端问题。
    </p>}
    {(flow.return_issues?.length ?? 0) > 0 && <><h3>上一轮要求修改</h3>{flow.return_issues?.map((jsIssue, nIndex) => <label className="field" key={jsIssue.issue_id}><span>{nIndex + 1}. {jsIssue.reason} {jsIssue.event_id && `· ${jsIssue.event_id}`} <button type="button" onClick={() => onJump(Number(jsIssue.t_us ?? 0))}>定位</button></span><textarea value={mapResponses[jsIssue.issue_id] ?? ""} disabled={!bCanEdit || flow.state !== "RETURNED" || !bCanAct} onChange={(e) => setMapResponses({ ...mapResponses, [jsIssue.issue_id]: e.target.value })} placeholder="本项如何修改；提交后仍需审核人复核" /></label>)}</>}
    {flow.state === "RETURNED" && bCanEdit && <><label className="field"><span>本次修改说明</span><textarea value={strSummary} onChange={(e) => setStrSummary(e.target.value)} disabled={!bCanAct} /></label><button disabled={!bCanAct} onClick={() => void act("rework", { rework: { summary: strSummary, responses: (flow.return_issues ?? []).map((jsIssue) => ({ issue_id: jsIssue.issue_id, response: mapResponses[jsIssue.issue_id] ?? "" })) } })}>保存草稿及修改回应</button><p className="muted">保存草稿及修改回应后，点击“提交质检”，会建立下一轮复检。认为退回有误时填写理由，申请进一步确认。</p></>}
    {(flow.submitted_rework?.responses?.length ?? 0) > 0 && <div className="banner"><h3>已提交修改，等待复核</h3><p>{flow.submitted_rework?.summary}</p>{flow.submitted_rework?.responses?.map((jsResponse) => <p key={jsResponse.issue_id}>{flow.previous_issues?.find((jsIssue) => jsIssue.issue_id === jsResponse.issue_id)?.reason ?? "上一轮问题"}：{jsResponse.response} · {flow.review?.decision === "ACCEPT" ? "本轮人工已确认" : "尚未人工确认解决"}</p>)}</div>}
    {(flow.affected_snapshots?.length ?? 0) > 0 && <p className="error">引用本集的交付清单：{flow.affected_snapshots?.map((jsSnapshot) => `${jsSnapshot.snapshot_id}（${jsSnapshot.delivery_status === "WITHDRAWN" ? "已停用" : "有效"}）`).join("；")}</p>}
    {(bMm || vEvents.length > 0 || bCanReview) && <section className="quality-evidence" aria-label="证据与事件语义确认">
      {bMm && <>
      <h3>证据与候选</h3>
      {strQcError && <p className="error">读取质检报告失败：{strQcError}</p>}
      <p className="muted">运行第 {flow.generation ?? "—"} 代次 · 配置摘要 {(flow.quality_config_digest ?? "").slice(0, 8) || "—"}</p>
      {(jsQcReport?.evidence_index?.length ?? 0) === 0 ? <p className="muted">本集没有事件证据附件。</p> : <ul className="quality-evidence-list">
        {jsQcReport!.evidence_index!.map((jsEntry) => <li key={jsEntry.evidence_id}>
          <code>{jsEntry.evidence_id}</code>
          <span> {jsEntry.kind} · {jsEntry.event_id ?? "无事件"} · {jsEntry.range_us ? `${jsEntry.range_us[0]}–${jsEntry.range_us[1]} µs` : "无区间"}</span>
          <button type="button" onClick={() => void fnShowEvidence(jsEntry.path)}>查看证据</button>
        </li>)}
      </ul>}
      {jsQcReport?.candidates_ref && <p>候选 {jsQcReport.candidates_ref.count} 条
        <button type="button" onClick={() => void fnLoadCandidates()}>查看候选索引</button>
        {jsCandidates && <span> · {jsCandidates.parts.length} 个分片</span>}</p>}
      {jsEvidencePreview && <details open>
        <summary>证据 {jsEvidencePreview.path}</summary>
        <pre className="quality-evidence-json">{jsEvidencePreview.text}</pre>
      </details>}
      </>}
      <h3>逐段标注审核</h3>
      <p className="muted">逐条确认事件语义、起止位置与手臂归属。机器提示只用于定位核查，不能代替这些人工确认。</p>
      {vEvents.length === 0
        ? <label className="field"><span>空事件集依据（确认其为空）</span>
            <textarea disabled={!bCanAct || !bCanReview} value={strEmptyBasis} maxLength={4096}
                      onChange={(e) => setStrEmptyBasis(e.target.value)}
                      placeholder="例如：本集没有抓放动作，已核对整段视频" /></label>
        : vEvents.map((jsEvent) => {
          const strId = String(jsEvent.event_id ?? "");
          const jsConf = fnEventConf(strId);
          const vEv = (jsQcReport?.evidence_index ?? []).filter((jsEntry) => jsEntry.event_id === strId);
          return <div className="quality-event-confirm" key={strId || `${jsEvent.start_us}-${jsEvent.end_us}`}>
            <p><code>{strId || "（无事件 ID）"}</code> · {jsEvent.label_name ?? jsEvent.label_id ?? "未命名标签"} · {jsEvent.start_us ?? 0}–{jsEvent.end_us ?? 0} µs</p>
            <div className="row">
              <label>语义<select disabled={!bCanAct || !bCanReview} aria-label={`${strId}语义确认`} value={jsConf.semantic} onChange={(e) => fnSetEventConf(strId, { semantic: e.target.value })}>
                <option value="">未确认</option><option value="confirmed">已确认</option><option value="rejected">不成立</option><option value="unsure">不确定</option>
              </select></label>
              <label>开始<select disabled={!bCanAct || !bCanReview} aria-label={`${strId}开始确认`} value={jsConf.start} onChange={(e) => fnSetEventConf(strId, { start: e.target.value })}>
                <option value="">未确认</option><option value="confirmed">已确认</option><option value="rejected">不成立</option><option value="unknown">未知</option>
              </select></label>
              <label>结束<select disabled={!bCanAct || !bCanReview} aria-label={`${strId}结束确认`} value={jsConf.end} onChange={(e) => fnSetEventConf(strId, { end: e.target.value })}>
                <option value="">未确认</option><option value="confirmed">已确认</option><option value="rejected">不成立</option><option value="unknown">未知</option>
              </select></label>
              <label>手臂<select disabled={!bCanAct || !bCanReview} aria-label={`${strId}手臂确认`} value={jsConf.arm} onChange={(e) => fnSetEventConf(strId, { arm: e.target.value })}>
                <option value="">未确认</option><option value="confirmed">已确认</option><option value="rejected">不成立</option><option value="not_applicable">不适用</option><option value="unknown">未知</option>
              </select></label>
            </div>
            {vEv.length > 0 && <div className="row">
              {vEv.map((jsEntry) => <label key={jsEntry.evidence_id}>
                <input type="checkbox" disabled={!bCanAct || !bCanReview} checked={jsConf.evidence.includes(jsEntry.evidence_id)}
                       onChange={(e) => fnSetEventConf(strId, { evidence: e.target.checked ? [...jsConf.evidence, jsEntry.evidence_id] : jsConf.evidence.filter((strItem) => strItem !== jsEntry.evidence_id) })} />
                {jsEntry.evidence_id}
              </label>)}
            </div>}
            <input disabled={!bCanAct || !bCanReview} aria-label={`${strId}确认依据`} placeholder="人工核对依据（必填）" value={jsConf.reason}
                   onChange={(e) => fnSetEventConf(strId, { reason: e.target.value })} />
          </div>;
        })}
    </section>}
    <details><summary>修改前后对照</summary><button onClick={() => void showBefore()}>读取被检标注</button><div className="quality-compare"><pre>{jsBefore ? JSON.stringify(jsBefore, null, 2) : "尚未读取"}</pre><pre>{JSON.stringify({ episode: currentEpisode, events: currentEvents }, null, 2)}</pre></div></details>
    {(bCanReview || vActions.some((strAction) => ["assign", "retry", "restore", "escalate"].includes(strAction))) && <>
      <label className="field"><span>处理原因／补充说明</span><textarea value={strReason} onChange={(e) => setStrReason(e.target.value)} maxLength={4096} /></label>
      {bCanReview && <>
        <h3>补充修改要求</h3>
        {arrManual.map((jsItem, nIndex) => <div className="row" key={nIndex}><input aria-label={`修改要求${nIndex + 1}`} placeholder="说明哪里有问题、应如何修改" value={jsItem.reason} onChange={(e) => setArrManual(arrManual.map((jsOld, n) => n === nIndex ? { ...jsOld, reason: e.target.value } : jsOld))} /><input aria-label={`对应事件${nIndex + 1}`} placeholder="对应事件，可选" value={jsItem.event_id} onChange={(e) => setArrManual(arrManual.map((jsOld, n) => n === nIndex ? { ...jsOld, event_id: e.target.value } : jsOld))} /><input aria-label={`视频秒数${nIndex + 1}`} placeholder="视频秒数" type="number" min="0" step="0.001" value={jsItem.seconds} onChange={(e) => setArrManual(arrManual.map((jsOld, n) => n === nIndex ? { ...jsOld, seconds: e.target.value } : jsOld))} /></div>)}
        <button onClick={() => setArrManual([...arrManual, { reason: "", event_id: "", seconds: "" }])}>增加问题</button>
        <div className="row"><button className="primary" disabled={!bCanAct || flow.machine_decision === "REJECT"} onClick={() => void fnReview("ACCEPT")}>确认合格</button><button disabled={!bCanAct || !strReason.trim()} onClick={() => void fnReview("RETURN_FOR_EDIT")}>退回修改</button><button disabled={!bCanAct || !strReason.trim()} onClick={() => void fnReview("ESCALATE")}>待进一步确认</button><button disabled={!bCanAct || !strReason.trim()} onClick={() => void fnReview("REJECT_DATA")}>确认源数据不可用，隔离</button></div>
        <p className="muted">一般标注错误请退回修改。隔离仅用于原始数据确实不可用。有质检权限可自审，系统会记录自审身份。</p>
      </>}
      {vActions.includes("assign") && <div className="row"><input aria-label="返工接收人" placeholder="接收人用户编号，留空进入公共待领取" value={strAssignee} onChange={(e) => setStrAssignee(e.target.value)} /><button disabled={bBusy || !strReason.trim()} onClick={() => void act("assign", { assignee_id: strAssignee })}>转交返工</button></div>}
      {vActions.includes("retry") && <button disabled={bBusy || (flow.state === "NEEDS_CONFIRMATION" && !strReason.trim())} onClick={() => void act("retry")}>重试检查</button>}
      {vActions.includes("restore") && <button disabled={bBusy || !strReason.trim()} onClick={() => void fnRestore()}>解除隔离并重新检查</button>}
      {vActions.includes("escalate") && <button disabled={!bCanAct || !strReason.trim()} onClick={() => void act("escalate")}>申请进一步确认</button>}
    </>}
    <details><summary>训练信息与准入证据</summary>
      <p>{flow.training?.eligible ? "符合首版成功示范训练条件" : (flow.training?.reasons ?? []).join("；")}</p>
      {([ ["instruction", "任务指令"], ["instruction_english", "英文指令"], ["instruction_source", "指令来源"], ["collection_batch_id", "采集批次"], ["task_id", "任务"], ["scene_id", "场景"], ["robot_id", "机器人"] ] as const).map(([strKey, strLabel]) => <label className="field" key={strKey}><span>{strLabel}</span><input value={jsEvidence[strKey] ?? ""} onChange={(e) => setJsEvidence({ ...jsEvidence, [strKey]: e.target.value })} disabled={!bCanEdit && !api.hasPermission("quality.review")} /></label>)}
      <label className="field"><span>任务结果</span><select value={jsEvidence.outcome ?? ""} onChange={(e) => setJsEvidence({ ...jsEvidence, outcome: e.target.value })}><option value="">未确认</option><option value="success">成功</option><option value="failure">失败</option><option value="partial_success">部分成功</option><option value="unknown">不明确</option></select></label>
      <label><input type="checkbox" checked={jsEvidence.english_verified ?? false} onChange={(e) => setJsEvidence({ ...jsEvidence, english_verified: e.target.checked })} />英文指令已核验</label>
      <label><input type="checkbox" checked={jsEvidence.control_mode === "teleop_only"} onChange={(e) => setJsEvidence({ ...jsEvidence, control_mode: e.target.checked ? "teleop_only" : "unknown" })} />确认全程纯遥操作</label>
      <label><input type="checkbox" checked={jsEvidence.conflicting_control ?? false} onChange={(e) => setJsEvidence({ ...jsEvidence, conflicting_control: e.target.checked })} />控制来源证据存在冲突</label>
      <h4>整集控制来源记录</h4>
      {(jsEvidence.control_evidence ?? []).map((jsProof, nIndex) => <div className="row" key={nIndex}><input aria-label="证据包编号" placeholder="证据包编号" value={jsProof.package_id} onChange={(e) => setJsEvidence({ ...jsEvidence, control_evidence: jsEvidence.control_evidence?.map((jsOld, n) => n === nIndex ? { ...jsOld, package_id: e.target.value } : jsOld) })} /><input aria-label="证据版本" type="number" min="1" value={jsProof.version} onChange={(e) => setJsEvidence({ ...jsEvidence, control_evidence: jsEvidence.control_evidence?.map((jsOld, n) => n === nIndex ? { ...jsOld, version: Number(e.target.value) } : jsOld) })} /><input aria-label="证据文件路径" placeholder="文件在包中的路径" value={jsProof.path} onChange={(e) => setJsEvidence({ ...jsEvidence, control_evidence: jsEvidence.control_evidence?.map((jsOld, n) => n === nIndex ? { ...jsOld, path: e.target.value } : jsOld) })} /><button onClick={() => setJsEvidence({ ...jsEvidence, control_evidence: jsEvidence.control_evidence?.filter((_, n) => n !== nIndex) })}>移除</button></div>)}
      <button onClick={() => setJsEvidence({ ...jsEvidence, control_evidence: [...(jsEvidence.control_evidence ?? []), { package_id: "", version: 1, path: "", coverage: "whole_episode" }] })}>增加证据引用</button>
      <div className="row">{bCanEdit && <button disabled={bBusy} onClick={() => void act("evidence-save", { evidence: jsEvidence })}>保存训练信息</button>}{api.hasPermission("quality.review") && <button disabled={bBusy} onClick={() => void fnConfirmEvidence()}>核实并确认训练证据</button>}</div>
      {flow.training_evidence?.verified_by && <p>确认人 {flow.training_evidence.verified_by} · {flow.training_evidence.verified_at}</p>}
    </details>
    <details><summary>完整流转历史</summary>{strHistoryError && <p className="error">{strHistoryError}</p>}{history?.items.map((jsRound) => <p key={jsRound.round}>第{jsRound.round}轮 · 标注 v{jsRound.annotation_version} · {qualityLabel(jsRound)} · {jsRound.review?.reason ?? ""}{jsRound.submitted_rework?.summary && ` · 修改说明：${jsRound.submitted_rework.summary}`}</p>)}{history?.actions.map((jsItem) => <p key={jsItem.revision}>{jsItem.action.created_at} · {jsItem.action.actor_id} · {workflowActionLabel(jsItem.action.operation)} · {jsItem.action.reason}</p>)}</details>
    {strError && <p className="error" role="alert">{strError}。本地填写内容仍保留；刷新流转状态后可重试。</p>}
    {elConfirm}
  </section>;
}
