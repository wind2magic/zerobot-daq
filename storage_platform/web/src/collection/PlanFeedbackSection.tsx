/**
 * 结项闭包的主动学习计划反馈（Phase 3，懒加载 mini section）。
 *
 * - 模板：`GET .../plan-feedback/template?batch_id=...`，下载 `.artifact` 为 UTF-8 JSON；
 *   下载不等于发布，页面不声称自动发布或提交。
 * - 回执：`GET .../plan-feedback?batch_id=...`；显示 AL `record_seq`，并把 AL 历史入账
 *   与 CT 结项计数分开呈现。
 * - 提交：`POST .../plan-feedback`，使用已发布反馈包的固定 artifact 引用；
 *   结项不可变，故意不发送状态版本，仍使用幂等键。
 * - batch 只来自固定结项导出的真实 episode batch，或用户显式输入并由服务端核对。
 */

import { useEffect, useId, useRef, useState, type ReactNode } from "react";
import { ApiClient, describeApiError, SpApiError } from "../api/client";
import { useConfirmAction } from "../components/ConfirmDialog";
import { CopyableId } from "../components/CopyableId";
import {
  buildPlanFeedbackBody, isBatchId, planFeedbackFileName, readClosureBatchIds,
  readPlanFeedbackReceipt, readPlanFeedbackTemplate,
  validatePlanFeedbackForm,
  type PlanFeedbackReceipt, type PlanFeedbackTemplate,
} from "./planFeedback";
import { planRefJson } from "./planSource";
import { CollectionTaskApi } from "./taskApi";
import { countText, formatTime, intentKey, text, type CollectionClosure } from "./model";
import styles from "../pages/collectionTask.module.css";

