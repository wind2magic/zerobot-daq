/**
 * 复采建议预览面板（懒加载分包）。
 *
 * 只调用已实现的只读计算入口 `POST /v1/active-learning/recollection-preview`，
 * 不创建计划、不占用采集额度；承接为计划草稿时把本次四字段请求原样放进
 * `proposal_ref.preview`，由页面提供的 `onCreatePlan` 走既有写通道提交。
 *
 * 边界：
 * - 每处内容都标出「生产方声明」或「平台核验」：训练回传的消费与逐案例评估是生产方声明，
 *   平台只核对固定文件字节、身份、关联与覆盖；摘要、缺口、计数、决策、库存范围与在途承诺
 *   是平台核验结果。平台无法判断生产方数据是否为模拟数据，页面不替它断言。
 * - 承接入口按建议类别分别门控：`recollect_demo` 需要 cv=41（`bProposalEnabled`），
 *   `annotate_existing` 需要 cv=43（`bAnnotationProposalEnabled`）；缺字段按未开启。
 *   门控只影响承接入口：预览、决策、原因码、计数与库存候选照常显示，不因能力缺失隐藏诊断。
 * - 承接正文不自带类别字段：服务端按重跑预览的 `decision` 复核，客户端只给出额度与目标
 *   （新采：目标为正、额度 0；待标注：额度为正、目标 0）。人工草稿的标注额度不经过这里。
 * - 缺字段一律显示「未知」，不拿 0 或目标值顶替。
 * - `api` 变化即视为换项目/换人：清空全部面板状态，丢弃在途响应。
 */

import { useEffect, useId, useRef, useState, type ReactNode } from "react";
import type { ApiClient } from "../api/client";
import { useConfirmAction } from "../components/ConfirmDialog";
import { CopyableId } from "../components/CopyableId";
import styles from "../pages/activeLearning.module.css";
import {
  bpsText,
  countOrNull,
  countText,
  decisionInfo,
  declaredItemText,
  describePreviewFailure,
  formatTime,
  inventoryStatusText,
  isOpaqueId,
  kEvidenceKind,
  kFrame,
  kHashPattern,
  kPreviewMetric,
  kRole,
  num,
  obj,
  parseArtifact,
  parseRefKey,
  previewCountsUnavailable,
  reasonText,
  shortId,
  text,
  type PanelError,
  type PreviewGroup,
  type PreviewRequest,
  type PreviewResult,
  type Tone,
} from "./recollectionPreview";

/** 面板只依赖列表项里展示所需的最少字段。 */
export interface PreviewFeedbackOption {
  feedback_id: string;
  revision: number;
  source_kind: string;
  dataset_role: string;
  plannable: boolean;
}

export interface PreviewInventoryOption {
  inventory_id: string;
  observed_at: string;
}

export interface RecollectionPreviewPanelProps {
  /** 已绑定当前项目与用户的客户端。 */
  api: ApiClient;
  arrFeedback: PreviewFeedbackOption[];
  arrInventory: PreviewInventoryOption[];
  /** 是否具备数据管理写权限与训练交付权限；为 false 时只显示说明，不出现输入与提交。 */
  bCanPreview: boolean;
  /** 集群是否报告固定提案承接能力（cv=41，承接 recollect_demo）。 */
  bProposalEnabled: boolean;
  /** 集群是否报告固定待标注提案承接能力（cv=43，承接 annotate_existing）；缺字段按未开启。 */
  bAnnotationProposalEnabled: boolean;
  /** 页面侧是否有在途写请求；为 true 时禁用本面板的提交。 */
  bPlanBusy: boolean;
  /** 提交承接请求；由页面走既有写通道（幂等键、单一在途、写权限门槛）。 */
  onCreatePlan: (jsBody: Record<string, unknown>) => Promise<{ revision?: number } | null>;
}

// ---- 小组件（与页面同名组件保持同样的形状与文案） ----

function Badge({ children, tone }: { children: ReactNode; tone: Tone }) {
  return <span className={`${styles.badge} ${styles[`badge_${tone}`]}`}>{children}</span>;
}

function ErrorBlock({ strError }: { strError: PanelError | null }) {
  if (strError === null) return null;
  return (
    <div className={styles.errorBox} role="alert">
      <p className={styles.errorText}>{strError.message}</p>
      {strError.hint !== "" && <p className={styles.errorHint}>{strError.hint}</p>}
      {strError.items.length > 0 && (
        <ul className={styles.errorList}>
          {strError.items.map((strItem, i) => <li key={`${i}-${strItem}`}>{strItem}</li>)}
        </ul>
      )}
    </div>
  );
}

function Note({ children }: { children: ReactNode }) {
  return <p className={styles.note} role="status">{children}</p>;
}

/** 固定引用输入：粘贴 JSON，提交时校验五项，这里只展示解析状态。 */
function ArtifactInput({ id, label, value, onChange }: {
  id: string; label: string; value: string; onChange: (v: string) => void;
}) {
  const parsed = value.trim() === "" ? null : parseArtifact(value);
  return (
    <div className={styles.field}>
      <label htmlFor={id}>{label}</label>
      <textarea id={id} value={value} onChange={(e) => onChange(e.target.value)} rows={4}
        aria-invalid={parsed?.error !== undefined || undefined}
        aria-describedby={`${id}-status`}
        placeholder='{"package_id":"…","version":1,"manifest_digest":"…","path":"…","sha256":"…"}' />
      <div className={styles.fieldMeta} id={`${id}-status`}>
        {value.trim() === "" ? (
          <span>从包详情复制固定引用；只接受这五个字段。</span>
        ) : parsed?.value !== undefined ? (
          <span className={styles.okText}>引用格式有效：{parsed.value.path}</span>
        ) : (
          <span className={styles.overLimit}>{parsed?.error}</span>
        )}
      </div>
    </div>
  );
}

