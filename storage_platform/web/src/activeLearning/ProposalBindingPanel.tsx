/**
 * 计划侧的复采承诺绑定（静态小组件）。
 *
 * 只显示服务端写入的 `proposal_binding` 与 `plan_ref`；没有绑定时整块不出现。
 * 采集任务的额度分配、缺额结项与取消释放由采集任务记录；计划详情/导出只带一份只读投影
 * `recollection_work_items`，这里逐字显示服务端给出的任务、结算与结项事实：
 * - 摘要缺失（草稿、旧后端、非提案计划）就写「未附摘要」，不推算在途任务；
 * - `status=unavailable` 或未知状态码时不显示任何计数与明细，不拿 0 或目标值顶替；
 * - 计数覆盖全部匹配任务，明细最多 `max_items` 条，截断与否按服务端字段如实说明；
 * - 采集任务编号可复制，但当前路由没有「单个采集任务」地址，因此不伪造跳转链接。
 */

import type { ReactNode } from "react";
import { CopyableId } from "../components/CopyableId";
import styles from "../pages/activeLearning.module.css";
import {
  closureCounts,
  countText,
  formatTime,
  kClosureCountRows,
  obj,
  settlementModeText,
  targetMetText,
  text,
  workItemList,
  workItemsAvailable,
  workTaskStatusText,
  workTaskTone,
  type PlanFixedRef,
  type PlanProposalBinding,
  type PlanProposalRef,
  type RecollectionWorkClosure,
  type RecollectionWorkItem,
  type RecollectionWorkItems,
  type RecollectionWorkSettlement,
  type Tone,
} from "./recollectionPreview";

/** 面板只依赖计划视图里与绑定相关的字段。 */
export interface ProposalBindingPlan {
  status: string;
  proposal_binding?: PlanProposalBinding;
  proposal_ref?: PlanProposalRef;
  plan_ref?: PlanFixedRef;
  /** 只读采集工作摘要；仅「已确认且承接提案」的版本由服务端附加。 */
  recollection_work_items?: RecollectionWorkItems;
}

function Badge({ children, tone }: { children: ReactNode; tone: Tone }) {
  return <span className={`${styles.badge} ${styles[`badge_${tone}`]}`}>{children}</span>;
}

/** 结算记录的一行事实；`settlement` 为 null 表示服务端明确「没有结算记录」。 */
function SettlementLine({ settlement }: { settlement: RecollectionWorkSettlement | null | undefined }) {
  if (settlement === undefined) {
    return <p className={styles.workLine}>结算记录：未知（服务端未给出该字段）。</p>;
  }
  if (settlement === null) {
    return <p className={styles.workLine}>结算记录：无（该任务尚未产生复采结算）。</p>;
  }
  const jsSettlement = obj(settlement);
  const strAt = text(jsSettlement.created_at);
  const strBy = text(jsSettlement.created_by);
  return (
    <p className={styles.workLine}>
      结算：{settlementModeText(jsSettlement.mode)}
      {" · "}释放 <span className="num">{countText(jsSettlement.released_count)}</span>
      {" · "}合格 <span className="num">{countText(jsSettlement.qualified_count)}</span>
      {" / "}目标 <span className="num">{countText(jsSettlement.target_count)}</span>
      {strAt !== "" && ` · ${formatTime(strAt)}`}
      {strBy !== "" && ` · ${strBy}`}
    </p>
  );
}

/** 一条结项记录：编号、时点、观察时是否达标与当时的计数快照。 */
function ClosureRow({ closure }: { closure: RecollectionWorkClosure }) {
  const jsClosure = obj(closure);
  const strClosureId = text(jsClosure.closure_id);
  const jsCounts = closureCounts(jsClosure.counts);
  const bMet = jsClosure.target_met === true;
  const bNotMet = jsClosure.target_met === false;
  const jsSettlement = jsClosure.recollection_settlement;
  return (
    <li className={styles.closureItem}>
      <div className={styles.closureHead}>
        {strClosureId === ""
          ? <span className={styles.muted}>结项编号未知</span>
          : <CopyableId value={strClosureId} head={12} label="结项编号" />}
        <Badge tone={bMet ? "green" : bNotMet ? "orange" : "gray"}>
          观察时{targetMetText(jsClosure.target_met)}
        </Badge>
        <span className={styles.muted}>{formatTime(text(jsClosure.at))}</span>
      </div>
      {jsCounts === null ? (
        <p className={styles.workLine}>结项时计数：未知（服务端未给出）。</p>
      ) : (
        <p className={styles.workLine}>
          结项时：
          {kClosureCountRows.map((row, i) => (
            <span key={row.key}>
              {i > 0 && " · "}
              {row.label} <span className="num">{countText(jsCounts[row.key])}</span>
            </span>
          ))}
        </p>
      )}
      {jsSettlement !== undefined && jsSettlement !== null && (
        <p className={styles.workLine}>
          该次结项结算：{settlementModeText(obj(jsSettlement).mode)}
          {" · "}释放 <span className="num">{countText(obj(jsSettlement).released_count)}</span>
        </p>
      )}
    </li>
  );
}

