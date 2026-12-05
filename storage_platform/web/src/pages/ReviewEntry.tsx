/**
 * 审核入口：列出已发布标注的数据集，一键进入该版本的审核队列。
 *
 * - 识别口径与数据包列表的"标注数据"子栏一致：逐包读当前版本清单，看是否有
 *   role=annotation 条目；条目数即该版本已发布的标注条目（按集分布的 JSONL）。
 * - 识别只读当前版本清单，不下载清单文件本身。
 * - 4 路并发探测，避免一页 50 个包同时打服务端。
 * - 探测失败的行单列并允许重试，不假装该数据集没有标注。
 */

import { useCallback, useEffect, useRef, useState } from "react";
import { ApiClient, PackageSummary, describeApiError } from "../api/client";
import { runPool } from "./queueProbe";

interface AnnotationInfo {
  // 该版本清单里 role=annotation 的条目数（>0 才进列表）。
  nEntries: number;
}

type ProbeResult = AnnotationInfo | "error";

/**
 * 探测结果的缓存键。
 *
 * @param item 数据包摘要。
 * @returns `包ID:版本`，同一包的不同版本各自缓存。
 */
function strProbeKey(item: PackageSummary): string {
  return `${item.package_id}:${item.version}`;
}

/**
 * 审核入口页。
 *
 * Props 要点：
 * - api：当前项目作用域的客户端。
 * - onOpen：进入指定包/版本的审核队列，由上层切路由。
 * - 加载与探测都按请求序号丢弃迟到响应，翻页时旧页结果不覆盖新列表。
 */
