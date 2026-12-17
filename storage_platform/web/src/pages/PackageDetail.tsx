/**
 * 数据包详情页（§3.1）：版本时间线、状态、清单、文件条目与下载入口。
 *
 * 约束：
 * - 版本按包 ID 与版本号访问，不依赖 latest；版本号单调分配且允许空洞，已删除的版本不返回。
 * - 草稿只对写令牌可见；标注能力以服务端返回的 `enabled` 为准，不能按请求是否成功推断。
 * - 请求序号防护：晚到的旧响应不得覆盖新结果；切包时清空版本、清单与能力查询缓存。
 * - 只取传输层的“提交下载”入口，不订阅作业快照，避免 5Hz 的进度发布带动整页重渲染。
 */

import { useCallback, useEffect, useRef, useState } from "react";
import {
  AnnotationStatus,
  ApiClient,
  ManifestEntry,
  SpApiError,
  VersionInfo,
  VersionSummary,
} from "../api/client";
import { useTransferScope } from "../transfers/TransferProvider";
import { pickDirectory, pickSaveFile, supportsDirectoryDownload, supportsFileDownload, type LocalDirectory } from "../transfers/filesystem";
import { canDo } from "../auth/permissions";
import { useConfirmAction } from "../components/ConfirmDialog";

/**
 * 字节数的可读形式，按 1024 进制分级。
 *
 * @param n 字节数；缺失时返回破折号。
 * @returns `B` / `KiB` / `MiB` / `GiB` 字符串。
 */
function formatBytes(n?: number): string {
  if (n === undefined || n === null) return "-";
  if (n < 1024) return `${n} B`;
  if (n < 1024 ** 2) return `${(n / 1024).toFixed(1)} KiB`;
  if (n < 1024 ** 3) return `${(n / 1024 ** 2).toFixed(1)} MiB`;
  return `${(n / 1024 ** 3).toFixed(2)} GiB`;
}

// 准备状态的中文说明（§3.1 状态机：UNPREPARED → QUEUED → RUNNING → READY，可转 FAILED）。
function describePreparation(strState?: string | null): string {
  switch (strState) {
    case "READY":
      return "已就绪";
    case "QUEUED":
      return "已排队";
    case "RUNNING":
      return "生成中";
    case "FAILED":
      return "失败";
    default:
      return "未准备";
  }
}

// 版本状态中文映射：全中文界面不裸渲染状态枚举（与 describePreparation 同一处理）。
function versionStateLabel(strState: string): string {
  switch (strState) {
    case "PUBLISHED":
      return "已发布";
    case "DRAFT":
      return "草稿";
    default:
      return strState;
  }
}

/**
 * 渲染版本时间线与下载入口。
 *
 * Props 要点：
 * - `api`：业务客户端；变化时重建列表与清单加载。
 * - `project`：用于取传输 scope 的项目 ID。
 * - `packageId`：目标包 ID；变化时清空全部按版本缓存的查询状态。
 *
 * - 版本正文关闭即卸载，历史大清单不长期占用 DOM。
 * - 单文件下载的文件选择器必须在点击调用链里启动，不能先等网络请求。
 */
