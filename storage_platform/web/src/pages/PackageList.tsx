/**
 * 数据包列表：按设备、任务、时间、标签筛选，游标分页，并按类别分子栏。
 *
 * - 服务端每个包返回「满足条件的最高已发布未删除版本」，`version` 与
 *   `latest_version` 可能不同（SP-DESIGN-001 §7.2）。
 * - 输入框值与已执行查询分离：点「查询」才把输入提交为 `query`，翻页始终沿用上一次
 *   提交的条件。
 * - 游标是服务端返回的不透明串，前端不自行拼装，因此无需在其中携带项目身份；跨项目
 *   误用由外层 App 的 sessionKey remount 清空本组件状态来杜绝。
 * - 分类与计数只看当前页，服务端尚未提供 kind 或标注角色过滤。
 */

import { useCallback, useEffect, useMemo, useRef, useState } from "react";
// 数据包表的窄屏读法（≤639px 记录行网格）与列集收敛的分界：见该文件的 Table Restack Rule。
import "./PackageList.responsive.css";
import { ApiClient, PackagePage, PackageSummary, SpApiError } from "../api/client";
import { canDo } from "../auth/permissions";
import { useConfirmAction } from "../components/ConfirmDialog";

type PackageTab = "raw" | "converted" | "qc" | "annotation";

/**
 * 判断数据包所属子栏。
 *
 * - `raw` 为上传组装的原始数据；`qc` 为质检派生（`converted_by` 以 lerobot-event-qc
 *   开头）；其余 derived 都是转换数据。
 * - 只看清单标签，不额外请求服务端。
 * - 三个子栏按包类型互斥；标注数据是「当前版本清单含 role=annotation 条目」的横切
 *   视图，不在此列。
 *
 * @param item 当前页中的包摘要。
 * @returns 三个互斥子栏之一。
 */
function packageTab(item: PackageSummary): Exclude<PackageTab, "annotation"> {
  const strConvertedBy = item.tags?.converted_by ?? "";
  if (strConvertedBy.startsWith("lerobot-event-qc")) return "qc";
  if (item.kind === "derived") return "converted";
  return "raw";
}

/**
 * 已执行的查询条件，与输入框里的编辑值分离。
 *
 * - 游标是服务端返回的不透明串，前端不自行拼装，因此无需在其中携带项目身份；跨项目
 *   误用由外层 App 的 sessionKey remount 清空本组件状态（游标历史、rows、error）杜绝。
 */
interface AppliedQuery {
  device: string;
  task: string;
  from: string;
  to: string;
  tagKey: string;
  tagValue: string;
  limit: number;
}

/**
 * 渲染筛选区、子栏、数据包表格与分页。
 *
 * Props 要点：
 * - `api` 已绑定端点的客户端；实例变化会触发重新加载。
 */
