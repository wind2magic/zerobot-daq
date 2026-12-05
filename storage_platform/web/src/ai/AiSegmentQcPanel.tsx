/**
 * AI 分段 QC 面板：按稳定 event_id 展示已投影的 `QC_SEGMENT_REVIEW v2` 结果。
 *
 * 边界：
 * - 只消费调用方投影后的 `SegmentQcRow`（已由 `buildSegmentQcView` 校验/对齐），
 *   不解析原始 provider JSON，不自行生成/猜测证据链接。
 * - 状态用中文展示：当前/已过期；支持/发现问题/证据不足/未检查/检查超时互不混同。
 * - 不推导 PASS、分数或 APPROVED，也不提供审核通过/拒绝动作；规则 QA 独立。
 * - 证据定位只通过注入的 `onSeekEvidence` 走既有暂停/定位路径；无回调时只显示
 *   证据 ID，不拼 URL。
 * - 结论/建议/错误文案都做控制字符清洗与长度上限，避免把 provider 原文直接铺开。
 * - 授权范围如实区分两种策略：三路同步整集（`qc_scope=episode_sync`，正好三路相机、
 *   整集、冻结多段、采样帧、一次请求、不做部分回退）与旧单相机 legacy 策略；
 *   两者都逐路写出相机名，legacy 明确标注“不是三路同步”。
 */

import { useId } from "react";
import type { ConfirmOptions } from "../components/ConfirmDialog";
import {
  sameAiConsentScope,
  useGatedRunConsent,
  type AiConsentScope,
} from "./aiRunConsent";
import { kSegmentQcConclusionText } from "./segmentQc";
import type {
  SegmentQcConclusion,
  SegmentQcEvidence,
  SegmentQcRow,
  SegmentQcState,
} from "./segmentQc";

/** 展示契约标识；调用方负责把 prompt 的 status/conclusion/evidence_ids 投影成 rows。 */
export const kSegmentQcPromptContract = "QC_SEGMENT_REVIEW v2";

/** 启动 AI QC 时冻结的 submission/round/digest 上下文 + 外发 scope。 */
export interface AiQcRunProfile extends AiConsentScope {
  submission_id: string;
  round: number;
  annotation_digest: string;
  qc_ref_sha256: string;
  /** 本次窗口实际完整包含/未检查的段数；用于明确不声称整集已检查。 */
  not_checked_count?: number;
  total_segments?: number;
  /** 本次选中的窗口身份；进入 pin/consent，换窗即需重新确认。 */
  window_id?: string;
  window_segment_count?: number;
  /** 生产 QC 的激活元数据（capability 原样提供）；进入 pin/consent 摘要。 */
  activation_policy_digest?: string;
  activation_generation?: string;
  /** 旧单相机策略（legacy）：本次外发只用到这一路画面。 */
  camera_key?: string;
  /**
   * 三路同步时序相机键（`qc_scope=episode_sync`）：必须正好三路且都来自后端批准的
   * `qc_camera_keys`；进入 pin/consent 摘要并逐路显式展示。
   */
  camera_keys?: readonly string[];
  /** 整集模式（qc_scope=episode / episode_sync）：一次发送整集，不提供窗口选择。 */
  episode_scope?: boolean;
  /** 本次冻结段落涉及的标签名（同步模式下明确“完整 episode 的多段标注”）。 */
  segment_labels?: readonly string[];
}

/** 一个可选择的 QC 窗口（确定性划分；每个都满足权威范围/条数上限，绝不裁剪）。 */
export interface AiQcWindowOption {
  window_id: string;
  start_us: number;
  end_us: number;
  segment_count: number;
  event_ids: readonly string[];
}

/**
 * QC 运行就绪状态；只有 ready 才允许出现启动入口。
 *
 * not_ready 可带服务端稳定原因码（`code`）与可执行的下一步（`hint`）：调用方从
 * capability 的既有字段里读出来传进来，本组件不探测、不联网、不拼任何管理入口链接。
 */
export type AiQcRunReadiness =
  | { kind: "checking" }
  | { kind: "not_ready"; reason: string; code?: string | null; hint?: string | null }
  | { kind: "ready"; profile: AiQcRunProfile };

