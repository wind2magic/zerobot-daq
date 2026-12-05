/**
 * 审核队列页：按 episode 汇总标注、领取与审核状态，并给出 QC 判定与优先级。
 *
 * 数据来源：
 * - Episode 状态接口给出已有状态记录的标注 / 领取 / 审核状态。
 * - QC 索引（派生包 `qc/index.json`，§11.2）给出每集的判定与优先级。
 *
 * 约束：
 * - 队列只收 REVIEW / REJECT；PASS 的抽检样本由 `qc/sampling.json` 标记后才能领取（§10.2）。
 * - 排序见 model.ts：P0 物理冲突 > P1 边界严重 > P2 其余，同级按 QC 分升序。
 * - 每次交互只取一页，每页最多 200 集。
 * - 状态与 QC 索引按同一版本快照落地；请求序号隔离换项目 / 换包后的迟到响应。
 */

import { useCallback, useEffect, useMemo, useRef, useState } from "react";
import { ApiClient, AnnotationEpisodeStatus, QcIndex, SamplingReport, SpApiError }
  from "../api/client";
import {
  formatQcScore,
  isQueueMember,
  orderReviewQueue,
  type ReviewQueueItem,
} from "../annotation/model";
import { invalidateQcDiscovery } from "../annotation/qcDiscovery";
import { RunQcAction } from "../components/RunQcAction";

interface QueueRow extends ReviewQueueItem {
  published_version: number;
  review_seq: number;
  has_draft: boolean;
  sampled: boolean;
}

/**
 * 渲染审核队列与分页控件。
 *
 * Props 要点：
 * - `api`：业务客户端；客户端对象放 ref，只有 `scopeId` 作为语义依赖。
 * - `packageId`、`version`：队列所属包与版本，变化即清表重载。
 * - `onOpenEpisode`：打开单集复核。
 * - `onBack`：返回审核列表。
 *
 * - 视口宽度 ≤ 640px 时改为整页渲染，附加信息折进 Episode 单元格的二级行。
 * - 卸载时递增请求序号并中止在途请求，旧分页不会继续写状态。
 */
