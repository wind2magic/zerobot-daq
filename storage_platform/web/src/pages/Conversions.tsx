/**
 * 转换中心（§3.1 / §4.2）：选择原始数据集 → 创建任务 → 轮询状态 → 显示输出。
 *
 * - 输入包/版本/转换器都从服务端读取后用下拉选择：手填 32 位 ID 容易错，也看不到
 *   数据集名称与可用版本。
 * - 部署未启用转换服务（任务接口 404/405）时按 §5.3 显示"未启用"占位，不伪造能力。
 * - 轮询每 3s 合并首页任务，不重置分页；慢请求不会被下一个 tick 作废。
 * - 异步结果按会话代际与请求序号校验，切换项目后的迟到响应不写入新界面。
 */

import { useCallback, useEffect, useMemo, useRef, useState } from "react";
import {
  ApiClient,
  ConversionTask,
  PackageSummary,
  SpApiError,
  VersionSummary,
} from "../api/client";

const kNotDeployed = "not_deployed";

// 可选转换器（worker/sp_worker/converters.py 的注册名）。Worker 可以注册更多；
// 这里只列用户可选的内置项，lerobot-event-qc 由质检入口单独提交；未部署 Worker 时
// 任务会停在 QUEUED。
const kConverters = [
  { value: "hdf5-to-lerobot-v3", label: "HDF5 → LeRobot v3（hdf5-to-lerobot-v3）" },
  { value: "jsonl-compact", label: "JSONL 压缩（jsonl-compact）" },
  { value: "lerobot-v3-preview", label: "LeRobot v3 预览（lerobot-v3-preview）" },
];

/**
 * 把异常转成可显示的错误文案。
 *
 * @param e 任意异常。
 * @returns 404/405 返回 kNotDeployed 标记（界面据此显示"未启用"）；SpApiError 给出
 *   状态码与错误码；其余转成字符串。
 */
function describeError(e: unknown): string {
  if (e instanceof SpApiError) {
    if (e.status === 404 || e.status === 405) return kNotDeployed;
    return `${e.status} ${e.code}: ${e.message}`;
  }
  return String(e);
}

/**
 * 按创建时间倒序排任务。
 *
 * @param vItems 待排序任务，不修改入参。
 * @returns 新数组：created_at 倒序，同时间再按 task_id 升序保持稳定。
 * @note 服务端按 task_id 字典序返回（docs/api.md），界面要的是最新任务在最前。
 */
function sortTasks(vItems: ConversionTask[]): ConversionTask[] {
  return [...vItems].sort((a, b) => {
    const nCmp = String(b.created_at ?? "").localeCompare(String(a.created_at ?? ""));
    return nCmp !== 0 ? nCmp : a.task_id.localeCompare(b.task_id);
  });
}

/**
 * 合并两批任务，按 task_id 去重。
 *
 * @param vCurrent 当前列表。
 * @param vIncoming 新读到的任务；同 ID 覆盖旧条目。
 * @returns 按 sortTasks 规则排序的新数组。
 */
function mergeTasks(vCurrent: ConversionTask[], vIncoming: ConversionTask[]): ConversionTask[] {
  const mapTasks = new Map(vCurrent.map((task) => [task.task_id, task]));
  for (const task of vIncoming) mapTasks.set(task.task_id, task);
  return sortTasks([...mapTasks.values()]);
}

/**
 * 任务状态的中文文案。
 *
 * @param strState 服务端任务状态。
 * @returns 已知状态的中文名；未知状态原样返回。
 */
function stateLabel(strState: string): string {
  return ({ QUEUED: "排队中", RUNNING: "运行中", SUCCEEDED: "转换成功",
    FAILED: "转换失败", CANCELED: "已取消" } as Record<string, string>)[strState] ?? strState;
}

/**
 * 取任务的阶段文案。
 *
 * @param task 转换任务。
 * @returns QUEUED 返回"排队中"；RUNNING 按进度分段：0–40 下载输入、40–50 转换、
 *   50–95 上传产物、95–100 发布，取消请求中返回"等待 Worker 停止"；其余状态返回空串。
 * @note 转换子进程没有细粒度上报，50% 会停留到转换结束，用阶段文字说明"在做转换"。
 */
