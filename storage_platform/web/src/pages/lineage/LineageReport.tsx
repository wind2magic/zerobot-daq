/**
 * 固定报告页（§7.1、§15.2 的 /lineage/queries/:id）。
 *
 * - 报告一经生成即固定：分页按 cursor 续读，不重查图；切报告/重读开启新请求代际。
 * - 节点/关系/缺口/影响四张表共用同一 query_id 与权限；端点可落在其他页，
 *   客户端按 node_id / relation_id 合并，不从当前页推算总量。
 * - 未知/待补证/冲突/声明/已确认使用全部用文字标记；截断与资料缺口分开说明。
 * - 边界节点可“以相同水位另查”：新报告单独展示，不与本报告合并计数。
 * - 导出走带认证/项目头的受控请求再下载字节（裸 `<a download>` 带不上项目头，
 *   401/403/410 只会得到浏览器错误页）；导出沿用同一水位与条件，是固定报告 +
 *   当前可读性覆层，不重跑最新结果。
 * - 报告清理（purge）只对有 data.manage 的账号显示，必须确认并填理由；成功后本页
 *   变为 410 状态，另发新查询仍受 capability 门控。
 */

import { useEffect, useMemo, useRef, useState } from "react";
import {
  freshLineageKey,
  isLineageNotFound,
  isLineageQueryPurged,
  lineageCurrentRevision,
  type LineageEntityRef,
  type LineageExportFormat,
  type LineageQueryPage,
  type LineageQueryTombstone,
  type LineageTaskAction,
} from "../../api/lineage";
import {
  availabilityLabel,
  beginLineageAction,
  buildPurgeAction,
  purgeActionBodyEquals,
  shouldReuseActionKeyOnError,
  classificationLabel,
  classificationMarkKey,
  coverageNotice,
  createRequestGeneration,
  directionLabel,
  directionNotice,
  entityRefLabel,
  evidenceHref,
  formatTimestamp,
  gapMarker,
  inputRoleLabel,
  loadedCounts,
  mergeQueryPages,
  nodeStateMarker,
  pathText,
  purposeLabel,
  queryExportFilename as exportFilename,
  relationTypeLabel,
  reportIdentityText,
  runtimeBasisLabel,
  shortHex,
  trainingBasisLabel,
  truncationNotice,
  usageEvidence,
  usageSummary,
  type MergedQueryReport,
} from "./model";
import {
  CountGrid,
  CursorPager,
  LineageErrorNotice,
  LoadingCard,
  Mark,
  useLineageClient,
  type LineagePageContext,
} from "./shared";
import styles from "./lineage.module.css";

/**
 * 报告页。
 *
 * @param lineage 连接/会话上下文。
 * @param queryId 32 位小写十六进制 query_id（App 路由已校验）。
 * @param onOpenQuery 以新 root/水位另查后打开新报告。
 */
