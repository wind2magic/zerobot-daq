/**
 * 首页（§3.1）：平台概览与功能入口。
 *
 * - 取数全部来自既有只读接口；任一接口不可用时该卡片降级为"—"，其余内容照常。
 * - 数字用占位符而非 0：取数失败时 0 会让人误以为"确实没有"（§16 反馈要诚实）。
 * - 入口按项目权限决定是否可用：只读账号不会先看到上传/转换再收到 403。
 * - 隐藏标签页不轮询，回到可见立即补一次；迟到的旧响应按请求序号丢弃。
 */

import { useCallback, useEffect, useRef, useState } from "react";
import { ApiClient } from "../api/client";
import { canDo } from "../auth/permissions";
import type { Page } from "../App";

interface Overview {
  packages: number | null;
  running: number | null;
  queued: number | null;
  failed: number | null;
  health: string | null;
  database: boolean | null;
  storage: boolean | null;
  freeRatio: number | null;
}

const kEmptyOverview: Overview = {
  packages: null,
  running: null,
  queued: null,
  failed: null,
  health: null,
  database: null,
  storage: null,
  freeRatio: null,
};

/**
 * 把 ISO 时间格式化成 HH:mm。
 *
 * @param strIso ISO 8601 时间串。
 * @returns 24 小时制的 HH:mm；无法解析时原样返回，避免显示 Invalid Date。
 */
function formatClock(strIso: string): string {
  const dt = new Date(strIso);
  if (Number.isNaN(dt.getTime())) return strIso;
  return dt.toLocaleTimeString("zh-CN", { hour: "2-digit", minute: "2-digit", hour12: false });
}

/**
 * 首页：概览卡片、状态条与功能入口。
 *
 * Props 要点：
 * - api：当前项目作用域的客户端，概览与健康探测都经它发请求。
 * - onNavigate：切换页面，卡片与入口都走同一导航。
 * - nActiveTransfers / nInterruptedTransfers：在途与上次刷新中断的传输数，
 *   由外层传入，首页不自行读取传输状态。
 */
