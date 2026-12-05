/**
 * 导入任务详情（§11.1、§11.2、§15.2 的 /lineage/imports/:id）。
 *
 * - 任务详情只含当前状态与计数；逐项结果另读 /items（分页）。
 * - 3 秒轮询只在 QUEUED/RUNNING；终态或离开立即停止，并在转为终态时重读逐项结果。
 * - 逐项同时展示 initial_status 与当前 status：引用补齐不回写首次结论。
 * - cancel/retry 是两个固定路由，均带 expected_revision 与理由；409 保留输入并刷新
 *   revision，供人复核后重新提交，不自动覆盖。
 */

import { useEffect, useRef, useState } from "react";
import type { ApiClient } from "../../api/client";
import {
  isLineageNotFound,
  lineageCurrentRevision,
  type LineageImportItem,
  type LineageImportTask,
  type LineageItemStatus,
} from "../../api/lineage";
import {
  createPollLoop,
  createRequestGeneration,
  evidenceHref,
  formatTimestamp,
  importCountsText,
  importProgressText,
  itemReasonLabel,
  itemStatusDiff,
  itemStatusLabel,
  kImportPollIntervalMs,
  applyPolledTask,
  mergeImportItems,
  shortHex,
  utf8ByteLength,
  shouldPollTask,
  taskActions,
  taskStateLabel,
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

const kItemStatuses: LineageItemStatus[] = [
  "accepted",
  "already_received",
  "pending_reference",
  "invalid",
  "conflict",
  "unsupported",
  "canceled",
];

/**
 * 导入任务详情页。
 *
 * @param api 既有客户端（只用于权限提示）。
 * @param lineage 连接/会话上下文。
 * @param importId 32 位小写十六进制 import_id。
 */
export function LineageImportDetailPage({
  api,
  lineage,
  importId,
}: {
  api: ApiClient;
  lineage: LineagePageContext;
  importId: string;
}) {
  const client = useLineageClient(lineage);
  const cap = useLineageCapability(client);
  const [task, setTask] = useState<LineageImportTask | null>(null);
  const [loading, setLoading] = useState(true);
  const [error, setError] = useState<unknown>(null);
  const [nTaskReload, setNTaskReload] = useState(0);
  const taskGen = useRef(createRequestGeneration());
  const pollGen = useRef(createRequestGeneration());

  const [items, setItems] = useState<LineageImportItem[]>([]);
  const [itemsLoading, setItemsLoading] = useState(true);
  const [itemsError, setItemsError] = useState<unknown>(null);
  const [itemsPageError, setItemsPageError] = useState<unknown>(null);
  const [itemsCursor, setItemsCursor] = useState<string | null>(null);
  const [itemsMoreLoading, setItemsMoreLoading] = useState(false);
  const [statusFilter, setStatusFilter] = useState<"" | LineageItemStatus>("");
  const [nItemsReload, setNItemsReload] = useState(0);
  const itemsGen = useRef(createRequestGeneration());

  const [reason, setReason] = useState("");
  const [actionBusy, setActionBusy] = useState(false);
  const [actionError, setActionError] = useState<unknown>(null);
  const [actionNotice, setActionNotice] = useState<string | null>(null);

  useEffect(() => {
    const token = taskGen.current.begin();
    let bCancelled = false;
    setLoading(true);
    setError(null);
    client
      .getImport(importId)
      .then((next) => {
        if (bCancelled || !taskGen.current.isCurrent(token)) return;
        setTask(next);
        setLoading(false);
      })
      .catch((e: unknown) => {
        if (bCancelled || !taskGen.current.isCurrent(token)) return;
        setError(e);
        setLoading(false);
      });
    return () => {
      bCancelled = true;
    };
  }, [client, importId, nTaskReload]);

  useEffect(() => {
    const token = itemsGen.current.begin();
    let bCancelled = false;
    setItemsLoading(true);
    setItemsError(null);
    setItemsPageError(null);
    setItems([]);
    setItemsCursor(null);
    client
      .listImportItems(importId, { status: statusFilter || undefined })
      .then((list) => {
        if (bCancelled || !itemsGen.current.isCurrent(token)) return;
        setItems(list.items);
        setItemsCursor(list.next_cursor);
        setItemsLoading(false);
      })
      .catch((e: unknown) => {
        if (bCancelled || !itemsGen.current.isCurrent(token)) return;
        setItemsError(e);
        setItemsLoading(false);
      });
    return () => {
      bCancelled = true;
    };
  }, [client, importId, statusFilter, nItemsReload]);

  // 轮询：只在活动态；转为终态时补一次逐项读取，停止后续轮询。
  const bActive = task !== null && shouldPollTask(task.state);
  // - 同一时刻只允许一个在途 tick：任务读得慢时不会排队叠加，也不会让两个响应的
  //   到达顺序决定界面（后到的旧 revision 被 applyPolledTask 拒绝）。
  // - 离开/终态时作废代际并清计时器；迟到响应不落地、不触发逐项重读。
  useEffect(() => {
    if (!bActive) return;
    const token = pollGen.current.begin();
    // 单飞与代际丢弃都在 createPollLoop 里：同时最多一个在途读取，交接任务后
    // 迟到响应不落地。
    const loop = createPollLoop<LineageImportTask>({
      intervalMs: kImportPollIntervalMs,
      isCurrent: () => pollGen.current.isCurrent(token),
      read: () => client.getImport(importId),
      onChange: (next) => {
        setTask((current) => applyPolledTask(current, next));
        // 读到终态就补一次逐项读取（引用补齐会改 current_status）；再读一次不会
        // 掩盖问题，重复触发只是多一次同一页的 GET。
        if (!shouldPollTask(next.state)) setNItemsReload((n) => n + 1);
      },
      // 轮询失败保留当前任务状态；下一次 tick 再试。
      onError: () => undefined,
    });
    return () => {
      loop.stop();
      pollGen.current.begin();
    };
  }, [bActive, client, importId]);

  const bCanManage = api.isAdmin || api.hasPermission("data.manage");
  const actions = task !== null
    ? taskActions(task, { processingAllowed: cap.status.enabled })
    : { canCancel: false, cancelReason: null, canRetry: false, retryReason: null };

  const onAction = async (strAction: "cancel" | "retry") => {
    if (task === null) return;
    setActionError(null);
    setActionNotice(null);
    const strReason = reason.trim();
    if (!strReason) {
      setActionNotice("请填写理由（≤512 UTF-8 字节）；取消与重试都要求理由。");
      return;
    }
    if (utf8ByteLength(strReason) > 512) {
      setActionNotice("理由超过 512 UTF-8 字节，请缩短。");
      return;
    }
    setActionBusy(true);
    try {
      const body = { expected_revision: task.revision, reason: strReason };
      const next =
        strAction === "cancel"
          ? await client.cancelImport(importId, body)
          : await client.retryImport(importId, body);
      setTask(next);
      setActionNotice(strAction === "cancel" ? "已记录取消请求。" : "已提交基础设施重试。");
      setReason("");
    } catch (e) {
      // 409：保留理由输入；刷新 revision 供人确认后重提，不自动覆盖。
      setActionError(e);
      if (lineageCurrentRevision(e) !== null) {
        // 409 revision 过期：刷新服务端 revision，理由输入保留，由人复核后重提。
        setNTaskReload((n) => n + 1);
      }
      if (cap.status.state === "disabled") {
        setActionNotice("血缘能力已关闭：不能发起重试；取消历史任务仍允许。");
      }
    } finally {
      setActionBusy(false);
    }
  };

  const onMoreItems = async () => {
    if (itemsCursor === null) return;
    const token = itemsGen.current.begin();
    setItemsMoreLoading(true);
    try {
      const list = await client.listImportItems(importId, {
        status: statusFilter || undefined,
        cursor: itemsCursor,
      });
      if (!itemsGen.current.isCurrent(token)) return;
      setItems((current) => mergeImportItems(current, list.items));
      setItemsCursor(list.next_cursor);
    } catch (e) {
      if (!itemsGen.current.isCurrent(token)) return;
      setItemsPageError(e);
    } finally {
      if (itemsGen.current.isCurrent(token)) setItemsMoreLoading(false);
    }
  };

  const header = (
    <div className="page-head">
      <h1>导入任务</h1>
      <p className="lede">
        任务状态与逐项结果分开读取；202 只表示任务已被接受。逐项 initial_status 保留首次结论，
        当前 status 表示后来补齐引用或处理后的值。
      </p>
      <p className={styles.codeLine}>
        <a href="#/lineage/imports">← 导入任务列表</a>
        {" · "}
        <a href="#/lineage">查询入口</a>
      </p>
    </div>
  );

  if (loading && task === null) {
    return (
      <div className={`page ${styles.page}`}>
        {header}
        <LoadingCard text="正在读取导入任务…" />
      </div>
    );
  }

  if (error !== null) {
    return (
      <div className={`page ${styles.page}`}>
        {header}
        {isLineageNotFound(error) && (
          <p className={styles.hint}>任务不存在或当前项目不可见（权限每次重新核验）。</p>
        )}
        <LineageErrorNotice
          error={error}
          title="读取导入任务失败"
          onRetry={() => setNTaskReload((n) => n + 1)}
        />
      </div>
    );
  }

  if (task === null) {
    return (
      <div className={`page ${styles.page}`}>
        {header}
        <p className={styles.hint}>没有任务数据。</p>
      </div>
    );
  }

  return (
    <div className={`page ${styles.page}`}>
      {header}
      <CapabilityBanner load={cap} />

      <section className="card" aria-labelledby="lineage-import-identity">
        <div className={styles.sectionHead}>
          <h2 id="lineage-import-identity">任务状态</h2>
          <Mark
            mark={{
              key: shouldPollTask(task.state)
                ? "pending"
                : task.state === "SUCCEEDED"
                  ? "known"
                  : task.state === "FAILED"
                    ? "conflict"
                    : "unknown",
              text: taskStateLabel(task.state),
            }}
          />
        </div>
        <p className={styles.codeLine}>{task.import_id}</p>
        <dl className={styles.formGrid}>
          <div>
            <dt className={styles.summaryLabel}>来源版本</dt>
            <dd className={styles.codeLine}>
              package {task.source_ref.package_id} v{task.source_ref.version}
              <div className={styles.subtle}>manifest {task.source_ref.manifest_digest}</div>
            </dd>
          </div>
          <div>
            <dt className={styles.summaryLabel}>transfer</dt>
            <dd>{task.transfer_id}</dd>
          </div>
          <div>
            <dt className={styles.summaryLabel}>进度</dt>
            <dd>{importProgressText(task)}</dd>
          </div>
          <div>
            <dt className={styles.summaryLabel}>revision</dt>
            <dd>{task.revision}</dd>
          </div>
          <div>
            <dt className={styles.summaryLabel}>创建 / 开始 / 完成</dt>
            <dd>
              {formatTimestamp(task.created_at)} / {formatTimestamp(task.started_at)} /{" "}
              {formatTimestamp(task.completed_at)}
            </dd>
          </div>
          <div>
            <dt className={styles.summaryLabel}>取消请求 / 最近错误</dt>
            <dd>
              {task.cancel_requested ? "已请求取消" : "未请求"} ·{" "}
              {task.last_error_code ?? "无"}
            </dd>
          </div>
        </dl>
        <p className={styles.hint}>首次 → 当前计数：{importCountsText(task)}</p>
        {bActive && (
          <p className={styles.hint} role="status">
            任务仍在排队/运行：每 3 秒刷新状态；终态后自动停止。
          </p>
        )}
      </section>

      <section className="card" aria-labelledby="lineage-import-actions">
        <div className={styles.sectionHead}>
          <h2 id="lineage-import-actions">任务动作</h2>
          <span className={styles.hint}>
            cancel 与 retry 是两个固定路由；均以 expected_revision 做 CAS，并必填理由。
          </span>
        </div>
        {!bCanManage && (
          <p className={styles.notice}>需要「数据管理」（data.manage）权限才能取消或重试任务。</p>
        )}
        <form
          onSubmit={(event) => {
            event.preventDefault();
            void onAction("cancel");
          }}
        >
          <label className={styles.field}>
            <span>理由（必填，≤512 UTF-8 字节）</span>
            <textarea
              value={reason}
              disabled={!bCanManage || actionBusy}
              onChange={(event) => setReason(event.target.value)}
            />
          </label>
          <div className={styles.actions}>
            <button
              type="submit"
              disabled={!bCanManage || actionBusy || !actions.canCancel}
              title={actions.cancelReason ?? undefined}
            >
              请求取消
            </button>
            <button
              type="button"
              disabled={!bCanManage || actionBusy || !actions.canRetry}
              title={actions.retryReason ?? undefined}
              onClick={() => void onAction("retry")}
            >
              基础设施重试
            </button>
            <span className={styles.hint}>
              {!actions.canCancel && actions.cancelReason !== null
                ? `取消：${actions.cancelReason}`
                : "取消：记录请求后由维护轮收束，已提交事实保留。"}
              {" "}
              {!actions.canRetry && actions.retryReason !== null
                ? `重试：${actions.retryReason}`
                : "重试：只重建可重试的基础设施失败。"}
            </span>
          </div>
        </form>
        {actionNotice !== null && <p className={styles.notice}>{actionNotice}</p>}
        {actionError !== null && (
          <LineageErrorNotice error={actionError} title="任务动作失败（输入已保留）" />
        )}
      </section>

      <section className="card" aria-labelledby="lineage-import-items">
        <div className={styles.sectionHead}>
          <h2 id="lineage-import-items">逐项结果</h2>
          <label className={styles.field}>
            <span>状态过滤</span>
            <select
              value={statusFilter}
              onChange={(event) => setStatusFilter(event.target.value as "" | LineageItemStatus)}
            >
              <option value="">全部状态</option>
              {kItemStatuses.map((strStatus) => (
                <option value={strStatus} key={strStatus}>
                  {itemStatusLabel(strStatus)}
                </option>
              ))}
            </select>
          </label>
        </div>
        {itemsLoading ? (
          <LoadingCard text="正在读取逐项结果…" />
        ) : itemsError !== null ? (
          <LineageErrorNotice
            error={itemsError}
            title="读取逐项结果失败"
            onRetry={() => setNItemsReload((n) => n + 1)}
          />
        ) : items.length === 0 ? (
          <p className={styles.hint}>该过滤条件下没有逐项记录。</p>
        ) : (
          <div className={styles.tableWrap}>
            <table className="list">
              <caption className="visually-hidden">逐项结果：首次状态、当前状态与证据</caption>
              <thead>
                <tr>
                  <th scope="col">#</th>
                  <th scope="col">record_type / record_id</th>
                  <th scope="col">首次 → 当前</th>
                  <th scope="col">原因</th>
                  <th scope="col">证据 / 登记水位</th>
                  <th scope="col">摘要</th>
                </tr>
              </thead>
              <tbody>
                {items.map((item) => {
                  const diff = itemStatusDiff(item);
                  return (
                    <tr key={item.index_ordinal}>
                      <td>{item.index_ordinal}</td>
                      <td>
                        <div>{item.record_type}</div>
                        <div className={styles.codeLine}>{item.record_id}</div>
                      </td>
                      <td>
                        <Mark
                          mark={{
                            key:
                              item.status === "accepted" || item.status === "already_received"
                                ? "known"
                                : item.status === "conflict"
                                  ? "conflict"
                                  : item.status === "pending_reference"
                                    ? "pending"
                                    : "unknown",
                            text: diff.text,
                          }}
                        />
                      </td>
                      <td>{itemReasonLabel(item.reason_code)}</td>
                      <td>
                        {item.evidence_id === null ? (
                          <span className={styles.subtle}>未生成证据</span>
                        ) : (
                          <a href={evidenceHref(item.evidence_id)} title={item.evidence_id}>
                            {shortHex(item.evidence_id, 12)}
                          </a>
                        )}
                        <div className={styles.subtle}>
                          水位 {item.registration_seq ?? "未登记"} · revision {item.revision}
                        </div>
                      </td>
                      <td>
                        <span className={styles.codeLine}>
                          {item.record_sha256 === null ? "未知" : shortHex(item.record_sha256, 16)}
                        </span>
                      </td>
                    </tr>
                  );
                })}
              </tbody>
            </table>
          </div>
        )}
        {itemsPageError !== null && (
          <LineageErrorNotice error={itemsPageError} title="读取下一页失败（已载入的条目仍有效）" />
        )}
        <div className={styles.pager}>
          <button
            type="button"
            onClick={() => void onMoreItems()}
            disabled={itemsCursor === null || itemsMoreLoading}
          >
            {itemsMoreLoading ? "读取中…" : "继续读取下一页"}
          </button>
          <button
            type="button"
            onClick={() => setNItemsReload((n) => n + 1)}
            disabled={itemsLoading}
          >
            从第一页重读
          </button>
          <span className={styles.hint}>
            逐项按 index_ordinal 升序；引用补齐后 current status 可能变化，initial status 不回写。
          </span>
        </div>
      </section>
    </div>
  );
}