/** 来源与核验口径说明：页面任何数字都要能读出是生产方声明还是平台核验。 */
function ProvenanceLegend() {
  return (
    <dl className={styles.legendRow} aria-label="证据来源与核验口径">
      <div>
        <dt><Badge tone="orange">生产方声明</Badge></dt>
        <dd>
          训练平台回传的逐案例评估与训练消费内容。平台只核对固定文件字节、身份、关联与覆盖，
          不核验内容真伪，也无法判断是否为模拟数据。
        </dd>
      </div>
      <div>
        <dt><Badge tone="green">平台核验</Badge></dt>
        <dd>
          平台按固定版本字节与当前状态计算：摘要、证据缺口、各项计数、决策、库存范围与在途复采承诺。
        </dd>
      </div>
    </dl>
  );
}

/** 固定依据与摘要：请求固定文件、平台回显的依据与三份摘要。 */
function PreviewBasisView({ preview, request }: { preview: PreviewResult; request: PreviewRequest | null }) {
  const jsBasis = obj(preview.basis);
  const strInventoryDigest = text(jsBasis.inventory_digest);
  const strFeedbackDigest = text(jsBasis.feedback_digest);
  const arrRefs = Array.isArray(preview.evidence_refs) ? preview.evidence_refs : [];
  return (
    <div className={styles.basisBlock}>
      <h3 className={styles.subHead}>固定依据与摘要</h3>
      <dl className={styles.bindRow}>
        <div>
          <dt>报告</dt>
          <dd className={styles.mono}>
            {request === null ? "未知" : `${shortId(request.feedback_ref.feedback_id)} v${request.feedback_ref.revision}`}
          </dd>
        </div>
        <div>
          <dt>库存</dt>
          <dd className={styles.mono}>{request === null ? "未知" : shortId(request.inventory_id)}</dd>
        </div>
        <div>
          <dt>训练输入文件</dt>
          <dd className={styles.mono}>{request === null ? "未知" : request.input_artifact.path}</dd>
        </div>
        <div>
          <dt>策略文件</dt>
          <dd className={styles.mono}>{request === null ? "未知" : request.policy_ref.path}</dd>
        </div>
        <div>
          <dt>规则版本</dt>
          <dd className={styles.mono}>{text(preview.algorithm) || "未知"}</dd>
        </div>
        <div>
          <dt>报告证据摘要</dt>
          <dd>{strFeedbackDigest === "" ? "未知" : <CopyableId value={strFeedbackDigest} head={12} label="报告证据摘要" />}</dd>
        </div>
        <div>
          <dt>库存证据摘要</dt>
          <dd>{strInventoryDigest === "" ? "未知" : <CopyableId value={strInventoryDigest} head={12} label="库存证据摘要" />}</dd>
        </div>
      </dl>
      <div className={styles.digestRow}>
        <span className={styles.metaLabel}>输入摘要（平台核验）</span>
        {text(preview.input_digest) === "" ? <span className={styles.muted}>未知</span>
          : <CopyableId value={text(preview.input_digest)} head={16} label="输入摘要" />}
      </div>
      <div className={styles.digestRow}>
        <span className={styles.metaLabel}>观察状态摘要（平台核验）</span>
        {text(preview.observed_state_digest) === "" ? <span className={styles.muted}>未知</span>
          : <CopyableId value={text(preview.observed_state_digest)} head={16} label="观察状态摘要" />}
      </div>
      <div className={styles.digestRow}>
        <span className={styles.metaLabel}>整份建议摘要（平台核验）</span>
        {text(preview.proposal_digest) === "" ? <span className={styles.muted}>未知</span>
          : <CopyableId value={text(preview.proposal_digest)} head={16} label="建议摘要" />}
      </div>
      {text(preview.proposal_id) !== "" && (
        <div className={styles.digestRow}>
          <span className={styles.metaLabel}>建议编号</span>
          <CopyableId value={text(preview.proposal_id)} head={24} label="建议编号" />
        </div>
      )}
      <h4 className={styles.detailLabel}>预览实际读取的固定文件（{arrRefs.length}）</h4>
      {arrRefs.length === 0 ? (
        <p className={styles.muted}>服务端没有返回固定文件清单。</p>
      ) : (
        <ul className={styles.gapList}>
          {arrRefs.slice(0, 24).map((ref, i) => (
            <li key={`${text(ref.path)}-${i}`}>
              <span className={styles.mono}>{text(ref.path) || "（路径未知）"}</span>
              <span className={styles.muted}>
                {" · "}{kEvidenceKind[text(ref.kind)] ?? (text(ref.kind) || "种类未知")}
                {" · "}包 {shortId(text(ref.package_id))} v{num(ref.version) ?? "?"}
                {" · "}文件摘要 {shortId(text(ref.sha256))}
              </span>
              <Badge tone={text(ref.byte_validation) === "passed" ? "green" : "gray"}>
                {text(ref.byte_validation) === "passed" ? "平台已核对字节" : "字节核验未知"}
              </Badge>
            </li>
          ))}
          {arrRefs.length > 24 && <li className={styles.muted}>其余 {arrRefs.length - 24} 项未展开。</li>}
        </ul>
      )}
    </div>
  );
}

