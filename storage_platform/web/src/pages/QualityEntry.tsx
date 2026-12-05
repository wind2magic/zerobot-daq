/**
 * 标注与审核入口页：按状态分页列出待处理任务。
 *
 * - 先读能力开关；未启用时退回旧的入口页（标注）或旧的队列（审核）。
 * - 「我的返工」与「公共待领取」都查 RETURNED，分别带 mine 与 unassigned 过滤。
 * - 10s 轮询，仅在标签页可见时发起请求；卸载后清定时器并让在途响应失效。
 * - 响应按自增代次校验，切 tab 后到达的旧结果被丢弃；切 tab 同时重置游标。
 */

import type { ReactNode } from "react";
import { useCallback, useEffect, useRef, useState } from "react";
import { ApiClient, describeApiError } from "../api/client";
import { qualityLabel, qualityTone, type QualityFlow, type QualityPage } from "../api/workflow";
import { AnnotationEntryPage } from "./AnnotationEntry";
import { ReviewEntryPage } from "./ReviewEntry";

const kAnnotationTabs = [
  ["UNSUBMITTED", "待标注"],
  ["MINE", "我的返工"],
  ["PUBLIC", "公共待领取"],
  ["SUBMITTED", "已提交"],
];
const kReviewTabs = [
  ["AWAITING_REVIEW", "待人工确认"],
  ["NEEDS_CONFIRMATION", "待进一步确认"],
  ["APPROVED", "已合格"],
  ["RETURNED", "退回修改"],
  ["QUARANTINED", "已隔离"],
  ["QC_FAILED", "检查异常"],
];

function countFor(page: QualityPage | null, strKey: string): number | null {
  if (!page) return null;
  const nCount = page.counts[strKey as keyof typeof page.counts];
  return typeof nCount === "number" ? nCount : null;
}

/**
 * 标注与审核任务入口。
 *
 * Props 要点：
 * - `api`：后端客户端。
 * - `mode`：`annotation` 为标注与返工视图，`review` 为质检审核视图；决定 tab 集合。
 * - `packageId`：限定单个数据包，缺省时列全部。
 * - `legacyQueue`：能力关闭时的旧队列，仅审核模式使用。
 * - `onOpen`：带包、版本、集号与模式进入工作台；路径由任务状态决定。
 */
