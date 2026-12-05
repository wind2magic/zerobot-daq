/**
 * 矛盾列表与详情（§11.1、§12.4、§15.2 的 /lineage/conflicts[/:id]）。
 *
 * - 列表只读：按 OPEN/RESOLVED 过滤、游标分页；差异与双方依据在详情。
 * - 详情展示冲突原因、双方声明（variant）、处理历史；只有 data.manage 才出现处理表单。
 * - 提交 SELECT_DECLARATION（必须选中一个 record_sha256）或 REJECT_ALL；
 *   expected_revision 是 CAS，409 时保留理由输入、刷新 revision 供人复核后重提。
 * - 人工决定只改变新水位结论；旧报告不改写，另有“另查最新”入口。
 */

import { useEffect, useRef, useState } from "react";
import type { ApiClient } from "../../api/client";
import {
  isLineageNotFound,
  lineageCurrentRevision,
  type LineageConflictRecord,
  type LineageConflictVariant,
} from "../../api/lineage";
import {
  buildConflictResolution,
  canResolveConflict,
  conflictReasonLabel,
  conflictStateLabel,
  createRequestGeneration,
  decisionLabel,
  entityRefLabel,
  evidenceHref,
  fieldError,
  formatTimestamp,
  shortHex,
  type LineageFieldError,
} from "./model";
import {
  CapabilityBanner,
  LineageErrorNotice,
  LoadingCard,
  Mark,
  useLineageCapability,
  useLineageClient,
  type LineagePageContext,
} from "./shared";
import styles from "./lineage.module.css";

/**
 * 矛盾列表页（/lineage/conflicts）。
 *
 * @param lineage 连接/会话上下文。
 */