/** 顶层证据状态与评估/训练摘要：缺口逐条列出，未知不写成 0。 */
function PreviewScopeView({ preview }: { preview: PreviewResult }) {
  const jsStatus = obj(preview.evidence_status);
  const bComplete = jsStatus.complete === true;
  const arrReasons = Array.isArray(jsStatus.reasons) ? jsStatus.reasons.filter((r): r is string => typeof r === "string") : [];
  const jsEvaluation = obj(preview.evaluation);
  const jsTraining = obj(preview.training);
  const arrEvalKeys = Object.keys(jsEvaluation);
  const arrTrainKeys = Object.keys(jsTraining);
  const optDecision = decisionInfo(text(preview.decision));
  return (
    <div className={styles.basisBlock}>
      <h3 className={styles.subHead}>证据状态与总体决策</h3>
      <div className={styles.badges}>
        <Badge tone={bComplete ? "green" : "orange"}>{bComplete ? "证据完整（平台核验）" : "证据不完整（平台核验）"}</Badge>
        <Badge tone={optDecision.tone}>{optDecision.label}</Badge>
        <Badge tone="green">平台核验</Badge>
      </div>
      <p className={styles.muted}>{optDecision.next}</p>
      {arrReasons.length > 0 && (
        <>
          <p className={styles.detailLabel}>证据缺口（{arrReasons.length}）</p>
          <ul className={styles.gapList}>
            {arrReasons.slice(0, 16).map((strCode, i) => <li key={`${strCode}-${i}`}>{reasonText(strCode)}</li>)}
            {arrReasons.length > 16 && <li className={styles.muted}>其余 {arrReasons.length - 16} 项未展开。</li>}
          </ul>
        </>
      )}
      {Array.isArray(preview.reason_codes) && preview.reason_codes.length > 0 && (
        <>
          <p className={styles.detailLabel}>总体原因码</p>
          <ul className={styles.gapList}>
            {preview.reason_codes.slice(0, 12).map((strCode, i) => <li key={`${strCode}-${i}`}>{reasonText(strCode)}</li>)}
          </ul>
        </>
      )}
      {arrEvalKeys.length > 0 && (
        <>
          <p className={styles.detailLabel}>评估摘要（平台按固定报告核对）</p>
          <div className={styles.metricStrip}>
            {arrEvalKeys.map((strKey) => (
              <span key={strKey}>
                {strKey}{" "}
                <span className="num">
                  {typeof jsEvaluation[strKey] === "number" || typeof jsEvaluation[strKey] === "string"
                    ? String(jsEvaluation[strKey])
                    : jsEvaluation[strKey] === null ? "未知" : "见原始文件"}
                </span>
              </span>
            ))}
          </div>
        </>
      )}
      {arrTrainKeys.length > 0 && (
        <>
          <p className={styles.detailLabel}>训练消费摘要（平台按固定消费记录核对）</p>
          <div className={styles.metricStrip}>
            {arrTrainKeys.map((strKey) => (
              <span key={strKey}>
                {strKey}{" "}
                <span className="num">
                  {typeof jsTraining[strKey] === "number" || typeof jsTraining[strKey] === "string"
                    ? String(jsTraining[strKey])
                    : jsTraining[strKey] === null ? "未知" : "见原始文件"}
                </span>
              </span>
            ))}
          </div>
        </>
      )}
    </div>
  );
}

