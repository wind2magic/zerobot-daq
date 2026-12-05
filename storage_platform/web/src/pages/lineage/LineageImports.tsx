/**
 * 导入任务页（§11.1、§12、§15.2 的 /lineage/imports）。
 *
 * - 列表按状态过滤、游标分页；轮询只在存在 QUEUED/RUNNING 时每 3 秒**逐条**刷新
 *   已载入的任务（GET imports/{id}），终态或离开立即停止。
 *   不用"重拉首页再合并"：那会重复拉下一页的数据、把已离开过滤条件的行塞回来，
 *   也会在过滤切换后让上一视图的响应落地。
 * - 创建表单固定 source_ref（package/version/manifest_digest）、索引与交接清单的
 *   路径+摘要、transfer_id；202 只表示任务被接受，不代表逐项成功。
 * - 409/413/422 等错误保留输入，不自动改写或重试写请求；幂等键由请求体稳定派生。
 * - 管理员区提供历史补登记与索引重建（没有 feature 读取接口，因此不提供开关编辑）。
 */

import { useEffect, useMemo, useRef, useState, type FormEvent } from "react";
import type { ApiClient } from "../../api/client";
import {
  type LineageImportTask,
  type LineageMaintenanceTask,
  type LineageTaskState,
} from "../../api/lineage";
import {
  buildImportCreate,
  createPollLoop,
  createRequestGeneration,
  fieldError,
  formatTimestamp,
  importCountsText,
  importProgressText,
  kImportPollIntervalMs,
  mergeImportTasks,
  applyPolledTasks,
  beginLineageAction,
  shouldReuseActionKeyOnError,
  shouldPollTask,
  taskStateLabel,
  type ImportFormInput,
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

const kTaskStates: LineageTaskState[] = [
  "QUEUED",
  "RUNNING",
  "SUCCEEDED",
  "PARTIAL",
  "FAILED",
  "CANCELED",
];

const kEmptyForm: ImportFormInput = {
  packageId: "",
  version: "",
  manifestDigest: "",
  indexPath: "",
  indexSha256: "",
  manifestPath: "",
  manifestSha256: "",
  transferId: "",
};

/**
 * 导入列表 / 创建页。
 *
 * @param api 既有客户端（只用于权限判断：data.manage / admin）。
 * @param lineage 连接/会话上下文。
 * @param project 当前项目 ID（管理员索引重建需要）。
 * @param onOpenImport 创建成功后打开任务详情。
 */
export function LineageImportsPage({
  api,
  lineage,
  project,
  onOpenImport,
}: {
  api: ApiClient;
  lineage: LineagePageContext;
  project: string;
  onOpenImport: (strImportId: string) => void;
}) {
  const client = useLineageClient(lineage);
  const cap = useLineageCapability(client);
  const [stateFilter, setStateFilter] = useState<"" | LineageTaskState>("");
  const [tasks, setTasks] = useState<LineageImportTask[]>([]);
  const [nextCursor, setNextCursor] = useState<string | null>(null);
  const [loading, setLoading] = useState(true);
  const [loadingMore, setLoadingMore] = useState(false);
  const [error, setError] = useState<unknown>(null);
  const [pageError, setPageError] = useState<unknown>(null);
  const [nReload, setNReload] = useState(0);
  const loadGen = useRef(createRequestGeneration());
  const pollGen = useRef(createRequestGeneration());
  // 轮询回调里读取最新列表，避免把 tasks 放进 effect 依赖导致每次响应都重建计时器。
  const tasksRef = useRef<LineageImportTask[]>([]);
  tasksRef.current = tasks;

  const [form, setForm] = useState<ImportFormInput>(kEmptyForm);
  const [formErrors, setFormErrors] = useState<LineageFieldError[]>([]);
  const [creating, setCreating] = useState(false);
  const [createError, setCreateError] = useState<unknown>(null);

  const [maintenance, setMaintenance] = useState<LineageMaintenanceTask | null>(null);
  const [maintenanceError, setMaintenanceError] = useState<unknown>(null);
  const [maintenanceBusy, setMaintenanceBusy] = useState(false);
  const maintenanceGen = useRef(createRequestGeneration());

  const bCanManage = api.isAdmin || api.hasPermission("data.manage");
  const bCanCreate = cap.status.canImport && bCanManage;
  const bActive = tasks.some((task) => shouldPollTask(task.state));

  useEffect(() => {
    const token = loadGen.current.begin();
    let bCancelled = false;
    setLoading(true);
    setError(null);
    setPageError(null);
    setTasks([]);
    setNextCursor(null);
    client
      .listImports({ state: stateFilter || undefined })
      .then((list) => {
        if (bCancelled || !loadGen.current.isCurrent(token)) return;
        setTasks(list.items);
        setNextCursor(list.next_cursor);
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
  }, [client, stateFilter, nReload]);

  // 3 秒轮询：逐条刷新已载入的在途任务，不重置分页；终态/卸载停止。
  //
  // - 只读已经显示的 import_id：不新增行、不动 next_cursor，因此不会把服务端列表的
  //   当前首页混进用户翻到第 N 页的视图。
  // - 同一时刻只允许一个在途 tick（上一轮未回不发下一轮），并按代际丢弃迟到响应，
  //   避免慢响应后到把刚变成终态的行改回 RUNNING。
  // - 轮询结果逐条过当前 state 过滤：任务离开过滤条件就从本视图移除。
  useEffect(() => {
    if (!bActive) return;
    const token = pollGen.current.begin();
    const loop = createPollLoop<LineageImportTask[]>({
      intervalMs: kImportPollIntervalMs,
      isCurrent: () => pollGen.current.isCurrent(token),
      read: async () => {
        const vPending = tasksRef.current.filter((task) => shouldPollTask(task.state));
        if (vPending.length === 0) return [];
        const vResults = await Promise.all(
          vPending.map((task) =>
            client
              .getImport(task.import_id)
              .then((next) => ({ ok: true as const, next }))
              .catch(() => ({ ok: false as const, next: null })),
          ),
        );
        return vResults
          .filter((result) => result.ok && result.next !== null)
          .map((result) => result.next as LineageImportTask);
      },
      onChange: (vUpdated) => {
        if (vUpdated.length === 0) return;
        setTasks((current) => applyPolledTasks(current, vUpdated, stateFilter));
      },
      // 轮询失败不改写已有列表：下一次 tick 再试，终态判断仍以服务端状态为准。
      onError: () => undefined,
    });
    return () => {
      loop.stop();
      pollGen.current.begin();
    };
  }, [bActive, client, stateFilter]);

  // 运维任务轮询（补登记 / 重建）。只依赖任务身份与状态，避免每次进度更新重建计时器。
  const strMaintenanceId = maintenance?.maintenance_id ?? null;
  const strMaintenanceKind = maintenance?.kind ?? null;
  const bMaintenanceActive = maintenance !== null && shouldPollTask(maintenance.state);
  useEffect(() => {
    if (!bMaintenanceActive || strMaintenanceId === null || strMaintenanceKind === null) return;
    const token = maintenanceGen.current.begin();
    // 与导入轮询共用同一单飞实现：慢响应时不叠加请求、迟到响应按代际丢弃。
    const loop = createPollLoop<LineageMaintenanceTask>({
      intervalMs: kImportPollIntervalMs,
      isCurrent: () => maintenanceGen.current.isCurrent(token),
      read: () =>
        strMaintenanceKind === "BACKFILL"
          ? client.getBackfill(strMaintenanceId)
          : client.getRebuild(strMaintenanceId),
      onChange: (next) => setMaintenance(next),
      // 运维任务读取失败不覆盖已展示的进度。
      onError: () => undefined,
    });
    return () => {
      loop.stop();
      maintenanceGen.current.begin();
    };
  }, [bMaintenanceActive, client, strMaintenanceId, strMaintenanceKind]);

  const onMore = async () => {
    if (nextCursor === null) return;
    const token = loadGen.current.begin();
    setLoadingMore(true);
    try {
      const list = await client.listImports({ state: stateFilter || undefined, cursor: nextCursor });
      if (!loadGen.current.isCurrent(token)) return;
      setTasks((current) => mergeImportTasks(current, list.items));
      setNextCursor(list.next_cursor);
    } catch (e) {
      if (!loadGen.current.isCurrent(token)) return;
      setPageError(e);
    } finally {
      if (loadGen.current.isCurrent(token)) setLoadingMore(false);
    }
  };

  const onCreate = async (event: FormEvent<HTMLFormElement>) => {
    event.preventDefault();
    if (!bCanCreate) return;
    setFormErrors([]);
    setCreateError(null);
    const result = buildImportCreate(form);
    if (!result.ok) {
      setFormErrors(result.errors);
      return;
    }
    setCreating(true);
    try {
      // 幂等键由路由 + 请求体派生：响应丢失后重试同一输入会返回原任务。
      const task = await client.createImport(result.body);
      onOpenImport(task.import_id);
    } catch (e) {
      // 失败保留全部输入；409/413/422 都是可读的终态说明，不自动改写输入。
      setCreateError(e);
    } finally {
      setCreating(false);
    }
  };

  /**
   * 发起一次维护动作（backfill/rebuild）。
   *
   * 幂等键语义（§15.2"同一写入响应丢失复用 key"）：
   * - 每次**用户新操作**生成新键。请求体几乎恒定，若沿用稳定派生键，第二次人工发起
   *   会被服务端当成同一意图重放旧任务。
   * - 瞬时失败（网络/超时/429/5xx）重试**同一操作**时复用同一个键，保证响应丢失后不
   *   重复开任务。
   * - 进行中不允许重复点击；成功后清键（下一次点=新操作）。
   */
  const actionKeyRef = useRef<{ kind: "BACKFILL" | "REBUILD"; key: string } | null>(null);
  const onStartMaintenance = async (strKind: "BACKFILL" | "REBUILD") => {
    if (maintenanceBusy) return;
    setMaintenanceError(null);
    setMaintenanceBusy(true);
    const strKey =
      actionKeyRef.current !== null && actionKeyRef.current.kind === strKind
        ? actionKeyRef.current.key
        : beginLineageAction(strKind === "BACKFILL" ? "backfill" : "rebuild");
    actionKeyRef.current = { kind: strKind, key: strKey };
    try {
      const next =
        strKind === "BACKFILL"
          ? await client.createBackfill(strKey)
          : await client.createRebuild(project, strKey);
      setMaintenance(next);
      actionKeyRef.current = null;
    } catch (e) {
      setMaintenanceError(e);
      if (!shouldReuseActionKeyOnError(e)) actionKeyRef.current = null;
    } finally {
      setMaintenanceBusy(false);
    }
  };

  const setField = (strKey: keyof ImportFormInput, strValue: string) => {
    setForm((current) => ({ ...current, [strKey]: strValue }));
  };

  const filterHint = useMemo(
    () =>
      bActive
        ? "存在排队/运行中的任务：每 3 秒刷新已载入条目，终态后自动停止。"
        : "当前没有排队/运行中的任务：不轮询。",
    [bActive],
  );

  return (
    <div className={`page ${styles.page}`}>
      <div className="page-head">
        <h1>血缘导入任务</h1>
        <p className="lede">
          外部证据经已发布固定包版本导入：固定索引与交接清单路径/摘要，后台逐项解析登记。
          202 只代表任务被接受，逐项结果另读任务详情。
        </p>
        <p className={styles.codeLine}>
          <a href="#/lineage">← 查询入口</a>
          {" · "}
          <a href="#/lineage/conflicts">矛盾列表</a>
        </p>
      </div>

      <CapabilityBanner load={cap} />

      <section className="card" aria-labelledby="lineage-imports-create">
        <div className={styles.sectionHead}>
          <h2 id="lineage-imports-create">创建导入任务</h2>
          <span className={styles.hint}>
            {bCanCreate
              ? "需要 data.manage 权限；服务端仍逐次复核授权。"
              : cap.status.importReason ??
                "当前不能创建导入任务（需要 data.manage 权限且能力/外部导入已开启）。"}
          </span>
        </div>
        <form onSubmit={(event) => void onCreate(event)} aria-busy={creating}>
          <div className={styles.formGrid}>
            <label className={styles.field}>
              <span>package_id（已发布固定版本）</span>
              <input
                className="mono"
                value={form.packageId}
                spellCheck={false}
                autoComplete="off"
                disabled={!bCanCreate || creating}
                onChange={(event) => setField("packageId", event.target.value)}
              />
              {fieldError(formErrors, "packageId") !== null && (
                <span className={styles.fieldError}>{fieldError(formErrors, "packageId")}</span>
              )}
            </label>
            <label className={styles.field}>
              <span>version</span>
              <input
                type="number"
                inputMode="numeric"
                min={1}
                step={1}
                value={form.version}
                disabled={!bCanCreate || creating}
                onChange={(event) => setField("version", event.target.value)}
              />
              {fieldError(formErrors, "version") !== null && (
                <span className={styles.fieldError}>{fieldError(formErrors, "version")}</span>
              )}
            </label>
            <label className={styles.field}>
              <span>manifest_digest</span>
              <input
                className="mono"
                value={form.manifestDigest}
                spellCheck={false}
                autoComplete="off"
                disabled={!bCanCreate || creating}
                onChange={(event) => setField("manifestDigest", event.target.value)}
              />
              {fieldError(formErrors, "manifestDigest") !== null && (
                <span className={styles.fieldError}>{fieldError(formErrors, "manifestDigest")}</span>
              )}
            </label>
            <label className={styles.field}>
              <span>transfer_id（外部业务身份）</span>
              <input
                value={form.transferId}
                disabled={!bCanCreate || creating}
                onChange={(event) => setField("transferId", event.target.value)}
              />
              {fieldError(formErrors, "transferId") !== null && (
                <span className={styles.fieldError}>{fieldError(formErrors, "transferId")}</span>
              )}
            </label>
            <label className={styles.field}>
              <span>index_path（交接目录内相对路径）</span>
              <input
                className="mono"
                value={form.indexPath}
                placeholder="lineage-index.json"
                spellCheck={false}
                autoComplete="off"
                disabled={!bCanCreate || creating}
                onChange={(event) => setField("indexPath", event.target.value)}
              />
              {fieldError(formErrors, "indexPath") !== null && (
                <span className={styles.fieldError}>{fieldError(formErrors, "indexPath")}</span>
              )}
            </label>
            <label className={styles.field}>
              <span>index_sha256</span>
              <input
                className="mono"
                value={form.indexSha256}
                spellCheck={false}
                autoComplete="off"
                disabled={!bCanCreate || creating}
                onChange={(event) => setField("indexSha256", event.target.value)}
              />
              {fieldError(formErrors, "indexSha256") !== null && (
                <span className={styles.fieldError}>{fieldError(formErrors, "indexSha256")}</span>
              )}
            </label>
            <label className={styles.field}>
              <span>transfer_manifest_path</span>
              <input
                className="mono"
                value={form.manifestPath}
                placeholder="manifest.json"
                spellCheck={false}
                autoComplete="off"
                disabled={!bCanCreate || creating}
                onChange={(event) => setField("manifestPath", event.target.value)}
              />
              {fieldError(formErrors, "manifestPath") !== null && (
                <span className={styles.fieldError}>{fieldError(formErrors, "manifestPath")}</span>
              )}
            </label>
            <label className={styles.field}>
              <span>transfer_manifest_sha256</span>
              <input
                className="mono"
                value={form.manifestSha256}
                spellCheck={false}
                autoComplete="off"
                disabled={!bCanCreate || creating}
                onChange={(event) => setField("manifestSha256", event.target.value)}
              />
              {fieldError(formErrors, "manifestSha256") !== null && (
                <span className={styles.fieldError}>{fieldError(formErrors, "manifestSha256")}</span>
              )}
            </label>
          </div>
          <div className={styles.actions}>
            <button type="submit" className="primary" disabled={!bCanCreate || creating}>
              {creating ? "提交中…" : "创建导入任务（POST /v1/lineage/imports）"}
            </button>
            <span className={styles.hint}>
              根索引/清单损坏会同步返回 422；版本不可见 404、已删除 410、摘要不符 409。
            </span>
          </div>
          {createError !== null && (
            <LineageErrorNotice error={createError} title="创建失败（输入已保留）" />
          )}
        </form>
      </section>

      <section className="card" aria-labelledby="lineage-imports-list">
        <div className={styles.sectionHead}>
          <h2 id="lineage-imports-list">任务列表</h2>
          <div className="row">
            <label className={styles.field}>
              <span>状态过滤</span>
              <select
                value={stateFilter}
                onChange={(event) => setStateFilter(event.target.value as "" | LineageTaskState)}
              >
                <option value="">全部状态</option>
                {kTaskStates.map((strState) => (
                  <option value={strState} key={strState}>
                    {taskStateLabel(strState)}
                  </option>
                ))}
              </select>
            </label>
            <button type="button" onClick={() => setNReload((n) => n + 1)} disabled={loading}>
              刷新
            </button>
          </div>
        </div>
        <p className={styles.hint}>{filterHint}</p>
        {loading ? (
          <LoadingCard text="正在读取导入任务…" />
        ) : error !== null ? (
          <LineageErrorNotice
            error={error}
            title="读取导入任务失败"
            onRetry={() => setNReload((n) => n + 1)}
          />
        ) : tasks.length === 0 ? (
          <p className={styles.hint}>该过滤条件下没有导入任务。</p>
        ) : (
          <div className={styles.tableWrap}>
            <table className="list">
              <caption className="visually-hidden">导入任务：状态、来源版本、进度与计数</caption>
              <thead>
                <tr>
                  <th scope="col">状态</th>
                  <th scope="col">任务</th>
                  <th scope="col">来源版本</th>
                  <th scope="col">进度</th>
                  <th scope="col">首次 → 当前计数</th>
                  <th scope="col">创建时间</th>
                </tr>
              </thead>
              <tbody>
                {tasks.map((task) => (
                  <tr key={task.import_id}>
                    <td>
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
                    </td>
                    <td>
                      <a href={`#/lineage/imports/${task.import_id}`} className={styles.idCell}>
                        {task.import_id}
                      </a>
                      <div className={styles.subtle}>transfer {task.transfer_id}</div>
                    </td>
                    <td className={styles.codeLine}>
                      package {task.source_ref.package_id.slice(0, 12)}… v{task.source_ref.version}
                      <div className={styles.subtle}>
                        manifest {task.source_ref.manifest_digest.slice(0, 12)}…
                      </div>
                    </td>
                    <td>
                      <div>{importProgressText(task)}</div>
                      <div className={styles.subtle}>
                        revision {task.revision}
                        {task.cancel_requested ? " · 已请求取消" : ""}
                      </div>
                    </td>
                    <td className={styles.subtle}>{importCountsText(task)}</td>
                    <td>{formatTimestamp(task.created_at)}</td>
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
              ? "已到列表末尾（游标绑定项目、过滤条件与创建水位）。"
              : "还有后续页；空页也可能带 next_cursor（服务端扫描预算触顶）。"}
          </span>
        </div>
      </section>

      {api.isAdmin && (
        <section className="card" aria-labelledby="lineage-maintenance">
          <div className={styles.sectionHead}>
            <h2 id="lineage-maintenance">运维（管理员）</h2>
            <span className={styles.hint}>
              历史补登记与索引重建是独立运维任务；重建期间索引覆盖水位以任务为准。
              每次点按都是一次新操作（新幂等键）；请求在途时按钮禁用，网络失败重试沿用同一键。
            </span>
          </div>
          <div className={styles.actions}>
            <button type="button" onClick={() => void onStartMaintenance("BACKFILL")} disabled={maintenanceBusy}>
              启动历史补登记
            </button>
            <button
              type="button"
              onClick={() => void onStartMaintenance("REBUILD")}
              disabled={maintenanceBusy || !/^[0-9a-f]{32}$/.test(project)}
            >
              启动索引重建（本项目）
            </button>
            {!/^[0-9a-f]{32}$/.test(project) && (
              <span className={styles.hint}>当前项目 ID 不是 32 位小写十六进制，不能触发重建。</span>
            )}
          </div>
          {maintenance !== null && (
            <div className={styles.notice}>
              <strong>
                {maintenance.kind === "BACKFILL" ? "历史补登记" : "索引重建"} ·{" "}
                {taskStateLabel(maintenance.state)}
              </strong>
              <div className={styles.codeLine}>{maintenance.maintenance_id}</div>
              <div>
                扫描水位 {maintenance.scan_watermark} · 覆盖水位{" "}
                {maintenance.covered_watermark} · 已处理 {maintenance.processed} · 缺口{" "}
                {maintenance.gap_count}
              </div>
              {maintenance.error_code !== null && <div>错误码 {maintenance.error_code}</div>}
            </div>
          )}
          {maintenanceError !== null && (
            <LineageErrorNotice error={maintenanceError} title="运维任务启动失败" />
          )}
        </section>
      )}
    </div>
  );
}