function stageLabel(task: ConversionTask): string {
  if (task.state === "QUEUED") return "排队中";
  if (task.state === "RUNNING") {
    if (task.cancel_requested) return "等待 Worker 停止";
    const nProgress = task.progress ?? 0;
    if (nProgress < 40) return "下载输入";
    if (nProgress <= 50) return "转换中";
    if (nProgress < 95) return "上传产物";
    return "发布中";
  }
  return "";
}

/**
 * 下拉选项里的数据集标签。
 *
 * @param item 数据包摘要。
 * @returns 「名称 · 原始/转换 · v版本 [· 设备]」。
 */
function packageLabel(item: PackageSummary): string {
  const strName = item.name?.trim() || `数据包 ${item.package_id.slice(0, 8)}`;
  const strKind = item.kind === "derived" ? "转换" : "原始";
  const strDevice = item.device ? ` · ${item.device}` : "";
  return `${strName} · ${strKind} · v${item.version}${strDevice}`;
}

/**
 * 转换中心页。
 *
 * Props 要点：
 * - api：当前项目作用域的客户端。
 * - initialPackageId / initialVersion：深链带入的固定输入；不在首页列表时单独注入。
 * - 列表页与"加载更多"用 limit=50，轮询用 limit=200 并最多多扫一页。
 */