export function LineageConflictsPage({ lineage }: { lineage: LineagePageContext }) {
  const client = useLineageClient(lineage);
  const [stateFilter, setStateFilter] = useState<"" | "OPEN" | "RESOLVED">("");
  const [items, setItems] = useState<LineageConflictRecord[]>([]);
  const [nextCursor, setNextCursor] = useState<string | null>(null);
  const [loading, setLoading] = useState(true);
  const [loadingMore, setLoadingMore] = useState(false);
  const [error, setError] = useState<unknown>(null);
  const [pageError, setPageError] = useState<unknown>(null);
  const [nReload, setNReload] = useState(0);
  const genRef = useRef(createRequestGeneration());

  useEffect(() => {
    const token = genRef.current.begin();
    let bCancelled = false;
    setLoading(true);
    setError(null);
    setPageError(null);
    setItems([]);
    setNextCursor(null);
    client
      .listConflicts({ state: stateFilter || undefined })
      .then((list) => {
        if (bCancelled || !genRef.current.isCurrent(token)) return;
        setItems(list.items);
        setNextCursor(list.next_cursor);
        setLoading(false);
      })
      .catch((e: unknown) => {
        if (bCancelled || !genRef.current.isCurrent(token)) return;
        setError(e);
        setLoading(false);
      });
    return () => {
      bCancelled = true;
    };
  }, [client, stateFilter, nReload]);

  const onMore = async () => {
    if (nextCursor === null) return;
    const token = genRef.current.begin();
    setLoadingMore(true);
    try {
      const list = await client.listConflicts({
        state: stateFilter || undefined,
        cursor: nextCursor,
      });
      if (!genRef.current.isCurrent(token)) return;
      setItems((current) => {
        const map = new Map(current.map((item) => [item.conflict_id, item]));
        for (const item of list.items) map.set(item.conflict_id, item);
        return [...map.values()];
      });
      setNextCursor(list.next_cursor);
    } catch (e) {
      if (!genRef.current.isCurrent(token)) return;
      setPageError(e);
    } finally {
      if (genRef.current.isCurrent(token)) setLoadingMore(false);
    }
  };

  return (
    <div className={`page ${styles.page}`}>
      <div className="page-head">
        <h1>血缘矛盾</h1>
        <p className="lede">
          两个不可变声明对同一主体给出不同内容时进入矛盾组；冲突分支不作为无争议依据，
          也不进入报告的有效关系。列表按 (created_at, id) 升序，游标绑定项目与过滤条件。
        </p>
        <p className={styles.codeLine}>
          <a href="#/lineage">← 查询入口</a>
          {" · "}
          <a href="#/lineage/imports">导入任务</a>
        </p>
      </div>

      <section className="card" aria-labelledby="lineage-conflicts-list">
        <div className={styles.sectionHead}>
          <h2 id="lineage-conflicts-list">矛盾组</h2>
          <div className="row">
            <label className={styles.field}>
              <span>状态过滤</span>
              <select
                value={stateFilter}
                onChange={(event) =>
                  setStateFilter(event.target.value as "" | "OPEN" | "RESOLVED")
                }
              >
                <option value="">全部状态</option>
                <option value="OPEN">待处理</option>
                <option value="RESOLVED">已有处理决定</option>
              </select>
            </label>
            <button type="button" onClick={() => setNReload((n) => n + 1)} disabled={loading}>
              刷新
            </button>
          </div>
        </div>
        {loading ? (
          <LoadingCard text="正在读取矛盾列表…" />
        ) : error !== null ? (
          <LineageErrorNotice
            error={error}
            title="读取矛盾列表失败"
            onRetry={() => setNReload((n) => n + 1)}
          />
        ) : items.length === 0 ? (
          <p className={styles.hint}>该过滤条件下没有矛盾组。</p>
        ) : (
          <div className={styles.tableWrap}>
            <table className="list">
              <caption className="visually-hidden">矛盾组：主体、原因、声明数量与状态</caption>
              <thead>
                <tr>
                  <th scope="col">状态</th>
                  <th scope="col">主体</th>
                  <th scope="col">原因</th>
                  <th scope="col">声明数</th>
                  <th scope="col">revision / 创建时间</th>
                </tr>
              </thead>
              <tbody>
                {items.map((conflict) => (
                  <tr key={conflict.conflict_id}>
                    <td>
                      <Mark
                        mark={{
                          key: conflict.state === "OPEN" ? "pending" : "known",
                          text: conflictStateLabel(conflict.state),
                        }}
                      />
                    </td>
                    <td>
                      <a href={`#/lineage/conflicts/${conflict.conflict_id}`}>
                        {entityRefLabel(conflict.subject)}
                      </a>
                      <div className={styles.codeLine}>{shortHex(conflict.conflict_id, 16)}</div>
                    </td>
                    <td>{conflictReasonLabel(conflict.reason_code)}</td>
                    <td>{conflict.variants.length}</td>
                    <td>
                      revision {conflict.revision}
                      <div className={styles.subtle}>{formatTimestamp(conflict.created_at)}</div>
                    </td>
                  </tr>
                ))}
              </tbody>
            </table>
          </div>
        )}
        {pageError !== null && (
          <LineageErrorNotice error={pageError} title="读取下一页失败（已载入的条目仍有效）" />
        )}
        <div className={styles.pager}>
          <button
            type="button"
            onClick={() => void onMore()}
            disabled={nextCursor === null || loadingMore}
          >
            {loadingMore ? "读取中…" : "继续读取下一页"}
          </button>
          <button type="button" onClick={() => setNReload((n) => n + 1)} disabled={loading}>
            从第一页重读
          </button>
          <span className={styles.hint}>
            {nextCursor === null
              ? "已到列表末尾；空页也可能带 next_cursor（服务端扫描预算触顶）。"
              : "还有后续页；状态字段是当前读取值，不是历史快照。"}
          </span>
        </div>
      </section>
    </div>
  );
}

/**
 * 矛盾详情页（/lineage/conflicts/:id）。
 *
 * @param api 既有客户端（权限判断）。
 * @param lineage 连接/会话上下文。
 * @param conflictId 32 位小写十六进制 conflict_id。
 */
