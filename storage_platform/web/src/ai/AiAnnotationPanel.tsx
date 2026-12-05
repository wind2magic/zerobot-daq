/**
 * AI 标注面板：外发授权、生命周期、结果与来源的纯展示组件。
 *
 * 边界：
 * - 不联网、不持久化、不直接调用模型；只有调用方注入的 `onAuthorizeRun` 才会在
 *   一次显式确认后执行真实运行入口。
 * - 只有调用方报告权威 `ready` 且提供运行入口时才显示“开始”按钮；否则只解释未就绪。
 * - 结果只展示为“已加入可编辑草稿”，不做插入确认、不自动正式提交；时间轴上的编辑/
 *   删除/撤销仍由既有工作台原生处理。
 * - 生命周期按 idle/running/failed/stale/result 显示；失败/过期不假装有结果。
 * - 展示调用方投影后的 `AiDraftItem` 与来源，不解析原始 provider 响应。
 */

import { useId } from "react";
import {
  sameAiConsentScope,
  useGatedRunConsent,
  type AiConsentReadiness,
  type AiConsentScope,
} from "./aiRunConsent";
import type { AiDraftItem } from "./draftTimeline";

/** 调用方已确认的权威运行条件；scope id 与冻结 revision 必须能标识本次输入。 */
export interface AiAnnotationProfile extends AiConsentScope {}

/** 运行就绪状态；只有 ready 才允许出现运行入口。 */
export type AiAnnotationReadiness = AiConsentReadiness<AiAnnotationProfile>;

/** 运行生命周期；result 只表示草稿已更新，不表示已正式提交。 */
export type AiAnnotationLifecycle =
  | { kind: "idle" }
  | { kind: "running"; message?: string }
  | { kind: "failed"; message: string }
  | { kind: "stale"; reason: string }
  | { kind: "result"; items: readonly AiDraftItem[]; ignored_count: number };

export interface AiAnnotationPanelProps {
  lifecycle: AiAnnotationLifecycle;
  readiness: AiAnnotationReadiness;
  /**
   * 调用方的真实运行入口。只在 readiness=ready、lifecycle=idle 且用户完成一次
   * 外发确认后调用；收到的是确认时冻结的 scope，组件自身不发起请求。
   */
  onAuthorizeRun?: (scope: Readonly<AiAnnotationProfile>) => void;
}

const kMaxDraftRows = 5;
const kMaxProvenanceRows = 3;

function safeText(value: unknown, fallback: string, nMax = 240): string {
  if (typeof value !== "string") return fallback;
  const strClean = value
    .replace(/[\u0000-\u001f\u007f]+/g, " ")
    .replace(/\s+/g, " ")
    .trim();
  if (strClean === "") return fallback;
  return strClean.length > nMax ? `${strClean.slice(0, nMax - 1)}…` : strClean;
}

function formatUs(value: number): string {
  if (!Number.isSafeInteger(value) || value < 0) return "未知";
  return `${(value / 1_000_000).toFixed(3)} s`;
}

function formatRange(startUs: number, endUs: number): string {
  if (startUs === endUs) return formatUs(startUs);
  return `${formatUs(startUs)}–${formatUs(endUs)}`;
}

function shortId(value: string): string {
  return value.length > 12 ? `${value.slice(0, 12)}…` : value;
}

function count(value: number): number {
  return Number.isSafeInteger(value) && value >= 0 ? value : 0;
}

function statusChip(
  lifecycle: AiAnnotationLifecycle,
  readiness: AiAnnotationReadiness,
): { className: string; text: string } {
  switch (lifecycle.kind) {
    case "running":
      return { className: "state running", text: "运行中" };
    case "failed":
      return { className: "state failed", text: "失败" };
    case "stale":
      return { className: "state", text: "已过期" };
    case "result":
      return { className: "state", text: "已加入草稿" };
    default:
      return {
        className: "state queued",
        text: readiness.kind === "ready" ? "待授权" : readiness.kind === "checking" ? "检查中" : "未就绪",
      };
  }
}

