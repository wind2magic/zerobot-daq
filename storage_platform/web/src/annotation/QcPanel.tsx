/**
 * 只读 QC 面板与审核决策入口（方案 §9.2 / §9.4 / §9.5）。
 *
 * 职责：
 * - 列出 QC 问题、标记证据时间段，点击跳转到对应画面；不画数值曲线。
 * - 审核员持有租约时给出五类决策入口：ACCEPT / REJECT_DATA / ESCALATE 走 POST …/reviews，
 *   ADJUST / RELABEL 走父组件提交的 review 上下文。
 *
 * 约束：
 * - 自动质检证据始终可见，不按名单隐藏。
 * - 数据取自 QC 派生包的 `qc/index.json` 与 `qc/episodes/NNNNNN.json`（§11.2 / §11.3），
 *   经通用 Blob GET 读取，不新增读取契约。
 * - 面板自身不改事件状态，所有写操作都经父组件传入的回调。
 */

import { memo, useCallback, useEffect, useMemo, useRef, useState } from "react";
import { AnnotationQcRef, AnnotationReviewDecisionRequest, ApiClient, QcEpisodeReport,
         QcIssueView, describeApiError } from "../api/client";
import { formatUs } from "../annotation/model";
import { RunQcAction } from "../components/RunQcAction";
import { plainRuleText } from "./qcRules";

// 审核决策入口；父组件提供租约与提交能力，未提供时不渲染决策条。
//
// - 自动质检证据始终显示，不按名单隐藏。
// - onSubmitReview 返回“是否已发布 / 已记录”：父组件校验未过或被拒时返回 false，
//   面板据此决定要不要提示成功，不能无条件宣称已提交。
export interface QcReviewActions {
  bHasLease: boolean;
  onReview: (jsReview: AnnotationReviewDecisionRequest) => Promise<void>;
  onSubmitReview: (jsReview: { decision: "ADJUST" | "RELABEL";
                               adjust_basis?: "visual" | "evidence" | "other";
                               reason?: string; rule_ids?: string[];
                               qc_ref?: AnnotationQcRef }) => Promise<boolean>;
}

/**
 * 渲染 QC 问题列表；有租约时附带审核决策栏。
 *
 * Props 要点：
 * - `api`：业务客户端。
 * - `sourcePackageId`、`sourceVersion`：QC 结果的来源版本。
 * - `episode`：集号，用于定位 `qc/episodes/NNNNNN.json`。
 * - `onJump`：跳到时间点，可选带证据区间。
 * - `optReview`：审核能力与提交回调；缺省时面板只读。
 * - `layout`：`side` 为工作台右栏，`page` 为审核页主内容（含底部决策栏）。
 *
 * - 外包 memo：工作台播放时页面以 ~15Hz 重渲染，本面板的 props 在播放期间稳定，
 *   memo 让问题列表与决策表单不跟着播放头重渲染。
 * - `page` 布局下每条问题需逐条判定，全部判完才能提交结论。
 */
