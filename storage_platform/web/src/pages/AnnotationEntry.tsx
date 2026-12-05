/**
 * 标注入口：直接列出转换后的数据集，逐包探测标注能力。
 *
 * - 不绕道数据包详情；就绪的行一键进入标注工作台。
 * - 转换数据 = `kind=derived` 且 `converted_by` 不以 `lerobot-event-qc` 开头，
 *   与数据包列表「转换数据 / 质检数据」的分类规则相同。
 * - 能力取 `GET /v1/packages/{id}/versions/{ver}/annotation` 的 `enabled` 与
 *   `preparation`，判据与版本详情一致；不能按「请求是否成功」推断。
 */

import { useCallback, useEffect, useRef, useState } from "react";
import { AnnotationStatus, ApiClient, PackageSummary, describeApiError } from "../api/client";
import { runPool } from "./queueProbe";

type ProbeResult = AnnotationStatus | "error";

/**
 * 探测结果的缓存键。
 *
 * @param item 数据包摘要。
 * @returns `包ID:版本` 形式的键。
 */
function strProbeKey(item: PackageSummary): string {
  return `${item.package_id}:${item.version}`;
}

/**
 * 判断数据包是否为标注目标：质检派生的不算。
 *
 * @param item 数据包摘要。
 * @returns 属于转换数据且非质检派生时为 true。
 */
function bConverted(item: PackageSummary): boolean {
  if (item.kind !== "derived") return false;
  return !(item.tags?.converted_by ?? "").startsWith("lerobot-event-qc");
}

/**
 * 把探测结果映射成表格中的状态文案与色调。
 *
 * @param jsProbe 探测结果；`undefined` 表示请求尚未返回。
 * @returns 文案、色调类名与能否进入标注工作台。
 */
function describeCapability(jsProbe: ProbeResult | undefined): {
  strText: string;
  strTone: string;
  bReady: boolean;
} {
  if (jsProbe === undefined) return { strText: "检查中…", strTone: "queued", bReady: false };
  if (jsProbe === "error") return { strText: "能力检查失败", strTone: "failed", bReady: false };
  if (!jsProbe.enabled) {
    return {
      strText: jsProbe.reason ? `不可标注：${jsProbe.reason}` : "不可标注",
      strTone: "failed",
      bReady: false,
    };
  }
  const optPrep = jsProbe.preparation;
  switch (optPrep?.state) {
    case "READY":
      return { strText: "就绪", strTone: "succeeded", bReady: true };
    case "QUEUED":
      return { strText: "排队准备中", strTone: "queued", bReady: false };
    case "RUNNING":
      return { strText: `准备中 ${optPrep.progress ?? 0}%`, strTone: "running", bReady: false };
    case "FAILED":
      return { strText: "准备失败", strTone: "failed", bReady: false };
    default:
      return { strText: "未准备", strTone: "queued", bReady: false };
  }
}

/**
 * 渲染转换后数据集列表与逐行标注能力。
 *
 * Props 要点：
 * - `api` 已绑定端点的客户端。
 * - `onOpen` 进入标注工作台，参数为包 ID 与版本号。
 */
export function AnnotationEntryPage({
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
  // 探测去重：同一包在途时，翻页/状态更新触发的重跑不再重复请求。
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

  // 逐包探测标注能力（4 路并发）；结果按 pkg:version 缓存，翻页只补新增。
  useEffect(() => {
    const vPending = items.filter(
      (item) =>
        bConverted(item) &&
        probes[strProbeKey(item)] === undefined &&
        !inFlightRef.current.has(strProbeKey(item)),
    );
    if (vPending.length === 0) return;
    for (const item of vPending) inFlightRef.current.add(strProbeKey(item));
    setBProbing(true);
    void runPool(vPending, 4, async (item) => {
      const strKey = strProbeKey(item);
      let jsProbe: ProbeResult;
      try {
        jsProbe = await api.getAnnotationStatus(item.package_id, item.version);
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

  const vConverted = items.filter(bConverted);

  return (
    <div className="page">
      <div className="page-head">
        <h1>标注 · 转换后的数据集</h1>
        <p className="lede">
          转换产出的数据集在这里直接进入标注工作台。能力与准备状态以服务端返回为准；
          未就绪的会显示原因，稍后刷新即可。
        </p>
        <div className="row">
          <button onClick={() => void load(null)} disabled={loading}>
            {loading ? "读取中…" : "刷新"}
          </button>
          <a href="#/conversions">转换中心 →</a>
          {bProbing && <span className="muted small">正在检查标注能力…</span>}
        </div>
      </div>

      {error && (
        <p className="error" role="alert">
          {error}{" "}
          <button onClick={() => void load(null)}>重试</button>
        </p>
      )}

      <section className="card">
        {loading && items.length === 0 ? (
          <p className="muted">读取转换后的数据集…</p>
        ) : vConverted.length === 0 ? (
          <div className="empty">
            <span className="empty-mark" aria-hidden="true">◍</span>
            <span className="empty-title">还没有转换后的数据集</span>
            <p className="empty-desc">
              在「转换中心」把原始数据转成 LeRobot v3 布局后，可标注的数据集会出现在这里。
            </p>
            <a href="#/conversions">去转换中心 →</a>
          </div>
        ) : (
          <table className="list queue-table">
            <thead>
              <tr>
                <th className="col-name">数据集</th>
                <th className="col-version">版本</th>
                <th className="col-device">设备</th>
                <th className="col-task">任务</th>
                <th className="col-capability">标注能力</th>
                <th className="col-actions"></th>
              </tr>
            </thead>
            <tbody>
              {vConverted.map((item) => {
                const jsProbe = probes[strProbeKey(item)];
                const cap = describeCapability(jsProbe);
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
                      <div className="muted small">
                        <span className="num">{item.entry_count ?? 0}</span>{" "}
                        <span className="unit">个文件</span>
                      </div>
                    </td>
                    <td className="col-version num">
                      v{item.version}
                      {item.version !== item.latest_version && (
                        <div className="muted small">最新 v{item.latest_version}</div>
                      )}
                    </td>
                    <td className="col-device">{item.device ?? "-"}</td>
                    <td className="col-task">{item.task ?? "-"}</td>
                    <td className="col-capability">
                      <span className={"state " + cap.strTone}>{cap.strText}</span>
                    </td>
                    <td className="col-actions">
                      <button
                        className={cap.bReady ? "primary" : ""}
                        disabled={!cap.bReady}
                        title={
                          cap.bReady
                            ? "进入标注工作台"
                            : "标注能力就绪后可进入；原因见左侧状态"
                        }
                        onClick={() => onOpen(item.package_id, item.version)}
                      >
                        标注
                      </button>
                    </td>
                  </tr>
                );
              })}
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