export function HomePage({
  api,
  onNavigate,
  nActiveTransfers = 0,
  nInterruptedTransfers = 0,
}: {
  api: ApiClient;
  onNavigate: (page: Page) => void;
  nActiveTransfers?: number;
  nInterruptedTransfers?: number;
}) {
  const [data, setData] = useState<Overview>(kEmptyOverview);
  const [loading, setLoading] = useState(true);
  const [nFailures, setNFailures] = useState(0);
  const [lastSuccessAt, setLastSuccessAt] = useState<string | null>(null);
  // 恢复感知：失败数从 >0 降到 0 时短暂提示"已全部恢复"，然后回到常规 hint。
  const refPrevFailed = useRef<number | null>(null);
  const [bRecovered, setBRecovered] = useState(false);
  // 请求序号：切换项目会重建 api 并重新加载，旧项目的迟到响应不得写入新项目界面。
  // 只有编号最新的响应可更新数据与 loading。
  const reqSeqRef = useRef(0);

  const refresh = useCallback(async () => {
    const nSeq = ++reqSeqRef.current;
    // 概览由服务端在 15s 内共享缓存；失败仍由页面级状态条表达，轮询不闪 loading。
    const [summary, ready] = await Promise.allSettled([
      api.projectSummary(),
      api.healthReady(),
    ]);
    if (nSeq !== reqSeqRef.current) return; // 已被更新的请求/会话取代，丢弃
    const nFailed = [summary, ready].filter((r) => r.status === "rejected").length;
    // 失败数从 >0 降到 0 是恢复时刻：短暂展示"已全部恢复"，3 秒后回到常规 hint。
    const nFailedCount = summary.status === "fulfilled" ? summary.value.conversions.FAILED : null;
    if (refPrevFailed.current !== null && refPrevFailed.current > 0 && nFailedCount === 0) {
      setBRecovered(true);
      window.setTimeout(() => setBRecovered(false), 3000);
    }
    refPrevFailed.current = nFailedCount;
    const jsSummary = summary.status === "fulfilled" ? summary.value : null;
    const jsConversions = jsSummary?.conversions ?? null;
    setData({
      packages: jsSummary?.packages_total ?? null,
      running: jsConversions?.RUNNING ?? null,
      queued: jsConversions?.QUEUED ?? null,
      failed: jsConversions?.FAILED ?? null,
      health: ready.status === "fulfilled" ? ready.value.status : "unavailable",
      database: ready.status === "fulfilled" ? ready.value.database ?? null : null,
      storage: ready.status === "fulfilled" ? ready.value.storage ?? null : null,
      freeRatio: ready.status === "fulfilled"
        ? ready.value.disk_free_ratio ?? null
        : null,
    });
    setNFailures(nFailed);
    if (nFailed === 0) setLastSuccessAt(new Date().toISOString());
    setLoading(false);
  }, [api]);

  useEffect(() => {
    // 项目/会话切换后先清空旧项目摘要，避免新请求完成前显示过期计数。
    setData(kEmptyOverview);
    setLoading(true);
    setNFailures(0);
    void refresh();
    // 隐藏标签页不轮询：多标签各开一份是对共享缓存接口的无意义放大；
    // 回到可见立即补一次，不等下一个 15s 周期。
    const timer = setInterval(() => {
      if (document.visibilityState === "visible") void refresh();
    }, 15000);
    const onVisible = () => {
      if (document.visibilityState === "visible") void refresh();
    };
    document.addEventListener("visibilitychange", onVisible);
    return () => {
      clearInterval(timer);
      document.removeEventListener("visibilitychange", onVisible);
    };
  }, [refresh]);

  // 数字用占位符而非 0：取数失败时 0 会让人误以为"确实没有"（§16 反馈要诚实）。
  const show = (value: number | null) => (value === null ? "—" : String(value));
  const healthOk = data.health === "ok";
  // 权限决定入口是否存在：只读账号不应先看到"上传/转换"，点击后才收到 403。
  const bCanManage = canDo(api, "data.manage");
  const bCanConvert = canDo(api, "data.convert");
  // 三个工作台各自有独立入口页，首页直接可达，不必先绕到数据包列表。
  const bCanAnnotate = canDo(api, "annotation.edit");
  const bCanReview = canDo(api, "quality.review");
  const bCanDeliver = canDo(api, "training.deliver");

  return (
    <div className="page">
      <section className="home-head">
        <div>
          <h1>采集数据存储平台</h1>
          <p className="lede">
            面向 MCAP、HDF5、MP4 等原始采集文件与 JSONL 标注包，提供可靠上传、
            元数据检索、文件读取与不可变版本管理。
          </p>
        </div>
        <div className="home-actions">
          <button className="primary" onClick={() => onNavigate("transfers")}
            disabled={!bCanManage}
            title={bCanManage ? undefined : "需要数据管理权限"}>
            上传数据包
          </button>
          <button onClick={() => onNavigate("packages")}>浏览数据包</button>
        </div>
      </section>

      {nFailures > 0 && (
        <div className="home-status" role="status" aria-live="polite">
          <strong>{nFailures === 2 ? "无法连接 API" : "部分数据读取失败"}</strong>
          <span>
            上次成功 {lastSuccessAt === null ? "无记录" : formatClock(lastSuccessAt)}
          </span>
          <button onClick={() => void refresh()}>重试</button>
        </div>
      )}

      <div className="stat-grid">
        <Stat
          label="数据包"
          navigateTo={data.packages === 0 ? "transfers" : "packages"}
          onNavigate={onNavigate}
          value={show(data.packages)}
          hint={loading
            ? "正在读取…"
            : data.packages === 0
              ? "还没有数据包 · 上传第一个"
              : lastSuccessAt === null
                ? "当前项目"
                : `当前项目 · 更新于 ${formatClock(lastSuccessAt)}`}
        />
        <Stat
          label="运行中转换"
          navigateTo="conversions"
          onNavigate={onNavigate}
          value={show(data.running)}
          hint={
            (data.queued === null ? "转换服务不可用" : `另有 ${data.queued} 个排队`) +
            ` · 在途传输 ${nActiveTransfers}` +
            (nInterruptedTransfers > 0
              ? ` · 上次刷新中断 ${nInterruptedTransfers} 个，传输页可续传`
              : "")
          }
        />
        <Stat
          label="API 服务"
          navigateTo="status"
          onNavigate={onNavigate}
          value={healthOk ? "正常" : data.health === null ? "—" : "异常"}
          tone={healthOk ? "ok" : data.health === null ? undefined : "bad"}
          hint={
            data.database === null
              ? "健康接口不可达"
              : `数据库 ${data.database ? "正常" : "异常"} · 存储 ${
                  data.storage ? "正常" : "异常"
                }${data.freeRatio === null ? "" : ` · 剩余 ${Math.round(data.freeRatio * 100)}%`}`
          }
        />
        <Stat
          label="失败转换"
          navigateTo="conversions"
          onNavigate={onNavigate}
          value={show(data.failed)}
          tone={data.failed === null ? undefined : data.failed > 0 ? "bad" : "ok"}
          hint={
            bRecovered
              ? "已全部恢复"
              : data.failed === null
                ? "转换服务不可用"
                : data.failed === 0
                  ? "当前没有失败任务"
                  : "可在转换中心重试"
          }
        />
      </div>

      <section className="card">
        <div className="card-head">
          <h2>功能入口</h2>
        </div>
        <div className="entry-grid">
          <Entry
            title="数据包"
            desc="按设备、任务、采集时间与标签筛选；查看版本时间线与清单条目，逐文件或整包下载。"
            onClick={() => onNavigate("packages")}
            tone="blue"
            icon={
              <svg width="17" height="17" viewBox="0 0 16 16" fill="none" stroke="currentColor" strokeWidth="1.5" strokeLinejoin="round">
                <path d="M2 5.5 8 2.5l6 3v5l-6 3-6-3v-5Z" />
                <path d="M2 5.5 8 8.5l6-3M8 8.5v6" />
              </svg>
            }
          />
          <Entry
            title="传输"
            desc="浏览器直接上传与下载：分片续传、校验、进度与取消，无需安装本地程序。"
            onClick={() => onNavigate("transfers")}
            tone="green"
            bDisabled={!bCanManage}
            icon={
              <svg width="17" height="17" viewBox="0 0 16 16" fill="none" stroke="currentColor" strokeWidth="1.5" strokeLinecap="round" strokeLinejoin="round">
                <path d="M5 6.5 2.5 9 5 11.5M2.5 9h7" />
                <path d="M11 4.5 13.5 7 11 9.5M13.5 7h-7" />
              </svg>
            }
          />
          <Entry
            title="转换中心"
            desc="创建转换任务，由 Linux Worker 读取固定输入版本、产出新版本并自动发布。"
            onClick={() => onNavigate("conversions")}
            tone="orange"
            bDisabled={!bCanConvert}
            icon={
              <svg width="17" height="17" viewBox="0 0 16 16" fill="none" stroke="currentColor" strokeWidth="1.5" strokeLinecap="round" strokeLinejoin="round">
                <path d="M13 6.5A5.2 5.2 0 0 0 3.6 4.9M3 9.5a5.2 5.2 0 0 0 9.4 1.6" />
                <path d="M13 2.5v4h-4M3 13.5v-4h4" />
              </svg>
            }
          />
          <Entry
            title="标注"
            desc="转换后的数据集按集进入标注工作台：相机、时间轴、事件与草稿/提交。"
            onClick={() => onNavigate("annotation")}
            tone="blue"
            bDisabled={!bCanAnnotate}
            icon={
              <svg width="17" height="17" viewBox="0 0 16 16" fill="none" stroke="currentColor" strokeWidth="1.5" strokeLinecap="round" strokeLinejoin="round">
                <path d="M11.2 2.8 13.2 4.8 6.4 11.6l-2.6.6.6-2.6 6.8-6.8Z" />
                <path d="M2.5 13.5h5" />
              </svg>
            }
          />
          <Entry
            title="审核"
            desc="已发布标注的数据集按集列出状态、QC 判定与优先级，逐条判定后进入交付。"
            onClick={() => onNavigate("review")}
            tone="green"
            bDisabled={!bCanReview}
            icon={
              <svg width="17" height="17" viewBox="0 0 16 16" fill="none" stroke="currentColor" strokeWidth="1.5" strokeLinecap="round" strokeLinejoin="round">
                <path d="M2.5 8.5 6 12l7.5-8" />
              </svg>
            }
          />
          <Entry
            title="抽样"
            desc="质检包的抽检档位、抽中样本、漏检率与误杀率，以及按任务/机器人/操作员的分层。"
            onClick={() => onNavigate("sampling")}
            tone="orange"
            bDisabled={!bCanReview}
            icon={
              <svg width="17" height="17" viewBox="0 0 16 16" fill="none" stroke="currentColor" strokeWidth="1.5" strokeLinecap="round">
                <path d="M8 2.5v11M2.5 8h11" />
                <circle cx="8" cy="8" r="5.5" />
              </svg>
            }
          />
          <Entry
            title="训练交付"
            desc="挑选合格数据、冻结成不可变清单并导出交付文件；冻结后成员不可改。"
            onClick={() => onNavigate("training")}
            tone="gray"
            bDisabled={!bCanDeliver}
            icon={
              <svg width="17" height="17" viewBox="0 0 16 16" fill="none" stroke="currentColor" strokeWidth="1.5" strokeLinecap="round" strokeLinejoin="round">
                <path d="M8 2.5v7M5 6.5 8 9.5l3-3" />
                <path d="M2.5 11v2.5h11V11" />
              </svg>
            }
          />
          <Entry
            title="系统状态"
            desc="API 健康与就绪探测、数据库与存储可用性、浏览器传输能力。"
            onClick={() => onNavigate("status")}
            tone="gray"
            icon={
              <svg width="17" height="17" viewBox="0 0 16 16" fill="none" stroke="currentColor" strokeWidth="1.5" strokeLinecap="round">
                <path d="M1.5 8h3l1.5-4 2.5 8 1.5-4h4.5" />
              </svg>
            }
          />
        </div>
      </section>
    </div>
  );
}