export const QcPanel = memo(function QcPanel({
  api,
  sourcePackageId,
  sourceVersion,
  episode,
  onJump,
  optReview,
  layout = "side",
}: {
  api: ApiClient;
  sourcePackageId: string;
  sourceVersion: number;
  episode: number;
  onJump: (us: number, optSpan?: { startUs: number; endUs: number }) => void;
  optReview?: QcReviewActions;
  // "side"（默认，标注工作台右栏）/ "page"（审核工作台主内容：头 + 可滚动列表 + 底部决策栏）。
  layout?: "side" | "page";
}) {
  const bPage = layout === "page";
  const [state, setState] = useState<"idle" | "loading" | "absent" | "ready" | "error">("idle");
  const [report, setReport] = useState<QcEpisodeReport | null>(null);
  const [error, setError] = useState<string | null>(null);
  const [ruleMeta, setRuleMeta] = useState<{ qc_rule_version?: string;
                                            robot_profile_version?: string }>({});
  // 决策条状态：qc_ref 由本面板自持的 QC 包信息 + 报告里的标注摘要构造（§11.5）。
  const [qcRef, setQcRef] = useState<AnnotationQcRef | undefined>(undefined);
  const [reason, setReason] = useState("");
  const [basis, setBasis] = useState<"visual" | "evidence" | "other">("visual");
  const [busy, setBusy] = useState(false);
  const [note, setNote] = useState<string | null>(null);
  // 不可逆审核决策的内联确认：ACCEPT 是低风险确认（直接执行）；REJECT_DATA / ESCALATE
  // 与 ADJUST / RELABEL（会发布新版本）改变审核结论或事件，先经二次确认，防误点。
  const [pendingDecision, setPendingDecision] = useState<
    null | "REJECT_DATA" | "ESCALATE" | "ADJUST" | "RELABEL">(null);
  // 修正类决策（ADJUST/RELABEL）的二级组展开态：basis 选择只对该组有意义，默认收起。
  const [bAdjustOpen, setBAdjustOpen] = useState(false);
  // note 是一个双用通道（成功提示 / 接口错误）：分开记住“是不是错误”，
  // 渲染时才能选对活区语义（role=alert 隐含 assertive，不能拿它播成功提示）。
  const [bNoteError, setBNoteError] = useState(false);
  // 质检结果重读计数：运行/刷新质检后自增，触发上面的读取 effect。
  const [nQcReload, setNQcReload] = useState(0);
  const fnReloadQc = useCallback(() => setNQcReload((n) => n + 1), []);
  const fnNote = useCallback((strMessage: string | null, bIsError: boolean) => {
    setNote(strMessage);
    setBNoteError(bIsError);
  }, []);

  useEffect(() => {
    let alive = true;
    const controller = new AbortController();
    setReport(null);
    setError(null);
    setQcRef(undefined);
    setNote(null);
    setBNoteError(false);
    setState("loading");
    void (async () => {
      try {
        const found = await api.findQcPackage(sourcePackageId, sourceVersion,
                                              { signal: controller.signal });
        if (!alive) return;
        if (found === null) {
          setState("absent");
          return;
        }
        const index = await api.readQcEntry<{
          qc_rule_version?: string; robot_profile_version?: string;
        }>(found.qcPackageId, found.qcVersion, "qc/index.json", controller.signal);
        const rep = await api.readQcEntry<QcEpisodeReport>(
          found.qcPackageId, found.qcVersion,
          `qc/episodes/${String(episode).padStart(6, "0")}.json`, controller.signal);
        if (!alive) return;
        setRuleMeta({ qc_rule_version: index.qc_rule_version,
                      robot_profile_version: index.robot_profile_version });
        setReport(rep);
        if (rep.annotation_digest) {
          // 服务端在 apply 内比对 qc_ref.annotation_digest 与该 episode 当前已发布摘要（§11.5）。
          setQcRef({ package_id: found.qcPackageId, version: found.qcVersion,
                     annotation_digest: rep.annotation_digest });
        }
        setState("ready");
      } catch (e) {
        if (!alive) return;
        // 被移除节点（503 node_not_member）是终态：给可读提示，不显示成裸 HTTP 状态。
        setError(describeApiError(e));
        setState("error");
      }
    })();
    return () => {
      alive = false;
      controller.abort();
    };
  }, [api, episode, sourcePackageId, sourceVersion, nQcReload]);

  const issues = useMemo(() => report?.issues ?? [], [report]);
  const vRuleIds = useMemo(
    () => Array.from(new Set(issues.map((js) => js.rule).filter(Boolean))).slice(0, 16),
    [issues]);
  // 机器拒绝（QC-03）：不能显示“无 QC 问题”，也不能把拒绝当成可批准。
  // 正式 issues 优先；schema<2 的历史报告只有 Worker 内部字段 `_reasons`，
  // 仍要能查看原始拒绝依据，但不补造问题条目。
  const bReject = report?.decision === "REJECT";
  const vRejectReasons = useMemo(() => {
    const vRaw = report?._reasons;
    return Array.isArray(vRaw) ? vRaw.map(String) : [];
  }, [report]);
  // schema=2 报告才有逐流覆盖与训练阻断；schema=1 保持原面板，不显示空的新区块。
  const bMmReport = (report?.schema_version ?? 0) >= 2;
  const vCoverage = useMemo(
    () => (bMmReport && Array.isArray(report?.coverage) ? report!.coverage : []),
    [bMmReport, report]);
  const vTrainingBlockers = useMemo(
    () => (bMmReport && Array.isArray(report?.training_blockers) ? report!.training_blockers : []),
    [bMmReport, report]);
  const vLimitations = useMemo(
    () => (bMmReport && Array.isArray(report?.limitations) ? report!.limitations : []),
    [bMmReport, report]);
  const strGeneration = report?.identity?.generation !== undefined
    ? `运行 #${report.identity.generation}` : null;
  const strAttempt = report?.identity?.attempt !== undefined
    ? `尝试 ${report.identity.attempt}` : null;
  const strConfigDigest = report?.configuration?.config_digest ?? "";

  // 逐条质检判定（审核页）：每条标“通过 / 不通过”，全部判完才能提交结论。
  // 以结果下标为键（报告顺序稳定）；换 episode、换版本或重跑质检都清空。
  const [mapVerdicts, setMapVerdicts] = useState<Record<number, "pass" | "fail">>({});
  useEffect(() => {
    setMapVerdicts({});
  }, [episode, sourcePackageId, sourceVersion, nQcReload]);
  // 上次审核结论：读最新一条审核记录（GET …/reviews）。结论本来就存在服务端，
  // 重开这一集必须能看见，且据此回填逐条判定，避免“上次判完、这次一片空白”。
  const [optLastReview, setOptLastReview] = useState<
    { strDecision: string; nSeq: number; strAt: string; vRuleIds: string[] } | null
  >(null);
  const [nReviewReload, setNReviewReload] = useState(0);
  useEffect(() => {
    let alive = true;
    void (async () => {
      try {
        const page = await api.listAnnotationReviews(sourcePackageId, episode);
        if (!alive) return;
        const vItems = page.items ?? [];
        const jsLast = vItems.reduce<typeof vItems[number] | null>(
          (best, cur) => (best === null || cur.review_seq > best.review_seq ? cur : best), null);
        setOptLastReview(jsLast === null ? null : {
          strDecision: String(jsLast.decision ?? ""),
          nSeq: jsLast.review_seq,
          strAt: jsLast.created_at ?? "",
          vRuleIds: (jsLast.rule_ids ?? []).map(String),
        });
      } catch {
        // 读不到审核记录不影响审核本身：只当"暂无上次结论"。
        if (alive) setOptLastReview(null);
      }
    })();
    return () => { alive = false; };
  }, [api, episode, sourcePackageId, sourceVersion, nReviewReload]);

  const nJudged = issues.reduce((n, _js, i) => n + (mapVerdicts[i] !== undefined ? 1 : 0), 0);
  const vFailRules = useMemo(
    () => Array.from(new Set(issues
      .filter((_js, i) => mapVerdicts[i] === "fail")
      .map((js) => js.rule)
      .filter(Boolean))).slice(0, 16),
    [issues, mapVerdicts]);
  const bAllJudged = issues.every((_js, i) => mapVerdicts[i] !== undefined);
  const bSeededRef = useRef(false);
  useEffect(() => {
    bSeededRef.current = false;
  }, [episode, sourcePackageId, sourceVersion]);
  useEffect(() => {
    if (bSeededRef.current || optLastReview === null || issues.length === 0) return;
    // 只回填"通过/不通过"两类结论；上报复核等其它决策不改写判定。
    if (optLastReview.strDecision !== "ACCEPT" && optLastReview.strDecision !== "REJECT_DATA") return;
    bSeededRef.current = true;
    const setFail = new Set(optLastReview.vRuleIds);
    const jsNext: Record<number, "pass" | "fail"> = {};
    issues.forEach((js, i) => {
      jsNext[i] = setFail.has(String(js.rule)) ? "fail" : "pass";
    });
    setMapVerdicts(jsNext);
  }, [optLastReview, issues]);
  const bAnyFail = vFailRules.length > 0;
  const fnSetVerdict = (nIndex: number, strVerdict: "pass" | "fail") => {
    setMapVerdicts((cur) => ({ ...cur, [nIndex]: strVerdict }));
  };
  // 提交质检结论：全部通过 → ACCEPT；有任一条不通过 → REJECT_DATA（本集退回重新标注）。
  const fnSubmitVerdicts = async () => {
    if (!optReview || !bAllJudged) return;
    // 原始数据被机器硬拒绝时人工不能批准（按钮已禁用，这里再兜底，避免任何路径提交 ACCEPT）。
    if (bReject && !bAnyFail) return;
    setBusy(true);
    fnNote(null, false);
    try {
      const strSummary = `${issues.length} 条质检：${issues.length - vFailRules.length} 通过 / `
        + `${vFailRules.length} 不通过`;
      await optReview.onReview({
        decision: bAnyFail ? "REJECT_DATA" : "ACCEPT",
        rule_ids: bAnyFail ? vFailRules : vRuleIds,
        reason: [reason.trim(), strSummary].filter(Boolean).join(" · ") || undefined,
        qc_ref: qcRef,
      });
      fnNote(bAnyFail
        ? "已提交：本集不通过，需重新标注。"
        : "已提交：本集通过，可送入训练。", false);
      setNReviewReload((n) => n + 1);
    } catch (e) {
      fnNote(describeApiError(e), true);
    } finally {
      setBusy(false);
    }
  };

  const doDecide = async (strDecision: "ACCEPT" | "REJECT_DATA" | "ESCALATE") => {
    if (!optReview) return;
    setPendingDecision(null);
    setBusy(true);
    fnNote(null, false);
    try {
      await optReview.onReview({ decision: strDecision, rule_ids: vRuleIds,
                                 reason: reason.trim() || undefined, qc_ref: qcRef });
      fnNote(strDecision === "ACCEPT" ? "已记录：接受（QC 判定无误）。"
                                       : `已记录：${strDecision}。`, false);
      setNReviewReload((n) => n + 1);
    } catch (e) {
      fnNote(describeApiError(e), true);
    } finally {
      setBusy(false);
    }
  };

  const doSubmitReview = async (strDecision: "ADJUST" | "RELABEL") => {
    if (!optReview) return;
    setPendingDecision(null);
    setBusy(true);
    fnNote(null, false);
    try {
      const bPublished = await optReview.onSubmitReview({
        decision: strDecision,
        adjust_basis: strDecision === "ADJUST" ? basis : undefined,
        reason: reason.trim() || undefined,
        rule_ids: vRuleIds, qc_ref: qcRef });
      // 父组件返回 false（校验未过/发布被拒）时它已把原因写进页面提示，这里不能宣称成功。
      fnNote(bPublished
        ? "已提交修正：事件与审核记录在同一次发布中写入（§4.4）。"
        : null, false);
    } catch (e) {
      fnNote(describeApiError(e), true);
    } finally {
      setBusy(false);
    }
  };

  // 判定/优先级 chip：报告就绪即显示（盲审已移除，不再有"隐藏证据"的分支）。
  const bShowDecisionChip = optReview !== undefined;
  return (
    <section
      className={"qc-panel" + (bPage ? " qc-page" : "") + (state === "absent" ? " empty" : "")}
      aria-label="质检结果（只读）"
    >
      <div className="qc-head">
        <h3>
          质检结果
          {state === "ready" && issues.length > 0 && (
            <span className="qc-count">{issues.length}</span>
          )}
          {state === "ready" && bPage && issues.length > 0 && (
            <span className="qc-progress">已判定 {nJudged}/{issues.length}</span>
          )}
          {state === "ready" && optLastReview !== null && (
            <span
              className={"chip qc-last " + optLastReview.strDecision.toLowerCase()}
              title={`审核号 ${optLastReview.nSeq}${optLastReview.strAt ? ` · ${optLastReview.strAt}` : ""}`}
            >
              {optLastReview.strDecision === "ACCEPT" ? "上次：通过"
                : optLastReview.strDecision === "REJECT_DATA" ? "上次：不通过"
                : optLastReview.strDecision === "ESCALATE" ? "上次：已上报"
                : `上次：${optLastReview.strDecision}`}
            </span>
          )}
          {state === "ready" && bShowDecisionChip && report !== null && report.decision ? (
            <span className={"chip qc-decision qc-" + String(report.decision).toLowerCase()}>
              {report.decision}
              {report.priority ? ` · ${report.priority}` : ""}
            </span>
          ) : null}
        </h3>
        {state === "ready" && report !== null && (
          <p className="qc-meta">
            规则版本 {ruleMeta.qc_rule_version ?? "-"} · profile{" "}
            {ruleMeta.robot_profile_version ?? "-"}
            {report.annotation_digest
              ? ` · 标注摘要 ${report.annotation_digest.slice(0, 12)}…`
              : ""}
            {bMmReport && (strGeneration || strAttempt)
              ? ` · ${[strGeneration, strAttempt].filter(Boolean).join(" / ")}`
              : ""}
            {bMmReport && strConfigDigest
              ? ` · 配置 ${strConfigDigest.slice(0, 8)}…`
              : ""}
            {bMmReport && report.execution?.status && report.execution.status !== "completed"
              ? ` · 执行 ${report.execution.status}`
              : ""}
          </p>
        )}
      </div>

      <div className="qc-body">
        {state === "loading" && <p className="muted">读取 QC 结果…</p>}
        {state === "absent" && (
          <>
            <p className="muted">还没有质检结果：该版本未运行质检，或质检结果尚未发布。</p>
            {/* 没有结果不等于只能干等：就地提交 lerobot-event-qc 质检任务，
                完成后自动重读，审核员不必离开本页。 */}
            <RunQcAction
              api={api}
              packageId={sourcePackageId}
              version={sourceVersion}
              onFinished={fnReloadQc}
            />
          </>
        )}
        {state === "error" && <p className="error" role="alert">读取 QC 失败：{error}</p>}
        {state === "ready" && report !== null && bReject && issues.length > 0 && (
          // 正式问题优先：先说明“这是机器拒绝”，再按原有顺序逐条展示问题。
          // `_reasons` 只做细节（title），不再重复一长串列表。
          <p className="qc-reject-note muted small"
             title={vRejectReasons.length > 0 ? vRejectReasons.join("；") : undefined}>
            机器拒绝：原始数据完整性未通过（{issues.length} 条依据）
          </p>
        )}
        {state === "ready" && report !== null && bMmReport && vCoverage.length > 0 && (
          <section className="qc-coverage" aria-label="检查覆盖">
            <div className="qc-coverage-head">
              <span className="qc-coverage-title">检查覆盖</span>
              <span className="muted small">{vCoverage.length} 项</span>
            </div>
            <div className="qc-coverage-scroll">
              <table className="qc-coverage-table">
                <thead>
                  <tr><th>流</th><th>规则</th><th>执行</th><th>结果</th><th>样本</th><th>原因</th></tr>
                </thead>
                <tbody>
                  {vCoverage.map((jsCov, i) => (
                    <tr key={`${jsCov.stream}/${jsCov.rule}/${i}`}
                        className={`qc-cov-row qc-cov-ex-${jsCov.execution} qc-cov-res-${jsCov.result}`}>
                      <td className="qc-cov-stream">{jsCov.stream}</td>
                      <td>{jsCov.rule}</td>
                      <td>
                        <span className={"qc-cov-tag qc-cov-ex-" + jsCov.execution}>
                          {coverageExecutionText(jsCov.execution)}
                        </span>
                      </td>
                      <td className={"qc-cov-result qc-cov-res-" + jsCov.result}>
                        {coverageResultText(jsCov.result)}
                      </td>
                      <td className="qc-cov-num">{jsCov.sample_count ?? "-"}</td>
                      <td className="qc-cov-reason" title={jsCov.reason ?? ""}>
                        {jsCov.reason ?? ""}
                      </td>
                    </tr>
                  ))}
                </tbody>
              </table>
            </div>
          </section>
        )}
        {state === "ready" && report !== null && (
          issues.length === 0 ? (
            bReject ? (
              vRejectReasons.length > 0 ? (
                // schema<2 历史报告：正式 issues 为空，原始原因只留在 `_reasons`。
                // 只读展示原文，不补造问题、不改判定。
                <div className="qc-reject-reasons">
                  <p className="qc-reject-title">
                    <strong>机器拒绝依据（历史报告原始字段）</strong>
                  </p>
                  <p className="muted small">该报告未带正式问题条目。</p>
                  <ul className="qc-reject-reasons-list small">
                    {vRejectReasons.map((strReason, i) => (
                      <li key={i}>{strReason}</li>
                    ))}
                  </ul>
                </div>
              ) : (
                <p className="muted">机器拒绝：原始数据完整性未通过，报告未带可展示的拒绝依据。</p>
              )
            ) : (
              <p className="muted">无 QC 问题。</p>
            )
          ) : (
            <ul className="qc-issues">
              {issues.map((js, i) => (
                <QcIssueRow
                  key={i}
                  issue={js}
                  nIndex={i}
                  optVerdict={mapVerdicts[i]}
                  bJudge={bPage}
                  onVerdict={fnSetVerdict}
                  onJump={onJump}
                />
              ))}
            </ul>
          )
        )}
        {state === "ready" && report !== null && bMmReport && vTrainingBlockers.length > 0 && (
          <section className="qc-blockers" aria-label="训练阻断">
            <p className="qc-blockers-title">训练阻断</p>
            <ul className="qc-blockers-list">
              {vTrainingBlockers.map((strCode) => (
                <li key={strCode}>
                  <code>{strCode}</code>
                  <span className="qc-blockers-text">{trainingBlockerText(strCode)}</span>
                </li>
              ))}
            </ul>
          </section>
        )}
        {state === "ready" && report !== null && bMmReport && vLimitations.length > 0 && (
          <details className="qc-limits">
            <summary>已知限制（{vLimitations.length}）</summary>
            <ul className="qc-limits-list">
              {vLimitations.map((jsLimit) => (
                <li key={jsLimit.code}>
                  <code>{jsLimit.code}</code>
                  <span>{jsLimit.detail}</span>
                </li>
              ))}
            </ul>
          </details>
        )}
      </div>

      {state === "ready" && report !== null && optReview?.bHasLease && bPage && (
        <div className="qc-decide">
          <div className="qc-decide-head">
            <span className="qc-decide-title">审核结论</span>
            <span className="qc-decide-hint">
              {bReject
                // 原始数据被机器硬拒绝：不能批准，提示改为退回/上报，绝不显示“可直接通过”。
                ? "原始数据被机器拒绝，不能批准；请退回修改或上报复核"
                : !bAllJudged
                  ? `还有 ${issues.length - nJudged} 条未判定，全部判完才能提交`
                  : bAnyFail
                    ? `${vFailRules.length} 条不通过 → 本集需重新标注`
                    : issues.length === 0
                      ? "无质检问题 → 可直接通过"
                      : "全部通过 → 本集可送入训练"}
            </span>
          </div>
          <div className="qc-decide-bar">
            <input
              className="wb-input qc-reason"
              placeholder="备注（可选，≤512 字节）"
              value={reason}
              maxLength={512}
              onChange={(e) => setReason(e.target.value)}
            />
            <button
              className="primary"
              // REJECT 下“通过（ACCEPT）”不可用；“不通过（REJECT_DATA，退回修改）”仍可提交。
              disabled={busy || !bAllJudged || (bReject && !bAnyFail)}
              onClick={() => void fnSubmitVerdicts()}
            >
              {bAllJudged
                ? (bAnyFail ? "提交质检结论（不通过）" : "提交质检结论（通过）")
                : `待判定 ${nJudged}/${issues.length}`}
            </button>
            <button disabled={busy} onClick={() => setPendingDecision("ESCALATE")}>
              上报复核…
            </button>
          </div>
          <p className="qc-policy">
            整包数据只有在全部质检项都通过后才能送入训练；任一条不通过，整包退回重新标注。
          </p>
          {pendingDecision === "ESCALATE" && (
            <div className="banner" role="alertdialog" aria-live="assertive" aria-label="确认审核决策">
              <span>确认「上报复核」？该决策会记入审核记录。</span>
              <button className="primary" disabled={busy}
                      onClick={() => void doDecide("ESCALATE")}>
                确认
              </button>
              <button disabled={busy} onClick={() => setPendingDecision(null)}>取消</button>
            </div>
          )}
          {note && (
            <p className="muted small"
               {...(bNoteError ? { role: "alert" }
                                 : { role: "status", "aria-live": "polite" })}>
              {note}
            </p>
          )}
        </div>
      )}

      {state === "ready" && report !== null && optReview?.bHasLease && !bPage && (
        <div className="qc-decide">
          <div className="qc-decide-head">
            <span className="qc-decide-title">审核决策</span>
            <span className="qc-decide-hint">
              接受 / 数据不可用 / 上报不改事件；修改与重标会随提交发布新版本。
            </span>
          </div>
          <div className="qc-decide-bar">
            <input
              className="wb-input qc-reason"
              placeholder="原因（可选，≤512 字节）"
              value={reason}
              maxLength={512}
              onChange={(e) => setReason(e.target.value)}
            />
            {/* 低风险确认：Accept 为主操作直接执行。 */}
            <button className="primary" disabled={busy} onClick={() => void doDecide("ACCEPT")}>
              接受（Accept）
            </button>
            {/* 修正类（会发布新版本）收进二级组：点了才展开依据与提交入口。 */}
            <button
              disabled={busy}
              aria-expanded={bAdjustOpen}
              onClick={() => { setBAdjustOpen((v) => !v); setPendingDecision(null); }}
            >
              修正并提交…
            </button>
            {/* 不可逆/升级类：降权为次级，先经二次确认。 */}
            <button disabled={busy} onClick={() => setPendingDecision("REJECT_DATA")}>
              数据不可用…
            </button>
            <button disabled={busy} onClick={() => setPendingDecision("ESCALATE")}>
              上报复核…
            </button>
          </div>
          {bAdjustOpen && (
            <div className="qc-decide-bar">
              <select
                value={basis}
                onChange={(e) => setBasis(e.target.value as "visual" | "evidence" | "other")}
                title="修改依据（ADJUST 必填，§6.3/§9.5）"
              >
                <option value="visual">看视频判断</option>
                <option value="evidence">采用 QC 证据</option>
                <option value="other">其它</option>
              </select>
              <button disabled={busy} onClick={() => setPendingDecision("ADJUST")}>
                修改后提交（Adjust）…
              </button>
              <button disabled={busy} onClick={() => setPendingDecision("RELABEL")}>
                重新标注后提交（Relabel）…
              </button>
            </div>
          )}
          {pendingDecision !== null && (
            // 二次确认条：不可逆/发布类决策执行前必须明确确认，防误点。
            <div className="banner" role="alertdialog" aria-live="assertive" aria-label="确认审核决策">
              <span>
                {pendingDecision === "REJECT_DATA" && "确认判定「数据不可用」？该决策会记入审核记录。"}
                {pendingDecision === "ESCALATE" && "确认「上报复核」？该决策会记入审核记录。"}
                {pendingDecision === "ADJUST" && "确认「修改后提交」？将随本次提交发布新版本。"}
                {pendingDecision === "RELABEL" && "确认「重新标注后提交」？将随本次提交发布新版本。"}
              </span>
              <button
                className="primary"
                disabled={busy}
                onClick={() => void (pendingDecision === "ADJUST" || pendingDecision === "RELABEL"
                  ? doSubmitReview(pendingDecision)
                  : doDecide(pendingDecision))}
              >
                确认
              </button>
              <button disabled={busy} onClick={() => setPendingDecision(null)}>取消</button>
            </div>
          )}
          {note && (
            // 决策结果回读：失败用 role="alert"（assertive），成功用 role="status"（polite）。
            <p className="muted small"
               {...(bNoteError ? { role: "alert" }
                                 : { role: "status", "aria-live": "polite" })}>
              {note}
            </p>
          )}
        </div>
      )}
    </section>
  );
});