export function ReviewQueuePage({
  api,
  packageId,
  version,
  onOpenEpisode,
  onBack,
}: {
  api: ApiClient;
  packageId: string;
  version: number;
  onOpenEpisode: (nEpisode: number) => void;
  onBack: () => void;
}) {
  const [nextCursor, setNextCursor] = useState<string | undefined>(undefined);
  const [pageCursors, setPageCursors] = useState<(string | undefined)[]>([undefined]);
  const [pageIndex, setPageIndex] = useState(0);
  const [scrollTop, setScrollTop] = useState(0);
  const viewportRef = useRef<HTMLDivElement | null>(null);
  const [compactRows, setCompactRows] = useState(() =>
    typeof window !== "undefined" && typeof window.matchMedia === "function" &&
      window.matchMedia("(max-width: 640px)").matches);
  useEffect(() => {
    if (typeof window === "undefined" || typeof window.matchMedia !== "function") return;
    const media = window.matchMedia("(max-width: 640px)");
    const onChange = () => {
      setCompactRows(media.matches);
      setScrollTop(0);
      if (viewportRef.current) viewportRef.current.scrollTop = 0;
    };
    media.addEventListener("change", onChange);
    return () => media.removeEventListener("change", onChange);
  }, []);
  const [error, setError] = useState<string | null>(null);
  const [loading, setLoading] = useState(true);
  const [statuses, setStatuses] = useState<AnnotationEpisodeStatus[]>([]);
  const [qcIndex, setQcIndex] = useState<QcIndex | null>(null);
  const [qcAbsent, setQcAbsent] = useState(false);
  // 抽样报表：抽中样本（抽中的 PASS/REJECT 也要能领取复核）。
  const [sampling, setSampling] = useState<SamplingReport | null>(null);

  // 请求序号：本页状态分页与 QC 发现有多段在途请求；切换项目后
  // 旧项目的迟到响应绝不能被写入新项目界面。只有编号最新的加载可提交全部状态。
  const reqSeqRef = useRef(0);
  // 客户端放 ref：CSRF 轮换会让 App 重建 ApiClient，若把 api 对象放进 load 的依赖，每次轮换
  // 都会清表并从第一页重拉全部 episode 状态。这个 effect 必须排在下面的加载 effect 之前，
  // 这样同一轮渲染里 load 读到的已是最新客户端。
  const apiRef = useRef(api);
  useEffect(() => {
    apiRef.current = api;
  }, [api]);
  // 在途请求的中止器：换包/版本或卸载时中止，不让旧请求继续翻页。
  const abortRef = useRef<AbortController | null>(null);
  // 卸载没有人再调用 load，reqSeq 不会自己递增：旧实例的在途分页会继续跑完并写状态。
  // 卸载时递增一次让它们在下一步作废，并中止在途请求。
  useEffect(() => () => {
    reqSeqRef.current += 1;
    abortRef.current?.abort();
  }, []);

  // 客户端归属（端点 + 项目 + 用户）。它是重载的语义依赖：CSRF 轮换会重建 ApiClient
  // 但 scopeId 不变——那不该清表重拉；项目/端点/用户变了（scopeId 变）必须重载，否则界面
  // 会一直显示上一个项目的队列。
  const strScopeId = api.scopeId;

  const load = useCallback(async (bRefreshQc = false, strPageCursor?: string) => {
    const nSeq = ++reqSeqRef.current;
    const client = apiRef.current;
    abortRef.current?.abort();
    const controller = new AbortController();
    abortRef.current = controller;
    const signal = controller.signal;
    setLoading(true);
    setError(null);
    setStatuses([]);
    // Episode 状态与 QC 索引必须作为同一版本快照更新。先清空旧 QC/抽样结果，
    // 避免新状态分页已返回而 QC 请求尚未完成时，把旧包的判定套到当前 Episode。
    setQcIndex(null);
    setQcAbsent(false);
    setSampling(null);
    try {
      setNextCursor(undefined);
      // 每次交互仅请求一页。
      const page = await client.listAnnotationEpisodes(packageId, strPageCursor, 200, signal);
      if (nSeq !== reqSeqRef.current) return;
      if (page.next_cursor && page.next_cursor === strPageCursor) {
        throw new Error("Episode 状态分页游标重复，已停止翻页");
      }
      setStatuses(page.items);
      setNextCursor(page.next_cursor || undefined);
      setScrollTop(0);
      if (viewportRef.current) viewportRef.current.scrollTop = 0;
      // QC 索引（可能尚未运行）：缺失不报错，只提示。发现经共享缓存（§8.2），显式刷新时失效。
      if (bRefreshQc) invalidateQcDiscovery(client.scopeId);
      const found = await client.findQcPackage(packageId, version,
                                                { bRefresh: bRefreshQc, signal });
      if (nSeq !== reqSeqRef.current) return;
      if (found === null) {
        setQcIndex(null);
        setQcAbsent(true);
        setSampling(null);
      } else {
        const idx = await client.readQcEntry<QcIndex>(found.qcPackageId, found.qcVersion,
                                                      "qc/index.json", signal);
        if (nSeq !== reqSeqRef.current) return;
        setQcIndex(idx);
        setQcAbsent(false);
        try {
          const jsSampling = await client.readQcEntryOptional<SamplingReport>(
            found.qcPackageId, found.qcVersion, "qc/sampling.json", signal);
          if (nSeq !== reqSeqRef.current) return;
          setSampling(jsSampling);
        } catch {
          // 抽样报表读取失败：命中样本标记缺失即可，不影响队列主流程。
          if (nSeq !== reqSeqRef.current) return;
          setSampling(null);
        }
      }
    } catch (e) {
      if (nSeq !== reqSeqRef.current) return; // 迟到的旧错误不得覆盖新会话界面
      setError(e instanceof SpApiError ? `${e.status} ${e.code}: ${e.message}` : String(e));
    } finally {
      if (nSeq === reqSeqRef.current) setLoading(false);
    }
  }, [packageId, strScopeId, version]);

  useEffect(() => {
    setPageCursors([undefined]);
    setPageIndex(0);
    void load(false);
  }, [load]);

  // 抽中样本集合（§10.2 报表的 selected）：PASS/REJECT 抽中后进队列可领取。
  const setSampled = useMemo(() => new Set<number>([
    ...(sampling?.selected?.pass ?? []), ...(sampling?.selected?.reject ?? [])]), [sampling]);

  const rows: QueueRow[] = useMemo(() => {
    const mapQc = new Map<number, { decision?: string; priority?: string;
                                    s_event?: number | null }>();
    for (const e of qcIndex?.episodes ?? []) {
      // 该页把 QC 索引的 `score`（= `round(核心事件最差 S_event×100)`，0–100，§11.2）
      // 放进模型的 `s_event` 字段：排序用它升序即"同级按 QC 分升序"（§9.5），展示为
      // 「QC 分」列的整数；`null`（无可用核心事件分）按 0 参与排序（未知先审）。
      mapQc.set(e.episode_index, { decision: e.decision, priority: e.priority,
                                   s_event: e.score });
    }
    const v_rows: QueueRow[] = statuses.map((s) => {
      const q = mapQc.get(s.episode_index);
      return {
        episode_index: s.episode_index,
        decision: q?.decision ?? "REVIEW",
        priority: q?.priority ?? "P2",
        s_event: q?.s_event ?? null,
        has_draft: s.has_draft,
        lease_holder: s.lease?.display_name ?? null,
        published_version: s.episode_published_version,
        review_seq: s.review_seq,
        sampled: setSampled.has(s.episode_index),
      };
    });
    return orderReviewQueue(
      v_rows.filter((r) => isQueueMember(r.decision, r.sampled))) as QueueRow[];
  }, [qcIndex, statuses, setSampled]);

  // 桌面固定行高可窗口化；窄屏把附加信息换行放入 Episode，行高随内容变化，
  // 因此按服务端分页展示本页（最多 200 集），避免用 52px 偏移跳过条目。
  const nRowHeight = 52;
  const nStart = compactRows ? 0 : Math.min(Math.max(0, rows.length - 1), Math.max(0, Math.floor(scrollTop / nRowHeight) - 4));
  const nEnd = compactRows ? rows.length : Math.min(rows.length, nStart + 24);
  const changePage = (nIndex: number, strCursor?: string) => {
    if (pageCursors.slice(0, nIndex).includes(strCursor)) {
      setError("Episode 状态分页游标重复，已停止翻页");
      return;
    }
    setPageIndex(nIndex);
    // 刷新后下一页游标可能变化：替换当前位置并丢弃旧前向历史，避免返回时重用过期游标。
    setPageCursors([...pageCursors.slice(0, nIndex), strCursor]);
    void load(false, strCursor);
  };

  return (
    <div className="page">
      <div className="wb-bar">
        <button className="link" onClick={onBack}>← 返回审核列表</button>
        {/* 页面主标题（WCAG 2.4.6）：本页只有这一个标题，直接把 h2 提为 h1；
            字号/字重/字距/行高/边距由 annotation.css 的 .wb-bar h1 逐项对齐，视觉不变。 */}
        <h1>审核队列 · v{version}</h1>
        <span className="wb-spacer" />
        <button onClick={() => void load(true, pageCursors[pageIndex])} disabled={loading}>
          刷新
        </button>
      </div>

      {error && <p className="error" role="alert">{error}</p>}
      {loading && <p className="muted" role="status" aria-live="polite">读取队列…</p>}
      {qcAbsent && !loading && (
        <div className="banner" role="status" aria-live="polite">
          <p className="muted">
            尚无 QC 结果（该版本未运行 lerobot-event-qc），队列按“全部待复核”展示；
            运行质检后可用判定与优先级排序。
          </p>
          {/* 不把审核员留在"只能干等"：就地提交质检任务，完成后自动重读队列。 */}
          <RunQcAction
            api={api}
            packageId={packageId}
            version={version}
            onFinished={() => void load(true, pageCursors[pageIndex])}
          />
        </div>
      )}

      <p className="muted">第 {pageIndex + 1} 页 · 每页最多 200 集，本页按优先级排序。</p>
      <div className="review-viewport" ref={viewportRef} key={`${pageIndex}:${packageId}:${version}`}
           onScroll={(e) => setScrollTop(e.currentTarget.scrollTop)}>
      <table className="list review-table" aria-rowcount={rows.length + 1}>
        <thead>
          <tr>
            <th className="col-priority">优先级</th><th className="col-decision">判定</th>
            <th className="col-episode">Episode</th><th className="col-score">QC 分</th>
            <th className="col-published">发布版本</th><th className="col-review-seq">审核号</th>
            <th className="col-holder">领取者</th>
            <th className="col-actions"></th>
          </tr>
        </thead>
        <tbody>
          {nStart > 0 && <tr aria-hidden="true"><td colSpan={8} style={{ height: nStart * nRowHeight, padding: 0 }} /></tr>}
          {rows.slice(nStart, nEnd).map((r, nIndex) => (
            <tr key={r.episode_index} aria-rowindex={nStart + nIndex + 2} className="review-row">
              <td className="col-priority"><span className={"chip sev-" + r.priority.toLowerCase()}>{r.priority}</span></td>
              <td className="col-decision">{r.decision}{r.sampled ? " · 抽检" : ""}</td>
              <td className="col-episode">#{r.episode_index}
                {/* 640px 下的二级行：承载被隐藏列（发布版本/审核号/领取者）的信息，
                    宽屏 display:none（读屏只读原列，不重复朗读）。 */}
                <span className="review-sub">
                  {r.published_version > 0 ? `v${r.published_version}` : "未提交"}
                  {" · 审核号 "}{r.review_seq > 0 ? r.review_seq : "-"}
                  {" · "}{r.lease_holder ?? "未领取"}
                </span>
              </td>
              <td className="col-score">{formatQcScore(r.s_event)}</td>
              <td className="col-published">{r.published_version > 0 ? `v${r.published_version}` : "未提交"}</td>
              <td className="col-review-seq">{r.review_seq > 0 ? r.review_seq : "-"}</td>
              <td className="col-holder">{r.lease_holder ?? "-"}</td>
              <td className="col-actions">
                <button onClick={() => onOpenEpisode(r.episode_index)}>打开复核</button>
              </td>
            </tr>
          ))}
          {nEnd < rows.length && <tr aria-hidden="true"><td colSpan={8} style={{ height: (rows.length - nEnd) * nRowHeight, padding: 0 }} /></tr>}
          {!loading && rows.length === 0 && (
            <tr><td colSpan={8} className="muted">本页无 REVIEW/REJECT。</td></tr>
          )}
        </tbody>
      </table>
      </div>
      <div className="row" aria-label="审核队列分页">
        <button disabled={loading || pageIndex === 0}
                onClick={() => changePage(pageIndex - 1, pageCursors[pageIndex - 1])}>上一页</button>
        <button disabled={loading || !nextCursor}
                onClick={() => changePage(pageIndex + 1, nextCursor)}>下一页</button>
      </div>
    </div>
  );
}