/** 一个任务×场景分组的建议：决策、当前范围、计数、人工下一步与承接入口。 */
function PreviewGroupCard({
  idPrefix, g, bCanPreview, bProposalEnabled, bAnnotationProposalEnabled, bBusy, bAdoptOpen,
  onOpenAdopt, onCancelAdopt, strAdoptValue, setStrAdoptValue, strAdoptReason, setStrAdoptReason, onAdopt,
}: {
  idPrefix: string;
  g: PreviewGroup;
  bCanPreview: boolean;
  bProposalEnabled: boolean;
  bAnnotationProposalEnabled: boolean;
  bBusy: boolean;
  bAdoptOpen: boolean;
  onOpenAdopt: () => void;
  onCancelAdopt: () => void;
  strAdoptValue: string;
  setStrAdoptValue: (v: string) => void;
  strAdoptReason: string;
  setStrAdoptReason: (v: string) => void;
  onAdopt: () => void;
}) {
  const strTask = text(g.task_id);
  const strScene = text(g.scene_id);
  const strDecision = text(g.decision);
  const optDecision = decisionInfo(strDecision);
  const bCanRequest = g.can_generate_request === true;
  const arrCodes = Array.isArray(g.reason_codes) ? g.reason_codes : [];
  const jsCounts = obj(g.counts);
  const bCountsUnavailable = previewCountsUnavailable(g);
  const jsInventory = obj(g.inventory);
  const strInventoryStatus = text(jsInventory.status);
  const bActive = jsInventory.active_recollection === true;
  const arrUsedConflicts = Array.isArray(jsInventory.used_source_conflicts) ? jsInventory.used_source_conflicts : [];
  const arrExcludedConflicts = Array.isArray(jsInventory.excluded_source_conflicts) ? jsInventory.excluded_source_conflicts : [];
  const arrReuse = Array.isArray(jsInventory.reuse_recommendations) ? jsInventory.reuse_recommendations : [];
  const arrPending = Array.isArray(jsInventory.pending_annotation_candidates) ? jsInventory.pending_annotation_candidates : [];
  const arrCases = Array.isArray(g.cases) ? g.cases : [];
  const arrConsumed = Array.isArray(g.consumed) ? g.consumed : [];
  const jsAcquisition = obj(g.acquisition_spec);
  const jsAcceptance = obj(g.acceptance_spec);
  const nSuggested = countOrNull(g.counts?.suggested_new_qualified_count);
  const nPending = countOrNull(g.counts?.pending_annotation_sources);
  const bRecollect = strDecision === "recollect_demo";
  const bAnnotate = strDecision === "annotate_existing";
  // 承接依据只读服务端字段：新采看 can_generate_request 与建议数量，待标注看待标注候选数量。
  // 依据不足时不给入口，但决策、原因码与计数照常显示（不把「不能承接」藏成「没有诊断」）。
  const bAdoptBasis = bRecollect
    ? bCanRequest && nSuggested !== null && nSuggested >= 1
    : bAnnotate
      ? nPending !== null && nPending >= 1
      : false;
  const bCapability = bRecollect ? bProposalEnabled : bAnnotate ? bAnnotationProposalEnabled : false;
  const nAdoptMax = bAnnotate ? nPending : nSuggested;
  // 任务/场景是不透明 ID：只用于生成稳定的表单 id，去掉不适合出现在 id 里的字符。
  const strFieldId = `${idPrefix}-adopt-${`${strTask}-${strScene}`.replace(/[^\w-]/g, "_")}`;
  return (
    <li className={styles.resultGroup}>
      <div className={styles.draftGroupHead}>
        <span><strong>{strTask || "（任务未知）"}</strong> / {strScene || "（场景未知）"}</span>
        <span className={styles.badges}>
          <Badge tone={optDecision.tone}>{optDecision.label}</Badge>
          {g.weak === true && <Badge tone="orange">薄弱</Badge>}
          {g.weak === false && <Badge tone="gray">未判薄弱</Badge>}
          <Badge tone={bCanRequest ? "green" : "gray"}>{bCanRequest ? "可生成复采请求" : "不生成复采请求"}</Badge>
        </span>
      </div>

      {/* 人工下一步：非请求类决策只有人工动作，平台不自动推进。 */}
      <div className={bCanRequest ? styles.nextBox : styles.nextBoxManual}>
        <p className={styles.detailLabel}>{bCanRequest ? "承接方式" : "进行中 · 人工下一步"}</p>
        <p className={styles.muted}>{optDecision.next}</p>
      </div>

      {arrCodes.length > 0 && (
        <>
          <p className={styles.detailLabel}>原因码（平台核验）</p>
          <ul className={styles.gapList}>
            {arrCodes.slice(0, 12).map((strCode, i) => <li key={`${strCode}-${i}`}>{reasonText(strCode)}</li>)}
          </ul>
        </>
      )}

      <p className={styles.detailLabel}>当前范围（平台核验）</p>
      <div className={styles.metricStrip}>
        <span>库存范围：{inventoryStatusText(strInventoryStatus)}</span>
        <span className={bActive ? styles.warnText : undefined}>
          在途复采承诺：{bActive ? "有" : jsInventory.active_recollection === false ? "无" : "未知"}
        </span>
        <span>已消费冲突来源 <span className="num">{arrUsedConflicts.length}</span></span>
        <span>已排除冲突来源 <span className="num">{arrExcludedConflicts.length}</span></span>
      </div>
      {strInventoryStatus !== "" && strInventoryStatus !== "complete" && (
        <p className={styles.warnLine}>
          该分组的库存范围不是「范围内完整」：候选与缺口只反映当前可确定部分，不能据此声称没有可用数据。
        </p>
      )}

      <p className={styles.detailLabel}>计数（平台核验）</p>
      {bCountsUnavailable ? (
        <p className={styles.muted}>
          证据或策略里没有这个任务×场景：各项计数为未知，页面不把结构性的 0 当作实际值。
        </p>
      ) : (
        <>
          <div className={styles.metricStrip}>
            {kPreviewMetric.map((m) => {
              const v = jsCounts[m.key];
              return (
                <span key={m.key} title={m.hint}>
                  {m.label}{" "}
                  <span className="num">{m.bps === true ? bpsText(v) : countText(v)}</span>
                </span>
              );
            })}
          </div>
          {/* 口径说明同时给键盘与读屏用户，不只依赖悬停提示。 */}
          <details className={styles.details}>
            <summary>计数口径说明</summary>
            <dl className={styles.metricList}>
              {kPreviewMetric.map((m) => (
                <div key={`hint-${m.key}`} className={styles.metricRow}>
                  <dt>{m.label}</dt>
                  <dd>{m.hint}</dd>
                </div>
              ))}
            </dl>
          </details>
        </>
      )}

      {(arrReuse.length > 0 || arrPending.length > 0) && (
        <details className={styles.details}>
          <summary>库存候选（复用 {arrReuse.length} · 待标注 {arrPending.length}，平台核验）</summary>
          {arrReuse.length > 0 && (
            <>
              <p className={styles.detailLabel}>可复用（已审核未用）</p>
              <ul className={styles.gapList}>
                {arrReuse.slice(0, 12).map((item, i) => (
                  <li key={`reuse-${i}`}>
                    <span className={styles.mono}>{text(obj(item).episode_id) || "（集未知）"}</span>
                    <span className={styles.muted}>
                      {" · "}同源 {text(obj(item).source_group_id) || "未知"}
                      {text(obj(item).collection_batch_id) !== "" && ` · 批次 ${text(obj(item).collection_batch_id)}`}
                      {text(obj(item).usage_status) !== "" && ` · 使用 ${text(obj(item).usage_status)}`}
                      {text(obj(item).reason) !== "" && ` · ${text(obj(item).reason)}`}
                    </span>
                  </li>
                ))}
                {arrReuse.length > 12 && <li className={styles.muted}>其余 {arrReuse.length - 12} 项未展开。</li>}
              </ul>
            </>
          )}
          {arrPending.length > 0 && (
            <>
              <p className={styles.detailLabel}>待标注（通过标注与质检前不抵扣覆盖）</p>
              <ul className={styles.gapList}>
                {arrPending.slice(0, 12).map((item, i) => (
                  <li key={`pending-${i}`}>
                    <span className={styles.mono}>{text(obj(item).episode_id) || "（集未知）"}</span>
                    <span className={styles.muted}>
                      {" · "}同源 {text(obj(item).source_group_id) || "未知"}
                      {text(obj(item).reason) !== "" && ` · ${text(obj(item).reason)}`}
                    </span>
                  </li>
                ))}
                {arrPending.length > 12 && <li className={styles.muted}>其余 {arrPending.length - 12} 项未展开。</li>}
              </ul>
            </>
          )}
        </details>
      )}

      {(arrCases.length > 0 || arrConsumed.length > 0) && (
        <details className={styles.details}>
          <summary>生产方声明的评估案例（{arrCases.length}）与训练消费（{arrConsumed.length}）</summary>
          <p className={styles.muted}>
            以下内容由训练平台声明；平台核对了文件字节、身份、关联与覆盖，不核验其内容真伪。
          </p>
          {arrCases.length > 0 && (
            <>
              <p className={styles.detailLabel}>逐案例评估</p>
              <ul className={styles.gapList}>
                {arrCases.slice(0, 12).map((item, i) => (
                  <li key={`case-${i}`}>
                    <Badge tone="orange">生产方声明</Badge>
                    {" "}{declaredItemText(item, ["case_id", "episode_id", "source_group_id", "result", "failure_codes"])}
                  </li>
                ))}
                {arrCases.length > 12 && <li className={styles.muted}>其余 {arrCases.length - 12} 项未展开。</li>}
              </ul>
            </>
          )}
          {arrConsumed.length > 0 && (
            <>
              <p className={styles.detailLabel}>训练消费</p>
              <ul className={styles.gapList}>
                {arrConsumed.slice(0, 12).map((item, i) => (
                  <li key={`consumed-${i}`}>
                    <Badge tone="orange">生产方声明</Badge>
                    {" "}{declaredItemText(item, ["episode_id", "source_group_id", "collection_batch_id", "sampling_exposures", "input_roles"])}
                  </li>
                ))}
                {arrConsumed.length > 12 && <li className={styles.muted}>其余 {arrConsumed.length - 12} 项未展开。</li>}
              </ul>
            </>
          )}
        </details>
      )}

      {bCanRequest && (
        <>
          <p className={styles.detailLabel}>采集与验收要求（平台核验的建议规格）</p>
          <dl className={styles.bindRow}>
            <div>
              <dt>采集指令</dt>
              <dd>{text(jsAcquisition.instruction) || "未知"}</dd>
            </div>
            <div>
              <dt>建议新采数量</dt>
              <dd className="num">{countText(g.counts?.suggested_new_qualified_count)}</dd>
            </div>
            <div>
              <dt>计数单位</dt>
              <dd className={styles.mono}>{text(jsAcquisition.counting_unit) || "未知"}</dd>
            </div>
            <div>
              <dt>验收要求</dt>
              <dd>
                {Object.keys(jsAcceptance).length === 0
                  ? "未知"
                  : Object.entries(jsAcceptance)
                    .filter(([k]) => k !== "task_id" && k !== "scene_id")
                    .map(([k, v]) => `${k}=${typeof v === "boolean" ? (v ? "是" : "否") : String(v)}`)
                    .join(" · ")}
              </dd>
            </div>
            <div>
              <dt>后续评估</dt>
              <dd>{g.followup_evaluation === null || g.followup_evaluation === undefined
                ? "未知"
                : obj(g.followup_evaluation).same_protocol === true ? "同一协议复测" : "协议未知"}</dd>
            </div>
            <div>
              <dt>分组提案摘要</dt>
              <dd>
                {text(g.proposal_digest) === "" ? "未知"
                  : <CopyableId value={text(g.proposal_digest)} head={16} label="分组提案摘要" />}
              </dd>
            </div>
          </dl>
        </>
      )}

      {/* 承接入口：能力门控只影响这一块；上面的诊断与计数不受影响。 */}
      {(bRecollect || bAnnotate) && (
        <>
          <p className={styles.detailLabel}>{bAnnotate ? "承接待标注建议" : "承接新采建议"}</p>
          {!bAdoptBasis ? (
            <p className={styles.muted}>
              {bAnnotate
                ? "服务端没有给出可用的待标注候选数量（未知或为 0），本页不提供承接入口；上面的决策、原因码与计数照常显示。"
                : bCanRequest
                  ? "服务端没有给出可用的建议数量（未知或为 0），本页不提供承接入口；上面的决策、原因码与计数照常显示。"
                  : "服务端判定该分组不生成复采请求：本页不提供承接入口，请按上面的人工下一步处理。"}
            </p>
          ) : !bCapability ? (
            <p className={styles.muted}>
              {bAnnotate
                ? "承接待标注建议需要集群全部成员支持固定待标注提案承接（命令版本 43）；当前集群未报告该能力，因此这里不提供承接入口。预览与诊断照常显示，人工草稿里的标注额度不受影响。"
                : "承接新采建议需要集群报告固定提案承接能力（命令版本 41）；当前集群未报告该能力，因此这里不提供承接入口。预览与诊断照常显示。"}
            </p>
          ) : !bCanPreview ? (
            <p className={styles.muted}>承接为计划草稿另需训练交付权限；当前会话没有该权限，请由负责人另行处理。</p>
          ) : !bAdoptOpen ? (
            <div className={styles.actions}>
              <button type="button" disabled={bBusy} onClick={onOpenAdopt}>承接为计划草稿</button>
            </div>
          ) : (
            <div className={styles.recheckBox}>
              <p className={styles.muted}>
                {bAnnotate
                  ? "只创建草稿：一次承接这一个任务×场景，复采目标固定为 0（不占用新采额度）；确认时服务端按同一固定请求重跑预览。"
                  : "只创建草稿：一次承接这一个任务×场景，待标注额度固定为 0；确认时服务端按同一固定请求重跑预览。"}
              </p>
              <div className={styles.field}>
                <label htmlFor={`${strFieldId}-value`}>
                  {bAnnotate ? "承接的待标注额度" : "承接的复采目标"}<span className={styles.req} aria-hidden="true"> *</span>
                </label>
                <input id={`${strFieldId}-value`} type="number" min={1} step={1}
                  max={nAdoptMax ?? undefined}
                  value={strAdoptValue} disabled={bBusy}
                  aria-describedby={`${strFieldId}-value-hint`}
                  onChange={(e) => setStrAdoptValue(e.target.value)} />
                <div className={styles.fieldMeta} id={`${strFieldId}-value-hint`}>
                  {bAnnotate
                    ? `人工决定，须为正整数且不超过待标注候选数量 ${nPending === null ? "未知" : nPending}；复采目标固定为 0。`
                    : `人工决定，须为正整数且不超过建议数量 ${nSuggested === null ? "未知" : nSuggested}。`}
                </div>
              </div>
              <div className={styles.field}>
                <label htmlFor={`${strFieldId}-reason`}>
                  承接理由<span className={styles.req} aria-hidden="true"> *</span>
                </label>
                <input id={`${strFieldId}-reason`} value={strAdoptReason} disabled={bBusy} maxLength={4096}
                  aria-describedby={`${strFieldId}-reason-hint`}
                  onChange={(e) => setStrAdoptReason(e.target.value)}
                  placeholder={bAnnotate
                    ? "说明已核对的待标注候选、覆盖缺口与标注要求"
                    : "说明已核对的失败案例、覆盖缺口与采集要求"} />
                <div className={styles.fieldMeta} id={`${strFieldId}-reason-hint`}>
                  {bAnnotate
                    ? "理由作为该分组的薄弱判断理由写入计划；不会自动标注、训练、部署或派发采集。"
                    : "理由作为该分组的薄弱判断理由写入计划；不会自动训练、部署或派发采集。"}
                </div>
              </div>
              <div className={styles.actions}>
                <button type="button" className="primary"
                  disabled={bBusy || strAdoptValue.trim() === "" || strAdoptReason.trim() === ""}
                  onClick={onAdopt}>{bBusy ? "提交中…" : "创建草稿"}</button>
                <button type="button" disabled={bBusy} onClick={onCancelAdopt}>取消</button>
              </div>
            </div>
          )}
        </>
      )}
    </li>
  );
}