QcPanel.displayName = "QcPanel";

/**
 * 渲染一条 QC 问题，审核页下附带判定按钮。
 *
 * Props 要点：
 * - `issue`：QC 报告中的条目。
 * - `nIndex`：报告内下标，用作判定表的键与可访问名称。
 * - `optVerdict`：当前判定；未判定时为 undefined。
 * - `bJudge`：true 时显示通过 / 不通过按钮，侧栏只读。
 * - `onVerdict`、`onJump`：判定与跳转回调。
 *
 * - 整行是一个按钮：有可跳转时间才启用，否则只展示文字。
 */
// 覆盖枚举的中文标签：未知取值原样显示，避免把新枚举悄悄说成“通过”。
function coverageExecutionText(strExecution: string): string {
  const mapText: Record<string, string> = {
    completed: "已执行", not_applicable: "不适用", insufficient: "证据不足",
    not_run: "未执行", error: "执行错误",
  };
  return mapText[strExecution] ?? strExecution;
}

function coverageResultText(strResult: string): string {
  const mapText: Record<string, string> = {
    clear: "无发现", finding: "有发现", unknown: "未知",
  };
  return mapText[strResult] ?? strResult;
}

// 训练阻断码直接来自服务端/报告，未知前缀原样展示，不猜测含义。
function trainingBlockerText(strCode: string): string {
  if (strCode.startsWith("camera_missing:")) {
    return `缺少相机 ${strCode.slice("camera_missing:".length)}，三路相机训练不可用`;
  }
  if (strCode.startsWith("stream_insufficient:")) {
    return `流 ${strCode.slice("stream_insufficient:".length)} 证据不足，不能据此训练`;
  }
  return "该事实阻断当前训练用途";
}