/**
 * 数值切换动画：旧值在下方淡出，新值原位淡入。
 *
 * Props 要点：
 * - value：已格式化的展示文本，按字符串比较变化。
 * - 只动 opacity，时长 120ms；旧值带 aria-hidden，读屏只播报新值。
 */
function StatValue({ value }: { value: string }) {
  const refCur = useRef(value);
  const [strPrev, setStrPrev] = useState<string | null>(null);
  const [bSwap, setBSwap] = useState(false);
  useEffect(() => {
    if (value === refCur.current) return;
    setStrPrev(refCur.current);
    refCur.current = value;
    setBSwap(true);
    const h = window.setTimeout(() => setBSwap(false), 120);
    return () => window.clearTimeout(h);
  }, [value]);
  return (
    <span className="stat-swap">
      {bSwap && strPrev !== null && (
        <span className="swap-prev" aria-hidden="true">{strPrev}</span>
      )}
      <span className={"swap-now" + (bSwap ? " in" : "")}>{value}</span>
    </span>
  );
}

/**
 * 首页统计卡。
 *
 * Props 要点：
 * - label / value / hint：标题、数值与说明；value 已是格式化文本。
 * - tone：ok / bad 决定数值色，未给出时用默认色。
 * - navigateTo 与 onNavigate 同时给出时整卡可点，按 button 渲染。
 */