/**
 * 复采建议预览面板。
 *
 * Props 要点：
 * - `onCreatePlan` 由页面提供：面板只组装正文，写入、幂等键与在途管理留在页面。
 * - 面板自带确认对话框；同一时刻只会出现一个待确认动作。
 */
export default function RecollectionPreviewPanel({
  api, arrFeedback, arrInventory, bCanPreview, bProposalEnabled, bAnnotationProposalEnabled,
  bPlanBusy, onCreatePlan,
}: RecollectionPreviewPanelProps) {
  const idPrefix = useId();
  const { elConfirm, request: requestConfirm } = useConfirmAction();
  const [strFeedback, setStrFeedback] = useState("");
  const [strInventory, setStrInventory] = useState("");
  const [strInputRaw, setStrInputRaw] = useState("");
  const [strPolicyRaw, setStrPolicyRaw] = useState("");
  const [optPreview, setOptPreview] = useState<PreviewResult | null>(null);
  /** 本次预览实际发出的四字段请求；承接计划时必须原样回传。 */
  const [optRequest, setOptRequest] = useState<PreviewRequest | null>(null);
  const [bBusy, setBBusy] = useState(false);
  const [optError, setOptError] = useState<PanelError | null>(null);
  const [strNote, setStrNote] = useState<string | null>(null);
  /** 正在填写承接信息的分组键（任务|场景）；同一时间只开一条。 */
  const [strAdoptKey, setStrAdoptKey] = useState("");
  /** 承接的额度（新采为复采目标，待标注为标注额度）；由人填写，范围由服务端建议限定。 */
  const [strAdoptValue, setStrAdoptValue] = useState("");
  const [strAdoptReason, setStrAdoptReason] = useState("");
  const apiRef = useRef(api);
  apiRef.current = api;
  const nPreviewRef = useRef(0);

  /** api 变化即视为换项目/换人：清空建议与在途响应，不把旧建议画到新项目上。 */
  useEffect(() => {
    ++nPreviewRef.current;
    setBBusy(false);
    setOptPreview(null);
    setOptRequest(null);
    setOptError(null);
    setStrNote(null);
    setStrAdoptKey("");
    setStrAdoptValue("");
    setStrAdoptReason("");
  }, [api]);

  /**
   * 调用只读预览入口。
   *
   * - 请求体固定四个字段：报告引用、训练输入固定文件、库存、策略固定文件。
   * - 预览不创建计划、不占用采集额度；结果里的决策、计数与缺口都由服务端给出。
   * - 失败时清空旧结果，避免把上一份建议当成这次输入的结论。
   */
  async function runPreview() {
    if (!bCanPreview || bBusy || bPlanBusy) return;
    setOptError(null);
    setStrNote(null);
    if (strFeedback === "") {
      setOptError({ message: "请选择预览使用的报告。", hint: "预览必须精确绑定一份已登记报告。", items: [] });
      return;
    }
    if (strInventory === "") {
      setOptError({ message: "请选择预览使用的库存。", hint: "库存决定候选、排除与在途承诺范围。", items: [] });
      return;
    }
    const parsedInput = parseArtifact(strInputRaw);
    if (parsedInput.value === undefined) {
      setOptError({ message: `训练输入文件固定引用无效：${parsedInput.error}`, hint: "", items: [] });
      return;
    }
    const parsedPolicy = parseArtifact(strPolicyRaw);
    if (parsedPolicy.value === undefined) {
      setOptError({ message: `复采分析策略文件固定引用无效：${parsedPolicy.error}`, hint: "", items: [] });
      return;
    }
    const { feedback_id: strFeedbackId, revision: nRevision } = parseRefKey(strFeedback);
    if (!isOpaqueId(strFeedbackId) || !Number.isSafeInteger(nRevision) || nRevision < 1) {
      setOptError({ message: "报告引用无效。", hint: "请重新选择已登记报告。", items: [] });
      return;
    }
    const jsBody: PreviewRequest = {
      feedback_ref: { feedback_id: strFeedbackId, revision: nRevision },
      input_artifact: parsedInput.value,
      inventory_id: strInventory,
      policy_ref: parsedPolicy.value,
    };
    const nPreview = ++nPreviewRef.current;
    setBBusy(true);
    try {
      const jsResult = await api.send<PreviewResult>(
        "POST",
        "/v1/active-learning/recollection-preview",
        { json: jsBody },
      );
      if (apiRef.current !== api || nPreview !== nPreviewRef.current) return;
      setOptPreview(jsResult);
      setOptRequest(jsBody);
      setStrAdoptKey("");
      setStrAdoptValue("");
      setStrAdoptReason("");
      setStrNote("预览已生成（只读计算）：没有创建计划，也没有占用采集额度。");
    } catch (err) {
      if (apiRef.current === api && nPreview === nPreviewRef.current) {
        setOptPreview(null);
        setOptRequest(null);
        setOptError(describePreviewFailure(err));
      }
    } finally {
      if (apiRef.current === api && nPreview === nPreviewRef.current) setBBusy(false);
    }
  }

  /**
   * 把一个可承接的建议承接为计划草稿。
   *
   * - `recollect_demo`：需要 cv=41（`bProposalEnabled`）与 `can_generate_request`；
   *   复采目标为正且不超过建议数量，待标注额度固定 0。
   * - `annotate_existing`：需要 cv=43（`bAnnotationProposalEnabled`）；
   *   待标注额度为正且不超过待标注候选数量，复采目标固定 0。
   * - 正文不带类别字段：服务端重跑预览后按 `decision` 复核，类别不一致时整份拒绝。
   * - 两条路径都只创建草稿；确认时服务端按同一固定请求重跑预览并登记承诺。
   */
  async function adoptProposal(g: PreviewGroup) {
    if (!bCanPreview || optRequest === null || bPlanBusy) return;
    setOptError(null);
    const strTask = text(g.task_id);
    const strScene = text(g.scene_id);
    const strDigest = text(g.proposal_digest);
    const strDecision = text(g.decision);
    const bRecollect = strDecision === "recollect_demo";
    const bAnnotate = strDecision === "annotate_existing";
    if (!bRecollect && !bAnnotate) {
      setOptError({ message: "该分组不是可承接的建议。", hint: "只有新采建议与待标注建议可以承接为固定提案。", items: [] });
      return;
    }
    // 能力门控与渲染一致：缺能力时入口本就不出现，这里再拦一次，避免误发写请求。
    if (bRecollect ? !bProposalEnabled : !bAnnotationProposalEnabled) return;
    if (bRecollect && g.can_generate_request !== true) {
      setOptError({ message: "该分组不是可承接的新采建议。", hint: "只有服务端标记可生成请求的分组才能承接。", items: [] });
      return;
    }
    const nLimit = bAnnotate
      ? countOrNull(g.counts?.pending_annotation_sources)
      : countOrNull(g.counts?.suggested_new_qualified_count);
    if (nLimit === null || nLimit < 1) {
      setOptError({
        message: bAnnotate ? "服务端没有给出待标注候选数量，不能承接。" : "服务端没有给出建议数量，不能承接。",
        hint: "请重新预览后再试。",
        items: [],
      });
      return;
    }
    if (!kHashPattern.test(strDigest)) {
      setOptError({ message: "该分组缺少可用的提案摘要，不能承接。", hint: "请重新预览后再试。", items: [] });
      return;
    }
    const nValue = strAdoptValue === "" ? Number.NaN : Number(strAdoptValue);
    if (!Number.isInteger(nValue) || nValue < 1) {
      setOptError({
        message: bAnnotate ? "待标注额度必须是正整数。" : "复采目标必须是正整数。",
        hint: "",
        items: [],
      });
      return;
    }
    if (nValue > nLimit) {
      setOptError({
        message: bAnnotate
          ? `待标注额度不得超过待标注候选数量 ${nLimit}。`
          : `复采目标不得超过建议数量 ${nLimit}。`,
        hint: "由人填写，但只能在服务端给出的范围内。",
        items: [],
      });
      return;
    }
    const strReason = strAdoptReason.trim();
    if (strReason === "") {
      setOptError({ message: "请填写承接理由。", hint: "理由会作为该分组的薄弱判断理由写入计划。", items: [] });
      return;
    }
    const bOk = await requestConfirm({
      strTitle: bAnnotate ? "承接这份待标注建议为计划草稿？" : "承接这份复采建议为计划草稿？",
      strMessage: (
        <p>
          {bAnnotate
            ? "只创建草稿：不会派发采集、不会改变数据资格，复采目标固定为 0；确认时服务端会按同一固定请求重跑预览并核对摘要，证据变化时整份拒绝。"
            : "只创建草稿：不会派发采集、不会占用额度，也不会改变数据资格。确认时服务端会按同一固定请求重跑预览并核对摘要，证据变化时整份拒绝。"}
        </p>
      ),
      strConfirmLabel: "创建草稿",
      strCancelLabel: "返回检查",
      arrDetails: [
        { strLabel: "任务×场景", strValue: `${strTask} / ${strScene}` },
        { strLabel: "提案摘要", strValue: strDigest },
        { strLabel: bAnnotate ? "待标注候选数量" : "建议数量", strValue: `${nLimit}` },
        { strLabel: bAnnotate ? "待标注额度" : "复采目标", strValue: `${nValue}` },
        { strLabel: "承接理由", strValue: strReason },
      ],
    });
    if (!bOk || !bCanPreview || bPlanBusy) return;
    const jsPlan = await onCreatePlan({
      expected_revision: 0,
      inventory_id: optRequest.inventory_id,
      feedback_refs: [optRequest.feedback_ref],
      groups: [{
        task_id: strTask,
        scene_id: strScene,
        assessment: { kind: "weak", reason: strReason },
        priority_order: 1,
        // 服务端据这两个数推导类别（目标 0 且额度为正 → 待标注），再按重跑预览的 decision 复核。
        annotation_quota: bAnnotate ? nValue : 0,
        recollection_target: bAnnotate ? 0 : nValue,
      }],
      proposal_ref: { preview: optRequest, proposal_digest: strDigest },
    });
    if (jsPlan !== null) {
      setStrAdoptKey("");
      setStrAdoptValue("");
      setStrAdoptReason("");
      setStrNote(`已按固定提案创建草稿（第 ${jsPlan.revision ?? "?"} 版）。核对绑定与${bAnnotate ? "额度" : "目标"}后再确认；确认前不产生承诺。`);
    }
  }

  const arrGroups = Array.isArray(optPreview?.groups) ? optPreview.groups : [];
  return (
    <section className="card" aria-labelledby="al-recollection">
      <div className={styles.sectionHead}>
        <h2 id="al-recollection">复采建议预览</h2>
        <p className={styles.muted}>只读计算：按固定报告、训练输入、库存与策略给出逐组建议；不创建计划、不占用采集额度。</p>
      </div>
      <ProvenanceLegend />
      {!bCanPreview ? (
        <p className={styles.muted}>
          预览需要本项目的「管理」写权限与训练交付权限。当前会话没有这些权限，因此这里不提供输入与提交。
        </p>
      ) : (
        <>
          <div className={styles.previewForm}>
            <div className={styles.field}>
              <label htmlFor={`${idPrefix}-pv-fb`}>预览使用的报告</label>
              <select id={`${idPrefix}-pv-fb`} value={strFeedback}
                disabled={bBusy || arrFeedback.length === 0}
                aria-describedby={`${idPrefix}-pv-fb-hint`}
                onChange={(e) => setStrFeedback(e.target.value)}>
                <option value="">{arrFeedback.length === 0 ? "还没有登记报告" : "请选择报告"}</option>
                {arrFeedback.map((fb) => (
                  <option key={`${fb.feedback_id}|${fb.revision}`} value={`${fb.feedback_id}|${fb.revision}`}>
                    {`${shortId(fb.feedback_id)} v${fb.revision} · ${kFrame[fb.source_kind] ?? fb.source_kind} · ${kRole[fb.dataset_role] ?? fb.dataset_role}${fb.plannable ? "" : " · 不可规划"}`}
                  </option>
                ))}
              </select>
              <div className={styles.fieldMeta} id={`${idPrefix}-pv-fb-hint`}>
                预览精确绑定一份已登记报告；不可规划或独立测试的报告只会作为证据缺口返回。
              </div>
            </div>
            <div className={styles.field}>
              <label htmlFor={`${idPrefix}-pv-inv`}>预览使用的库存</label>
              <select id={`${idPrefix}-pv-inv`} value={strInventory}
                disabled={bBusy || arrInventory.length === 0}
                aria-describedby={`${idPrefix}-pv-inv-hint`}
                onChange={(e) => setStrInventory(e.target.value)}>
                <option value="">{arrInventory.length === 0 ? "还没有登记库存" : "请选择库存"}</option>
                {arrInventory.map((inv) => (
                  <option key={inv.inventory_id} value={inv.inventory_id}>
                    {`${shortId(inv.inventory_id)} · 观测 ${formatTime(inv.observed_at)}`}
                  </option>
                ))}
              </select>
              <div className={styles.fieldMeta} id={`${idPrefix}-pv-inv-hint`}>
                库存决定候选、排除与在途复采承诺范围。
              </div>
            </div>
            <ArtifactInput id={`${idPrefix}-pv-input`} label="训练输入文件固定引用（JSON）"
              value={strInputRaw} onChange={setStrInputRaw} />
            <ArtifactInput id={`${idPrefix}-pv-policy`} label="复采分析策略文件固定引用（JSON）"
              value={strPolicyRaw} onChange={setStrPolicyRaw} />
          </div>
          <ErrorBlock strError={optError} />
          {strNote !== null && <Note>{strNote}</Note>}
          <div className={styles.actions}>
            <button type="button" className="primary"
              disabled={bBusy || bPlanBusy || arrFeedback.length === 0 || arrInventory.length === 0}
              onClick={() => void runPreview()}>
              {bBusy ? "计算中…" : "生成复采预览"}
            </button>
            {(arrFeedback.length === 0 || arrInventory.length === 0) && (
              <span className={styles.muted}>先登记至少一份报告与一份库存。</span>
            )}
          </div>
        </>
      )}
      {optPreview !== null && (
        <div className={styles.previewResult}>
          <PreviewBasisView preview={optPreview} request={optRequest} />
          <PreviewScopeView preview={optPreview} />
          <h3 className={styles.subHead}>逐组建议（{arrGroups.length}）</h3>
          {arrGroups.length === 0 ? (
            <p className={styles.muted} role="status">
              预览没有返回任何任务×场景分组：请按上面的证据缺口补齐后重新预览。平台不会据此生成复采请求。
            </p>
          ) : (
            <ul className={styles.resultGroups}>
              {arrGroups.map((g, i) => {
                const strKey = `${text(g.task_id)}|${text(g.scene_id)}`;
                return (
                  <PreviewGroupCard
                    key={`${strKey}-${i}`}
                    idPrefix={idPrefix}
                    g={g}
                    bCanPreview={bCanPreview}
                    bProposalEnabled={bProposalEnabled}
                    bAnnotationProposalEnabled={bAnnotationProposalEnabled}
                    bBusy={bBusy || bPlanBusy}
                    bAdoptOpen={strAdoptKey === strKey}
                    onOpenAdopt={() => { setStrAdoptKey(strKey); setStrAdoptValue(""); setStrAdoptReason(""); }}
                    onCancelAdopt={() => { setStrAdoptKey(""); setStrAdoptValue(""); setStrAdoptReason(""); }}
                    strAdoptValue={strAdoptValue}
                    setStrAdoptValue={setStrAdoptValue}
                    strAdoptReason={strAdoptReason}
                    setStrAdoptReason={setStrAdoptReason}
                    onAdopt={() => void adoptProposal(g)}
                  />
                );
              })}
            </ul>
          )}
        </div>
      )}
      {elConfirm}
    </section>
  );
}