export function ReviewEntryPage({
  api,
  onOpen,
}: {
  api: ApiClient;
  onOpen: (packageId: string, version: number) => void;
}) {
  const [items, setItems] = useState<PackageSummary[]>([]);
  const [nextCursor, setNextCursor] = useState<string | null>(null);
  const [loading, setLoading] = useState(true);
  const [error, setError] = useState<string | null>(null);
  const [probes, setProbes] = useState<Record<string, ProbeResult>>({});
  const [bProbing, setBProbing] = useState(false);
  const reqSeqRef = useRef(0);
  const aliveRef = useRef(true);
  const inFlightRef = useRef(new Set<string>());

  const load = useCallback(
    async (strCursor: string | null) => {
      const nSeq = ++reqSeqRef.current;
      setLoading(true);
      setError(null);
      try {
        const page = await api.listPackages({ limit: 50, cursor: strCursor ?? undefined });
        if (nSeq !== reqSeqRef.current) return;
        setItems((cur) => (strCursor === null ? page.items : [...cur, ...page.items]));
        setNextCursor(page.next_cursor);
      } catch (e) {
        if (nSeq !== reqSeqRef.current) return;
        setError(describeApiError(e));
      } finally {
        if (nSeq === reqSeqRef.current) setLoading(false);
      }
    },
    [api],
  );

  useEffect(() => {
    aliveRef.current = true;
    void load(null);
    return () => {
      aliveRef.current = false;
    };
  }, [load]);

  // 逐包识别"当前版本是否含已发布标注"（4 路并发；结果按 pkg:version 缓存）。
  useEffect(() => {
    const vPending = items.filter(
      (item) =>
        probes[strProbeKey(item)] === undefined && !inFlightRef.current.has(strProbeKey(item)),
    );
    if (vPending.length === 0) return;
    for (const item of vPending) inFlightRef.current.add(strProbeKey(item));
    setBProbing(true);
    void runPool(vPending, 4, async (item) => {
      const strKey = strProbeKey(item);
      let jsProbe: ProbeResult;
      try {
        const info = await api.getVersion(item.package_id, item.version);
        const nEntries = (info.manifest?.entries ?? []).filter(
          (entry) => entry.role === "annotation",
        ).length;
        jsProbe = { nEntries };
      } catch {
        jsProbe = "error";
      } finally {
        inFlightRef.current.delete(strKey);
      }
      if (!aliveRef.current) return;
      setProbes((cur) => ({ ...cur, [strKey]: jsProbe }));
    }).finally(() => {
      if (aliveRef.current) setBProbing(false);
    });
  }, [items, probes, api]);

  // 只展示"确有已发布标注"的行；检查失败的行单列在末尾（可重试），不假装没有标注。
  const vAnnotated = items.filter((item) => {
    const jsProbe = probes[strProbeKey(item)];
    return jsProbe !== undefined && jsProbe !== "error" && jsProbe.nEntries > 0;
  });
  const vFailed = items.filter((item) => probes[strProbeKey(item)] === "error");
  const bAllProbed =
    items.length > 0 && items.every((item) => probes[strProbeKey(item)] !== undefined);

  return (
    <div className="page">
      <div className="page-head">
        <h1>审核 · 已标注的数据</h1>
        <p className="lede">
          已发布标注的数据集在这里直接进入审核队列（按 episode 列状态、QC 判定与优先级）。
        </p>
        <div className="row">
          <button onClick={() => void load(null)} disabled={loading}>
            {loading ? "读取中…" : "刷新"}
          </button>
          <a href="#/annotation">标注列表 →</a>
          {bProbing && <span className="muted small">正在识别已标注的数据集…</span>}
        </div>
      </div>

      {error && (
        <p className="error" role="alert">
          {error}{" "}
          <button onClick={() => void load(null)}>重试</button>
        </p>
      )}

      <section className="card">
        {items.length === 0 && loading ? (
          <p className="muted">读取数据集…</p>
        ) : vAnnotated.length === 0 && vFailed.length === 0 && !bProbing && bAllProbed ? (
          <div className="empty">
            <span className="empty-mark" aria-hidden="true">◍</span>
            <span className="empty-title">还没有标注后的数据</span>
            <p className="empty-desc">
              在标注工作台提交并发布后，数据集的当前版本会带上标注条目，这里就能进入审核队列。
            </p>
            <a href="#/annotation">去标注列表 →</a>
          </div>
        ) : (
          <table className="list queue-table">
            <thead>
              <tr>
                <th className="col-name">数据集</th>
                <th className="col-version">版本</th>
                <th className="col-device">设备</th>
                <th className="col-task">任务</th>
                <th className="col-count">标注条目</th>
                <th className="col-actions"></th>
              </tr>
            </thead>
            <tbody>
              {vAnnotated.map((item) => {
                const jsProbe = probes[strProbeKey(item)];
                const nEntries = jsProbe !== undefined && jsProbe !== "error"
                  ? jsProbe.nEntries
                  : 0;
                return (
                  <tr key={item.package_id}>
                    <td className="col-name">
                      <a
                        href={`#/package/${item.package_id}`}
                        aria-label={`打开数据包 ${item.name || item.package_id}`}
                      >
                        {item.name || `数据包 ${item.package_id.slice(0, 8)}`}
                      </a>
                      <div className="muted small mono">{item.package_id}</div>
                    </td>
                    <td className="col-version num">
                      v{item.version}
                      {item.version !== item.latest_version && (
                        <div className="muted small">最新 v{item.latest_version}</div>
                      )}
                    </td>
                    <td className="col-device">{item.device ?? "-"}</td>
                    <td className="col-task">{item.task ?? "-"}</td>
                    <td className="col-count num">{nEntries}</td>
                    <td className="col-actions">
                      <button className="primary" onClick={() => onOpen(item.package_id, item.version)}>
                        审核
                      </button>
                    </td>
                  </tr>
                );
              })}
              {/* 识别失败的数据集不静默丢弃，也不假装没有标注：列出并允许整页重试。 */}
              {vFailed.map((item) => (
                <tr key={`${item.package_id}-failed`}>
                  <td className="col-name">
                    {item.name || `数据包 ${item.package_id.slice(0, 8)}`}
                    <div className="muted small mono">{item.package_id}</div>
                  </td>
                  <td className="col-version num">v{item.version}</td>
                  <td className="col-device">{item.device ?? "-"}</td>
                  <td className="col-task">{item.task ?? "-"}</td>
                  <td className="col-count">
                    <span className="state failed">识别失败</span>
                  </td>
                  <td className="col-actions">
                    <button onClick={() => setProbes((cur) => {
                      const next = { ...cur };
                      delete next[strProbeKey(item)];
                      return next;
                    })}>
                      重试
                    </button>
                  </td>
                </tr>
              ))}
              {bProbing && (
                <tr>
                  <td colSpan={6} className="muted">
                    正在识别其余数据集…
                  </td>
                </tr>
              )}
            </tbody>
          </table>
        )}
        {nextCursor !== null && (
          <div className="row pager">
            <button onClick={() => void load(nextCursor)} disabled={loading}>
              {loading ? "加载中…" : "加载更多"}
            </button>
          </div>
        )}
      </section>
    </div>
  );
}