function Stat({
  label,
  value,
  hint,
  tone,
  navigateTo,
  onNavigate,
}: {
  label: string;
  value: string;
  hint: string;
  tone?: "ok" | "bad";
  navigateTo?: Page;
  onNavigate?: (page: Page) => void;
}) {
  const bClickable = navigateTo !== undefined && onNavigate !== undefined;
  const cls = "stat" + (bClickable ? " clickable" : "");
  const body = (<>
    <span className="label">{label}</span>
    <span className={"value" + (/^[\d.,%]+$/.test(value) ? " num" : "") +
      (tone ? ` ${tone}` : "")}>
      <StatValue value={value} />
    </span>
    <span className="hint">{hint}</span>
  </>);
  if (bClickable) {
    return (
      <button type="button" className={cls}
        onClick={() => navigateTo && onNavigate?.(navigateTo)}>
        {body}
      </button>
    );
  }
  return <div className={cls}>{body}</div>;
}

/**
 * 首页功能入口块。
 *
 * Props 要点：
 * - title / desc / icon：标题、一行说明与图标节点。
 * - tone：图块底色取既有 tint 色板（blue/green/orange/gray），与状态胶囊同一语言。
 * - bDisabled：无权限时置灰，title 与右下文案都说明原因。
 */
function Entry({
  title,
  desc,
  onClick,
  icon,
  tone,
  bDisabled = false,
}: {
  title: string;
  desc: string;
  onClick: () => void;
  icon: React.ReactNode;
  tone: "blue" | "green" | "orange" | "gray";
  bDisabled?: boolean;
}) {
  return (
    <button className="entry" onClick={onClick} disabled={bDisabled}
      title={bDisabled ? "当前账号没有该操作权限" : undefined}>
      <span className={`entry-icon ${tone}`} aria-hidden="true">
        {icon}
      </span>
      <span className="entry-title">{title}</span>
      <span className="entry-desc">{desc}</span>
      <span className="entry-go">{bDisabled ? "无权限" : "进入 →"}</span>
    </button>
  );
}