export function PackageDetailPage({
  api,
  project,
  packageId,
  initialVersion,
}: {
  api: ApiClient;
  project: string;
  packageId: string;
  initialVersion?: number;
}) {
  // 只取“提交下载”的能力，不订阅作业快照：传输进度每 200ms 发布一次，
  // 而本页不展示任何进度数字（提示文案已写明“进度见‘传输’页”）。
  // 整页订阅会让版本时间线与清单表格以 5Hz 重渲染。
  const { manager, getScope } = useTransferScope();
  const bCanManage = canDo(api, "data.manage");
  const { elConfirm, request: requestConfirm } = useConfirmAction();
  const [versions, setVersions] = useState<VersionSummary[]>([]);
  const [cursor, setCursor] = useState<string | null>(null);
  const [more, setMore] = useState(false);
  const [error, setError] = useState<string | null>(null);
  const [openVersion, setOpenVersion] = useState<number | null>(initialVersion ?? null);
  const [hDestDir, setDestDir] = useState<LocalDirectory | null>(null);
  const [jobNote, setJobNote] = useState<string | null>(null);
  // 删除版本（墓碑）：入口只在数据包界面；上传页对已归属文件没有任何操作入口。
  const [nDeleteBusy, setNDeleteBusy] = useState<number | null>(null);
  // 整包下载两步确认：大包（可达 100GB 级）直接弹目录选择器会让人措手不及，
  // 先明示"将拉取全部文件清单并下载"再进入选择器（与删除版本同一确认模式）。
  const [nConfirmDownload, setNConfirmDownload] = useState<number | null>(null);
  // 展开的版本的完整 Manifest 按需加载（列表接口只给摘要，不含 manifest）。
  const [manifestPages, setManifestPages] = useState<Record<number, number>>({});
  const [manifests, setManifests] = useState<Record<number, VersionInfo>>({});
  const manifestSeqRef = useRef(0);

  // 版本列表按版本号倒序分页；已删除版本不返回，草稿需写令牌。
  //
  // - 不能先读 v1 再按 latest 并发探测：v1 删除后整个详情会 404，且版本号有空洞、
  //   上限不可控（版本多时请求量无上限）。
  // - 请求序号守卫：慢响应晚于快响应返回时丢弃，避免旧结果覆盖新结果。
  const seqRef = useRef(0);
  const loadVersions = useCallback(async () => {
    const nSeq = ++seqRef.current;
    setError(null);
    try {
      const page = await api.listVersions(packageId, { limit: 50 });
      if (nSeq !== seqRef.current) return;
      let vItems = page.items;
      if (initialVersion !== undefined && !vItems.some((item) => item.version === initialVersion)) {
        try {
          const exact = await api.getVersion(packageId, initialVersion);
          if (nSeq !== seqRef.current) return;
          if (exact.state === "PUBLISHED") {
            const summary: VersionSummary = {
              package_id: exact.package_id, version: exact.version, state: exact.state,
              expected_parent_version: exact.expected_parent_version,
              latest_version: exact.latest_version, note: exact.note, source: exact.source,
              created_at: exact.created_at, published_at: exact.published_at,
              manifest_digest: exact.manifest_digest,
            };
            vItems = [...vItems, summary].sort((a, b) => b.version - a.version);
          }
        } catch (err) {
          if (nSeq !== seqRef.current) return;
          if (!(err instanceof SpApiError && err.status === 404)) throw err;
        }
      }
      setVersions(vItems);
      setCursor(page.next_cursor);
      setMore(Boolean(page.next_cursor));
      setOpenVersion(initialVersion !== undefined &&
        vItems.some((item) => item.version === initialVersion)
        ? initialVersion : vItems[0]?.version ?? null);
    } catch (e) {
      if (nSeq !== seqRef.current) return;
      setError(
        e instanceof SpApiError
          ? e.status === 404
            ? "数据包不存在或不属于当前项目"
            : `${e.status} ${e.code}: ${e.message}`
          : String(e),
      );
    }
  }, [api, packageId, initialVersion]);

  useEffect(() => {
    void loadVersions();
  }, [loadVersions]);

  // 标注发布等操作会在其它标签页推进版本；回到本页时重新拉取时间线与最新版本。
  useEffect(() => {
    const fnRefresh = () => {
      if (document.visibilityState === "visible") void loadVersions();
    };
    window.addEventListener("focus", fnRefresh);
    document.addEventListener("visibilitychange", fnRefresh);
    return () => {
      window.removeEventListener("focus", fnRefresh);
      document.removeEventListener("visibilitychange", fnRefresh);
    };
  }, [loadVersions]);

  const deleteVersionNow = async (nVersion: number) => {
    setNDeleteBusy(nVersion);
    setError(null);
    try {
      await api.deleteVersion(packageId, nVersion);
      setOpenVersion((cur) => (cur === nVersion ? null : cur));
      await loadVersions();
      // 只有确认这是最后一个可见版本（且没有更早分页）才回列表；否则留在详情
      // 让 loadVersions 刷新剩余版本，避免把还有历史的包误判为空。
      if (versions.length === 1 && versions[0].version === nVersion && !more) {
        window.location.hash = "/packages";
      }
    } catch (e) {
      setError(e instanceof SpApiError ? `${e.status} ${e.code}: ${e.message}` : String(e));
    } finally {
      setNDeleteBusy(null);
    }
  };

  const loadMore = async () => {
    if (!cursor) return;
    const nSeq = ++seqRef.current;
    try {
      const page = await api.listVersions(packageId, { limit: 50, cursor });
      if (nSeq !== seqRef.current) return;
      setVersions((cur) => [...cur, ...page.items]);
      setCursor(page.next_cursor);
      setMore(Boolean(page.next_cursor));
    } catch (e) {
      if (nSeq !== seqRef.current) return;
      setError(e instanceof SpApiError ? `${e.status} ${e.code}: ${e.message}` : String(e));
    }
  };

  // 按需拉取某个版本的完整 Manifest（列表接口只给摘要，不含 manifest）。
  const ensureManifest = useCallback(
    async (nVersion: number) => {
      if (manifests[nVersion]) return;
      const nManifestSeq = manifestSeqRef.current;
      try {
        const info = await api.getVersion(packageId, nVersion);
        if (manifestSeqRef.current !== nManifestSeq) return;
        setManifests((cur) => ({ ...cur, [nVersion]: info }));
      } catch (e) {
        if (manifestSeqRef.current !== nManifestSeq) return;
        setJobNote(
          `读取 v${nVersion} 清单失败：` +
            (e instanceof SpApiError ? `${e.status} ${e.code}: ${e.message}` : String(e)),
        );
      }
    },
    [api, packageId, manifests],
  );

  // 默认展开的版本必须自动加载清单：只设 openVersion 而不取数据会让它永远停在
  // "正在读取清单…"（列表摘要不含 manifest，必须单独请求）。
  useEffect(() => {
    if (openVersion !== null) void ensureManifest(openVersion);
  }, [openVersion, ensureManifest]);

  const toggleVersion = async (nVersion: number) => {
    if (openVersion === nVersion) {
      setOpenVersion(null);
      return;
    }
    setOpenVersion(nVersion);
  };

  const downloadEntry = async (entry: ManifestEntry, nVersion: number) => {
    setJobNote(null);
    try {
      const scope = getScope(project);
      // 文件选择器必须在用户点击的调用链中启动，不能先等网络请求。
      const hFile = !hDestDir && supportsFileDownload() ? await pickSaveFile(entry.path.split("/").pop()!) : undefined;
      manager.download(entry, scope, hDestDir ?? undefined, hFile);
      setJobNote(`已提交 v${nVersion} 下载：${entry.path}，进度见“传输”页。`);
    } catch (errDownload) {
      if (errDownload instanceof DOMException && errDownload.name === "AbortError") return;
      setJobNote(`提交失败：${errDownload instanceof Error ? errDownload.message : String(errDownload)}`);
    }
  };

  const downloadWholePackage = async (nVersion: number) => {
    setJobNote(null);
    try {
      const scope = getScope(project);
      const hDir = hDestDir ?? await pickDirectory();
      setDestDir(hDir);
      manager.downloadPackage(packageId, nVersion, scope, hDir);
      setJobNote(`已提交整包下载：v${nVersion}，进度见“传输”页。`);
    } catch (errDownload) {
      if (errDownload instanceof DOMException && errDownload.name === "AbortError") return;
      setJobNote(`提交失败：${errDownload instanceof Error ? errDownload.message : String(errDownload)}`);
    }
  };

  const chooseDirectory = async () => {
    try { setDestDir(await pickDirectory()); }
    catch (errPicker) {
      if (!(errPicker instanceof DOMException && errPicker.name === "AbortError")) {
        setJobNote(errPicker instanceof Error ? errPicker.message : String(errPicker));
      }
    }
  };

  // 标注入口（docs/lerobot-annotation-design.md §2/§5）。
  //
  // - 能力状态以服务端返回的 enabled 为准，不能按请求是否成功推断；enabled 只表示格式可
  //   标注，预览是否就绪看 preparation.state，两者都在面板里如实展示。
  // - 状态按版本号分桶：时间线上每个版本都有自己的“标注”按钮，共用一份页面级状态会在
  //   “点开 v2 再点 v3、请求未返回”的窗口里用 v2 的结果渲染 v3 的面板。
  const [annotationStatus, setAnnotationStatus] = useState<Record<number, AnnotationStatus>>({});
  const [annotationError, setAnnotationError] = useState<Record<number, string>>({});
  const [annotationLoading, setAnnotationLoading] = useState<Record<number, boolean>>({});
  // 每版本一个请求序号：快速连点同一版本的"标注"时丢弃过期响应，避免先发的
  // 旧结果覆盖后发的新结果（与 loadVersions 同一处理）。
  const annotationSeqRef = useRef<Record<number, number>>({});

  useEffect(() => {
    // 包切换时清掉版本、Manifest 与能力查询缓存；否则旧包的同号版本会在新请求
    // 返回前继续显示，且迟到的 Manifest 响应可能写入新包的状态。
    manifestSeqRef.current += 1;
    setVersions([]);
    setCursor(null);
    setMore(false);
    setOpenVersion(initialVersion ?? null);
    setManifests({});
    setManifestPages({});
    setAnnotationStatus({});
    setAnnotationError({});
    setAnnotationLoading({});
    annotationSeqRef.current = {};
  }, [api, packageId, project, initialVersion]);

  const openAnnotation = async (nVersion: number) => {
    const nSeq = (annotationSeqRef.current[nVersion] ?? 0) + 1;
    annotationSeqRef.current[nVersion] = nSeq;
    setAnnotationLoading((cur) => ({ ...cur, [nVersion]: true }));
    setAnnotationError((cur) => {
      const next = { ...cur };
      delete next[nVersion];
      return next;
    });
    try {
      const status = await api.getAnnotationStatus(packageId, nVersion);
      if (annotationSeqRef.current[nVersion] !== nSeq) return;
      setAnnotationStatus((cur) => ({ ...cur, [nVersion]: status }));
    } catch (e) {
      if (annotationSeqRef.current[nVersion] !== nSeq) return;
      setAnnotationStatus((cur) => {
        const next = { ...cur };
        delete next[nVersion];
        return next;
      });
      setAnnotationError((cur) => ({
        ...cur,
        [nVersion]:
          e instanceof SpApiError ? `${e.status} ${e.code}: ${e.message}` : String(e),
      }));
    } finally {
      if (annotationSeqRef.current[nVersion] === nSeq) {
        setAnnotationLoading((cur) => ({ ...cur, [nVersion]: false }));
      }
    }
  };

  const enterWorkbench = (nVersion: number) => {
    window.location.hash = `/annotation/${packageId}/${nVersion}/0`;
  };

  return (
    <div className="page">
      <div className="page-head">
        <h1>
          数据包 <span className="mono">{packageId}</span>
        </h1>
        <p className="lede">
          版本号从 1 单调分配、允许空洞；删除的版本不显示，历史版本内容不变。
        </p>
      </div>
      {error && <p className="error" role="alert">{error}</p>}

      <section className="card">
        <h2>版本时间线</h2>
        {versions.length === 0 && !error && (
          <div className="empty">
            <span className="empty-mark" aria-hidden="true">◍</span>
            <span className="empty-title">暂无可见版本</span>
            <p className="empty-desc">
              该数据包尚无已发布版本；草稿仅对写令牌可见（R06）。
            </p>
          </div>
        )}
        <ul className="timeline">
          {versions.map((v) => (
            <li key={v.version}>
              <div className="timeline-head">
                <button
                  className={"link" + (openVersion === v.version ? " active" : "")}
                  aria-expanded={openVersion === v.version}
                  onClick={() => void toggleVersion(v.version)}
                >
                  v{v.version}
                </button>
                <span className={"state " + v.state.toLowerCase()}>{versionStateLabel(v.state)}</span>
                {v.source && (
                  <span className="chip">
                    转换自 {v.source.package_id.slice(0, 8)} · v{v.source.version}
                  </span>
                )}
                {v.version === v.latest_version && <span className="chip">最新发布头</span>}
                <span className="muted">发布 {v.published_at ?? "-"}</span>
                {v.note ? <span className="muted">备注 {v.note}</span> : null}
                {v.state === "PUBLISHED" && (
                  nConfirmDownload === v.version ? (
                    <>
                      <span className="muted">将下载该版本全部文件到所选目录。</span>
                      <button onClick={() => {
                        setNConfirmDownload(null);
                        void downloadWholePackage(v.version);
                      }}>确认下载</button>
                      <button onClick={() => setNConfirmDownload(null)}>取消</button>
                    </>
                  ) : (
                    <button onClick={() => setNConfirmDownload(v.version)}>整包下载…</button>
                  )
                )}
                <button onClick={() => void openAnnotation(v.version)}>标注</button>
                {bCanManage && (
                  <button disabled={nDeleteBusy === v.version} onClick={() => {
                    void (async () => {
                      const bConfirmed = await requestConfirm({
                        strTitle: `删除数据包 v${v.version}？`,
                        strMessage: <p>删除后立即不可见，物理回收按保留期；引用该版本的训练清单会被服务端拒绝删除。</p>,
                        strConfirmLabel: "确认删除",
                        strCancelLabel: "取消",
                        bDanger: true,
                        arrDetails: [
                          { strLabel: "数据包", strValue: packageId },
                          { strLabel: "版本", strValue: `v${v.version}` },
                        ],
                      });
                      if (bConfirmed) await deleteVersionNow(v.version);
                    })();
                  }}>
                    {nDeleteBusy === v.version ? "删除中…" : "删除版本"}
                  </button>
                )}
              </div>
              {openVersion === v.version &&
                (() => {
                  const bLoading = Boolean(annotationLoading[v.version]);
                  const optStatus = annotationStatus[v.version];
                  const strErr = annotationError[v.version];
                  if (!bLoading && optStatus === undefined && strErr === undefined) return null;
                  return (
                    <div className="annotation-entry">
                      {bLoading && <p className="muted">正在查询标注能力…</p>}
                      {!bLoading && strErr !== undefined && (
                        <p className="muted">标注能力不可查询：{strErr}</p>
                      )}
                      {!bLoading && optStatus !== undefined && (
                        <>
                          {optStatus.enabled ? (
                            <>
                              <p className="muted">
                                事件标注可用 · 预览{" "}
                                {describePreparation(optStatus.preparation?.state)} · 源版本{" "}
                                {optStatus.source_version} · 发布头 {optStatus.latest_version}
                              </p>
                              <div className="row">
                                <button
                                  className="primary"
                                  onClick={() => enterWorkbench(v.version)}
                                >
                                  进入标注工作台
                                </button>
                                <button
                                  onClick={() => {
                                    window.location.hash = `/review/${packageId}/${v.version}`;
                                  }}
                                >
                                  审核队列
                                </button>
                                <button
                                  onClick={() => {
                                    window.location.hash = `/sampling/${packageId}/${v.version}`;
                                  }}
                                >
                                  抽检报表
                                </button>
                              </div>
                            </>
                          ) : (
                            <p className="muted">
                              该版本不支持事件标注：{optStatus.reason ?? "服务端未给出原因"}
                            </p>
                          )}
                        </>
                      )}
                    </div>
                  );
                })()}
              {/* 关闭的版本卸载正文，避免历史大清单占用 DOM。 */}
              <div
                className={"accordion" + (openVersion === v.version ? " open" : "")}
                aria-hidden={openVersion !== v.version}
              >
                <div className="version-body">
                  {openVersion === v.version && (() => {
                    const detail = manifests[v.version];
                    const meta = detail?.manifest?.metadata;
                    const entries = detail?.manifest?.entries ?? [];
                    const nPage = Math.min(manifestPages[v.version] ?? 0, Math.max(0, Math.ceil(entries.length / 100) - 1));
                    return (
                      <>
                        <p className="muted">
                          设备 {meta?.device ?? "-"} · 任务 {meta?.task ?? "-"} · 采集{" "}
                          {meta?.captured_at ?? "-"} · 标签{" "}
                          {Object.entries(meta?.tags ?? {})
                            .map(([k, val]) => `${k}=${val}`)
                            .join(", ") || "-"}
                        </p>
                        {(detail?.source ?? v.source) && (
                          <p className="muted">
                            来源：包 {(detail?.source ?? v.source)?.package_id} v
                            {(detail?.source ?? v.source)?.version}
                          </p>
                        )}
                        {!detail && openVersion === v.version && (
                          <p className="muted">正在读取清单…</p>
                        )}
                        {detail && (
                          <table className="list">
                            <thead>
                              <tr>
                                <th>路径</th>
                                <th>角色</th>
                                <th>大小</th>
                                <th>SHA-256</th>
                                <th></th>
                              </tr>
                            </thead>
                            <tbody>
                              {entries.length === 0 && (
                                <tr>
                                  <td colSpan={5} className="muted">
                                    该版本没有文件条目
                                  </td>
                                </tr>
                              )}
                              {entries.slice(nPage * 100, (nPage + 1) * 100).map((entry) => (
                                <tr key={entry.path}>
                                  <td className="mono">{entry.path}</td>
                                  <td>{entry.role}</td>
                                  <td>{formatBytes(entry.size)}</td>
                                  <td className="mono sha">{entry.sha256 ?? "-"}</td>
                                  <td>
                                    <button
                                      onClick={() => void downloadEntry(entry, v.version)}
                                    >
                                      下载
                                    </button>
                                  </td>
                                </tr>
                              ))}
                            </tbody>
                          </table>
                        )}
                        {entries.length > 100 && <div className="row" aria-label="文件清单分页">
                          <button disabled={nPage === 0} onClick={() => setManifestPages((map) => ({ ...map, [v.version]: nPage - 1 }))}>上一页</button>
                          <span>第 {nPage + 1} / {Math.ceil(entries.length / 100)} 页 · {entries.length} 个文件</span>
                          <button disabled={(nPage + 1) * 100 >= entries.length} onClick={() => setManifestPages((map) => ({ ...map, [v.version]: nPage + 1 }))}>下一页</button>
                        </div>}
                      </>
                    );
                  })()}
                </div>
              </div>
            </li>
          ))}
        </ul>
        {more && (
          <div className="row">
            <button onClick={() => void loadMore()}>加载更早的版本</button>
          </div>
        )}
      </section>

      <section className="card">
        <h2>下载设置</h2>
        <p>目标目录：{hDestDir?.name ?? "尚未选择；单文件下载时可选择保存文件"}</p>
        {supportsDirectoryDownload() && <div className="row">
          <button onClick={() => void chooseDirectory()}>选择下载目录</button>
          {hDestDir && <button onClick={() => setDestDir(null)}>清除目录选择</button>}
        </div>}
        <p className="muted">选择目录后可恢复未完成的下载；整包按包 ID 和版本创建子目录，已有不同内容的文件不会被覆盖。
          下载期间请保持网页打开，预留临时分段与最终文件的磁盘空间。</p>
        {!supportsDirectoryDownload() && <p className="muted">大文件和整包下载请使用 HTTPS 下的 Chrome 或 Edge；当前浏览器单文件兼容下载上限为 64 MiB。</p>}
        {jobNote && <p role="status" aria-live="polite" className="muted">{jobNote}</p>}
      </section>
      {elConfirm}
    </div>
  );
}