/** 一个引用该固定正文引用的采集任务：编号、状态、分配额度、结算与结项。 */
function WorkItemRow({ item }: { item: RecollectionWorkItem }) {
  const jsItem = obj(item);
  const strTaskId = text(jsItem.collection_task_id);
  const jsAllocation = obj(jsItem.allocation);
  const strProposalDigest = text(jsAllocation.proposal_digest);
  const arrClosures = jsItem.closures;
  const bUnsettled = jsItem.unsettled === true;
  const bSettled = jsItem.unsettled === false;
  return (
    <li className={styles.workItem}>
      <div className={styles.workItemHead}>
        {strTaskId === ""
          ? <span className={styles.muted}>采集任务编号未知</span>
          : <CopyableId value={strTaskId} head={12} label="采集任务" />}
        <span className={styles.badges}>
          <Badge tone={workTaskTone(jsItem.status)}>{workTaskStatusText(jsItem.status)}</Badge>
          {bUnsettled && <Badge tone="orange">未结算</Badge>}
          {bSettled && <Badge tone="green">已结算</Badge>}
          {!bUnsettled && !bSettled && <Badge tone="gray">结算状态未知</Badge>}
        </span>
      </div>
      <div className={styles.workMeta}>
        <span>任务×场景 {text(jsItem.task_id) || "未知"} / {text(jsItem.scene_id) || "未知"}</span>
        <span>分配目标 <span className="num">{countText(jsItem.target_count)}</span></span>
        <span>
          分配提案摘要{" "}
          {strProposalDigest === ""
            ? "未知"
            : <CopyableId value={strProposalDigest} head={12} label="分配提案摘要" />}
        </span>
      </div>
      <SettlementLine settlement={jsItem.settlement as RecollectionWorkSettlement | null | undefined} />
      {!Array.isArray(arrClosures) ? (
        <p className={styles.workLine}>结项记录：未知（服务端未给出）。</p>
      ) : arrClosures.length === 0 ? (
        <p className={styles.workLine}>结项记录：无。</p>
      ) : (
        <>
          <p className={styles.detailLabel}>结项记录 · {arrClosures.length}</p>
          <ul className={styles.closureList}>
            {arrClosures.map((closure, i) => (
              <ClosureRow key={`${text(obj(closure).closure_id)}-${i}`} closure={closure as RecollectionWorkClosure} />
            ))}
          </ul>
        </>
      )}
    </li>
  );
}

/**
 * 采集工作摘要：状态、计数、截断说明与逐任务明细。
 *
 * 摘要字段缺失与「读取不可用」是两件事：前者说明这个版本本就不带投影（草稿/旧后端），
 * 后者说明平台这次读不到稳定结果——两种情况都不显示任何计数或明细。
 */
function RecollectionWorkSummary({ summary }: { summary: RecollectionWorkItems | undefined }) {
  if (summary === undefined || summary === null) {
    return (
      <div className={styles.workSummary}>
        <div className={styles.workSummaryHead}>
          <h4 className={styles.subHead}>承接的采集工作</h4>
          <span className={styles.badges}><Badge tone="gray">未附摘要</Badge></span>
        </div>
        <p className={styles.muted}>
          当前查看的版本没有采集工作摘要：只有「已确认且承接提案」的版本由服务端附加该只读投影。
          打开确认版即可查看；本页不按计划目标推算在途采集任务。
        </p>
      </div>
    );
  }
  const jsSummary = obj(summary);
  const strStatus = text(jsSummary.status);
  const bAvailable = workItemsAvailable(summary);
  const arrItems = workItemList(summary);
  const bTruncated = jsSummary.truncated === true;
  const bTruncatedUnknown = jsSummary.truncated !== true && jsSummary.truncated !== false;
  const nMaxItems = countText(jsSummary.max_items);
  return (
    <div className={styles.workSummary}>
      <div className={styles.workSummaryHead}>
        <h4 className={styles.subHead}>承接的采集工作</h4>
        <span className={styles.badges}>
          {bAvailable
            ? <Badge tone="green">平台核验</Badge>
            : strStatus === "unavailable"
              ? <Badge tone="orange">读取不可用</Badge>
              : <Badge tone="gray">状态未知</Badge>}
        </span>
      </div>
      {!bAvailable && (
        <p className={styles.warnLine}>
          {strStatus === "unavailable"
            ? "平台这次读不到稳定的采集工作结果：没有任何计数或明细可显示，也不拿 0、目标值或旧记录顶替。请稍后重新打开确认版。"
            : `服务端给出的摘要状态为「${strStatus === "" ? "未知" : strStatus}」：本页不显示任何计数或明细，请以采集任务记录为准。`}
        </p>
      )}
      {bAvailable && (
        <>
          <div className={styles.metricStrip}>
            <span>引用该正文的任务 <span className="num">{countText(jsSummary.task_count)}</span></span>
            <span>已结算 <span className="num">{countText(jsSummary.settled_task_count)}</span></span>
            <span className={countText(jsSummary.unsettled_task_count) !== "0" ? styles.warnText : undefined}>
              未结算 <span className="num">{countText(jsSummary.unsettled_task_count)}</span>
            </span>
          </div>
          <p className={styles.muted}>
            计数覆盖全部引用该固定正文引用的采集任务；额度分配、缺额结项与取消释放仍以采集任务记录为准，
            本页只读、不推算也不改写。
          </p>
          {bTruncated && (
            <p className={styles.warnLine}>
              明细已截断：只列出前 {nMaxItems} 个任务，另有任务未在此显示；上方计数仍覆盖全部任务。
            </p>
          )}
          {bTruncatedUnknown && (
            <p className={styles.muted}>服务端未说明明细是否截断：下方明细可能不完整，请以上方计数为准。</p>
          )}
          {arrItems === null ? (
            <p className={styles.warnLine}>服务端未给出任务明细：只显示上方计数。</p>
          ) : arrItems.length === 0 ? (
            <p className={styles.muted}>当前没有引用该固定正文引用的采集任务。</p>
          ) : (
            <ul className={styles.workList}>
              {arrItems.map((item, i) => (
                <WorkItemRow key={`${text(obj(item).collection_task_id)}-${i}`} item={item} />
              ))}
            </ul>
          )}
          <p className={styles.muted}>
            采集任务编号可复制；当前路由没有「单个采集任务」地址，请复制编号后到「采集任务」页查看详情。
          </p>
        </>
      )}
    </div>
  );
}