export function LineageConflictDetailPage({
  api,
  lineage,
  conflictId,
}: {
  api: ApiClient;
  lineage: LineagePageContext;
  conflictId: string;
}) {
  const client = useLineageClient(lineage);
  const cap = useLineageCapability(client);
  const [conflict, setConflict] = useState<LineageConflictRecord | null>(null);
  const [loading, setLoading] = useState(true);
  const [error, setError] = useState<unknown>(null);
  const [nReload, setNReload] = useState(0);
  const genRef = useRef(createRequestGeneration());

  const [decision, setDecision] = useState<"SELECT_DECLARATION" | "REJECT_ALL">("SELECT_DECLARATION");
  const [selectedSha, setSelectedSha] = useState("");
  const [reason, setReason] = useState("");
  const [formErrors, setFormErrors] = useState<LineageFieldError[]>([]);
  const [actionBusy, setActionBusy] = useState(false);
  const [actionError, setActionError] = useState<unknown>(null);
  const [actionNotice, setActionNotice] = useState<string | null>(null);
  const actionGen = useRef(createRequestGeneration());

  useEffect(() => {
    const token = genRef.current.begin();
    let bCancelled = false;
    setLoading(true);
    setError(null);
    client
      .getConflict(conflictId)
      .then((next) => {
        if (bCancelled || !genRef.current.isCurrent(token)) return;
        setConflict(next);
        setLoading(false);
      })
      .catch((e: unknown) => {
        if (bCancelled || !genRef.current.isCurrent(token)) return;
        setError(e);
        setLoading(false);
      });
    return () => {
      bCancelled = true;
    };
  }, [client, conflictId, nReload]);

  useEffect(() => {
    if (conflict === null) return;
    setSelectedSha((current) =>
      current !== "" ? current : (conflict.variants[0]?.record_sha256 ?? ""),
    );
  }, [conflict]);

  const bCanManage = api.isAdmin || api.hasPermission("data.manage");
  const bCapabilityReady = cap.status.state === "ready" && cap.status.enabled;
  const actionState = conflict !== null ? canResolveConflict(conflict, bCanManage) : { allowed: false, reason: null };
  const strBlockedReason = !actionState.allowed
    ? actionState.reason
    : cap.status.state === "loading"
      ? "正在读取血缘能力：暂不提交写操作。"
      : cap.status.state === "unavailable"
        ? "无法读取血缘能力：不确定当前开关状态，暂不提交写操作。"
        : !bCapabilityReady
          ? "血缘能力已关闭：不能提交新的人工处理决定；历史决定仍可查看。"
          : null;

  const onSubmit = async () => {
    if (conflict === null) return;
    setFormErrors([]);
    setActionError(null);
    setActionNotice(null);
    const result = buildConflictResolution({
      expectedRevision: conflict.revision,
      decision,
      selectedRecordSha256: decision === "SELECT_DECLARATION" ? selectedSha : null,
      reason,
    });
    if (!result.ok) {
      setFormErrors(result.errors);
      return;
    }
    if (
      decision === "SELECT_DECLARATION" &&
      !conflict.variants.some((variant) => variant.record_sha256 === selectedSha)
    ) {
      setFormErrors([
        { field: "selectedRecordSha256", message: "所选摘要不属于本矛盾组的任何声明" },
      ]);
      return;
    }
    const token = actionGen.current.begin();
    setActionBusy(true);
    try {
      const next = await client.resolveConflict(conflictId, result.body);
      if (!actionGen.current.isCurrent(token)) return;
      setConflict(next);
      setReason("");
      setActionNotice("已记录人工处理决定（新 revision）；旧报告不重写，如需最新结论请另发新查询。");
    } catch (e) {
      if (!actionGen.current.isCurrent(token)) return;
      // 409：保留理由与选择，刷新冲突（含 revision）供人复核；不自动重提。
      setActionError(e);
      if (lineageCurrentRevision(e) !== null) setNReload((n) => n + 1);
    } finally {
      if (actionGen.current.isCurrent(token)) setActionBusy(false);
    }
  };

  const header = (
    <div className="page-head">
      <h1>矛盾详情</h1>
      <p className="lede">
        差异双方都是已登记的外部声明；人工决定只表示当前采用哪一声明，不把文件校验提升为
        真实训练/加载的独立认证。
      </p>
      <p className={styles.codeLine}>
        <a href="#/lineage/conflicts">← 矛盾列表</a>
        {" · "}
        <a href="#/lineage">查询入口</a>
      </p>
    </div>
  );

  if (loading && conflict === null) {
    return (
      <div className={`page ${styles.page}`}>
        {header}
        <LoadingCard text="正在读取矛盾详情…" />
      </div>
    );
  }

  if (error !== null) {
    return (
      <div className={`page ${styles.page}`}>
        {header}
        {isLineageNotFound(error) && (
          <p className={styles.hint}>矛盾组不存在或当前项目不可见（权限每次重新核验）。</p>
        )}
        <LineageErrorNotice
          error={error}
          title="读取矛盾详情失败"
          onRetry={() => setNReload((n) => n + 1)}
        />
      </div>
    );
  }

  if (conflict === null) {
    return (
      <div className={`page ${styles.page}`}>
        {header}
        <p className={styles.hint}>没有矛盾数据。</p>
      </div>
    );
  }

  return (
    <div className={`page ${styles.page}`}>
      {header}
      <CapabilityBanner load={cap} />

      <section className="card" aria-labelledby="lineage-conflict-identity">
        <div className={styles.sectionHead}>
          <h2 id="lineage-conflict-identity">矛盾组</h2>
          <Mark
            mark={{
              key: conflict.state === "OPEN" ? "pending" : "known",
              text: conflictStateLabel(conflict.state),
            }}
          />
        </div>
        <p className={styles.codeLine}>{conflict.conflict_id}</p>
        <dl className={styles.formGrid}>
          <div>
            <dt className={styles.summaryLabel}>主体</dt>
            <dd>{entityRefLabel(conflict.subject)}</dd>
          </div>
          <div>
            <dt className={styles.summaryLabel}>原因</dt>
            <dd>{conflictReasonLabel(conflict.reason_code)}</dd>
          </div>
          <div>
            <dt className={styles.summaryLabel}>revision / 创建时间</dt>
            <dd>
              {conflict.revision} · {formatTimestamp(conflict.created_at)}
            </dd>
          </div>
          <div>
            <dt className={styles.summaryLabel}>声明数量</dt>
            <dd>{conflict.variants.length}</dd>
          </div>
        </dl>
        <p className={styles.hint}>
          冲突分支不进入报告 edges、路径与计数；某条关系有争议不会自动污染两端实体。
          管理员处理只改变新水位的结论，旧报告保持原摘要。
        </p>
      </section>

      <section className="card" aria-labelledby="lineage-conflict-variants">
        <div className={styles.sectionHead}>
          <h2 id="lineage-conflict-variants">双方依据</h2>
          <span className={styles.hint}>每个 variant 是同一主体的一份不可变声明。</span>
        </div>
        <ul className={styles.variantList}>
          {conflict.variants.map((variant: LineageConflictVariant) => {
            const bSelected = decision === "SELECT_DECLARATION" && selectedSha === variant.record_sha256;
            return (
              <li
                key={`${variant.record_sha256}|${variant.evidence_id}`}
                className={`${styles.variantItem} ${bSelected ? styles.variantSelected : ""}`}
              >
                <div className={styles.markRow}>
                  <label className={styles.checkItem}>
                    <input
                      type="radio"
                      name="lineage-conflict-variant"
                      checked={bSelected}
                      disabled={strBlockedReason !== null || actionBusy}
                      onChange={() => {
                        setDecision("SELECT_DECLARATION");
                        setSelectedSha(variant.record_sha256);
                      }}
                    />
                    <span>采用此声明</span>
                  </label>
                  <span className={styles.codeLine}>record_id {variant.record_id}</span>
                </div>
                <div className={styles.codeLine}>sha256 {variant.record_sha256}</div>
                <div className={styles.subtle}>
                  生产者 {variant.producer.component} · 版本 {variant.producer.version}
                </div>
                <div>
                  <a href={evidenceHref(variant.evidence_id)} title={variant.evidence_id}>
                    证据 {shortHex(variant.evidence_id, 16)}
                  </a>
                </div>
              </li>
            );
          })}
        </ul>
      </section>

      <section className="card" aria-labelledby="lineage-conflict-resolve">
        <div className={styles.sectionHead}>
          <h2 id="lineage-conflict-resolve">人工处理</h2>
          <span className={styles.hint}>
            只有 data.manage 才有处理权限；提交使用当前 revision 做 CAS。
          </span>
        </div>
        {strBlockedReason !== null && <p className={styles.notice}>{strBlockedReason}</p>}
        <fieldset disabled={strBlockedReason !== null || actionBusy}>
          <legend className={styles.hint}>决定</legend>
          <div className={styles.checkRow}>
            <label className={styles.checkItem}>
              <input
                type="radio"
                name="lineage-conflict-decision"
                checked={decision === "SELECT_DECLARATION"}
                onChange={() => setDecision("SELECT_DECLARATION")}
              />
              <span>{decisionLabel("SELECT_DECLARATION")}</span>
            </label>
            <label className={styles.checkItem}>
              <input
                type="radio"
                name="lineage-conflict-decision"
                checked={decision === "REJECT_ALL"}
                onChange={() => setDecision("REJECT_ALL")}
              />
              <span>{decisionLabel("REJECT_ALL")}</span>
            </label>
          </div>
          <label className={styles.field}>
            <span>理由（必填，≤512 UTF-8 字节）</span>
            <textarea
              value={reason}
              disabled={strBlockedReason !== null || actionBusy}
              onChange={(event) => setReason(event.target.value)}
            />
            {fieldError(formErrors, "reason") !== null && (
              <span className={styles.fieldError}>{fieldError(formErrors, "reason")}</span>
            )}
          </label>
          {decision === "SELECT_DECLARATION" && selectedSha === "" && (
            <p className={styles.fieldError}>请先在双方依据中选择一份声明。</p>
          )}
          <div className={styles.actions}>
            <button
              type="button"
              onClick={() => void onSubmit()}
              disabled={strBlockedReason !== null || actionBusy}
            >
              {actionBusy ? "提交中…" : "提交处理决定"}
            </button>
            <span className={styles.hint}>
              当前 revision {conflict.revision}；提交成功后服务端填 actor/time 与
              resolution_revision，旧决定保留在历史中。
            </span>
          </div>
        </fieldset>
        {fieldError(formErrors, "selectedRecordSha256") !== null && (
          <p className={styles.fieldError}>{fieldError(formErrors, "selectedRecordSha256")}</p>
        )}
        {fieldError(formErrors, "expectedRevision") !== null && (
          <p className={styles.fieldError}>{fieldError(formErrors, "expectedRevision")}</p>
        )}
        {actionNotice !== null && (
          <p className={`${styles.notice} ${styles.noticeOk}`} role="status">
            {actionNotice}
          </p>
        )}
        {actionError !== null && (
          <LineageErrorNotice
            error={actionError}
            title="处理失败（理由与选择已保留；revision 已刷新时请复核后重提）"
          />
        )}
      </section>

      <section className="card" aria-labelledby="lineage-conflict-history">
        <div className={styles.sectionHead}>
          <h2 id="lineage-conflict-history">处理历史</h2>
          <span className={styles.hint}>每次决定是新 revision；旧决定不会删除。</span>
        </div>
        {conflict.history.length === 0 ? (
          <p className={styles.hint}>还没有人工处理决定。</p>
        ) : (
          <div className={styles.tableWrap}>
            <table className="list">
              <caption className="visually-hidden">矛盾处理历史：revision、决定、所选摘要、理由与登记水位</caption>
              <thead>
                <tr>
                  <th scope="col">revision</th>
                  <th scope="col">决定</th>
                  <th scope="col">所选声明</th>
                  <th scope="col">理由</th>
                  <th scope="col">操作者 / 时间</th>
                  <th scope="col">登记水位</th>
                </tr>
              </thead>
              <tbody>
                {conflict.history.map((entry) => (
                  <tr key={`${entry.revision}|${entry.registration_seq}`}>
                    <td>{entry.revision}</td>
                    <td>{decisionLabel(entry.decision)}</td>
                    <td className={styles.codeLine}>
                      {entry.selected_record_sha256 === null
                        ? "无（REJECT_ALL）"
                        : shortHex(entry.selected_record_sha256, 16)}
                    </td>
                    <td>{entry.reason}</td>
                    <td>
                      {entry.actor_id}
                      <div className={styles.subtle}>{formatTimestamp(entry.recorded_at)}</div>
                    </td>
                    <td>{entry.registration_seq}</td>
                  </tr>
                ))}
              </tbody>
            </table>
          </div>
        )}
        <p className={styles.hint}>
          需要最新结论时另发新查询：人工处理只产生新水位；“另查最新”不会把旧报告改成新结果。
        </p>
        <div className={styles.actions}>
          <a href="#/lineage">另查最新（新查询）</a>
        </div>
      </section>
    </div>
  );
}