/** 面板行：在纯视图行上增加可选建议；其他字段仍是 `SegmentQcRow`。 */
export interface AiSegmentQcPanelRow extends SegmentQcRow {
  recommendation?: string;
}

export interface AiSegmentQcPanelProps {
  rows: readonly AiSegmentQcPanelRow[];
  loading?: boolean;
  error?: string | null;
  /**
   * 证据定位入口。调用方应走既有暂停/seek 路径（先暂停再定位）；组件不拼 URL。
   */
  onSeekEvidence?: (seekUs: number) => void;
  /**
   * 可选的 QC 启动就绪状态。只有调用方报告 ready 且注入运行入口时才出现启动按钮；
   * 组件自身不探测、不联网、不持久化。
   */
  runReadiness?: AiQcRunReadiness;
  /**
   * 调用方的真实 QC 运行入口；收到确认时冻结的 submission/round/digest scope。
   */
  onAuthorizeRun?: (scope: Readonly<AiQcRunProfile>) => void;
  /** 可选择的窗口；为空时不渲染选择器（能力未开放/无法规划窗口）。 */
  runWindows?: readonly AiQcWindowOption[];
  selectedWindowId?: string | null;
  onSelectWindow?: (strWindowId: string) => void;
  /** 已运行覆盖说明；调用方不给就不渲染，避免暗示未达成的覆盖。 */
  coverageNote?: string | null;
  /** 运行/等待结果的状态文案；轮询有界，状态始终可见。 */
  statusNote?: string | null;
  /** 新一次尝试失败时的提示：保留的旧结论标为“上一轮”，不当作新结论。 */
  previousNotice?: string | null;
  /**
   * 是否在本面板内渲染启动入口。审核工作台把入口放在播放栏（同一个确认实例），
   * 这时传 false：本面板只保留结果与就绪/状态说明，不出现第二个启动按钮。
   */
  bShowRunEntry?: boolean;
}

const kMaxEvidenceLinks = 3;