export function QualityEntryPage({ api, mode, packageId, legacyQueue, onOpen }: {
  legacyQueue?: ReactNode; api: ApiClient; mode: "annotation" | "review"; packageId?: string;
  onOpen: (strPackage: string, nVersion: number, nEpisode: number, strMode: "annotation" | "review") => void;
}) {
  const [bEnabled, setBEnabled] = useState<boolean | null>(null);
  const [strTab, setStrTab] = useState(mode === "annotation" ? "UNSUBMITTED" : "AWAITING_REVIEW");
  const [page, setPage] = useState<QualityPage | null>(null);
  const [strError, setStrError] = useState<string | null>(null);
  const [bBusy, setBBusy] = useState(false);
  const [strCursor, setStrCursor] = useState<string | undefined>();
  const nGeneration = useRef(0);
  // 同 useQualityFlow：api 会随会话刷新重建，不应成为"重拉"信号；
  // 403 是终态，记下后不再轮询该能力。
  const apiRef = useRef(api);
  apiRef.current = api;
  const bCapabilityDeniedRef = useRef(false);

  const load = useCallback(async () => {
    if (bCapabilityDeniedRef.current) return;
    const nCurrent = ++nGeneration.current;
    setBBusy(true);
    setStrError(null);
    try {
      const jsCapability = await apiRef.current.qualityCapability();
      if (nCurrent !== nGeneration.current) return;
      setBEnabled(jsCapability.enabled);
      if (!jsCapability.enabled) return;
      const jsPage = await apiRef.current.listQuality({
        state: strTab === "MINE" || strTab === "PUBLIC" ? "RETURNED" : strTab,
        mine: strTab === "MINE" ? true : undefined,
        unassigned: strTab === "PUBLIC" ? true : undefined,
        package_id: packageId,
        limit: 50,
        cursor: strCursor,
      });
      if (nCurrent === nGeneration.current) setPage(jsPage);
    } catch (err) {
      if (nCurrent !== nGeneration.current) return;
      // 403：当前用户没有质量能力，重试不会改变结果，记下并停轮询。
      if ((err as { status?: number })?.status === 403) bCapabilityDeniedRef.current = true;
      setStrError(describeApiError(err));
    } finally {
      if (nCurrent === nGeneration.current) setBBusy(false);
    }
  }, [strTab, strCursor, packageId]);

  useEffect(() => {
    setPage(null);
    void load();
    // 轮询只在该页可见时刷新；后台标签页继续打请求只会白耗服务端。
    const nTimer = window.setInterval(() => {
      if (bCapabilityDeniedRef.current) { window.clearInterval(nTimer); return; }
      if (!document.hidden) void load();
    }, 10_000);
    return () => {
      ++nGeneration.current;
      window.clearInterval(nTimer);
    };
  }, [load]);

  if (bEnabled === false) {
    return mode === "annotation"
      ? <AnnotationEntryPage api={api} onOpen={(strPackage, nVersion) => onOpen(strPackage, nVersion, 0, "annotation")} />
      : legacyQueue ?? <ReviewEntryPage api={api} onOpen={(strPackage, nVersion) => onOpen(strPackage, nVersion, 0, "review")} />;
  }

  function open(jsFlow: QualityFlow) {
    onOpen(
      jsFlow.package_id,
      jsFlow.annotation_version ?? 1,
      jsFlow.episode_index,
      jsFlow.state === "RETURNED" || jsFlow.state === "UNSUBMITTED" ? "annotation" : "review",
    );
  }

  const vTabs = mode === "annotation" ? kAnnotationTabs : kReviewTabs;
  const bLoading = bEnabled === null;

  return (
    <div className="page quality-page">
      <header className="quality-head">
        <div>
          <h1>{mode === "annotation" ? "标注与返工" : "质检审核"}</h1>
          <p className="lede">
            {mode === "annotation" ? "领取、继续或提交标注。" : "确认机器检查结果。"}
          </p>
        </div>
        <button disabled={bBusy} onClick={() => void load()}>
          {bBusy ? "刷新中…" : "刷新"}
        </button>
      </header>

      <div className="quality-tabs" role="tablist" aria-label="任务视图">
        {vTabs.map(([strKey, strLabel]) => {
          const nCount = countFor(page, strKey);
          return (
            <button
              role="tab"
              key={strKey}
              id={`quality-tab-${strKey}`}
              aria-controls="quality-panel"
              aria-selected={strKey === strTab}
              className={"quality-tab" + (strKey === strTab ? " active" : "")}
              onClick={() => {
                setStrTab(strKey);
                setStrCursor(undefined);
              }}
            >
              {strLabel}
              {nCount !== null && <span className="quality-tab-count">{nCount}</span>}
            </button>
          );
        })}
      </div>

      {strError && <p className="error" role="alert">{strError}</p>}

      <section
        className="card quality-card"
        id="quality-panel"
        role="tabpanel"
        aria-labelledby={`quality-tab-${strTab}`}
      >
        <table className="quality-table">
          <thead>
            <tr>
              <th>数据包 / 集</th>
              <th>状态</th>
              <th>标注版本</th>
              <th>接收人</th>
              <th />
            </tr>
          </thead>
          <tbody>
            {bLoading && (
              <tr><td colSpan={5} className="quality-empty">正在读取…</td></tr>
            )}
            {!bLoading && page?.items.length === 0 && (
              <tr>
                <td colSpan={5} className="quality-empty">
                  <strong>暂无任务</strong>
                  <span className="muted">当前视图没有需要处理的数据。</span>
                </td>
              </tr>
            )}
            {page?.items.map((jsFlow) => (
              <tr key={`${jsFlow.package_id}/${jsFlow.episode_index}`}>
                <td>
                  <div className="quality-id">
                    <strong className="mono" title={jsFlow.package_id}>
                      {jsFlow.package_id.slice(0, 8)}
                    </strong>
                    <span className="muted">第 {jsFlow.episode_index} 集</span>
                  </div>
                </td>
                <td>
                  <span className={`state ${qualityTone(jsFlow.state)}`}>
                    {qualityLabel(jsFlow)}
                  </span>
                  {jsFlow.state === "QC_FAILED" && (
                    <span className="quality-hint">检查未完成</span>
                  )}
                </td>
                <td className="mono">v{jsFlow.annotation_version ?? "—"}</td>
                <td className="quality-assignee">
                  {jsFlow.assignee_id || <span className="muted">公共待领取</span>}
                </td>
                <td className="quality-action">
                  <button onClick={() => open(jsFlow)}>
                    {jsFlow.actions?.includes("annotate")
                      ? "领取/修改"
                      : jsFlow.actions?.includes("review")
                        ? "审核"
                        : "查看"}
                  </button>
                </td>
              </tr>
            ))}
          </tbody>
        </table>
        <div className="quality-pager">
          <button disabled={!strCursor || bBusy}
            onClick={() => setStrCursor(undefined)}>第一页</button>
          <button disabled={!page?.next_cursor || bBusy}
            onClick={() => setStrCursor(page?.next_cursor ?? undefined)}>下一页</button>
        </div>
      </section>
    </div>
  );
}
