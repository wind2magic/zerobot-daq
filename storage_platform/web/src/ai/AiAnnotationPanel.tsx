/**
 * AI 标注控制：底部工具栏里的一个按钮 + 一行紧凑状态，外发授权仍走阻断式确认对话框。
 *
 * 边界（与旧面板一致，只改呈现位置与体量）：
 * - 不联网、不持久化、不直接调用模型；只有调用方注入的 `onAuthorizeRun` 才会在
 *   一次显式确认后执行真实运行入口。
 * - 只有调用方报告权威 `ready` 且提供运行入口时按钮才可点；否则按钮保持禁用并用
 *   状态行解释原因，不伪造可运行。
 * - 外发确认不可弱化：必须先弹出对话框，列出 scope id / 冻结 revision / 端点 / 模型 /
 *   模态与范围 / 结果边界 / 可能费用，确认与取消动作不变；不使用 tooltip 或 hover 代替。
 * - 结果只以「已加入草稿 N 条 · 忽略 M 条」呈现；来源清单与逐条草稿行不再占位，
 *   盒子本身在时间轴上可编辑、删除、撤销。
 * - 状态行是 `role="status"` 活区，只给够操作者行动的一句话；长文本视觉截断，
 *   读屏与 title 仍能读到全文。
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

/** 运行就绪状态；只有 ready 才允许出现可点的运行入口。 */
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

type AiStatusTone = "info" | "warn" | "error" | "ok";

interface AiStatus {
  strText: string;
  strTone: AiStatusTone;
}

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

function count(value: number): number {
  return Number.isSafeInteger(value) && value >= 0 ? value : 0;
}

/**
 * 折叠成一句就够行动的状态；没有可报告的运行时返回 null（状态行留空但保留活区）。
 *
 * 优先级：生命周期（运行/失败/过期/结果）优先于就绪解释——只要有过一次运行，
 * 运行条件的后续变化由 hook 自身判 stale，不需要再用「未就绪」覆盖结果。
 */
function resolveStatus(
  lifecycle: AiAnnotationLifecycle,
  readiness: AiAnnotationReadiness,
  bHasEntry: boolean,
): AiStatus | null {
  switch (lifecycle.kind) {
    case "running":
      return { strText: safeText(lifecycle.message, "AI 正在处理…"), strTone: "info" };
    case "failed":
      return {
        strText: `AI 标注失败：${safeText(lifecycle.message, "未知错误")}`,
        strTone: "error",
      };
    case "stale":
      return {
        strText: `AI 结果已过期：${safeText(lifecycle.reason, "来源或版本已变化")}`,
        strTone: "warn",
      };
    case "result":
      return {
        strText: `已加入草稿 ${count(lifecycle.items.length)} 条 · 忽略 ${count(lifecycle.ignored_count)} 条`,
        strTone: "ok",
      };
    default:
      if (readiness.kind === "checking") {
        return { strText: "正在确认 AI 运行条件…", strTone: "info" };
      }
      if (readiness.kind === "not_ready") {
        return { strText: safeText(readiness.reason, "当前条件尚未就绪。"), strTone: "warn" };
      }
      if (!bHasEntry) {
        return { strText: "AI 运行入口由调用方接入后才会出现。", strTone: "warn" };
      }
      return null;
  }
}

/**
 * 渲染 AI 标注控制：工具栏按钮 + 工具栏下方的一行紧凑状态 + 外发确认对话框。
 *
 * 按钮与状态放在同一个 `position: relative` 的小盒子里：盒子只按按钮宽度参与
 * `.wb-tools` 的 flex 换行，状态行绝对定位在盒子下方预留的一行里，因此
 * - 状态文字再长也不会把工具栏撑成第二行；
 * - 预留行只在有内容时出现，且位于时间轴下方，时间轴位置不变。
 *
 * Props 要点：
 * - `readiness`：调用方权威的 ready/not_ready/checking，组件不自行探测。
 * - `lifecycle`：idle/running/failed/stale/result；result 的 items 只用于计数。
 * - `onAuthorizeRun`：真实运行入口；缺失时按钮保持禁用并在状态行说明，不伪造请求。
 */
export function AiAnnotationPanel({
  lifecycle,
  readiness,
  onAuthorizeRun,
}: AiAnnotationPanelProps) {
  const strStatusId = useId();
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
  const bBusy = bInFlight || lifecycle.kind === "running";
  const jsStatus = resolveStatus(lifecycle, readiness, onAuthorizeRun !== undefined);
  const nLines = (jsStatus === null ? 0 : 1) + (consentError === null ? 0 : 1);

  return (
    <div className={nLines === 0 ? "wb-ai" : `wb-ai has-status lines-${nLines}`}>
      <button
        className="wb-ai-run"
        type="button"
        aria-label="AI 标注"
        aria-busy={bBusy}
        aria-describedby={strStatusId}
        disabled={!bCanAuthorize}
        onClick={() => void requestConsent()}
      >
        {/* 可见文字在窄屏换成短形式以少占一行；可访问名始终由 aria-label 提供，
            读屏与键盘用户看到的仍是「AI 标注」，命中区尺寸不变。 */}
        <span className="wb-ai-run-full" aria-hidden="true">AI 标注</span>
        <span className="wb-ai-run-short" aria-hidden="true">AI</span>
      </button>
      {/* 状态带绝对定位在按钮下方，不参与 .wb-tools 的 flex 换行；外层按行数预留高度。
          活区常驻：内容变化时才播报，空行不占位。 */}
      <div className="wb-ai-statuses">
        <span
          className={jsStatus === null ? "wb-ai-status" : `wb-ai-status tone-${jsStatus.strTone}`}
          id={strStatusId}
          role="status"
          aria-live="polite"
          title={jsStatus?.strText}
        >
          {jsStatus?.strText ?? ""}
        </span>
        {consentError !== null && (
          <span className="wb-ai-status tone-error" role="alert">{consentError}</span>
        )}
      </div>
      {elConfirm}
    </div>
  );
}