export function ProposalBindingPanel({ plan }: { plan: ProposalBindingPlan | null }) {
  if (plan === null) return null;
  const jsBinding = obj(plan.proposal_binding);
  const jsRef = obj(plan.proposal_ref);
  const jsPlanRef = obj(plan.plan_ref);
  if (Object.keys(jsBinding).length === 0 && Object.keys(jsRef).length === 0) return null;
  const strDigest = text(jsBinding.proposal_digest);
  const strInputDigest = text(jsBinding.input_digest);
  const strObserved = text(jsBinding.observed_state_digest);
  const strPlanSha = text(jsPlanRef.sha256);
  const bCancelled = plan.status === "cancelled";
  return (
    <div className={styles.bindingPanel}>
      <div className={styles.sectionHead}>
        <h3 className={styles.subHead}>复采承诺绑定</h3>
        <span className={styles.badges}>
          <Badge tone="green">平台核验</Badge>
          {bCancelled && <Badge tone="gray">计划已取消</Badge>}
        </span>
      </div>
      <dl className={styles.bindRow}>
        <div>
          <dt>绑定任务×场景</dt>
          <dd>{text(jsBinding.task_id) || "未知"} / {text(jsBinding.scene_id) || "未知"}</dd>
        </div>
        <div>
          <dt>提案摘要</dt>
          <dd>{strDigest === "" ? "未知" : <CopyableId value={strDigest} head={16} label="提案摘要" />}</dd>
        </div>
        <div>
          <dt>输入摘要</dt>
          <dd>{strInputDigest === "" ? "未知" : <CopyableId value={strInputDigest} head={16} label="输入摘要" />}</dd>
        </div>
        <div>
          <dt>观察状态摘要</dt>
          <dd>{strObserved === "" ? "未知" : <CopyableId value={strObserved} head={16} label="观察状态摘要" />}</dd>
        </div>
        <div>
          <dt>建议数量（平台核验）</dt>
          <dd className="num">{countText(jsBinding.suggested_new_qualified_count)}</dd>
        </div>
        <div>
          <dt>复采目标（人工决定）</dt>
          <dd className="num">{countText(jsBinding.recollection_target)}</dd>
        </div>
        <div>
          <dt>采集指令（来自固定策略）</dt>
          <dd>{text(jsBinding.instruction) || "未知"}</dd>
        </div>
        <div>
          <dt>固定正文引用</dt>
          <dd>
            {strPlanSha === ""
              ? "未知（仅已确认版本提供）"
              : <CopyableId value={strPlanSha} head={16} label="计划正文摘要" />}
          </dd>
        </div>
      </dl>
      <p className={styles.muted}>
        承接提案的采集任务必须引用上面的固定正文引用与同一指令；额度分配、缺额结项与取消释放由采集任务记录，
        本页不改写、不推算，只在下方显示服务端给出的只读摘要。
      </p>
      {bCancelled && (
        <p className={styles.warnLine}>
          计划已取消：已占用的工作项与采集任务不会自动重新分配，需在采集任务侧处置。
        </p>
      )}
      <RecollectionWorkSummary summary={plan.recollection_work_items} />
    </div>
  );
}