const kCodeHint: Record<string, string> = {
  invalid_request: "请求内容不完整或超出范围。",
  invalid_artifact: "反馈文件固定引用不完整。",
  invalid_evidence: "反馈正文与固定引用/计划分组不一致。",
  invalid_reference: "计划固定引用或来源不一致。",
  plan_not_found: "计划修订不存在或不可读。",
  revision_not_confirmed: "计划修订尚未确认，不能作为反馈来源。",
  plan_digest_mismatch: "计划正文摘要与固定引用不一致。",
  group_not_found: "计划中没有该任务/场景分组。",
  recollection_target_missing: "该分组没有正复采目标。",
  record_conflict: "同一反馈身份已有不同内容。",
  not_found: "任务、结项或反馈记录不存在。",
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

function ErrorBlock({ failure }: { failure: Failure | null }) {
  if (failure === null) return null;
  return (
    <div className={styles.errorBox} role="alert">
      <p className={styles.errorText}>{failure.message}</p>
      {failure.hint !== "" && <p className={styles.errorHint}>{failure.hint}</p>}
    </div>
  );
}

function FieldError({ id, strError }: { id: string; strError: string | undefined }) {
  if (strError === undefined) return null;
  return <span id={id} className={styles.fieldError}>{strError}</span>;
}

/** 下载模板 artifact 为 UTF-8 JSON；只生成本地文件，不调用发布接口。 */
function downloadTemplate(jsArtifact: unknown, strFileName: string) {
  const strText = `${JSON.stringify(jsArtifact, null, 2)}\n`;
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

export interface PlanFeedbackSectionProps {
  api: ApiClient;
  strTaskId: string;
  strClosureId: string;
  closure: CollectionClosure;
  /** 已包含项目写权限与 plan_feedback_enabled。 */
  bCanWrite: boolean;
  /** 服务器能力；父页面只在 true 时渲染。 */
  bEnabled: boolean;
}

/**
 * 单个结项闭包的计划反馈面板。
 *
 * Props 要点：模板/回执读取对所有读权限开放；POST 只在 `bCanWrite` 时可用。
 */
export function PlanFeedbackSection({
  api, strTaskId, strClosureId, closure, bCanWrite, bEnabled,
}: PlanFeedbackSectionProps) {
  const idPrefix = useId();
  const { elConfirm, request: requestConfirm } = useConfirmAction();

  const [strBatchId, setStrBatchId] = useState("");
  const [arrBatchIds, setArrBatchIds] = useState<string[]>([]);
  const [bBatchLoading, setBBatchLoading] = useState(false);
  const [strBatchError, setStrBatchError] = useState<string | null>(null);

  const [optTemplate, setOptTemplate] = useState<PlanFeedbackTemplate | null>(null);
  const [bTemplateLoading, setBTemplateLoading] = useState(false);
  const [strTemplateError, setStrTemplateError] = useState<Failure | null>(null);

  const [optReceipt, setOptReceipt] = useState<PlanFeedbackReceipt | null>(null);
  const [bReceiptLoading, setBReceiptLoading] = useState(false);
  const [strReceiptError, setStrReceiptError] = useState<Failure | null>(null);

  const [strArtifactRaw, setStrArtifactRaw] = useState("");
  const [strReason, setStrReason] = useState("");
  const [bArtifactTouched, setBArtifactTouched] = useState(false);
  const [jsFieldErrors, setJsFieldErrors] = useState<Record<string, string>>({});
  const [bBusy, setBBusy] = useState(false);
  const [strError, setStrError] = useState<Failure | null>(null);
  const [strNote, setStrNote] = useState<string | null>(null);

  const bMountedRef = useRef(false);
  const bBusyRef = useRef(false);
  const nBatchTokenRef = useRef(0);
  const nTemplateTokenRef = useRef(0);
  const nReceiptTokenRef = useRef(0);
  const mapIntentKeyRef = useRef(new Map<string, string>());

  useEffect(() => {
    bMountedRef.current = true;
    return () => { bMountedRef.current = false; };
  }, []);

  function setBatchInput(strValue: string) {
    nTemplateTokenRef.current += 1;
    nReceiptTokenRef.current += 1;
    setStrBatchId(strValue);
    setOptTemplate(null);
    setOptReceipt(null);
    setStrTemplateError(null);
    setStrReceiptError(null);
    setStrNote(null);
  }

  async function loadBatches() {    const nToken = ++nBatchTokenRef.current;
    setBBatchLoading(true);
    setStrBatchError(null);
    try {
      const jsExport = await new CollectionTaskApi(api).exportClosure(strTaskId, strClosureId);
      if (!bMountedRef.current || nBatchTokenRef.current !== nToken) return;
      setArrBatchIds(readClosureBatchIds(jsExport));
    } catch (err) {
      if (bMountedRef.current && nBatchTokenRef.current === nToken) {
        setStrBatchError(describeApiError(err));
      }
    } finally {
      if (bMountedRef.current) setBBatchLoading(false);
    }
  }

  async function loadTemplate() {
    const strBatch = strBatchId.trim();
    if (!isBatchId(strBatch) || bTemplateLoading) return;
    const nToken = ++nTemplateTokenRef.current;
    setBTemplateLoading(true);
    setOptTemplate(null);
    setStrTemplateError(null);
    setStrNote(null);
    try {
      const jsRaw = await new CollectionTaskApi(api).getPlanFeedbackTemplate(strTaskId, strClosureId, strBatch);
      if (!bMountedRef.current || nTemplateTokenRef.current !== nToken) return;
      const template = readPlanFeedbackTemplate(jsRaw);
      if (template === null) {
        setStrTemplateError({ message: "服务端返回的反馈模板无法识别。", hint: "" });
        return;
      }
      setOptTemplate(template);
      setStrNote("模板已读取；下载后仍需用现有包发布流程发布，平台不会自动发布或提交。");
    } catch (err) {
      if (bMountedRef.current && nTemplateTokenRef.current === nToken) {
        setStrTemplateError(describeFailure(err));
      }
    } finally {
      if (bMountedRef.current) setBTemplateLoading(false);
    }
  }

  async function loadReceipt() {
    const strBatch = strBatchId.trim();
    if (!isBatchId(strBatch) || bReceiptLoading) return;
    const nToken = ++nReceiptTokenRef.current;
    setBReceiptLoading(true);
    setOptReceipt(null);
    setStrReceiptError(null);
    setStrNote(null);
    try {
      const jsRaw = await new CollectionTaskApi(api).getPlanFeedbackReceipt(strTaskId, strClosureId, strBatch);
      if (!bMountedRef.current || nReceiptTokenRef.current !== nToken) return;
      const receipt = readPlanFeedbackReceipt(jsRaw);
      if (receipt === null) {
        setStrReceiptError({ message: "服务端返回的反馈回执无法识别。", hint: "" });
        return;
      }
      setOptReceipt(receipt);
    } catch (err) {
      if (bMountedRef.current && nReceiptTokenRef.current === nToken) {
        setStrReceiptError(describeFailure(err));
      }
    } finally {
      if (bMountedRef.current) setBReceiptLoading(false);
    }
  }

  async function submitFeedback() {
    if (!bCanWrite || bBusyRef.current) return;
    setBArtifactTouched(true);
    const check = validatePlanFeedbackForm({
      batch_id: strBatchId,
      artifact_raw: strArtifactRaw,
      reason: strReason,
    });
    setJsFieldErrors(check.fields);
    if (!check.ok || check.artifact === undefined) {
      setStrError({ message: "反馈信息还不完整。", hint: "检查 batch_id、固定 artifact 与原因。" });
      return;
    }
    const batchId = strBatchId.trim();
    const jsBody = buildPlanFeedbackBody(batchId, check.artifact, strReason);
    const bOk = await requestConfirm({
      strTitle: "提交计划反馈？",
      strMessage: (
        <p>
          平台只按已发布的固定反馈文件追加 AL 复采记录；不会改变已冻结的 CT 结项计数，
          也不会自动发布文件或自动提交下一步。
        </p>
      ),
      strConfirmLabel: "提交反馈",
      strCancelLabel: "返回核对",
      arrDetails: [
        { strLabel: "batch_id", strValue: batchId },
        { strLabel: "分类", strValue: jsBody.artifact.path },
        { strLabel: "包版本", strValue: `${jsBody.artifact.package_id.slice(0, 12)}… v${jsBody.artifact.version}` },
      ],
    });
    if (!bOk || !bMountedRef.current) return;

    const strPath = `/v1/collection-tasks/${strTaskId}/closures/${strClosureId}/plan-feedback`;
    const intent = intentKey(mapIntentKeyRef.current, strPath, jsBody, () => crypto.randomUUID());
    bBusyRef.current = true;
    setBBusy(true);
    setStrError(null);
    setStrNote(null);
    try {
      const jsRaw = await new CollectionTaskApi(api).submitPlanFeedback(
        strTaskId, strClosureId, jsBody, intent.key);
      if (!bMountedRef.current) return;
      mapIntentKeyRef.current.delete(intent.fingerprint);
      const receipt = readPlanFeedbackReceipt(jsRaw);
      if (receipt !== null) {
        setOptReceipt(receipt);
        setStrReceiptError(null);
        setStrNote(`反馈已登记；AL record_seq ${receipt.record_seq ?? "未知"}。CT 结项计数不变。`);
      } else {
        await loadReceipt();
        if (!bMountedRef.current) return;
        setStrNote("反馈已登记；已重新读取回执。CT 结项计数不变。");
      }
      setStrArtifactRaw("");
      setStrReason("");
      setBArtifactTouched(false);
      setJsFieldErrors({});
    } catch (err) {
      if (bMountedRef.current) setStrError(describeFailure(err));
    } finally {
      if (bMountedRef.current) {
        bBusyRef.current = false;
        setBBusy(false);
      }
    }
  }

  if (!bEnabled) return null;

  const strArtifactError = bArtifactTouched
    ? jsFieldErrors.artifact_raw
    : undefined;
  const jsClosureCounts = closure.counts ?? {};
  const arrProgress = optReceipt?.progress ?? [];

  return (
    <div className={styles.planFeedback} aria-labelledby={`${idPrefix}-plan-feedback`}>
      <div className={styles.sectionHead}>
        <h4 id={`${idPrefix}-plan-feedback`} className={styles.subHead}>主动学习计划反馈</h4>
        <p className={styles.muted}>结项不可变；反馈只追加 AL 复采账本，不推进任务状态。</p>
      </div>

      <div className={styles.lookupRow}>
        <div className={styles.field}>
          <label htmlFor={`${idPrefix}-batch`}>batch_id</label>
          <input id={`${idPrefix}-batch`} value={strBatchId}
            onChange={(e) => setBatchInput(e.target.value)}
            placeholder="使用结项导出中的真实 batch 或显式输入"
            autoComplete="off" spellCheck={false}
            disabled={bBusy}
            aria-invalid={jsFieldErrors.batch_id !== undefined || undefined}
            aria-describedby={`${idPrefix}-batch-hint ${idPrefix}-batch-err`} />
          <div className={styles.fieldMeta} id={`${idPrefix}-batch-hint`}>
            不要编造 batch；可从固定结项导出读取，或显式输入后由后端核对。
          </div>
          <FieldError id={`${idPrefix}-batch-err`} strError={jsFieldErrors.batch_id} />
        </div>
        <button type="button" onClick={() => void loadBatches()} disabled={bBusy || bBatchLoading}>
          {bBatchLoading ? "读取中…" : "读取结项批次"}
        </button>
        <button type="button" onClick={() => void loadTemplate()}
          disabled={bBusy || bTemplateLoading || !isBatchId(strBatchId.trim())}>
          {bTemplateLoading ? "读取中…" : "读取反馈模板"}
        </button>
        <button type="button" onClick={() => void loadReceipt()}
          disabled={bBusy || bReceiptLoading || !isBatchId(strBatchId.trim())}>
          {bReceiptLoading ? "读取中…" : "读取反馈回执"}
        </button>
      </div>

      {strBatchError !== null && <p className={styles.fieldError} role="alert">结项批次读取失败：{strBatchError}</p>}
      {arrBatchIds.length > 0 && (
        <div className={styles.field}>
          <label htmlFor={`${idPrefix}-batch-list`}>结项导出中的真实批次</label>
          <select id={`${idPrefix}-batch-list`} value=""
            disabled={bBusy}
            onChange={(e) => { if (e.target.value !== "") setBatchInput(e.target.value); }}>
            <option value="">选择一个真实 batch_id</option>
            {arrBatchIds.map((strBatch) => <option key={strBatch} value={strBatch}>{strBatch}</option>)}
          </select>
        </div>
      )}
      {arrBatchIds.length === 0 && strBatchError === null && (
        <p className={styles.footnote}>尚未读取结项批次；可先读取固定导出，或显式输入真实 batch_id。</p>
      )}

      <ErrorBlock failure={strTemplateError} />
      {optTemplate !== null && (
        <div className={styles.planFeedbackBlock}>
          <div className={styles.handoverRow}>
            <span className={styles.subHead}>冻结模板</span>
            <CopyableId value={optTemplate.batch_id} label="batch" head={20} />
            {optTemplate.plan_ref !== null && (
              <CopyableId value={optTemplate.plan_ref.plan_id} label="计划" head={16} />
            )}
            {optTemplate.plan_ref !== null && (
              <span className={styles.muted}>
                plan r{optTemplate.plan_ref.revision} · {planRefJson(optTemplate.plan_ref)?.replace(/\s+/g, " ")}
              </span>
            )}
          </div>
          {optTemplate.artifact !== undefined && optTemplate.artifact !== null ? (
            <div className={styles.formActions}>
              <button type="button" onClick={() => downloadTemplate(optTemplate.artifact, planFeedbackFileName(strClosureId))}>
                下载 UTF-8 JSON 模板
              </button>
              <span className={styles.muted}>下载后仍需用现有包发布流程发布；平台不会自动发布或提交。</span>
            </div>
          ) : (
            <p className={styles.muted}>模板响应没有可下载的 artifact。</p>
          )}
        </div>
      )}

      <ErrorBlock failure={strReceiptError} />
      {optReceipt !== null && (
        <div className={styles.planFeedbackBlock}>
          <div className={styles.handoverRow}>
            <span className={styles.subHead}>反馈回执</span>
            <BadgeTone tone="blue">AL record_seq {optReceipt.record_seq ?? "未知"}</BadgeTone>
            {optReceipt.counts_toward_target !== null && (
              <BadgeTone tone={optReceipt.counts_toward_target ? "green" : "gray"}>
                {optReceipt.counts_toward_target ? "本次计入 AL 目标" : "本次不计入 AL 目标"}
              </BadgeTone>
            )}
            {optReceipt.credited_count !== null && (
              <span className={styles.muted}>入账 {optReceipt.credited_count} · 未核验 {optReceipt.unverified_count ?? "未知"}</span>
            )}
          </div>
          <p className={styles.footnote}>
            回执序号与 AL 历史入账是计划账本；下列 CT 数字是任务结项时冻结的验收计数，两者不互相替换或相加。
          </p>
          <dl className={styles.metaGrid}>
            <div className={styles.metaRow}>
              <dt>CT 结项计数</dt>
              <dd>
                合格 {countText(jsClosureCounts.qualified_count)} / 目标 {countText(jsClosureCounts.target_count)}
                {" · "}待处理 {countText(jsClosureCounts.pending_count)}
                {" · "}交付 {countText(jsClosureCounts.delivered_count)}
                {closure.at !== undefined && closure.at !== "" ? ` · ${formatTime(text(closure.at))}` : ""}
              </dd>
            </div>
            <div className={styles.metaRow}>
              <dt>AL 回执身份</dt>
              <dd>
                {optReceipt.plan_id !== "" ? `plan ${optReceipt.plan_id.slice(0, 12)}…` : "计划缺失"}
                {optReceipt.revision !== null ? ` · r${optReceipt.revision}` : ""}
                {optReceipt.batch_id !== "" ? ` · batch ${optReceipt.batch_id}` : ""}
              </dd>
            </div>
          </dl>
          {arrProgress.length === 0 ? (
            <p className={styles.muted}>回执未包含 AL 复采进度；页面不推算或借用 CT 计数。</p>
          ) : (
            <ul className={styles.historyList}>
              {arrProgress.map((progress, nIndex) => (
                <li key={`${progress.task_id}|${progress.scene_id}|${nIndex}`} className={styles.historyItem}>
                  <div className={styles.historyRow}>
                    <code className={styles.mono}>{progress.task_id || "（缺失）"} / {progress.scene_id || "（缺失）"}</code>
                    <span className={styles.muted}>复采目标 {progress.recollection_target ?? "未知"}</span>
                  </div>
                  <p className={styles.historyReason}>
                    AL 历史入账 {progress.historical_qualified_count ?? "未知"}
                    {progress.historical_remaining_target !== null ? ` · 历史缺口 ${progress.historical_remaining_target}` : ""}
                  </p>
                  <p className={styles.historyReason}>
                    当前有效 {progress.current_valid_count ?? "未知"} · 当前无效 {progress.current_invalid_count ?? "未知"} · 当前未知 {progress.current_unknown_count ?? "未知"}
                  </p>
                </li>
              ))}
            </ul>
          )}
          <p className={styles.footnote}>
            这里只显示服务端返回的计划账本；AL 历史入账不是 CT 任务合格数，也不改变已冻结的结项证据。
          </p>
        </div>
      )}

      <ErrorBlock failure={strError} />
      {strNote !== null && <p className={styles.note} role="status">{strNote}</p>}

      <form className={styles.formGrid} onSubmit={(e) => { e.preventDefault(); void submitFeedback(); }}>
        <div className={`${styles.field} ${styles.fieldWide}`}>
          <label htmlFor={`${idPrefix}-artifact`}>已发布反馈文件固定引用（JSON）</label>
          <textarea id={`${idPrefix}-artifact`} rows={4} spellCheck={false}
            value={strArtifactRaw}
            onChange={(e) => setStrArtifactRaw(e.target.value)}
            placeholder='{"package_id":"…","version":1,"manifest_digest":"…","path":"…","sha256":"…"}'
            aria-invalid={strArtifactError !== undefined || undefined}
            aria-describedby={`${idPrefix}-artifact-hint ${idPrefix}-artifact-err`}
            disabled={!bCanWrite || bBusy} />
          <div className={styles.fieldMeta} id={`${idPrefix}-artifact-hint`}>
            先按现有包流程发布下载的模板，再把发布结果的五项固定引用粘贴到这里。
          </div>
          <FieldError id={`${idPrefix}-artifact-err`} strError={strArtifactError} />
        </div>
        <div className={`${styles.field} ${styles.fieldWide}`}>
          <label htmlFor={`${idPrefix}-reason`}>反馈原因<span className={styles.req} aria-hidden="true"> *</span></label>
          <textarea id={`${idPrefix}-reason`} rows={2} value={strReason}
            onChange={(e) => setStrReason(e.target.value)}
            aria-invalid={jsFieldErrors.reason !== undefined || undefined}
            aria-describedby={`${idPrefix}-reason-err`}
            disabled={!bCanWrite || bBusy} />
          <FieldError id={`${idPrefix}-reason-err`} strError={jsFieldErrors.reason} />
        </div>
        <div className={`${styles.field} ${styles.fieldWide}`}>
          <div className={styles.formActions}>
            <button type="submit" className="primary" disabled={!bCanWrite || bBusy}>
              {bBusy ? "提交中…" : "提交计划反馈"}
            </button>
            <span className={styles.muted}>
              {bCanWrite ? "不会自动提交；点击后仍需确认。" : "只读用户可读取模板/回执，不能提交反馈。"}
            </span>
          </div>
        </div>
      </form>

      {elConfirm}
    </div>
  );
}

function BadgeTone({ children, tone }: { children: ReactNode; tone: "gray" | "blue" | "orange" | "green" | "red" }) {
  return <span className={`${styles.badge} ${styles[`badge_${tone}`]}`}>{children}</span>;
}

export default PlanFeedbackSection;