export function ConversionsPage({ api, initialPackageId, initialVersion }: {
  api: ApiClient; initialPackageId?: string; initialVersion?: number;
}) {
  // ---- 可选输入（服务端读取）----
  const [packages, setPackages] = useState<PackageSummary[]>([]);
  const [bPackagesLoading, setBPackagesLoading] = useState(false);
  const [packagesError, setPackagesError] = useState<string | null>(null);
  const [strPackageCursor, setPackageCursor] = useState<string | null>(null);
  const [strPackageQuery, setStrPackageQuery] = useState("");
  const [bPackagesMore, setBPackagesMore] = useState(false);
  const [versions, setVersions] = useState<VersionSummary[]>([]);
  const [bVersionsLoading, setBVersionsLoading] = useState(false);
  const [strVersionCursor, setVersionCursor] = useState<string | null>(null);
  const [bVersionsMore, setBVersionsMore] = useState(false);

  const [packageId, setPackageId] = useState(initialPackageId ?? "");
  const [version, setVersion] = useState(initialVersion ? String(initialVersion) : "");
  const vPackagesShown = useMemo(() => {
    const strNeedle = strPackageQuery.trim().toLowerCase();
    if (!strNeedle) return packages;
    return packages.filter((item) => item.package_id === packageId
      || (item.name ?? "").toLowerCase().includes(strNeedle)
      || item.package_id.includes(strNeedle)
      || (item.device ?? "").toLowerCase().includes(strNeedle)
      || (item.task ?? "").toLowerCase().includes(strNeedle));
  }, [packages, strPackageQuery, packageId]);
  const [converter, setConverter] = useState("");
  const [parameters, setParameters] = useState("{}");
  const [items, setItems] = useState<ConversionTask[]>([]);
  const [cursor, setCursor] = useState<string | null>(null);
  const [more, setMore] = useState(false);
  const [error, setError] = useState<string | null>(null);
  const [notDeployed, setNotDeployed] = useState(false);
  const [submitNote, setSubmitNote] = useState<string | null>(null);
  const [strSubmittedTaskId, setStrSubmittedTaskId] = useState<string | null>(null);
  const [bSubmitting, setBSubmitting] = useState(false);
  const [bRefreshing, setBRefreshing] = useState(false);
  const [strRefreshedAt, setStrRefreshedAt] = useState<string | null>(null);
  // 请求序号：切换项目会重建 api 并重新加载，旧项目的迟到响应不得
  // 写入新项目界面。只有编号最新的刷新可更新列表、游标与错误。
  const reqSeqRef = useRef(0);
  const sessionSeqRef = useRef(0);
  const itemsRef = useRef(items);
  itemsRef.current = items;
  const optReadingSeqRef = useRef<number | null>(null);
  const optPollCursorRef = useRef<string | null>(null);
  const mapRetryKeysRef = useRef(new Map<string, string>());

  const readActiveTasks = useCallback(async (vPage: ConversionTask[], nSeq: number) => {
    // 列表首页之外的已知活跃任务也要跟踪到终态，单条失败不阻断其它任务。
    const setHeadIds = new Set(vPage.map((task) => task.task_id));
    const vPending = itemsRef.current.filter((task) =>
      ["QUEUED", "RUNNING"].includes(task.state) && !setHeadIds.has(task.task_id));
    const vReadErrors: string[] = [];
    for (let nIndex = 0; nIndex < vPending.length; nIndex += 4) {
      const vResults = await Promise.allSettled(vPending.slice(nIndex, nIndex + 4)
        .map((task) => api.getConversion(task.task_id)));
      if (nSeq !== reqSeqRef.current) return vReadErrors;
      const vTasks = vResults.flatMap((res) => res.status === "fulfilled" ? [res.value] : []);
      setItems((cur) => mergeTasks(cur, vTasks));
      vResults.forEach((res, nOffset) => {
        if (res.status === "rejected") vReadErrors.push(
          `${vPending[nIndex + nOffset].task_id}: ${String(res.reason)}`);
      });
    }
    return vReadErrors;
  }, [api]);

  const refresh = useCallback(async () => {
    const nSeq = ++reqSeqRef.current;
    optReadingSeqRef.current = nSeq;
    setBRefreshing(true);
    setError(null);
    try {
      const page = await api.listConversions({ limit: 50 });
      if (nSeq !== reqSeqRef.current) return; // 已被更新的刷新/会话取代，丢弃
      setItems((cur) => mergeTasks(cur, page.items));
      // API 按随机 task_id 排序；首页不能代替新建任务响应或活跃任务详情。
      setCursor(page.next_cursor);
      setMore(Boolean(page.next_cursor));
      setNotDeployed(false);
      const vReadErrors = await readActiveTasks(page.items, nSeq);
      if (nSeq !== reqSeqRef.current) return;
      setError(vReadErrors.length ? `部分任务状态读取失败：${vReadErrors.join("；")}` : null);
      if (vReadErrors.length === 0) setStrRefreshedAt(new Date().toLocaleTimeString());
    } catch (e) {
      if (nSeq !== reqSeqRef.current) return; // 迟到的旧错误不得覆盖新会话界面
      const described = describeError(e);
      if (described === kNotDeployed) {
        setNotDeployed(true);
        setItems([]);
        setCursor(null);
        setMore(false);
      } else {
        setError(described);
      }
    } finally {
      if (optReadingSeqRef.current === nSeq) optReadingSeqRef.current = null;
      if (nSeq === reqSeqRef.current) setBRefreshing(false);
    }
  }, [api, readActiveTasks]);

  // 轮询：合并首页任务到当前列表，而不是重置分页。这样"加载更多"不会
  // 让自动刷新永久停摆，新任务与状态变化也能持续进入当前视图。
  const poll = useCallback(async () => {
    // 慢请求不能被下一个 3 秒 tick 永久作废；手动刷新/翻页仍可取代本轮。
    const nSeq = reqSeqRef.current;
    if (optReadingSeqRef.current === nSeq) return;
    optReadingSeqRef.current = nSeq;
    try {
      const page = await api.listConversions({ limit: 200 });
      if (nSeq !== reqSeqRef.current) return;
      setItems((cur) => mergeTasks(cur, page.items));
      const vReadErrors = await readActiveTasks(page.items, nSeq);
      if (nSeq !== reqSeqRef.current) return;
      // 每轮最多多读一页，逐步发现其它页面创建的任务，不反复扫描全部历史。
      const strScanCursor = optPollCursorRef.current ?? page.next_cursor;
      if (strScanCursor) {
        const jsNext = await api.listConversions({ limit: 200, cursor: strScanCursor });
        if (nSeq !== reqSeqRef.current) return;
        setItems((cur) => mergeTasks(cur, jsNext.items));
        optPollCursorRef.current = jsNext.next_cursor;
      }
      setNotDeployed(false);
      setError(vReadErrors.length ? `部分任务状态读取失败：${vReadErrors.join("；")}` : null);
      if (vReadErrors.length === 0) setStrRefreshedAt(new Date().toLocaleTimeString());
    } catch (e) {
      if (nSeq !== reqSeqRef.current) return;
      const described = describeError(e);
      if (described === kNotDeployed) {
        setNotDeployed(true);
        setItems([]);
        setCursor(null);
        setMore(false);
      } else {
        setError(described);
      }
    } finally {
      if (optReadingSeqRef.current === nSeq) optReadingSeqRef.current = null;
    }
  }, [api, readActiveTasks]);

  // 输入数据集列表：优先加载，深链包即使不在首页 200 条里也必须作为已解析项注入。
  useEffect(() => {
    const hAbort = new AbortController();
    setBPackagesLoading(true);
    setPackagesError(null);
    api.listPackages({ limit: 200, signal: hAbort.signal })
      .then((page) => {
        if (hAbort.signal.aborted) return;
        let vItems = page.items;
        if (initialPackageId && !vItems.some((item) => item.package_id === initialPackageId)) {
          vItems = [{
            package_id: initialPackageId,
            name: `数据包 ${initialPackageId.slice(0, 8)}`,
            kind: "raw",
            version: initialVersion ?? 1,
            latest_version: initialVersion ?? 1,
            tags: {},
          }, ...vItems];
        }
        setPackages(vItems);
        setPackageCursor(page.next_cursor);
        setBPackagesMore(Boolean(page.next_cursor));
        const optFirst = vItems.find((item) => item.kind !== "derived") ?? vItems[0];
        setPackageId((cur) => cur || optFirst?.package_id || "");
      })
      .catch((errLoad) => {
        if (hAbort.signal.aborted) return;
        setPackagesError(describeError(errLoad));
      })
      .finally(() => {
        if (!hAbort.signal.aborted) setBPackagesLoading(false);
      });
    return () => hAbort.abort();
  }, [api, initialPackageId, initialVersion]);

  const loadMorePackages = async () => {
    if (!strPackageCursor || bPackagesLoading) return;
    setBPackagesLoading(true);
    try {
      const page = await api.listPackages({ limit: 200, cursor: strPackageCursor });
      setPackages((cur) => {
        const setIds = new Set(cur.map((item) => item.package_id));
        return [...cur, ...page.items.filter((item) => !setIds.has(item.package_id))];
      });
      setPackageCursor(page.next_cursor);
      setBPackagesMore(Boolean(page.next_cursor));
    } catch (errLoad) {
      setPackagesError(describeError(errLoad));
    } finally {
      setBPackagesLoading(false);
    }
  };

  // 选中包的已发布版本；深链指定的旧版本不在首页 50 条时单独读取并注入。
  useEffect(() => {
    if (!packageId) {
      setVersions([]);
      setVersion("");
      return;
    }
    const hAbort = new AbortController();
    setBVersionsLoading(true);
    void (async () => {
      try {
        const page = await api.listVersions(packageId, { limit: 50, signal: hAbort.signal });
        if (hAbort.signal.aborted) return;
        let vPublished = page.items.filter((item) => item.state === "PUBLISHED");
        const bWantedThisPackage = initialVersion !== undefined && packageId === initialPackageId;
        if (bWantedThisPackage && !vPublished.some((item) => item.version === initialVersion)) {
          try {
            const jsInfo = await api.getVersion(packageId, initialVersion!);
            if (!hAbort.signal.aborted && jsInfo.state === "PUBLISHED") {
              vPublished = [...vPublished, {
                package_id: jsInfo.package_id, version: jsInfo.version, state: jsInfo.state,
                expected_parent_version: jsInfo.expected_parent_version,
                latest_version: jsInfo.latest_version, published_at: jsInfo.published_at,
                manifest_digest: jsInfo.manifest_digest,
              }];
            }
          } catch {
            // 指定版本不可读：保留首页可选版本，提交前摘要仍会显示实际输入的包/版本。
          }
        }
        if (hAbort.signal.aborted) return;
        vPublished.sort((a, b) => b.version - a.version);
        setVersions(vPublished);
        setVersionCursor(page.next_cursor);
        setBVersionsMore(Boolean(page.next_cursor));
        const optWanted = bWantedThisPackage
          ? vPublished.find((item) => item.version === initialVersion)
          : undefined;
        setVersion((cur) => (optWanted ? String(optWanted.version)
          : cur && vPublished.some((item) => String(item.version) === cur) ? cur
            : vPublished[0] ? String(vPublished[0].version) : ""));
      } catch (errLoad) {
        if (hAbort.signal.aborted) return;
        setVersions([]);
        setVersion("");
        setError(describeError(errLoad));
      } finally {
        if (!hAbort.signal.aborted) setBVersionsLoading(false);
      }
    })();
    return () => hAbort.abort();
  }, [api, packageId, initialPackageId, initialVersion]);

  const loadMoreVersions = async () => {
    if (!strVersionCursor || bVersionsLoading) return;
    setBVersionsLoading(true);
    try {
      const page = await api.listVersions(packageId, { limit: 50, cursor: strVersionCursor });
      const vPublished = page.items.filter((item) => item.state === "PUBLISHED");
      setVersions((cur) => {
        const setVersions = new Set(cur.map((item) => item.version));
        return [...cur, ...vPublished.filter((item) => !setVersions.has(item.version))]
          .sort((a, b) => b.version - a.version);
      });
      setVersionCursor(page.next_cursor);
      setBVersionsMore(Boolean(page.next_cursor));
    } catch (errLoad) {
      setError(describeError(errLoad));
    } finally {
      setBVersionsLoading(false);
    }
  };

  const loadMore = async () => {
    if (!cursor) return;
    const nSeq = ++reqSeqRef.current;
    optReadingSeqRef.current = nSeq;
    setBRefreshing(true);
    try {
      const page = await api.listConversions({ limit: 50, cursor });
      if (nSeq !== reqSeqRef.current) return; // 会话已切换：丢弃旧项目的追加页
      setItems((cur) => mergeTasks(cur, page.items));
      setCursor(page.next_cursor);
      setMore(Boolean(page.next_cursor));
      setError(null);
      setStrRefreshedAt(new Date().toLocaleTimeString());
    } catch (e) {
      if (nSeq !== reqSeqRef.current) return;
      setError(describeError(e));
    } finally {
      if (optReadingSeqRef.current === nSeq) optReadingSeqRef.current = null;
      if (nSeq === reqSeqRef.current) setBRefreshing(false);
    }
  };

  useEffect(() => {
    // api 变化代表项目/会话作用域变化，旧项目的任务列表不能在新请求期间继续显示。
    ++sessionSeqRef.current;
    setItems([]);
    itemsRef.current = [];
    optPollCursorRef.current = null;
    mapRetryKeysRef.current.clear();
    setCursor(null);
    setMore(false);
    setError(null);
    setNotDeployed(false);
    setSubmitNote(null);
    setStrSubmittedTaskId(null);
    setBSubmitting(false);
    setStrRefreshedAt(null);
    void refresh();
    // §6：任务状态 1-3 秒轮询；poll 合并而不重置分页。
    const timer = setInterval(() => void poll(), 3000);
    return () => {
      clearInterval(timer);
      ++reqSeqRef.current;
      ++sessionSeqRef.current;
    };
  }, [poll, refresh]);

  const submit = async (optRetryTask?: ConversionTask) => {
    if (bSubmitting) return;
    setSubmitNote(null);
    const strSourcePackage = optRetryTask ? optRetryTask.source_package_id : packageId;
    const nSourceVersion = optRetryTask ? optRetryTask.source_version : Number(version);
    const strConverter = optRetryTask ? optRetryTask.converter : converter;
    if (!strSourcePackage || !nSourceVersion || !strConverter) {
      setSubmitNote("请先选择输入数据包、版本与转换器");
      return;
    }
    let params: unknown;
    try {
      params = optRetryTask ? optRetryTask.parameters ?? {} : JSON.parse(parameters);
      if (params === null || typeof params !== "object" || Array.isArray(params)) {
        setSubmitNote("参数必须是 JSON 对象");
        return;
      }
    } catch {
      setSubmitNote("参数必须是合法 JSON");
      return;
    }
    const nSessionSeq = sessionSeqRef.current;
    let strRetryKey: string | undefined;
    if (optRetryTask) {
      strRetryKey = mapRetryKeysRef.current.get(optRetryTask.task_id);
      if (!strRetryKey) {
        // 仅显式重新转换开启新意图；双击、网络重试与重复点击旧任务均复用此键。
        strRetryKey = `web-conv-retry-${optRetryTask.task_id}-${Date.now().toString(36)}-${Math.random().toString(36).slice(2)}`;
        mapRetryKeysRef.current.set(optRetryTask.task_id, strRetryKey);
      }
    }
    setBSubmitting(true);
    try {
      const res = await api.createConversion({
        source_package_id: strSourcePackage,
        source_version: nSourceVersion,
        converter: strConverter,
        parameters: params,
      }, strRetryKey);
      if (nSessionSeq !== sessionSeqRef.current) return;
      ++reqSeqRef.current;
      optReadingSeqRef.current = null;
      setBRefreshing(false);
      // 幂等 POST 可能重放创建时的 QUEUED 快照，真实状态必须以单任务 GET 为准。
      setItems((cur) => mergeTasks(cur, [res]));
      itemsRef.current = mergeTasks(itemsRef.current, [res]);
      setStrSubmittedTaskId(res.task_id);
      setNotDeployed(false);
      setSubmitNote("任务已受理，正在查询当前状态…");
      try {
        const task = await api.getConversion(res.task_id);
        if (nSessionSeq !== sessionSeqRef.current) return;
        ++reqSeqRef.current;
        optReadingSeqRef.current = null;
        setBRefreshing(false);
        setItems((cur) => mergeTasks(cur, [task]));
        itemsRef.current = mergeTasks(itemsRef.current, [task]);
        setSubmitNote(null);
      } catch (errRead) {
        if (nSessionSeq !== sessionSeqRef.current) return;
        setSubmitNote("任务已受理，请以下方当前任务的实时状态为准。");
        setError(`当前任务状态读取失败，将自动重试：${String(errRead)}`);
      }
    } catch (e) {
      if (nSessionSeq !== sessionSeqRef.current) return;
      const described = describeError(e);
      if (described === kNotDeployed) {
        setNotDeployed(true);
        setSubmitNote(
          "当前部署未启用转换服务：请确认后端已启动，且已部署转换 Worker。",
        );
      } else {
        setSubmitNote(`创建失败：${described}`);
      }
    } finally {
      if (nSessionSeq === sessionSeqRef.current) setBSubmitting(false);
    }
  };

  const cancel = async (id: string) => {
    const nSessionSeq = sessionSeqRef.current;
    try {
      await api.cancelConversion(id);
      if (nSessionSeq !== sessionSeqRef.current) return;
      const task = await api.getConversion(id);
      if (nSessionSeq !== sessionSeqRef.current) return;
      ++reqSeqRef.current;
      optReadingSeqRef.current = null;
      setBRefreshing(false);
      setItems((cur) => mergeTasks(cur, [task]));
      itemsRef.current = mergeTasks(itemsRef.current, [task]);
    } catch (e) {
      if (nSessionSeq !== sessionSeqRef.current) return;
      setError(describeError(e) === kNotDeployed ? "当前部署未启用转换服务" : describeError(e));
    }
  };
  const optSubmittedTask = items.find((task) => task.task_id === strSubmittedTaskId);

  return (
    <div className="page">
      <div className="page-head">
        <h1>转换中心</h1>
        <p className="lede">
          转换在 Linux Worker 执行：读取固定输入版本、产出新 Blob 与新版本并自动发布（§4.3）。
        </p>
      </div>
      {notDeployed && (
        <p className="banner">
          当前部署未启用转换服务（任务接口返回 404/405）：
          请确认后端已启动并已部署转换 Worker。
        </p>
      )}
      <section className="card">
        <h2>创建转换任务</h2>
        <p className="muted">
          输入数据包与版本来自已发布的数据集；转换完成后 Worker 会创建新的“转换数据集”并
          自动发布，可在<a href="#/packages">数据包</a>页查看。
        </p>
        {packagesError && <p className="error" role="alert">读取数据包失败：{packagesError}</p>}
        {!bPackagesLoading && !packagesError && packages.length === 0 && <p className="muted">
          还没有可用的数据包。先到<a href="#/transfers">传输</a>上传文件并在
          <a href="#/packages/new">新建数据包</a>发布。
        </p>}
        <div className="filters">
          <label>
            输入数据包
            <select value={packageId} onChange={(e) => {
              setPackageId(e.target.value);
              setVersion("");
            }}
              disabled={bPackagesLoading || packages.length === 0}>
              <option value="">{bPackagesLoading ? "读取中…" : "选择数据包"}</option>
              {vPackagesShown.map((item) => (
                <option key={item.package_id} value={item.package_id}>{packageLabel(item)}</option>
              ))}
            </select>
          </label>
          <label>
            输入版本
            <select value={version} onChange={(e) => setVersion(e.target.value)}
              disabled={bVersionsLoading || versions.length === 0}>
              <option value="">
                {bVersionsLoading ? "读取中…" : versions.length === 0 ? "无已发布版本" : "选择版本"}
              </option>
              {versions.map((item) => (
                <option key={item.version} value={item.version}>
                  v{item.version}{item.published_at ? ` · ${item.published_at}` : ""}
                </option>
              ))}
            </select>
          </label>
          <label>
            转换器
            <select value={converter} onChange={(e) => setConverter(e.target.value)}>
              <option value="">选择转换器</option>
              {kConverters.map((item) => (
                <option key={item.value} value={item.value}>{item.label}</option>
              ))}
            </select>
          </label>
        </div>
        <div className="row">
          <label className="conv-search">筛选已加载数据包
            <input value={strPackageQuery} placeholder="名称 / ID / 设备 / 任务"
              onChange={(e) => setStrPackageQuery(e.target.value)} />
          </label>
          {bPackagesMore && <button type="button" disabled={bPackagesLoading}
            onClick={() => void loadMorePackages()}>
            {bPackagesLoading ? "读取中…" : "加载更多数据包"}
          </button>}
          {bVersionsMore && <button type="button" disabled={bVersionsLoading}
            onClick={() => void loadMoreVersions()}>
            {bVersionsLoading ? "读取中…" : "加载更多版本"}
          </button>}
        </div>
        {packageId && version && (
          <p className="muted" role="status">
            固定输入：<span className="mono">{packageId}</span> · v{version}
            （创建任务后不随发布头变化）
          </p>
        )}
        <label>
          参数（JSON）
          <textarea
            rows={3}
            value={parameters}
            onChange={(e) => setParameters(e.target.value)}
          />
        </label>
        <div className="row">
          <button
            disabled={bSubmitting || !packageId || !version || !converter}
            onClick={() => void submit()}
          >
            {bSubmitting ? "创建中…" : "创建任务"}
          </button>
        </div>
        {submitNote && <p className="muted" role="status">{submitNote}</p>}
        {optSubmittedTask && <div className="banner" role="status">
          <p>当前任务：<span className="mono">{optSubmittedTask.task_id}</span></p>
          <p>{optSubmittedTask.state === "RUNNING" && optSubmittedTask.cancel_requested
              ? "取消中" : stateLabel(optSubmittedTask.state)} · {optSubmittedTask.progress ?? 0}%
            {optSubmittedTask.state === "QUEUED" && " · 等待 Worker 领取，尚无转换结果"}
            {optSubmittedTask.state === "RUNNING" && ` · ${stageLabel(optSubmittedTask)}`}
            {optSubmittedTask.state === "CANCELED" && " · 任务已取消，不会生成转换结果"}
          </p>
          {optSubmittedTask.result_package_id && <a href={`#/package/${optSubmittedTask.result_package_id}`}>
            打开当前任务的转换结果 v{optSubmittedTask.result_version ?? "-"}
          </a>}
          {optSubmittedTask.error && <p className="error">{optSubmittedTask.error}</p>}
          {["SUCCEEDED", "FAILED", "CANCELED"].includes(optSubmittedTask.state) &&
            <button disabled={bSubmitting} onClick={() => void submit(optSubmittedTask)}>重新转换当前任务</button>}
        </div>}
      </section>

      {error && <p className="error" role="alert">刷新失败，保留已显示任务并自动重试：{error}</p>}

      <section className="card">
        <h2>任务列表</h2>
        <div className="row" style={{ marginBottom: 8 }}>
          <button disabled={bRefreshing} onClick={() => void refresh()}>
            {bRefreshing ? "刷新中…" : "立即刷新"}
          </button>
          <span className="muted small" role="status">
            每 3 秒刷新状态；已加载任务按创建时间倒序
            {strRefreshedAt && `；最近刷新 ${strRefreshedAt}`}
          </span>
        </div>
        <div className="table-scroll">
        <table className="list conv-table">
          <thead>
            <tr>
              <th className="col-task">任务</th>
              <th className="col-state">状态</th>
              <th className="col-progress">进度</th>
              <th className="col-input">输入</th>
              <th className="col-output">输出</th>
              <th className="col-error">错误</th>
              <th className="col-actions"></th>
            </tr>
          </thead>
          <tbody>
            {items.length === 0 && (
              <tr>
                <td colSpan={7} className="muted">
                  {bRefreshing ? "正在读取转换任务…" : error ? "任务读取失败，请稍后重试" : "暂无转换任务"}
                </td>
              </tr>
            )}
            {items.map((task) => {
              const id = task.task_id;
              return (
                <tr key={id}>
                  <td className="col-task mono">{id.slice(0, 8)}</td>
                  <td className="col-state">
                    <span className={"state " + (task.state ?? "").toLowerCase()}>
                      {task.state === "RUNNING" && task.cancel_requested ? "取消中" : stateLabel(task.state) || "-"}
                    </span>
                    {task.state === "QUEUED" && <span className="muted small"> 等待 Worker 领取</span>}
                  </td>
                  <td className="col-progress num">
                    {task.progress ?? 0}%
                    {stageLabel(task) && (
                      <span className="muted small"> {stageLabel(task)}</span>
                    )}
                  </td>
                  <td className="col-input mono small conv-id">
                    {task.source_package_id
                      ? <a href={`#/package/${task.source_package_id}`}
                           title={task.source_package_id}>
                          {task.source_package_id.slice(0, 8)}…
                        </a>
                      : "-"} v{task.source_version ?? "-"}
                  </td>
                  <td className="col-output mono small conv-id">
                    {task.result_package_id
                      ? <a href={`#/package/${task.result_package_id}`}
                           title={task.result_package_id}>
                          查看转换结果 v{task.result_version ?? "-"}
                        </a>
                      : task.state === "CANCELED" ? "已取消，无结果" : "-"}
                  </td>
                  <td className="col-error">
                    {task.error
                      ? <details><summary className="conv-error" title={task.error}>{task.error}</summary>
                          <p>{task.error}</p></details>
                      : "-"}
                  </td>
                  <td className="col-actions">
                    {["QUEUED", "RUNNING"].includes(task.state) && (
                      <button disabled={task.cancel_requested} onClick={() => void cancel(id)}>
                        {task.cancel_requested ? "取消中…" : "取消"}
                      </button>
                    )}
                    {["SUCCEEDED", "FAILED", "CANCELED"].includes(task.state) &&
                      <button disabled={bSubmitting} onClick={() => void submit(task)}>重新转换</button>}
                  </td>
                </tr>
              );
            })}
          </tbody>
        </table>
        </div>
        {more && (
          <div className="row">
            <button disabled={bRefreshing} onClick={() => void loadMore()}>加载更多任务</button>
          </div>
        )}
      </section>
    </div>
  );
}