/**
 * 渲染 AI 标注面板。
 *
 * Props 要点：
 * - `readiness`：调用方权威的 ready/not_ready/checking，组件不自行探测。
 * - `lifecycle`：idle/running/failed/stale/result；result 的 items 是已投影的草稿项。
 * - `onAuthorizeRun`：真实运行入口；缺失时不渲染运行按钮，避免假按钮。
 */
export function AiAnnotationPanel({
  lifecycle,
  readiness,
  onAuthorizeRun,
}: AiAnnotationPanelProps) {
  const strTitleId = useId();
  const strChip = statusChip(lifecycle, readiness);
  const bIdle = lifecycle.kind === "idle";
  const {
    elConfirm, bInFlight, consentError, requestConsent,
  } = useGatedRunConsent<AiAnnotationProfile>({
    readiness,
    onAuthorizeRun,
    bIdle,
    fnSameScope: sameAiConsentScope,
    strChangedMessage:
      "运行条件在确认期间已变化（scope/冻结 revision/端点/模型/范围/就绪状态或运行入口）；" +
      "请重新确认当前 scope。",
    fnBuildConfirm: (jsProfile) => ({
      strTitle: "向模型发送授权输入并开始 AI 标注？",
      strMessage: (
        <p>
          这是本次 AI 标注的首次外发授权。确认后只发送下面的授权输入；结果仅加入
          可编辑草稿，不会自动提交为正式标注。此次调用可能产生 provider 费用，
          金额由调用方配置决定，本面板不估算。
        </p>
      ),
      strConfirmLabel: "确认并开始",
      strCancelLabel: "取消",
      bDanger: false,
      arrDetails: [
        { strLabel: "Scope", strValue: safeText(jsProfile.consent_scope_id, "未提供") },
        { strLabel: "冻结 revision", strValue: safeText(jsProfile.frozen_revision, "未提供") },
        { strLabel: "端点", strValue: safeText(jsProfile.host, "未提供") },
        { strLabel: "模型", strValue: safeText(jsProfile.model, "未提供") },
        {
          strLabel: "授权输入",
          strValue: `模态 ${jsProfile.modalities.length > 0
            ? jsProfile.modalities.map((item) => safeText(item, "未知", 40)).join("、")
            : "未声明"}；范围 ${formatRange(jsProfile.range.start_us, jsProfile.range.end_us)}`,
        },
        {
          strLabel: "结果边界",
          strValue: "仅加入可编辑草稿；不自动提交正式标注",
        },
        {
          strLabel: "可能费用",
          strValue: "可能产生 provider 费用；由调用方账户承担，本面板不估算",
        },
      ],
    }),
  });
  const bCanAuthorize = bIdle && readiness.kind === "ready" &&
    onAuthorizeRun !== undefined && !bInFlight;

  const vResultItems = lifecycle.kind === "result" ? lifecycle.items.slice(0, kMaxDraftRows) : [];
  const vSources = lifecycle.kind === "result"
    ? Array.from(new Map(lifecycle.items.map((item) => [
        `${item.source.task_id}|${item.source.window_id}|${item.source.suggestion_id}`,
        item.source,
      ])).values())
    : [];

  return (
    <section className="card" aria-labelledby={strTitleId}>
      <div className="row">
        <h2 id={strTitleId} style={{ margin: 0 }}>AI 标注</h2>
        <span className={strChip.className}>{strChip.text}</span>
      </div>

      {readiness.kind === "checking" && (
        <p className="muted" role="status">正在确认 AI 运行条件…</p>
      )}
      {readiness.kind === "not_ready" && (
        <p className="banner" role="status">{safeText(readiness.reason, "当前条件尚未就绪。")}</p>
      )}
      {readiness.kind === "ready" && (
        <p className="muted small">
          端点 <code title={safeText(readiness.profile.host, "未提供", 128)}>
            {safeText(readiness.profile.host, "未提供", 128)}
          </code>
          {" · "}模型 <code title={safeText(readiness.profile.model, "未提供", 128)}>
            {safeText(readiness.profile.model, "未提供", 128)}
          </code>
          {" · "}模态 {readiness.profile.modalities.length > 0
            ? readiness.profile.modalities.join("、")
            : "未声明"}
          {" · "}范围 {formatRange(readiness.profile.range.start_us, readiness.profile.range.end_us)}
        </p>
      )}

      {lifecycle.kind === "idle" && (
        <div className="row" style={{ marginTop: 10 }}>
          {readiness.kind === "ready" && onAuthorizeRun !== undefined ? (
            <button
              className="primary"
              type="button"
              disabled={!bCanAuthorize}
              onClick={() => void requestConsent()}
            >
              {bInFlight ? "等待确认…" : "开始 AI 标注…"}
            </button>
          ) : readiness.kind === "ready" ? (
            <p className="muted small" role="status">
              运行入口由调用方接入后才会出现；本面板不会伪造请求。
            </p>
          ) : null}
        </div>
      )}
      {lifecycle.kind === "idle" && readiness.kind === "ready" && onAuthorizeRun !== undefined && (
        <p className="muted small">
          运行可能产生 provider 费用；金额由调用方配置决定，本面板不估算。
        </p>
      )}
      {consentError !== null && <p className="error" role="alert">{consentError}</p>}

      {lifecycle.kind === "running" && (
        <p className="muted" role="status" aria-live="polite">
          {safeText(lifecycle.message, "AI 正在处理…")}
        </p>
      )}

      {lifecycle.kind === "failed" && (
        <p className="error" role="alert">
          AI 标注失败：{safeText(lifecycle.message, "未知错误")}
        </p>
      )}

      {lifecycle.kind === "stale" && (
        <p className="banner" role="status">
          AI 结果已过期：{safeText(lifecycle.reason, "来源或版本已变化")}。
          不会加入当前草稿。
        </p>
      )}

      {lifecycle.kind === "result" && (
        <div style={{ marginTop: 10 }}>
          <p>
            <strong>已加入草稿 {count(lifecycle.items.length)} 条 · 忽略 {count(lifecycle.ignored_count)} 条</strong>
          </p>
          <p className="muted small">
            结果只加入可编辑草稿；可直接在时间轴编辑、删除或撤销。
            没有单独的插入确认，也不会自动提交正式标注。
          </p>

          {vSources.length > 0 && (
            <div style={{ marginTop: 8 }}>
              <p className="muted small" style={{ marginBottom: 4 }}>来源</p>
              <ul className="muted small" style={{ margin: 0, paddingLeft: 18 }}>
                {vSources.slice(0, kMaxProvenanceRows).map((source, nIndex) => {
                  const strTask = safeText(source.task_id, "未知", 128);
                  const strWindow = safeText(source.window_id, "未知", 128);
                  const strSuggestion = safeText(source.suggestion_id, "未知", 128);
                  return (
                    <li key={`${strTask}|${strWindow}|${strSuggestion}|${nIndex}`}>
                      task <code title={strTask}>{shortId(strTask)}</code>
                      {" · "}window <code title={strWindow}>{shortId(strWindow)}</code>
                      {" · "}suggestion <code title={strSuggestion}>{shortId(strSuggestion)}</code>
                    </li>
                  );
                })}
                {vSources.length > kMaxProvenanceRows && (
                  <li>等 {vSources.length - kMaxProvenanceRows} 个来源</li>
                )}
              </ul>
            </div>
          )}

          {lifecycle.items.length === 0 ? (
            <p className="muted small">没有新增草稿；被忽略的候选不会写入时间轴。</p>
          ) : (
            <ul className="small" style={{ margin: "8px 0 0", paddingLeft: 18 }}>
              {vResultItems.map((item) => {
                const strLabel = safeText(item.event.label_name ?? item.event.label_id, "未命名", 80);
                const strSuggestion = safeText(item.source.suggestion_id, "未知", 128);
                return (
                  <li key={item.event_id}>
                    <code title={item.event_id}>{shortId(item.event_id)}</code>
                    {" · "}
                    {strLabel}
                    {" · "}
                    {formatRange(item.event.start_us, item.event.end_us)}
                    {" · "}来源 <code title={strSuggestion}>{shortId(strSuggestion)}</code>
                  </li>
                );
              })}
              {lifecycle.items.length > kMaxDraftRows && (
                <li className="muted">另有 {lifecycle.items.length - kMaxDraftRows} 条草稿（请在时间轴查看）</li>
              )}
            </ul>
          )}
        </div>
      )}

      {elConfirm}
    </section>
  );
}