export function PackageListPage({ api }: { api: ApiClient }) {
  // —— 正在编辑的过滤条件（输入框值，未提交）——
  const [device, setDevice] = useState("");
  const [task, setTask] = useState("");
  const [from, setFrom] = useState("");
  const [to, setTo] = useState("");
  const [tagKey, setTagKey] = useState("");
  const [tagValue, setTagValue] = useState("");
  const [limit, setLimit] = useState(50);

  // —— 已执行的查询 + 分页状态 ——
  // 分页（游标翻页）必须使用已执行的查询条件：用户改了输入框但还没点「查询」时，
  // 翻页继续沿用上一次提交的查询（`query`），而不是输入框里的半成品值。
  const [query, setQuery] = useState<AppliedQuery>({
    device: "", task: "", from: "", to: "", tagKey: "", tagValue: "", limit: 50,
  });
  const [data, setData] = useState<PackagePage | null>(null);
  const [cursor, setCursor] = useState<string | null>(null);
  const [stack, setStack] = useState<(string | null)[]>([]); // 游标历史，支持上一页
  const [error, setError] = useState<string | null>(null);
  const [loading, setLoading] = useState(false);
  // 子栏：原始 / 转换 / 质检 / 标注。批量选择只作用于当前子栏。
  const [tab, setTab] = useState<PackageTab>("raw");
  const [selected, setSelected] = useState<Set<string>>(new Set());
  const [busy, setBusy] = useState(false);
  const [notice, setNotice] = useState<string | null>(null);
  // 用户手动切过子栏后不再自动跳转；首次加载时若默认子栏为空，自动落到有数据的子栏，
  // 避免"标注发布的是转换包，默认原始栏看起来什么都没有"。
  const bTabTouchedRef = useRef(false);
  // 标注识别缓存：key = package_id:version。列表摘要不含条目角色，切到「标注数据」
  // 时按需拉取版本清单识别 role=annotation（4 路并发，结果缓存到本次挂载）。
  const [mapAnnCacheRef] = useState(() => new Map<string, boolean | "error">());
  const [nAnnTick, setAnnTick] = useState(0);
  const [nAnnRetry, setNAnnRetry] = useState(0);
  const [bAnnLoading, setBAnnLoading] = useState(false);
  const bCanManage = canDo(api, "data.manage");
  const bCanConvert = canDo(api, "data.convert");
  const { elConfirm, request: requestConfirm } = useConfirmAction();

  // 请求编号：项目（api 实例）、查询条件与游标共同确定一次请求。
  // 只有编号最新的响应能更新 data、error 与 loading，晚到的旧响应直接丢弃。
  const reqSeqRef = useRef(0);

  /**
   * 拉取一页数据。
   *
   * @param cur 游标；null 表示第一页，并先清空旧数据。
   */
  const load = useCallback(
    async (cur: string | null) => {
      const nSeq = ++reqSeqRef.current;
      setLoading(true);
      setError(null);
      if (cur === null) setData(null);
      try {
        const page = await api.listPackages({
          device: query.device || undefined,
          task: query.task || undefined,
          from: query.from || undefined,
          to: query.to || undefined,
          tags: query.tagKey ? { [query.tagKey]: query.tagValue } : undefined,
          limit: query.limit,
          cursor: cur ?? undefined,
        });
        if (nSeq !== reqSeqRef.current) return; // 已被更新的请求取代，丢弃
        setData(page);
      } catch (e) {
        if (nSeq !== reqSeqRef.current) return; // 同上，不覆盖新请求的结果/错误
        setError(e instanceof SpApiError ? `${e.status} ${e.code}: ${e.message}` : String(e));
        setData(null);
      } finally {
        if (nSeq === reqSeqRef.current) setLoading(false);
      }
    },
    [api, query],
  );

  useEffect(() => {
    void load(cursor);
    // api 变化（填写/更换连接配置）必须重新加载：否则首访时无令牌的 401 会一直
    // 留在页面上，用户保存凭据后仍看不到数据，必须手动点"查询"。
    // 分页只依赖 cursor 与已执行的 query：输入框（device/task/…）故意不放进依赖，
    // 它们由"查询"按钮显式提交为 query 后才生效。
    // eslint-disable-next-line react-hooks/exhaustive-deps
  }, [cursor, query, api]);

  // 标注发布/转换 Worker 可能在其它标签页推进版本：窗口重新获得焦点时重取当前页，
  // 避免"刚发布完，数据包页仍显示旧版本"。
  useEffect(() => {
    const fnRefresh = () => {
      if (document.visibilityState === "visible") void load(cursor);
    };
    window.addEventListener("focus", fnRefresh);
    document.addEventListener("visibilitychange", fnRefresh);
    return () => {
      window.removeEventListener("focus", fnRefresh);
      document.removeEventListener("visibilitychange", fnRefresh);
    };
  }, [load, cursor]);

  // 标注识别：进入子栏时补齐缺失的包（只拉当前页，4 路并发）。
  useEffect(() => {
    if (tab !== "annotation" || data === null) return;
    const vPending = data.items.filter(
      (item) => mapAnnCacheRef.get(`${item.package_id}:${item.version}`) === undefined);
    if (vPending.length === 0) return;
    let bAlive = true;
    setBAnnLoading(true);
    const fnWorker = async () => {
      while (bAlive) {
        const item = vPending.shift();
        if (item === undefined) return;
        const strKey = `${item.package_id}:${item.version}`;
        try {
          const info = await api.getVersion(item.package_id, item.version);
          const bHas = (info.manifest?.entries ?? []).some((entry) => entry.role === "annotation");
          mapAnnCacheRef.set(strKey, bHas);
        } catch {
          // 读取失败不等于"没有标注"：保留可重试的错误态，不把网络/权限故障伪装成空数据。
          mapAnnCacheRef.set(strKey, "error");
        }
        if (bAlive) setAnnTick((n) => n + 1);
      }
    };
    void Promise.all([fnWorker(), fnWorker(), fnWorker(), fnWorker()])
      .finally(() => { if (bAlive) setBAnnLoading(false); });
    return () => { bAlive = false; };
  }, [tab, data, api, nAnnRetry]);

  const vFiltered = useMemo(() => {
    const vItems = data?.items ?? [];
    if (tab === "annotation") {
      return vItems.filter(
        (item) => mapAnnCacheRef.get(`${item.package_id}:${item.version}`) === true);
    }
    return vItems.filter((item) => packageTab(item) === tab);
    // nAnnTick 只用于让识别结果写入后重算过滤；缓存本身在 ref 里。
    // eslint-disable-next-line react-hooks/exhaustive-deps
  }, [data, tab, nAnnTick]);
  const nAnnErrors = tab === "annotation"
    ? (data?.items ?? []).filter((item) =>
        mapAnnCacheRef.get(`${item.package_id}:${item.version}`) === "error").length
    : 0;
  /** 清掉识别失败的缓存项并触发重试。 */
  const retryAnnotationProbes = () => {
    for (const [strKey, value] of mapAnnCacheRef) {
      if (value === "error") mapAnnCacheRef.delete(strKey);
    }
    setNAnnRetry((n) => n + 1);
  };
  /**
   * 统计当前页属于某子栏的条目数。
   *
   * @param key 子栏标识。
   * @returns 当前页中的条目数。
   */
  const fnTabCount = (key: PackageTab): number => {
    const vItems = data?.items ?? [];
    if (key === "annotation") {
      return vItems.filter(
        (item) => mapAnnCacheRef.get(`${item.package_id}:${item.version}`) === true).length;
    }
    return vItems.filter((item) => packageTab(item) === key).length;
  };

  const vSelectedItems = useMemo(
    () => vFiltered.filter((item) => selected.has(item.package_id)),
    [vFiltered, selected],
  );

  // 选择集随数据/子栏变化做"求交保留"而非整体清空：自动刷新（focus/visibilitychange）
  // 会重拉 data，若此时整体清空，用户勾了一半的批量操作会被静默丢弃（可能误删）。
  // 只剔除已不在当前列表的 id，仍存在的保留。
  useEffect(() => {
    setSelected((prev) => {
      if (prev.size === 0) return prev;
      const vIds = new Set((data?.items ?? []).map((item) => item.package_id));
      const next = new Set([...prev].filter((id) => vIds.has(id)));
      return next.size === prev.size ? prev : next;
    });
  }, [data]);
  // 切换子栏是用户主动的语义重置（不同子栏的选中无意义），此时才整体清空。
  useEffect(() => {
    setSelected(new Set());
  }, [tab]);

  useEffect(() => {
    if (bTabTouchedRef.current || data === null) return;
    const mapCounts = { raw: 0, converted: 0, qc: 0 } as Record<PackageTab, number>;
    for (const item of data.items) mapCounts[packageTab(item)] += 1;
    if (mapCounts[tab] > 0) return;
    const strFirst = (["raw", "converted", "qc"] as const).find((key) => mapCounts[key] > 0);
    if (strFirst !== undefined) setTab(strFirst);
  }, [data, tab]);

  /**
   * 切换单个包的选中状态。
   *
   * @param strId 包 ID。
   */
  const toggleOne = (strId: string) => {
    setSelected((prev) => {
      const next = new Set(prev);
      if (next.has(strId)) next.delete(strId);
      else next.add(strId);
      return next;
    });
  };

  /** 选中或清空当前子栏（按过滤后的列表）。 */
  const toggleAll = () => {
    setSelected((prev) =>
      prev.size === vFiltered.length && vFiltered.length > 0
        ? new Set()
        : new Set(vFiltered.map((item) => item.package_id)));
  };

  /**
   * 删除选中的包，每个包删掉全部版本。
   *
   * - 服务端只提供按版本删除，全部版本删掉后包才从列表消失。
   * - 不可逆：调用前必须经过确认。
   */
  const deleteSelected = async () => {
    if (vSelectedItems.length === 0 || busy) return;
    setBusy(true);
    setNotice(null);
    const vErrors: string[] = [];
    let nDeleted = 0;
    for (const item of vSelectedItems) {
      try {
        const vVersions: number[] = [];
        let strCursor: string | null = null;
        do {
          const page = await api.listVersions(item.package_id, {
            limit: 200,
            cursor: strCursor ?? undefined,
          });
          vVersions.push(...page.items.map((v) => v.version));
          strCursor = page.next_cursor;
        } while (strCursor !== null);
        for (const nVersion of vVersions) await api.deleteVersion(item.package_id, nVersion);
        nDeleted += 1;
      } catch (errDelete) {
        vErrors.push(`${item.package_id.slice(0, 8)}：${
          errDelete instanceof SpApiError ? errDelete.message : String(errDelete)}`);
      }
    }
    setBusy(false);
    setSelected(new Set());
    setNotice(`已删除 ${nDeleted} 个数据包${
      vErrors.length ? `；失败 ${vErrors.length} 个：${vErrors.join("；")}` : ""}`);
    await load(cursor);
  };

  /**
   * 为每个选中的包各建一个默认转换任务。
   *
   * - 转换器固定为 hdf5-to-lerobot-v3，参数为空。
   * - 单个失败不影响其余包，失败项汇总到提示里。
   */
  const convertSelected = async () => {
    if (vSelectedItems.length === 0 || busy) return;
    setBusy(true);
    setNotice(null);
    const vErrors: string[] = [];
    let nCreated = 0;
    for (const item of vSelectedItems) {
      try {
        await api.createConversion({
          source_package_id: item.package_id,
          source_version: item.version,
          converter: "hdf5-to-lerobot-v3",
          parameters: {},
        });
        nCreated += 1;
      } catch (errConvert) {
        vErrors.push(`${item.name || item.package_id.slice(0, 8)}：${
          errConvert instanceof SpApiError ? errConvert.message : String(errConvert)}`);
      }
    }
    setBusy(false);
    setSelected(new Set());
    setNotice(`已创建 ${nCreated} 个转换任务${
      vErrors.length ? `；失败 ${vErrors.length} 个：${vErrors.join("；")}` : ""}（可在转换中心查看）`);
  };

  /**
   * 经确认对话框后执行批量删除或批量转换。
   *
   * - 确认框列出受影响的数据包与不可逆后果；取消则不做任何请求。
   *
   * @param strKind 操作类型。
   */
  const requestBulk = async (strKind: "delete" | "convert") => {
    if (vSelectedItems.length === 0 || busy) return;
    const strNames = vSelectedItems.slice(0, 6)
      .map((item) => item.name || item.package_id.slice(0, 8)).join("、")
      + (vSelectedItems.length > 6 ? ` 等 ${vSelectedItems.length} 个` : "");
    const bConfirmed = await requestConfirm({
      strTitle: strKind === "delete" ? "批量删除数据包？" : "批量创建转换任务？",
      strMessage: strKind === "delete"
        ? <p>将删除选中数据包（含全部版本）。删除立即不可见，物理回收按保留期，不能从界面恢复。</p>
        : <p>为选中的原始数据包各创建一个 HDF5→LeRobot v3 转换任务；任务可在转换中心取消。</p>,
      strConfirmLabel: strKind === "delete" ? "确认删除" : "确认创建",
      strCancelLabel: "取消",
      bDanger: strKind === "delete",
      arrDetails: [
        { strLabel: "数量", strValue: `${vSelectedItems.length} 个` },
        { strLabel: "数据包", strValue: strNames },
        ...(strKind === "delete" ? [{ strLabel: "影响", strValue: "全部版本与清单入口" }] : []),
      ],
    });
    if (!bConfirmed) return;
    if (strKind === "delete") await deleteSelected();
    else await convertSelected();
  };

  /** 清空筛选输入与游标历史，回到无条件的第一页。 */
  const clearFilters = () => {
    setDevice(""); setTask(""); setFrom(""); setTo(""); setTagKey(""); setTagValue("");
    setStack([]);
    setCursor(null);
    setQuery({ device: "", task: "", from: "", to: "", tagKey: "", tagValue: "", limit });
  };

  /**
   * 把输入框当前值提交为已执行查询，并回到第一页。
   *
   * - 每次都用新对象，条件未变也会重新取第一页。
   */
  const search = () => {
    setStack([]);
    setCursor(null);
    setQuery({ device, task, from, to, tagKey, tagValue, limit });
  };

  /**
   * 修改每页条数并回到第一页。
   *
   * - 每页条数属于已执行查询的一部分，旧游标随之失效。
   *
   * @param nLimit 新的每页条数。
   */
  const changeLimit = (nLimit: number) => {
    setLimit(nLimit);
    setStack([]);
    setCursor(null);
    setQuery((q) => ({ ...q, limit: nLimit }));
  };

  return (
    <div className="page">
      <div className="page-head">
        <h1>数据包</h1>
        <p className="lede">
          每个数据包返回"满足筛选条件的最高已发布未删除版本"；匹配版本与最新发布头可能不同。
        </p>
        {bCanManage && <p><a href="#/packages/new">＋ 从上传记录新建数据包</a></p>}
      </div>
      <section className="card">
        <div className="filters">
          <label>
            设备
            <input value={device} onChange={(e) => setDevice(e.target.value)} placeholder="精确匹配" />
          </label>
          <label>
            任务
            <input value={task} onChange={(e) => setTask(e.target.value)} placeholder="精确匹配" />
          </label>
          <label>
            采集时间从
            <input value={from} onChange={(e) => setFrom(e.target.value)} placeholder="2026-09-01T00:00:00Z" />
          </label>
          <label>
            到（不含）
            <input value={to} onChange={(e) => setTo(e.target.value)} placeholder="2026-10-01T00:00:00Z" />
          </label>
          <button onClick={search}>查询</button>
          <button type="button" onClick={clearFilters}>清空条件</button>
          {/* 已执行查询与输入框分离：改输入不自动生效，避免筛选与翻页口径错位。 */}
          <span className="muted small">
            {query.device || query.task || query.from || query.to || query.tagKey
              ? `已应用：${[
                  query.device && `设备=${query.device}`,
                  query.task && `任务=${query.task}`,
                  query.from && `从 ${query.from}`,
                  query.to && `到 ${query.to}`,
                  query.tagKey && `标签 ${query.tagKey}=${query.tagValue}`,
                ].filter(Boolean).join(" · ")}`
              : "未设置筛选条件"}
          </span>
          {/* 低频筛选渐进披露：常用的是设备、任务与时间，标签与每页收进折叠区，
              避免一次平铺全部控件。 */}
          <details className="more-filters">
            <summary>更多筛选</summary>
            <div className="filters">
              <label>
                标签键
                <input value={tagKey} onChange={(e) => setTagKey(e.target.value)} placeholder="scene" />
              </label>
              <label>
                标签值
                <input value={tagValue} onChange={(e) => setTagValue(e.target.value)} placeholder="warehouse" />
              </label>
              <label>
                每页
                <select value={limit} onChange={(e) => changeLimit(Number(e.target.value))}>
                  {[20, 50, 100, 200].map((n) => (
                    <option key={n} value={n}>
                      {n}
                    </option>
                  ))}
                </select>
              </label>
            </div>
          </details>
        </div>
      </section>

      <section className="card">
        <div className="seg" role="tablist" aria-label="数据包分类">
          {(["raw", "converted", "qc", "annotation"] as const).map((key) => (
            <button
              key={key}
              role="tab"
              aria-selected={tab === key}
              className={tab === key ? "active" : ""}
              onClick={() => { bTabTouchedRef.current = true; setTab(key); }}
            >
              {key === "raw" ? "原始数据"
                : key === "converted" ? "转换数据"
                : key === "qc" ? "质检数据" : "标注数据"}
              （{key === "annotation" && bAnnLoading ? "…" : fnTabCount(key)}）
            </button>
          ))}
        </div>
        <p className="muted small">
          分类与计数只针对当前页（服务端暂未提供 kind / 标注角色过滤）；翻页或调整筛选后再判断。
        </p>
        <div className="row" style={{ marginTop: 8 }}>
          <button
            disabled={busy || !bCanManage || vSelectedItems.length === 0}
            title={bCanManage ? undefined : "需要数据管理权限"}
            onClick={() => void requestBulk("delete")}
          >
            批量删除{selected.size > 0 ? `（${selected.size}）` : ""}
          </button>
          {tab === "raw" && (
            <button
              disabled={busy || !bCanConvert || vSelectedItems.length === 0}
              title={bCanConvert ? undefined : "需要数据转换权限"}
              onClick={() => void requestBulk("convert")}
            >
              批量转换{selected.size > 0 ? `（${selected.size}）` : ""}
            </button>
          )}
          <span className="muted">已选 {selected.size} / {vFiltered.length}</span>
          <button onClick={() => void load(cursor)} disabled={loading}>刷新</button>
          {busy && <span className="muted">处理中…</span>}
        </div>
        {notice && <p className="muted" role="status">{notice}</p>}
      </section>

      {error && (
        <p className="error" role="alert">
          {error}{" "}
          <button onClick={() => void load(cursor)} disabled={loading}>重试</button>
        </p>
      )}
      {tab === "annotation" && bAnnLoading && (
        <p className="muted" role="status">正在识别含标注的数据包…</p>
      )}
      {tab === "annotation" && !bAnnLoading && nAnnErrors > 0 && (
        <p className="banner warn" role="status">
          本页有 {nAnnErrors} 个数据包的标注能力读取失败，未计入上面的识别结果。
          <button type="button" onClick={retryAnnotationProbes}>重试识别</button>
        </p>
      )}
      {loading && <p className="muted">加载中…</p>}

      {data && (
        <div className="table-scroll">
        <table className="list package-table">
          <thead>
            <tr>
              <th className="col-check">
                <label className="package-select-target">
                  <input
                    type="checkbox"
                    aria-label="全选当前子栏"
                    checked={vFiltered.length > 0 && selected.size === vFiltered.length}
                    onChange={toggleAll}
                  />
                </label>
              </th>
              <th className="col-name">数据包</th>
              <th className="col-type">类型</th>
              <th className="col-ver-match">匹配版本</th>
              <th className="col-ver-latest">最新发布头</th>
              <th className="col-device">设备</th>
              <th className="col-task">任务</th>
              <th className="col-time">采集时间</th>
              <th className="col-tags">标签</th>
              <th className="col-published">发布时间</th>
              <th className="col-actions"></th>
            </tr>
          </thead>
          <tbody>
            {vFiltered.length === 0 && (
              <tr>
                <td colSpan={11}>
                  <div className="empty">
                    <span className="empty-mark" aria-hidden="true">◍</span>
                    <span className="empty-title">
                      {tab === "annotation"
                        ? nAnnErrors > 0
                          ? `本页有 ${nAnnErrors} 个数据包的标注能力读取失败`
                          : "当前页没有含标注的数据包"
                        : "当前页没有匹配的数据包"}
                    </span>
                    <p className="empty-desc">
                      {tab === "annotation"
                        ? nAnnErrors > 0
                          ? "读取失败不等同于没有标注；可重试识别，或到标注工作台查看服务端状态。"
                          : "该子栏按“当前版本清单含 role=annotation 条目”识别；更换筛选条件或到标注工作台提交标注后再看。"
                        : "调整设备、任务、采集时间或标签筛选后重试；清空条件可查看全部数据包。"}
                    </p>
                    {tab === "annotation" && nAnnErrors > 0 && (
                      <button type="button" onClick={retryAnnotationProbes}>重试识别</button>
                    )}
                    {tab !== "annotation" && <button type="button" onClick={clearFilters}>清空筛选条件</button>}
                  </div>
                </td>
              </tr>
            )}
            {vFiltered.map((item) => (
              <tr key={item.package_id}>
                <td className="col-check">
                  <label className="package-select-target">
                    <input
                      type="checkbox"
                      aria-label={`选择数据包 ${item.name || item.package_id}`}
                      checked={selected.has(item.package_id)}
                      onChange={() => toggleOne(item.package_id)}
                    />
                  </label>
                </td>
                <td className="col-name">
                  <a href={`#/package/${item.package_id}`} aria-label={`打开数据包 ${item.name || item.package_id}`}>
                    <svg width="14" height="14" viewBox="0 0 16 16" fill="none" stroke="currentColor"
                      strokeWidth="1.4" strokeLinejoin="round" aria-hidden="true" style={{ verticalAlign: "-2px", marginRight: 4 }}>
                      <path d="M1.5 4.5h5l1.2 1.5h6.8v6.5a1 1 0 0 1-1 1h-11a1 1 0 0 1-1-1v-8Z" />
                    </svg>
                    {item.name || `数据包 ${item.package_id.slice(0, 8)}`}
                  </a>
                  <div className="muted small mono">{item.package_id}</div>
                  <div className="muted small">
                    <span className="num">{item.entry_count ?? 0}</span>{" "}
                    <span className="unit">个文件</span>
                  </div>
                  {/* 容器变窄后隐藏的列在这里补齐，读屏与窄屏用户不丢字段。
                      宽屏（641px 起）用"·"把段串成一条；手机（≤639px）改用
                      .package-sub-list 逐字段成行——手机把表格重排成记录行后，
                      串行文字会折成一团，分字段才扫得动。非当前断点的段仍由
                      .package-sub-narrow / .package-sub-tight 控制显隐。 */}
                  <div className="package-sub muted small">
                    <span className="package-sub-mid">
                      {"最新 v"}{item.latest_version}
                      <span className="package-sub-sep">{" · "}</span>
                      <span className="package-sub-field">{"设备 "}{item.device ?? "-"}</span>
                      <span className="package-sub-sep">{" · "}</span>
                      <span className="package-sub-field">
                        {"标签 "}{Object.entries(item.tags ?? {}).map(([k, v]) => `${k}=${v}`).join(", ") || "-"}
                      </span>
                      <span className="package-sub-sep">{" · "}</span>
                      <span className="package-sub-field">{"发布 "}{item.published_at ?? "-"}</span>
                    </span>
                    <span className="package-sub-narrow">
                      <span className="package-sub-sep">{" · "}</span>
                      <span className="package-sub-field">
                        {item.kind === "derived" ? "转换数据集" : "原始数据集"}
                      </span>
                      <span className="package-sub-sep">{" · "}</span>
                      <span className="package-sub-field">{"任务 "}{item.task ?? "-"}</span>
                    </span>
                    <span className="package-sub-tight">
                      <span className="package-sub-sep">{" · "}</span>
                      <span className="package-sub-field">{"采集 "}{item.captured_at ?? "-"}</span>
                    </span>
                  </div>
                </td>
                <td className="col-type">{item.kind === "derived"
                  ? <span className="chip">转换数据集</span>
                  : <span className="chip">原始数据集</span>}</td>
                <td className="col-ver-match num">v{item.version}</td>
                <td className="col-ver-latest num">v{item.latest_version}</td>
                <td className="col-device">{item.device ?? "-"}</td>
                <td className="col-task">{item.task ?? "-"}</td>
                <td className="col-time num">{item.captured_at ?? "-"}</td>
                <td className="col-tags">{Object.entries(item.tags ?? {}).map(([k, v]) => `${k}=${v}`).join(", ") || "-"}</td>
                <td className="col-published num">{item.published_at ?? "-"}</td>
                <td className="col-actions">
                  <a href={`#/package/${item.package_id}`}>详情</a>
                  {bCanConvert && <>{" · "}<a href={`#/conversions/${item.package_id}/${item.version}`}>转换</a></>}
                </td>
              </tr>
            ))}
          </tbody>
        </table>
        </div>
      )}

      <div className="row pager">
        <button
          disabled={stack.length === 0}
          onClick={() => {
            const prev = stack[stack.length - 1];
            setStack(stack.slice(0, -1));
            setCursor(prev);
          }}
        >
          上一页
        </button>
        <button
          disabled={!data?.next_cursor}
          onClick={() => {
            if (data?.next_cursor) {
              setStack([...stack, cursor]);
              setCursor(data.next_cursor);
            }
          }}
        >
          下一页
        </button>
        <span className="muted">分页为不透明游标，不提供快照一致性</span>
      </div>
      {elConfirm}
    </div>
  );
}