export function LineageReportPage({
  lineage,
  queryId,
  onOpenQuery,
}: {
  lineage: LineagePageContext;
  queryId: string;
  onOpenQuery: (strQueryId: string) => void;
}) {
  const client = useLineageClient(lineage);
  const [pages, setPages] = useState<LineageQueryPage[]>([]);
  const [loading, setLoading] = useState(true);
  const [loadingMore, setLoadingMore] = useState(false);
  const [error, setError] = useState<unknown>(null);
  const [pageError, setPageError] = useState<unknown>(null);
  const [nReload, setNReload] = useState(0);
  const [requeryingKey, setRequeryingKey] = useState<string | null>(null);
  const [requeryError, setRequeryError] = useState<unknown>(null);
  const loadGen = useRef(createRequestGeneration());
  const requeryGen = useRef(createRequestGeneration());
  const exportGen = useRef(createRequestGeneration());

  // 导出：受控请求取字节再下载（不用裸链接），失败按 §11.2 的 code 提示。
  const [exporting, setExporting] = useState<LineageExportFormat | null>(null);
  const [exportError, setExportError] = useState<unknown>(null);
  const [exportNotice, setExportNotice] = useState<string | null>(null);

  // 清理：只对 data.manage 显示；必须确认 + 理由 + 读到 revision。
  const [purgeOpen, setPurgeOpen] = useState(false);
  const [purgeReason, setPurgeReason] = useState("");
  const [purgeError, setPurgeError] = useState<unknown>(null);
  const [purgeFieldError, setPurgeFieldError] = useState<string | null>(null);
  const [purging, setPurging] = useState(false);
  const [tombstone, setTombstone] = useState<LineageQueryTombstone | null>(null);
  const purgeGen = useRef(createRequestGeneration());
  // 幂等键与"它对应哪次请求体"一起保存：网络失败后可复用同一键，但**仅当**待重试的
  // 请求体逐字段相同（reason 被人工改过 = 新意图，必须换新键，否则服务端会按旧指纹
  // 重放旧清理意图，人以为改了理由实际没生效）。
  const purgeKeyRef = useRef<{ key: string; body: LineageTaskAction } | null>(null);

  useEffect(() => {
    const token = loadGen.current.begin();
    let bCancelled = false;
    setLoading(true);
    setLoadingMore(false);
    setError(null);
    setPageError(null);
    setPages([]);
    client
      .getQueryPage(queryId)
      .then((page) => {
        if (bCancelled || !loadGen.current.isCurrent(token)) return;
        setPages([page]);
        setLoading(false);
      })
      .catch((e: unknown) => {
        if (bCancelled || !loadGen.current.isCurrent(token)) return;
        setError(e);
        setLoading(false);
      });
    return () => {
      bCancelled = true;
    };
  }, [client, queryId, nReload]);

  // 离开报告页后不再因另查响应触发导航，也不再把迟到导出/清理结果落地。
  useEffect(
    () => () => {
      requeryGen.current.begin();
      exportGen.current.begin();
      purgeGen.current.begin();
    },
    [],
  );

  const merged = useMemo<MergedQueryReport | null>(
    () => (pages.length > 0 ? mergeQueryPages(pages) : null),
    [pages],
  );
  const nodeIndex = useMemo(() => {
    const map = new Map<string, { label: string; state: string }>();
    for (const node of merged?.nodes ?? []) {
      map.set(node.node_id, { label: entityRefLabel(node.ref), state: node.state });
    }
    return map;
  }, [merged]);

  const onMore = async () => {
    if (merged === null || merged.nextCursor === null) return;
    const token = loadGen.current.begin();
    setLoadingMore(true);
    setPageError(null);
    try {
      const next = await client.getQueryPage(queryId, { cursor: merged.nextCursor });
      if (!loadGen.current.isCurrent(token)) return;
      setPages((current) => [...current, next]);
    } catch (e) {
      if (!loadGen.current.isCurrent(token)) return;
      setPageError(e);
    } finally {
      if (loadGen.current.isCurrent(token)) setLoadingMore(false);
    }
  };

  /**
   * 以某个节点为 root、相同水位/用途另发查询。
   *
   * 旧报告不因新报告改变；新报告单独计数（§13.1、§15.2）。
   */
  const onRequery = async (ref: LineageEntityRef) => {
    if (merged === null) return;
    const token = requeryGen.current.begin();
    const strKey = entityRefLabel(ref);
    setRequeryingKey(strKey);
    setRequeryError(null);
    try {
      const body = {
        root: ref,
        purposes: merged.purposes,
        as_of_registration_seq: merged.asOfRegistrationSeq,
      };
      const strKey = freshLineageKey(merged.direction === "TRACE" ? "trace" : "impact");
      const page =
        merged.direction === "TRACE"
          ? await client.trace(body, { idempotencyKey: strKey })
          : await client.impact(body, { idempotencyKey: strKey });
      if (!requeryGen.current.isCurrent(token)) return;
      onOpenQuery(page.query_id);
    } catch (e) {
      if (!requeryGen.current.isCurrent(token)) return;
      setRequeryError(e);
    } finally {
      if (requeryGen.current.isCurrent(token)) setRequeryingKey(null);
    }
  };

  const bCanManage = lineage.hasPermission?.("data.manage") ?? false;
  // 清理的 CAS 基准是 query_page 的必需字段 revision（$defs/revision，服务端固定为 1），
  // 不是客户端自造的版本号：只读已载入页合并出的 merged.revision。
  // 页间 revision 不一致/缺失时 merged.revision 为 null —— 不发 CAS，等重读后再清理。
  // 409 lineage_revision_conflict 时按服务端 current_revision 重读，重读后的页 revision
  // 就是新基准；本页不缓存在别处，避免越过服务端页面自造 CAS 值。
  const nPurgeRevision = merged !== null ? merged.revision : null;

  /** 触发浏览器下载：把取回的字节包成 Blob，用一次性对象 URL 命名保存。 */
  const saveExport = (result: {
    body: Uint8Array;
    fileName: string | null;
    contentType: string | null;
  }, strFormat: LineageExportFormat) => {
    const strName =
      result.fileName ??
      exportFilename(merged?.queryId ?? queryId, merged?.asOfRegistrationSeq ?? 0, strFormat);
    const strType =
      result.contentType ??
      (strFormat === "csv" ? "text/csv; charset=utf-8" : "application/json; charset=utf-8");
    // 复制到独立 ArrayBuffer：Blob 不接受可能共享 backend 的视图类型。
    const bufBody = new Uint8Array(result.body).buffer as ArrayBuffer;
    const blob = new Blob([bufBody], { type: strType });
    const strUrl = URL.createObjectURL(blob);
    const anchor = document.createElement("a");
    anchor.href = strUrl;
    anchor.download = strName;
    anchor.rel = "noreferrer";
    document.body.appendChild(anchor);
    anchor.click();
    anchor.remove();
    // 立刻回收对象 URL：<a download> 已开始取数据，不需要保留。
    setTimeout(() => URL.revokeObjectURL(strUrl), 0);
  };

  const onExport = async (strFormat: LineageExportFormat) => {
    if (exporting !== null) return;
    const token = exportGen.current.begin();
    setExporting(strFormat);
    setExportError(null);
    setExportNotice(null);
    try {
      const result = await client.exportQuery(queryId, strFormat);
      if (!exportGen.current.isCurrent(token)) return;
      saveExport(result, strFormat);
      setExportNotice(
        `已开始下载 ${result.fileName ?? "导出文件"}（字节由服务端按固定报告生成；服务端文件名${
          result.fromServerFileName ? "取自 Content-Disposition" : "缺失，按 §17.6 规则本地命名"
        }）。`,
      );
    } catch (e) {
      if (!exportGen.current.isCurrent(token)) return;
      setExportError(e);
    } finally {
      if (exportGen.current.isCurrent(token)) setExporting(null);
    }
  };

  const onPurge = async () => {
    if (nPurgeRevision === null || purging) return;
    setPurgeError(null);
    setPurgeFieldError(null);
    const built = buildPurgeAction({ expectedRevision: nPurgeRevision, reason: purgeReason });
    if (!built.ok) {
      setPurgeFieldError(built.errors[0]?.message ?? "清理参数不合法");
      return;
    }
    const token = purgeGen.current.begin();
    setPurging(true);
    // 同 body → 复用上次网络失败保留的键（响应丢失重放同一意图）；body 不同 → 新意图。
    const jsPending = purgeKeyRef.current;
    const strKey =
      jsPending !== null && purgeActionBodyEquals(jsPending.body, built.body)
        ? jsPending.key
        : beginLineageAction("purge");
    purgeKeyRef.current = { key: strKey, body: built.body };
    const nRevisionUsed = nPurgeRevision;
    try {
      const next = await client.purgeQuery(queryId, built.body, strKey);
      if (!purgeGen.current.isCurrent(token)) return;
      setTombstone(next);
      setPurgeOpen(false);
      setPurgeReason("");
      purgeKeyRef.current = null;
    } catch (e) {
      if (!purgeGen.current.isCurrent(token)) return;
      setPurgeError(e);
      // 响应丢失/瞬时失败：保留同一个键，由人确认后再提交（不自动重放写请求）。
      if (!shouldReuseActionKeyOnError(e)) purgeKeyRef.current = null;
      // 409 lineage_revision_conflict：服务端 current_revision 与本页基准不同时代次已变，
      // 重读页面拿到新 revision 作下次 CAS 基准；同值说明本次请求本身失败，重读无益。
      // 不自动重放清理请求：仍需人再确认一次。
      const nCurrent = lineageCurrentRevision(e);
      if (nCurrent !== null && nCurrent !== nRevisionUsed) setNReload((n) => n + 1);
    } finally {
      if (purgeGen.current.isCurrent(token)) setPurging(false);
    }
  };

  const header = (
    <div className="page-head">
      <h1>血缘报告</h1>
      <p className="lede">
        同一 query_id 下的固定报告：链路表、影响清单、缺口与覆盖共用同一水位与权限。
        继续读取只翻固定报告的页，不重查图。
      </p>
      <p className={styles.codeLine}>
        <a href="#/lineage">← 返回查询入口</a>
        {" · "}
        <a href="#/lineage/imports">导入任务</a>
        {" · "}
        <a href="#/lineage/conflicts">矛盾列表</a>
      </p>
    </div>
  );

  if (loading && pages.length === 0) {
    return (
      <div className={`page ${styles.page}`}>
        {header}
        <LoadingCard text="正在读取固定报告…" />
      </div>
    );
  }

  if (error !== null) {
    if (isLineageQueryPurged(error)) {
      return (
        <div className={`page ${styles.page}`}>
          {header}
          <section className="card" role="alert">
            <h2>报告已清理（410 lineage_query_purged）</h2>
            <p>
              旧报告已按人工清理释放存储，只能返回轻量墓碑；不能把它悄悄重查成最新结果。
              如需当前认知，请另发新查询（生成新的 query_id 与水位）。
            </p>
            <div className={styles.actions}>
              <a href="#/lineage">另发新查询</a>
            </div>
          </section>
          <LineageErrorNotice error={error} title="服务端返回" />
        </div>
      );
    }
    if (isLineageNotFound(error)) {
      return (
        <div className={`page ${styles.page}`}>
          {header}
          <section className="card" role="alert">
            <h2>报告不存在或当前项目不可见</h2>
            <p className={styles.hint}>
              项目权限每次读取都重新核验；旧报告也不能绕过当前访问控制。
            </p>
          </section>
          <LineageErrorNotice error={error} title="服务端返回" />
        </div>
      );
    }
    return (
      <div className={`page ${styles.page}`}>
        {header}
        <LineageErrorNotice
          error={error}
          title="读取报告失败"
          onRetry={() => setNReload((n) => n + 1)}
        />
      </div>
    );
  }

  if (merged === null) {
    return (
      <div className={`page ${styles.page}`}>
        {header}
        <p className={styles.hint}>报告没有可用页面。</p>
      </div>
    );
  }

  const usage = usageSummary(merged.coverage);
  const truncation = truncationNotice({
    truncated: merged.truncated,
    truncation_reasons: merged.truncationReasons,
  });
  const loaded = loadedCounts(merged);
  const availabilityCounts = { available: 0, deleted: 0, missing: 0, unreadable: 0, other: 0 };
  for (const item of merged.availabilityItems) {
    if (item.state === "available") availabilityCounts.available += 1;
    else if (item.state === "deleted") availabilityCounts.deleted += 1;
    else if (item.state === "missing") availabilityCounts.missing += 1;
    else if (item.state === "unreadable") availabilityCounts.unreadable += 1;
    else availabilityCounts.other += 1;
  }

  return (
    <div className={`page ${styles.page}`}>
      {header}

      <section className="card" aria-labelledby="lineage-report-identity">
        <div className={styles.sectionHead}>
          <h2 id="lineage-report-identity">报告身份与条件</h2>
          <Mark mark={{ key: merged.truncated ? "pending" : "known", text: merged.truncated ? "已截断" : "未截断" }} />
        </div>
        <dl className={styles.formGrid}>
          <div>
            <dt className={styles.summaryLabel}>方向</dt>
            <dd>{directionLabel(merged.direction)}</dd>
          </div>
          <div>
            <dt className={styles.summaryLabel}>根实体</dt>
            <dd className={styles.codeLine}>{entityRefLabel(merged.root)}</dd>
          </div>
          <div>
            <dt className={styles.summaryLabel}>水位 / 生成时间</dt>
            <dd>
              登记水位 {merged.asOfRegistrationSeq} · {formatTimestamp(merged.observedAt)}
            </dd>
          </div>
          <div>
            <dt className={styles.summaryLabel}>报告修订 / 摘要</dt>
            <dd className={styles.codeLine}>
              revision {merged.revision ?? "读回不一致，待重读"} · {shortHex(merged.reportSha256, 20)}
            </dd>
          </div>
        </dl>
        <p className={styles.hint}>{reportIdentityText(merged)}</p>
        <div className={styles.chipRow}>
          {merged.purposes.map((strPurpose) => (
            <span className={styles.purposeChip} key={strPurpose}>
              {purposeLabel(strPurpose)}
            </span>
          ))}
        </div>
        <p className={styles.hint}>{directionNotice(merged.direction)}</p>
        <p className={styles.hint}>
          observed_at 是报告生成时间；运行/使用类记录来自离线回传，不是设备当前状态或设备时钟。
          逐条接收时间与可读性见证据页。
        </p>
        <p className={styles.usageLine}>{usage.summary}</p>
        <p className={styles.hint}>{coverageNotice(merged.coverage)}</p>
        <div className={`${styles.notice} ${truncation.truncated ? "" : styles.noticeInfo}`} role="status">
          {truncation.text}
        </div>
        {usage.confirmedUnknown && (
          <p className={styles.hint}>
            注意：服务端未给出“已确认使用”口径。没有消费记录不等于 0 条已使用，本页不会把它显示成 0 或成功。
          </p>
        )}
      </section>

      <section className="card" aria-labelledby="lineage-report-counts">
        <div className={styles.sectionHead}>
          <h2 id="lineage-report-counts">计数</h2>
          <span className={styles.hint}>计数取服务端完整已枚举结果；下表只展示已载入的页。</span>
        </div>
        <CountGrid
          items={[
            {
              label: "节点",
              value: String(merged.counts.nodes),
              note: `已载入 ${merged.nodes.length}`,
            },
            {
              label: "关系",
              value: String(merged.counts.edges),
              note: `已载入 ${merged.edges.length}`,
            },
            {
              label: "缺口",
              value: String(merged.counts.gaps),
              note: `已载入 ${merged.gaps.length}`,
            },
            {
              label: "影响行",
              value: String(merged.counts.impacts),
              note: `已载入 ${merged.impacts.length}`,
            },
          ]}
        />
        <p className={styles.hint}>{loaded.text}</p>
      </section>

      <section className="card" aria-labelledby="lineage-export">
        <div className={styles.sectionHead}>
          <h2 id="lineage-export">导出</h2>
          <span className={styles.hint}>
            固定报告 + 当前可读性覆层；不重跑最新结果。
          </span>
        </div>
        <div className={styles.actions}>
          <button
            type="button"
            onClick={() => void onExport("json")}
            disabled={exporting !== null}
            aria-busy={exporting === "json"}
          >
            {exporting === "json" ? "正在取 JSON…" : "导出 JSON"}
          </button>
          <button
            type="button"
            onClick={() => void onExport("csv")}
            disabled={exporting !== null}
            aria-busy={exporting === "csv"}
          >
            {exporting === "csv" ? "正在取 CSV…" : "导出 CSV（影响行）"}
          </button>
        </div>
        {exportNotice !== null && (
          <div className={`${styles.notice} ${styles.noticeOk}`} role="status">
            {exportNotice}
          </div>
        )}
        {exportError !== null && (
          <LineageErrorNotice error={exportError} title="导出失败（报告本身未改变）" />
        )}
        <p className={styles.hint}>
          导出由本页带会话与项目头取回字节后保存：401/403/410 会按服务端 error.code 说明原因，
          不把错误体当正文下载。JSON 内 report 与 report_sha256 与保存时一致；服务端返回
          JSON/CSV 均无 BOM、私有 no-store，文件名只含 32hex ID 与水位。响应字节摘要不能替代
          report_sha256。
        </p>
      </section>

      {bCanManage && (
        <section className="card" aria-labelledby="lineage-purge">
          <div className={styles.sectionHead}>
            <h2 id="lineage-purge">清理本报告</h2>
            <span className={styles.hint}>需要 data.manage；不可撤销。</span>
          </div>
          {tombstone !== null ? (
            <>
              <div className={`${styles.notice} ${styles.noticeOk}`} role="status">
                报告已清理（墓碑 revision {tombstone.revision}，{formatTimestamp(tombstone.purged_at)}）。
                本报告的 GET 与导出从此返回 410 lineage_query_purged。
              </div>
              <p className={styles.hint}>
                清理只释放这份报告自己的 Blob 引用并保留轻量墓碑；规范事实、证据与人工决定
                不受影响。需要当前认知请在查询入口另发新查询（新 query_id 与新水位）。
              </p>
            </>
          ) : nPurgeRevision === null ? (
            <p className={styles.hint}>
              {merged === null
                ? "报告尚未载入完成，暂不能清理。"
                : "读回的页 revision 不一致，无法确定 CAS 基准；请重新载入报告后再清理。"}
            </p>
          ) : (
            <>
              <p className={styles.hint}>
                清理会释放本报告的存储引用；之后本报告只能返回墓碑（410），历史摘要与
                问题的追溯请先导出 JSON。清理后另发新查询仍受能力开关门控。
              </p>
              <div className={styles.actions}>
                {!purgeOpen ? (
                  <button type="button" onClick={() => setPurgeOpen(true)} disabled={purging}>
                    清理此报告…
                  </button>
                ) : (
                  <>
                    <button type="button" onClick={() => void onPurge()} disabled={purging}>
                      {purging ? "提交中…" : "确认清理（不可撤销）"}
                    </button>
                    <button
                      type="button"
                      onClick={() => {
                        setPurgeOpen(false);
                        setPurgeFieldError(null);
                      }}
                      disabled={purging}
                    >
                      取消
                    </button>
                  </>
                )}
              </div>
              {purgeOpen && (
                <label className={styles.field}>
                  <span>清理理由（必填，≤512 UTF-8 字节）</span>
                  <input
                    type="text"
                    value={purgeReason}
                    onChange={(event) => setPurgeReason(event.target.value)}
                    disabled={purging}
                    placeholder="例如：已按保留期导出入档，清理旧报告"
                  />
                  {purgeFieldError !== null && (
                    <span className={styles.fieldError}>{purgeFieldError}</span>
                  )}
                </label>
              )}
              {purgeError !== null && (
                <LineageErrorNotice error={purgeError} title="清理未成功（报告仍在）" />
              )}
            </>
          )}
        </section>
      )}

      <section className="card" aria-labelledby="lineage-nodes">
        <div className={styles.sectionHead}>
          <h2 id="lineage-nodes">节点（{merged.nodes.length}）</h2>
          <span className={styles.hint}>state 只描述主体定义：冲突 &gt; 待补引用 &gt; 已知。</span>
        </div>
        {merged.nodes.length === 0 ? (
          <p className={styles.hint}>报告没有节点。</p>
        ) : (
          <div className={styles.tableWrap}>
            <table className="list">
              <caption className="visually-hidden">报告节点：实体身份与定义状态</caption>
              <thead>
                <tr>
                  <th scope="col">node_id</th>
                  <th scope="col">实体</th>
                  <th scope="col">状态</th>
                  <th scope="col">操作</th>
                </tr>
              </thead>
              <tbody>
                {merged.nodes.map((node) => {
                  const anyRef = node.ref as unknown as Record<string, unknown>;
                  const strDigest = typeof anyRef.digest === "string" ? anyRef.digest : null;
                  const strKey = entityRefLabel(node.ref);
                  return (
                    <tr key={node.node_id}>
                      <td>
                        <code className={styles.idCell} title={node.node_id}>
                          {shortHex(node.node_id, 16)}
                        </code>
                      </td>
                      <td>
                        <div>{entityRefLabel(node.ref)}</div>
                        <div className={styles.subtle}>
                          {strDigest !== null ? `摘要 ${shortHex(strDigest, 16)}` : "未提供摘要断言（可选）"}
                        </div>
                      </td>
                      <td>
                        <Mark mark={nodeStateMarker(node.state)} />
                      </td>
                      <td>
                        <button
                          type="button"
                          disabled={requeryingKey !== null}
                          onClick={() => void onRequery(node.ref)}
                        >
                          {requeryingKey === strKey ? "另查中…" : "以同水位另查"}
                        </button>
                      </td>
                    </tr>
                  );
                })}
              </tbody>
            </table>
          </div>
        )}
        <p className={styles.hint}>
          以节点另查会创建新报告（相同水位、相同用途），旧报告保持不变；新报告单独计数。
        </p>
        {requeryError !== null && (
          <LineageErrorNotice error={requeryError} title="另查失败（旧报告未改变）" />
        )}
      </section>

      <section className="card" aria-labelledby="lineage-edges">
        <div className={styles.sectionHead}>
          <h2 id="lineage-edges">关系（{merged.edges.length}）</h2>
          <span className={styles.hint}>
            只含该水位有效且关联一致的边；待补/冲突关系在缺口中，不参与传播。
          </span>
        </div>
        {merged.edges.length === 0 ? (
          <p className={styles.hint}>没有有效关系边（待补/冲突关系只在缺口表中列出）。</p>
        ) : (
          <div className={styles.tableWrap}>
            <table className="list">
              <caption className="visually-hidden">报告关系：端点、scope、输入角色与证据</caption>
              <thead>
                <tr>
                  <th scope="col">relation_id</th>
                  <th scope="col">类型</th>
                  <th scope="col">起点</th>
                  <th scope="col">终点</th>
                  <th scope="col">scope / 角色</th>
                  <th scope="col">证据</th>
                  <th scope="col">有效期</th>
                </tr>
              </thead>
              <tbody>
                {merged.edges.map((edge) => {
                  const from = nodeIndex.get(edge.from_node_id);
                  const to = nodeIndex.get(edge.to_node_id);
                  return (
                    <tr key={edge.relation_id}>
                      <td>
                        <code className={styles.idCell} title={edge.relation_id}>
                          {shortHex(edge.relation_id, 16)}
                        </code>
                      </td>
                      <td>{relationTypeLabel(edge.type)}</td>
                      <td>
                        {from?.label ?? (
                          <span className={styles.codeLine}>
                            节点 {shortHex(edge.from_node_id, 16)}（端点在其他页）
                          </span>
                        )}
                      </td>
                      <td>
                        {to?.label ?? (
                          <span className={styles.codeLine}>
                            节点 {shortHex(edge.to_node_id, 16)}（端点在其他页）
                          </span>
                        )}
                      </td>
                      <td>
                        <div>{edge.scope}</div>
                        <div className={styles.subtle}>
                          {edge.input_roles.length > 0
                            ? edge.input_roles.map((role) => inputRoleLabel(role)).join("、")
                            : "无输入角色"}
                        </div>
                      </td>
                      <td>
                        <ul className={styles.linkList}>
                          {edge.evidence_ids.map((strId) => (
                            <li key={strId}>
                              <a href={evidenceHref(strId)} title={strId}>
                                {shortHex(strId, 8)}
                              </a>
                            </li>
                          ))}
                        </ul>
                      </td>
                      <td>
                        <div className={styles.subtle}>
                          seq {edge.valid_from_seq} → {edge.valid_to_seq ?? "至今"}
                        </div>
                      </td>
                    </tr>
                  );
                })}
              </tbody>
            </table>
          </div>
        )}
      </section>

      <section className="card" aria-labelledby="lineage-impacts">
        <div className={styles.sectionHead}>
          <h2 id="lineage-impacts">影响清单（{merged.impacts.length}）</h2>
          <span className={styles.hint}>
            分类表示当前已知用途/使用状态；不代表因果、梯度贡献或线上故障归因。
            加载/任务使用行来自离线回传记录，带报告观察时间（observed_at），不等于机器人现在仍在运行。
          </span>
        </div>
        {merged.impacts.length === 0 ? (
          <p className={styles.hint}>
            {merged.direction === "IMPACT"
              ? "已枚举子图中没有影响行；这不等于“没有影响”——见覆盖与截断说明。"
              : "反向追溯报告不产生影响行（TRACE 的 impacts 为空）。"}
          </p>
        ) : (
          <div className={styles.tableWrap}>
            <table className="list">
              <caption className="visually-hidden">影响行：分类、训练/运行依据、路径与证据</caption>
              <thead>
                <tr>
                  <th scope="col">实体</th>
                  <th scope="col">分类</th>
                  <th scope="col">使用依据</th>
                  <th scope="col">声明 / 确认</th>
                  <th scope="col">继承 / 角色</th>
                  <th scope="col">路径</th>
                  <th scope="col">证据 / 缺口</th>
                </tr>
              </thead>
              <tbody>
                {merged.impacts.map((impact) => {
                  const strKey = `${entityRefLabel(impact.entity)}|${impact.classification}|${impact.training_basis}|${impact.runtime_basis}|${impact.path.join(",")}|${impact.is_inherited ? "1" : "0"}`;
                  return (
                    <tr key={strKey}>
                      <td>{entityRefLabel(impact.entity)}</td>
                      <td>
                        <Mark
                          mark={{
                            key: classificationMarkKey(impact.classification),
                            text: classificationLabel(impact.classification),
                          }}
                        />
                      </td>
                      <td>
                        <div className={styles.subtle}>
                          训练：{trainingBasisLabel(impact.training_basis)}
                        </div>
                        <div className={styles.subtle}>
                          运行：{runtimeBasisLabel(impact.runtime_basis)}
                        </div>
                      </td>
                      <td>
                        <Mark mark={usageEvidence(impact)} />
                      </td>
                      <td>
                        <div className={styles.subtle}>{impact.is_inherited ? "继承来源（是）" : "非继承"}</div>
                        <div className={styles.subtle}>
                          {impact.input_roles.length > 0
                            ? impact.input_roles.map((role) => inputRoleLabel(role)).join("、")
                            : "无输入角色"}
                        </div>
                      </td>
                      <td>
                        <div className={styles.pathCell}>{pathText(impact.path)}</div>
                      </td>
                      <td>
                        {impact.evidence_ids.length === 0 ? (
                          <span className={styles.subtle}>未列出证据</span>
                        ) : (
                          <ul className={styles.linkList}>
                            {impact.evidence_ids.map((strId) => (
                              <li key={strId}>
                                <a href={evidenceHref(strId)} title={strId}>
                                  {shortHex(strId, 8)}
                                </a>
                              </li>
                            ))}
                          </ul>
                        )}
                        {impact.gap_codes.length > 0 && (
                          <div className={styles.chipRow}>
                            {impact.gap_codes.map((strCode) => (
                              <span className={styles.purposeChip} key={strCode}>
                                缺口 {strCode}
                              </span>
                            ))}
                          </div>
                        )}
                      </td>
                    </tr>
                  );
                })}
              </tbody>
            </table>
          </div>
        )}
      </section>

      <section className="card" aria-labelledby="lineage-gaps">
        <div className={styles.sectionHead}>
          <h2 id="lineage-gaps">缺口（{merged.gaps.length}）</h2>
          <span className={styles.hint}>缺记录/字段、冲突分支与删除原因都在这里解释，不进 edges。</span>
        </div>
        {merged.gaps.length === 0 ? (
          <p className={styles.hint}>报告未列出缺口；覆盖范围仍仅限平台已登记证据。</p>
        ) : (
          <div className={styles.tableWrap}>
            <table className="list">
              <caption className="visually-hidden">报告缺口：代码、说明与相关节点/证据</caption>
              <thead>
                <tr>
                  <th scope="col">标记</th>
                  <th scope="col">code</th>
                  <th scope="col">说明</th>
                  <th scope="col">节点</th>
                  <th scope="col">证据</th>
                </tr>
              </thead>
              <tbody>
                {merged.gaps.map((gap) => (
                  <tr key={`${gap.code}|${gap.node_id ?? ""}|${gap.evidence_id ?? ""}`}>
                    <td>
                      <Mark mark={gapMarker(gap)} />
                    </td>
                    <td>
                      <code className={styles.idCell}>{gap.code}</code>
                    </td>
                    <td>{gap.message}</td>
                    <td>
                      {gap.node_id === null ? (
                        <span className={styles.subtle}>无</span>
                      ) : (
                        <span className={styles.codeLine}>
                          {nodeIndex.get(gap.node_id)?.label ?? `节点 ${shortHex(gap.node_id, 16)}`}
                        </span>
                      )}
                    </td>
                    <td>
                      {gap.evidence_id === null ? (
                        <span className={styles.subtle}>无</span>
                      ) : (
                        <a href={evidenceHref(gap.evidence_id)} title={gap.evidence_id}>
                          {shortHex(gap.evidence_id, 8)}
                        </a>
                      )}
                    </td>
                  </tr>
                ))}
              </tbody>
            </table>
          </div>
        )}
      </section>

      <section className="card" aria-labelledby="lineage-availability">
        <div className={styles.sectionHead}>
          <h2 id="lineage-availability">当前可读性覆层</h2>
          <span className={styles.hint}>
            报告之外重新核查；内容与摘要不变，只表示当前文件 available/deleted/missing/unreadable。
          </span>
        </div>
        <p className={styles.hint}>
          核查时间 {formatTimestamp(merged.availabilityCheckedAt)}（每次读取/导出重新核验）。
        </p>
        {merged.availabilityItems.length === 0 ? (
          <p className={styles.hint}>
            本次响应未附可读性条目：可读/删除/缺失的数量均为未知，不按 0 计，也不代表全部可读。
          </p>
        ) : (
          <>
            <CountGrid
              items={[
                { label: "可读", value: String(availabilityCounts.available) },
                { label: "已删除", value: String(availabilityCounts.deleted) },
                { label: "缺失", value: String(availabilityCounts.missing) },
                {
                  label: "暂不可读",
                  value: String(availabilityCounts.unreadable + availabilityCounts.other),
                },
              ]}
            />
            <details>
              <summary className={styles.hint}>
                展开 {merged.availabilityItems.length} 条可读性条目
              </summary>
              <ul className={styles.historyList}>
                {merged.availabilityItems.map((item) => (
                  <li key={item.evidence_id}>
                    <Mark mark={availabilityLabel(item.state)} />{" "}
                    <a href={evidenceHref(item.evidence_id)} title={item.evidence_id}>
                      {shortHex(item.evidence_id, 12)}
                    </a>
                    {item.reason !== null && (
                      <span className={styles.hint}> · {item.reason}</span>
                    )}
                  </li>
                ))}
              </ul>
            </details>
          </>
        )}
      </section>

      <section className="card" aria-labelledby="lineage-pager">
        <div className={styles.sectionHead}>
          <h2 id="lineage-pager">报告分页</h2>
        </div>
        <p className={styles.hint}>
          分页把固定报告按 nodes → edges → gaps → impacts 顺序展平，limit 是总记录数（1–200）。
          端点可能在其他页，客户端按 ID 逐页合并。
        </p>
        {pageError !== null && (
          <LineageErrorNotice error={pageError} title="读取下一页失败（已载入的页仍有效）" />
        )}
        <CursorPager
          hasNext={merged.hasNextPage}
          cursor={merged.nextCursor}
          loading={loadingMore}
          loadedLabel={`已载入 ${merged.loadedPages} 页${merged.ignoredPages > 0 ? `，丢弃 ${merged.ignoredPages} 页陈旧响应` : ""}`}
          onMore={() => void onMore()}
          onRestart={() => setNReload((n) => n + 1)}
        />
      </section>
    </div>
  );
}