function safePanelText(value: unknown, fallback: string, nMax = 240): string {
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

function stateText(state: SegmentQcState): string {
  return state === "STALE" ? "已过期" : "当前";
}

function stateClass(state: SegmentQcState): string {
  return state === "STALE" ? "state queued" : "state";
}

function conclusionText(conclusion: SegmentQcConclusion): string {
  return kSegmentQcConclusionText[conclusion];
}

/** 三路同步时序输入的相机路数：正好三路才允许声称同步。 */
export const kEpisodeSyncCameraCount = 3;

function stringList(value: readonly string[] | undefined): readonly string[] {
  return Array.isArray(value) ? value : [];
}

function sameStringList(
  a: readonly string[] | undefined,
  b: readonly string[] | undefined,
): boolean {
  const vA = stringList(a);
  const vB = stringList(b);
  return vA.length === vB.length && vA.every((value, nIndex) => value === vB[nIndex]);
}

/**
 * 是否为三路同步整集模式（`qc_scope=episode_sync`）。
 *
 * 只有“整集 + 正好三路互不相同且非空的相机键”才算同步输入；缺一路、多一路、
 * 重复或空键都不成立（hook 已拒绝，这里再防御一次），调用方据此如实展示为
 * 旧单相机策略，绝不把单路结果说成三路同步。
 */
export function isEpisodeSyncQcProfile(jsProfile: Readonly<AiQcRunProfile>): boolean {
  if (jsProfile.episode_scope !== true) return false;
  const vKeys = stringList(jsProfile.camera_keys);
  if (vKeys.length !== kEpisodeSyncCameraCount) return false;
  if (!vKeys.every((strKey) => typeof strKey === "string" && strKey.trim() !== "")) {
    return false;
  }
  return new Set(vKeys).size === vKeys.length;
}

/** 逐路清洗后的相机名（授权摘要与就绪说明共用）。 */
function syncCameraNames(jsProfile: Readonly<AiQcRunProfile>): string {
  return stringList(jsProfile.camera_keys)
    .map((strKey) => safePanelText(strKey, "未知相机", 80))
    .join("、");
}

/** 本次冻结的段数：窗口段数优先，其次整集总数。 */
function frozenSegmentCount(jsProfile: Readonly<AiQcRunProfile>): number | null {
  if (typeof jsProfile.window_segment_count === "number") {
    return jsProfile.window_segment_count;
  }
  if (typeof jsProfile.total_segments === "number") return jsProfile.total_segments;
  return null;
}

function sameQcRunScope(
  a: Readonly<AiQcRunProfile>,
  b: Readonly<AiQcRunProfile>,
): boolean {
  return sameAiConsentScope(a, b) &&
    a.submission_id === b.submission_id &&
    a.round === b.round &&
    a.annotation_digest === b.annotation_digest &&
    a.qc_ref_sha256 === b.qc_ref_sha256 &&
    (a.window_id ?? "") === (b.window_id ?? "") &&
    (a.activation_policy_digest ?? "") === (b.activation_policy_digest ?? "") &&
    (a.activation_generation ?? "") === (b.activation_generation ?? "") &&
    (a.camera_key ?? "") === (b.camera_key ?? "") &&
    // 三路相机与冻结标签属于外发内容：任一变化都必须重新确认。
    sameStringList(a.camera_keys, b.camera_keys) &&
    sameStringList(a.segment_labels, b.segment_labels) &&
    (a.episode_scope === true) === (b.episode_scope === true);
}

/** 冻结 scope 的同一性比较；调用方（面板或播放栏入口）复用同一个判断。 */
export const sameAiQcRunScope = sameQcRunScope;

/**
 * 一次外发授权确认的文案与明细（单一来源）。
 *
 * 面板内的启动按钮与播放栏的「AI 质检」入口共用这一份，保证两处授权内容完全一致。
 */
export function buildAiQcRunConfirm(jsProfile: Readonly<AiQcRunProfile>): ConfirmOptions {
  const bSync = isEpisodeSyncQcProfile(jsProfile);
  const vCameraKeys = stringList(jsProfile.camera_keys);
  const strRange = formatRange(jsProfile.range.start_us, jsProfile.range.end_us);
  const vLabels = stringList(jsProfile.segment_labels)
    .map((strLabel) => safePanelText(strLabel, "未知标签", 80));
  return {
    strTitle: "向模型发送授权输入并启动 AI 分段检查？",
    strMessage: (
      <>
        <p>
          这是本次 AI 分段检查的首次外发授权。确认后只发送当前冻结 submission/round
          对应的授权输入；结果仅作为分段检查证据，不改变机器三态或人工审核决定，
          不自动采纳。此次调用可能产生 provider 费用，金额由调用方配置决定，
          本面板不估算。
        </p>
        {bSync && (
          <p>
            本次为三路同步时序输入：三路画面在同一条预览时间轴上按同一时间戳对齐，
            不是各相机物理曝光的实测同步。
          </p>
        )}
      </>
    ),
    strConfirmLabel: "确认并启动",
    strCancelLabel: "取消",
    bDanger: false,
    arrDetails: [
      { strLabel: "Scope", strValue: safePanelText(jsProfile.consent_scope_id, "未提供") },
      { strLabel: "冻结 revision", strValue: safePanelText(jsProfile.frozen_revision, "未提供") },
      { strLabel: "submission", strValue: safePanelText(jsProfile.submission_id, "未提供") },
      { strLabel: "round", strValue: String(jsProfile.round) },
      {
        strLabel: "annotation digest",
        strValue: shortId(safePanelText(jsProfile.annotation_digest, "未提供", 128)),
      },
      {
        strLabel: "qc_ref",
        strValue: shortId(safePanelText(jsProfile.qc_ref_sha256, "未提供", 128)),
      },
      { strLabel: "端点", strValue: safePanelText(jsProfile.host, "未提供") },
      { strLabel: "模型", strValue: safePanelText(jsProfile.model, "未提供") },
      {
        strLabel: "授权输入",
        strValue: `模态 ${jsProfile.modalities.length > 0
          ? jsProfile.modalities.map((item) => safePanelText(item, "未知", 40)).join("、")
          : "未声明"}；范围 ${strRange}`,
      },
      {
        strLabel: "本次窗口",
        strValue: bSync
          ? "不划分窗口"
          : `${safePanelText(jsProfile.window_id, "未提供", 80)}；完整包含 ` +
            `${String(jsProfile.window_segment_count ?? jsProfile.modalities.length)} 段` +
            (typeof jsProfile.not_checked_count === "number"
              ? `；本窗口未包含 ${jsProfile.not_checked_count} 段` : ""),
      },
      ...(jsProfile.episode_scope === true ? [{
        strLabel: "整集范围",
        strValue: `${strRange}；` +
          `共 ${String(jsProfile.window_segment_count ?? jsProfile.total_segments ?? 0)} 段；` +
          "一次模型调用",
      }] : []),
      // 相机必须显式出现在授权摘要里：审核员要看到这次外发用的是哪一路画面。
      bSync ? {
        strLabel: "相机",
        strValue: `三路同步：${syncCameraNames(jsProfile)}`,
      } : {
        strLabel: "相机",
        strValue: safePanelText(jsProfile.camera_key, "未提供", 80),
      },
      // 同步模式：段数/范围/一次调用已在「整集范围」里，这里只补标签、采样帧与回退边界。
      ...(bSync ? [
        {
          strLabel: "冻结标签",
          strValue: vLabels.length > 0 ? vLabels.join("、") : "未声明",
        },
        {
          strLabel: "发送内容",
          strValue: "三路同步采样帧，不是原始视频",
        },
        {
          strLabel: "回退边界",
          strValue: "任一路或任一段无法完整覆盖即整体拒绝，不做部分回退",
        },
      ] : [
        {
          strLabel: "QC 策略",
          strValue: "旧单相机策略：只发送 " +
            `${safePanelText(jsProfile.camera_key, "未提供", 80)} 一路画面；不是三路同步输入`,
        },
      ]),
      ...(vCameraKeys.length > 0 && !bSync ? [{
        strLabel: "同步相机声明",
        strValue: `声明 ${String(vCameraKeys.length)} 路（${vCameraKeys
          .map((strKey) => safePanelText(strKey, "未知相机", 80))
          .join("、")}），不是三路互不相同的有效相机键；` +
          "不做部分回退，不会以部分相机冒充三路同步",
      }] : []),
      ...(typeof jsProfile.activation_generation === "string" ||
          typeof jsProfile.activation_policy_digest === "string" ? [{
        strLabel: "激活绑定",
        strValue: `代数 ${safePanelText(jsProfile.activation_generation, "未提供", 80)}` +
          `；策略 ${shortId(safePanelText(jsProfile.activation_policy_digest, "未提供", 128))}`,
      }] : []),
      {
        strLabel: "结果边界",
        strValue: "仅作为分段检查证据；不改变机器三态或人工审核决定，不自动采纳",
      },
      {
        strLabel: "可能费用",
        strValue: "可能产生 provider 费用；由调用方账户承担，本面板不估算",
      },
    ],
  };
}

/**
 * 把 `buildSegmentQcView` 的行与调用方建议合并成面板行。
 *
 * QC_SEGMENT_REVIEW v2 的 status/conclusion/evidence_ids 由调用方投影到
 * `SegmentQcRow`：status 投影为 state/conclusion，evidence_ids 投影为带真实
 * locator 的 evidence；本函数只补建议，不解析原始 provider 输出。
 * 建议按 event_id 提供；为空/缺失时不展示。
 */
export function toAiSegmentQcPanelRows(
  rows: readonly SegmentQcRow[],
  recommendations: Readonly<Record<string, string>> = {},
): AiSegmentQcPanelRow[] {
  return rows.map((row) => {
    const strRecommendation = recommendations[row.event_id];
    return strRecommendation === undefined
      ? { ...row }
      : { ...row, recommendation: strRecommendation };
  });
}

/** 一条证据：稳定 ID + 真实定位入口（无回调时只显示 ID，不拼 URL）。 */
function evidenceItem(
  evidence: SegmentQcEvidence,
  nIndex: number,
  onSeekEvidence: ((seekUs: number) => void) | undefined,
) {
  const strEvidenceId = safePanelText(evidence.evidence_id, "证据", 128);
  return (
    <li key={`${strEvidenceId}-${nIndex}`}>
      <code title={strEvidenceId}>{shortId(strEvidenceId)}</code>
      {" · "}
      {onSeekEvidence === undefined ? (
        <span className="muted small">未接入定位</span>
      ) : (
        <button
          type="button"
          className="link"
          aria-label={`定位证据 ${shortId(strEvidenceId)}`}
          onClick={() => onSeekEvidence(evidence.locator.time_us)}
        >
          定位
        </button>
      )}
    </li>
  );
}

function evidenceCell(
  row: AiSegmentQcPanelRow,
  onSeekEvidence: ((seekUs: number) => void) | undefined,
) {
  if (row.evidence.length === 0) {
    return <span className="muted small">无证据引用</span>;
  }
  const vShown = row.evidence.slice(0, kMaxEvidenceLinks);
  const vRest = row.evidence.slice(kMaxEvidenceLinks);
  return (
    <div>
      <ul className="small" style={{ margin: 0, paddingLeft: 18 }}>
        {vShown.map((evidence: SegmentQcEvidence, nIndex) =>
          evidenceItem(evidence, nIndex, onSeekEvidence))}
        {vRest.length > 0 && (
          <li>
            {/* 其余证据默认折叠：原生 details，展开后仍是真实定位按钮。 */}
            <details>
              <summary>其余 {vRest.length} 条证据</summary>
              <ul className="small" style={{ margin: "4px 0 0", paddingLeft: 18 }}>
                {vRest.map((evidence: SegmentQcEvidence, nIndex) =>
                  evidenceItem(evidence, nIndex + kMaxEvidenceLinks, onSeekEvidence))}
              </ul>
            </details>
          </li>
        )}
      </ul>
    </div>
  );
}

/**
 * 渲染 AI 分段 QC 面板。
 *
 * Props 要点：
 * - `rows`：调用方已校验/对齐的投影行；不是原始 provider 输出。
 * - `loading` / `error`：读取状态与安全错误文案。
 * - `onSeekEvidence`：可选的既有暂停/定位入口；无回调时不渲染定位按钮。
 */
export function AiSegmentQcPanel({
  rows,
  loading = false,
  error = null,
  onSeekEvidence,
  runReadiness,
  onAuthorizeRun,
  runWindows,
  selectedWindowId = null,
  onSelectWindow,
  coverageNote = null,
  statusNote = null,
  previousNotice = null,
  bShowRunEntry = true,
}: AiSegmentQcPanelProps) {
  const strTitleId = useId();
  const strError = error === null ? null : safePanelText(error, "读取 AI 分段检查失败");
  const bEmpty = !loading && strError === null && rows.length === 0;
  const jsQcReadiness: AiQcRunReadiness = runReadiness ?? {
    kind: "not_ready",
    reason: "调用方未提供 QC 运行入口",
  };
  const {
    elConfirm, bInFlight, consentError, requestConsent,
  } = useGatedRunConsent<AiQcRunProfile>({
    readiness: jsQcReadiness,
    onAuthorizeRun,
    bIdle: !loading,
    fnSameScope: sameQcRunScope,
    strChangedMessage:
      "QC 运行条件在确认期间已变化（submission/round/digest/scope/冻结 revision/" +
      "端点/模型/范围/相机/冻结段落或运行入口）；请重新确认当前冻结上下文。",
    fnBuildConfirm: buildAiQcRunConfirm,
  });
  const bCanStart = runReadiness?.kind === "ready" &&
    onAuthorizeRun !== undefined && !loading && !bInFlight;
  const vWindowOptions = runWindows ?? [];
  // not_ready 的可执行信息：原因码只展示服务端给的稳定码，下一步是调用方给的一句话。
  const strBlockerCode = runReadiness?.kind === "not_ready"
    ? safePanelText(runReadiness.code ?? null, "", 80) || null
    : null;
  const strBlockerHint = runReadiness?.kind === "not_ready"
    ? safePanelText(runReadiness.hint ?? null, "", 240) || null
    : null;
  // 就绪摘要的三路同步/legacy 判定：与确认框用同一个判断，避免两处说法不一致。
  const jsReadyProfile = runReadiness?.kind === "ready" ? runReadiness.profile : null;
  const bSyncReady = jsReadyProfile !== null && isEpisodeSyncQcProfile(jsReadyProfile);
  const vReadyCameraKeys = jsReadyProfile === null
    ? [] : stringList(jsReadyProfile.camera_keys);
  const nReadyFrozen = jsReadyProfile === null ? null : frozenSegmentCount(jsReadyProfile);
  const vReadyLabels = jsReadyProfile === null
    ? [] : stringList(jsReadyProfile.segment_labels)
      .map((strLabel) => safePanelText(strLabel, "未知标签", 80));

  return (
    <section className="card" aria-labelledby={strTitleId}>
      <div className="row">
        <h2 id={strTitleId} style={{ margin: 0 }}>AI 分段检查</h2>
        <span className="muted small">{kSegmentQcPromptContract}</span>
      </div>
      <p className="muted small">
        按稳定 event_id 逐段展示 AI 检查。支持不等于审核通过，本面板不改变机器三态
        或人工审核决定；规则 QA 结果独立，不在此合并。
      </p>

      {runReadiness !== undefined && (
        <div style={{ marginTop: 8 }}>
          {vWindowOptions.length > 0 && onSelectWindow !== undefined && (
            <div className="row">
              <label className="small">
                检查窗口
                <select
                  value={selectedWindowId ?? vWindowOptions[0].window_id}
                  disabled={loading || bInFlight}
                  onChange={(evt) => onSelectWindow(evt.target.value)}
                >
                  {vWindowOptions.map((jsWindow) => (
                    <option key={jsWindow.window_id} value={jsWindow.window_id}>
                      {`${formatRange(jsWindow.start_us, jsWindow.end_us)} · ` +
                        `${jsWindow.segment_count} 段`}
                    </option>
                  ))}
                </select>
              </label>
              <span className="muted small">
                每个窗口单独确认外发；只运行所选窗口，不会一次授权整集。
              </span>
            </div>
          )}
          {bShowRunEntry && (
            <div className="row">
              {runReadiness.kind === "ready" && onAuthorizeRun !== undefined ? (
                <button
                  className="primary"
                  type="button"
                  disabled={!bCanStart}
                  onClick={() => void requestConsent()}
                >
                  {bInFlight ? "等待确认…" : "启动 AI 分段检查…"}
                </button>
              ) : runReadiness.kind === "ready" ? (
                <p className="muted small" role="status">
                  运行入口由调用方接入后才会出现；本面板不会伪造请求。
                </p>
              ) : null}
            </div>
          )}
          {runReadiness.kind === "checking" && (
            <p className="muted" role="status">正在确认 QC 运行条件…</p>
          )}
          {runReadiness.kind === "not_ready" && (
            <>
              <p className="banner" role="status">
                {safePanelText(runReadiness.reason, "QC 运行条件尚未就绪。")}
              </p>
              {strBlockerCode !== null && (
                <p className="muted small">
                  服务端原因码：<code className="mono">{strBlockerCode}</code>
                </p>
              )}
              {strBlockerHint !== null && (
                <p className="muted small">下一步：{strBlockerHint}</p>
              )}
            </>
          )}
          {runReadiness.kind === "ready" && (
            <>
              <p className="muted small">
                冻结 submission {safePanelText(runReadiness.profile.submission_id, "未提供", 128)}
                {" · "}round {String(runReadiness.profile.round)}
                {" · "}端点 {safePanelText(runReadiness.profile.host, "未提供", 128)}
                {" · "}模型 {safePanelText(runReadiness.profile.model, "未提供", 128)}
                {" · "}模态 {runReadiness.profile.modalities.length > 0
                  ? runReadiness.profile.modalities.join("、")
                  : "未声明"}
                {" · "}范围 {formatRange(
                  runReadiness.profile.range.start_us,
                  runReadiness.profile.range.end_us,
                )}
                {" · "}相机 {bSyncReady
                  ? `三路同步 ${syncCameraNames(runReadiness.profile)}`
                  : safePanelText(runReadiness.profile.camera_key, "未提供", 80)}
                {" · "}运行可能产生 provider 费用。
              </p>
              {bSyncReady && (
                <p className="muted small" role="status">
                  整集冻结 {nReadyFrozen === null ? "未提供" : String(nReadyFrozen)} 段
                  {vReadyLabels.length > 0 ? `（标签 ${vReadyLabels.join("、")}）` : ""}
                  {" · "}发送三路同步采样帧，不是原始视频
                  {" · "}一次请求；任一路或任一段无法完整覆盖即整体拒绝，不做部分回退
                  {" · "}三路在同一条预览时间轴上按同一时间戳对齐，不是各相机物理曝光的实测同步。
                </p>
              )}
              {!bSyncReady && (
                <p className="muted small" role="status">
                  旧单相机策略：本次只发送{" "}
                  {safePanelText(runReadiness.profile.camera_key, "未提供", 80)} 一路画面
                  {runReadiness.profile.episode_scope === true ? "、整集一次调用" : ""}
                  ；不是三路同步输入。
                </p>
              )}
              {vReadyCameraKeys.length > 0 && !bSyncReady && (
                <p className="banner" role="status">
                  声明的同步相机不是三路互不相同的有效相机键（当前{" "}
                  {vReadyCameraKeys.length} 路）：不做部分回退，不会以部分相机冒充三路同步。
                </p>
              )}
              {bSyncReady && typeof runReadiness.profile.not_checked_count === "number" &&
                runReadiness.profile.not_checked_count > 0 && (
                <p className="banner" role="status">
                  本次无法完整覆盖整集：仍有 {runReadiness.profile.not_checked_count}
                  {typeof runReadiness.profile.total_segments === "number"
                    ? ` / ${runReadiness.profile.total_segments}` : ""}{" "}
                  段未纳入。不做部分回退，不会声称整集已全部检查。
                </p>
              )}
              {!bSyncReady && typeof runReadiness.profile.not_checked_count === "number" && (
                <p className="banner" role="status">
                  本次仅完整发送上述范围；未检查{" "}
                  {runReadiness.profile.not_checked_count}
                  {typeof runReadiness.profile.total_segments === "number"
                    ? ` / ${runReadiness.profile.total_segments}` : ""}{" "}
                  段。不会声称整集已全部检查。
                </p>
              )}
            </>
          )}
        </div>
      )}
      {previousNotice !== null && (
        <p className="banner" role="status">
          {safePanelText(previousNotice, "本次运行未产生结论。", 240)}
        </p>
      )}
      {coverageNote !== null && (
        <p className="muted small" role="status">{safePanelText(coverageNote, "", 240)}</p>
      )}
      {statusNote !== null && (
        <p className="muted small" role="status" aria-live="polite">
          {safePanelText(statusNote, "正在运行 AI 分段质检…", 240)}
        </p>
      )}
      {consentError !== null && <p className="error" role="alert">{consentError}</p>}

      {loading && (
        <p className="muted" role="status" aria-live="polite">正在读取 AI 分段检查…</p>
      )}
      {strError !== null && <p className="error" role="alert">{strError}</p>}
      {bEmpty && <p className="muted">尚未检查任何固定分段。</p>}

      {rows.length > 0 && (
        <table className="list">
          <caption className="visually-hidden">
            AI 分段检查：按稳定 event_id 展示当前/过期状态、结论、建议与证据
          </caption>
          <thead>
            <tr>
              <th>状态</th>
              <th>段落</th>
              <th>结论 / 建议</th>
              <th>证据</th>
            </tr>
          </thead>
          <tbody>
            {rows.map((row) => {
              const strConclusion = conclusionText(row.conclusion);
              const strMessage = safePanelText(row.message, row.conclusion_text || "（无说明）");
              const strRecommendation = safePanelText(row.recommendation, "");
              const strLabel = safePanelText(row.event.label_name ?? row.event.label_id, "未命名", 80);
              return (
                <tr key={row.event_id}>
                  <td data-label="状态">
                    <div className="row" style={{ gap: 4 }}>
                      <span className={stateClass(row.state)}>{stateText(row.state)}</span>
                      <span className="state">{strConclusion}</span>
                    </div>
                  </td>
                  <td data-label="段落">
                    <code className="mono small" title={row.event_id}>{shortId(row.event_id)}</code>
                    <div className="muted small">
                      {strLabel}
                      {" · "}
                      {formatRange(row.event.start_us, row.event.end_us)}
                    </div>
                  </td>
                  <td data-label="结论 / 建议">
                    <span>{strMessage}</span>
                    {strRecommendation !== "" && (
                      <p className="muted small" style={{ margin: "4px 0 0" }}>
                        建议：{strRecommendation}
                      </p>
                    )}
                  </td>
                  <td data-label="证据">{evidenceCell(row, onSeekEvidence)}</td>
                </tr>
              );
            })}
          </tbody>
        </table>
      )}
      {bShowRunEntry && elConfirm}
    </section>
  );
}