function QcIssueRow({
  issue,
  nIndex,
  optVerdict,
  bJudge,
  onVerdict,
  onJump,
}: {
  issue: QcIssueView;
  nIndex: number;
  optVerdict?: "pass" | "fail";
  // 审核页才显示判定按钮；标注工作台的侧栏只读。
  bJudge: boolean;
  onVerdict: (nIndex: number, strVerdict: "pass" | "fail") => void;
  onJump: (us: number, optSpan?: { startUs: number; endUs: number }) => void;
}) {
  const optSpan =
    issue.window_us !== undefined && issue.window_us.length === 2
      ? { startUs: issue.window_us[0], endUs: issue.window_us[1] }
      : undefined;
  const strWindow = optSpan !== undefined
    ? `${formatUs(optSpan.startUs)} – ${formatUs(optSpan.endUs)}`
    : null;
  const nJump = issue.jump_to_us ?? optSpan?.startUs;
  // 规则码的中文解释：审核员不必先记住 R14 / R20 是什么。
  const strPlain = plainRuleText(issue.rule);
  return (
    <li className={"qc-issue sev-" + String(issue.severity ?? "").toLowerCase()}>
      {/* 整行就是一个动作：查看这一段的画面（标注工作台里等价于定位播放头）。 */}
      <button
        type="button"
        className="qc-row"
        disabled={nJump === undefined}
        title={nJump !== undefined ? "查看这一段的画面" : "这条提示没有可跳转的时间"}
        onClick={() => {
          if (nJump !== undefined) onJump(nJump, optSpan);
        }}
      >
        <span className="qc-rule">{issue.rule} · {issue.severity}</span>
        <span className="qc-main">
          <span className="qc-reason" title={issue.reason}>{issue.reason}</span>
          {strPlain !== null && <span className="qc-plain">{strPlain}</span>}
        </span>
        {issue.event_type && (
          <span className="qc-tag">{issue.event_type}{issue.arm ? `/${issue.arm}` : ""}</span>
        )}
        {issue.s_event !== undefined && issue.s_event !== null && (
          <span className="qc-tag mono">S={issue.s_event.toFixed(2)}</span>
        )}
        {strWindow && <span className="qc-tag mono">{strWindow}</span>}
        <span className="qc-watch" aria-hidden="true">看画面</span>
      </button>
      {bJudge && (
        <div className="qc-verdict" role="group" aria-label={`第 ${nIndex + 1} 条判定`}>
          <button
            type="button"
            className={"qc-v qc-v-pass" + (optVerdict === "pass" ? " on" : "")}
            aria-pressed={optVerdict === "pass"}
            onClick={() => onVerdict(nIndex, "pass")}
          >
            通过
          </button>
          <button
            type="button"
            className={"qc-v qc-v-fail" + (optVerdict === "fail" ? " on" : "")}
            aria-pressed={optVerdict === "fail"}
            onClick={() => onVerdict(nIndex, "fail")}
          >
            不通过
          </button>
        </div>
      )}
    </li>
  );
}
