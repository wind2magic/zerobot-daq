/**
 * 抽样入口：列出质检派生包，进入抽检与质量报表。
 *
 * - 本页自己选数据源（质检包 + 版本），不经过数据包列表/详情。
 * - 识别口径：`kind=derived` 且 `tags.converted_by` 以 `lerobot-event-qc` 开头，
 *   与数据包列表的质检分类、审核入口的判据同源。
 * - 抽检报表 `qc/sampling.json` 可能缺失，报表页会退回按索引汇总并标注无报表；
 *   入口不预先探测，避免一页 50 个包同时打服务端。
 * - 列表按游标分页，请求序号校验丢弃过期响应，首页响应覆盖、后续页追加。
 */

import { useCallback, useEffect, useRef, useState } from "react";
import { ApiClient, PackageSummary, describeApiError } from "../api/client";

// 质检派生包判据：只有质检包才带抽检报表。
function bQcPackage(item: PackageSummary): boolean {
  if (item.kind !== "derived") return false;
  return (item.tags?.converted_by ?? "").startsWith("lerobot-event-qc");
}

/**
 * 质检数据集列表。
 *
 * Props 要点：
 * - `api`：后端客户端。
 * - `onOpen`：按包 ID 与版本打开抽检报表。
 */
export function SamplingEntryPage({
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
  const reqSeqRef = useRef(0);
  const aliveRef = useRef(true);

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

  const vQc = items.filter(bQcPackage);

  return (
    <div className="page">
      <div className="page-head">
        <h1>抽样 · 质检数据集</h1>
        <p className="lede">
          抽检与质量报表以质检包的某一版本为单位：在这里选数据集和版本，不经过数据包详情。
        </p>
        <div className="row">
          <button onClick={() => void load(null)} disabled={loading}>
            {loading ? "读取中…" : "刷新"}
          </button>
          <a href="#/review">审核列表 →</a>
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
          <p className="muted">读取质检数据集…</p>
        ) : vQc.length === 0 ? (
          <div className="empty">
            <span className="empty-mark" aria-hidden="true">◍</span>
            <span className="empty-title">还没有质检数据集</span>
            <p className="empty-desc">
              在审核台完成机器质检与人工确认后，Worker 会产出质检包；它的版本会出现在这里，
              可直接查看抽检结果与漏检率/误杀率。
            </p>
            <a href="#/review">去审核列表 →</a>
          </div>
        ) : (
          <table className="list queue-table">
            <thead>
              <tr>
                <th className="col-name">质检数据集</th>
                <th className="col-version">版本</th>
                <th className="col-device">设备</th>
                <th className="col-task">任务</th>
                <th className="col-count">文件数</th>
                <th className="col-actions"></th>
              </tr>
            </thead>
            <tbody>
              {vQc.map((item) => (
                <tr key={item.package_id}>
                  <td className="col-name">
                    <a
                      href={`#/package/${item.package_id}`}
                      aria-label={`打开数据包 ${item.name || item.package_id}`}
                    >
                      {item.name || `质检包 ${item.package_id.slice(0, 8)}`}
                    </a>
                    <div className="muted small mono">{item.package_id}</div>
                    {item.published_at && (
                      <div className="muted small">发布于 {item.published_at}</div>
                    )}
                  </td>
                  <td className="col-version num">
                    v{item.version}
                    {item.version !== item.latest_version && (
                      <div className="muted small">最新 v{item.latest_version}</div>
                    )}
                  </td>
                  <td className="col-device">{item.device ?? "-"}</td>
                  <td className="col-task">{item.task ?? "-"}</td>
                  <td className="col-count num">{item.entry_count ?? 0}</td>
                  <td className="col-actions">
                    <button className="primary" onClick={() => onOpen(item.package_id, item.version)}>
                      查看抽检
                    </button>
                  </td>
                </tr>
              ))}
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
