/**
 * 血缘页面共用的小组件与请求钩子。
 *
 * 约束：
 * - 页面只通过 `LineagePageContext` 拿到连接/会话信息，客户端在页面内按原始值 memo：
 *   App 外壳只传纯数据，避免路由 stub（无浏览器/无真实客户端）在渲染外壳时实例化客户端。
 * - 能力读取与业务请求都用请求代际：切换项目/端点/报告后旧响应不写入界面。
 * - 状态一律“文字先行”：`Mark` 输出可见文字，颜色与线型只是辅助（§15.2）。
 */

import { useEffect, useMemo, useRef, useState } from "react";
import { LineageClient, describeLineageError, type LineageCapability } from "../../api/lineage";
import {
  capabilityStatus,
  createRequestGeneration,
  type CapabilityStatus,
  type StatusMark,
} from "./model";
import styles from "./lineage.module.css";

/** 页面需要的连接与会话信息（App 只传纯数据，不传客户端实例）。 */
export interface LineagePageContext {
  endpoint: string;
  project: string;
  user: string;
  csrfToken: string;
  onUnauthorized: (clientId?: string) => void;
  onRefreshSession: (endpoint?: string) => void;
  /**
   * 权限查询（data.manage 等）。
   *
   * 只在有写入口的页面用得到；缺省实现一律返回 false，因此路由 stub 或旧测试外壳
   * 不提供它时，页面自行按"无权限"处理，不会因为访问 undefined 崩掉或误开写按钮。
   */
  hasPermission?: (strPermission: string) => boolean;
}

/**
 * 在页面内构造血缘客户端。
 *
 * 依赖只取原始字符串：外壳每次渲染新建 context 对象不会重建客户端，
 * 也就不会让页面 effect 反复重跑。
 *
 * @param ctx 连接/会话信息。
 * @returns 稳定的 LineageClient。
 */
export function useLineageClient(ctx: LineagePageContext): LineageClient {
  const ref = useRef(ctx);
  ref.current = ctx;
  return useMemo(
    () =>
      new LineageClient({
        endpoint: ctx.endpoint,
        project: ctx.project,
        user: ctx.user,
        csrfToken: ctx.csrfToken,
        onUnauthorized: (strClientId) => ref.current.onUnauthorized(strClientId),
        onCsrfFailed: () => ref.current.onRefreshSession(),
        onPermissionsChanged: (strClientId) => ref.current.onRefreshSession(strClientId),
      }),
    [ctx.endpoint, ctx.project, ctx.user, ctx.csrfToken],
  );
}

/** 能力读取结果（供各页面先读 capability）。 */
export interface CapabilityLoad {
  capability: LineageCapability | null;
  status: CapabilityStatus;
  error: unknown;
  loading: boolean;
  reload: () => void;
}

/**
 * 读取 GET /v1/lineage/capability，并在卸载/重读时丢弃迟到响应。
 *
 * @param client 页面客户端。
 * @returns 能力、视图状态与重读入口。
 */
export function useLineageCapability(client: LineageClient): CapabilityLoad {
  const [capability, setCapability] = useState<LineageCapability | null>(null);
  const [error, setError] = useState<unknown>(null);
  const [loading, setLoading] = useState(true);
  const [nReload, setNReload] = useState(0);
  const genRef = useRef(createRequestGeneration());

  useEffect(() => {
    const token = genRef.current.begin();
    let bCancelled = false;
    setLoading(true);
    setError(null);
    client
      .capability()
      .then((next) => {
        if (bCancelled || !genRef.current.isCurrent(token)) return;
        setCapability(next);
        setLoading(false);
      })
      .catch((e: unknown) => {
        if (bCancelled || !genRef.current.isCurrent(token)) return;
        setCapability(null);
        setError(e);
        setLoading(false);
      });
    return () => {
      bCancelled = true;
    };
  }, [client, nReload]);

  return {
    capability,
    status: capabilityStatus(capability, error),
    error,
    loading,
    reload: () => setNReload((n) => n + 1),
  };
}

// ---------------------------------------------------------------------------
// 状态标记
// ---------------------------------------------------------------------------

const kMarkGlyphs: Record<string, string> = {
  known: "●",
  pending: "◌",
  conflict: "▲",
  unknown: "?",
  declared: "◇",
  confirmed: "●",
  excluded: "⊘",
  evaluation: "◔",
  snapshot: "▣",
  source: "·",
  target: "▷",
  environment: "⌁",
  "run-usage": "↻",
};

/** 按语义键取模块类名（未知键退回 unknown 样式，不静默变成功色）。 */
function markClassName(strKey: string): string {
  const map: Record<string, string | undefined> = {
    known: styles.mark_known,
    pending: styles.mark_pending,
    conflict: styles.mark_conflict,
    unknown: styles.mark_unknown,
    declared: styles.mark_declared,
    confirmed: styles.mark_confirmed,
    excluded: styles.mark_excluded,
    evaluation: styles.mark_evaluation,
    snapshot: styles.mark_snapshot,
    source: styles.mark_source,
    target: styles.mark_target,
    environment: styles.mark_environment,
    "run-usage": styles.markRunUsage,
  };
  return [styles.mark, map[strKey] ?? styles.mark_unknown].filter(Boolean).join(" ");
}

/**
 * 渲染带文字的状态标记。
 *
 * @param mark 语义键与文字；文字必填，颜色只是补充。
 */
export function Mark({ mark }: { mark: StatusMark }) {
  const strGlyph = kMarkGlyphs[mark.key] ?? "?";
  return (
    <span className={markClassName(mark.key)}>
      <span className={styles.markGlyph} aria-hidden="true">
        {strGlyph}
      </span>
      <span>{mark.text}</span>
    </span>
  );
}

// ---------------------------------------------------------------------------
// 错误与能力横幅
// ---------------------------------------------------------------------------

/**
 * 统一的错误提示（按 §11.2 的 code 给出下一步）。
 *
 * @param error 任意异常；null/undefined 不渲染。
 * @param title 可选标题。
 * @param onRetry 可选重试入口（只重读，不自动重放写请求）。
 */
export function LineageErrorNotice({
  error,
  title,
  onRetry,
}: {
  error: unknown;
  title?: string;
  onRetry?: () => void;
}) {
  if (error === null || error === undefined) return null;
  const info = describeLineageError(error);
  return (
    <div className={`${styles.notice} ${styles.noticeDanger}`} role="alert">
      <strong>{title ?? "请求失败"}</strong>
      <div className={styles.codeLine}>
        {info.status > 0 ? `${info.status} ${info.code}` : info.code}：{info.message}
      </div>
      <div>{info.hint}</div>
      {onRetry !== undefined && (
        <div className={styles.actions}>
          <button type="button" onClick={onRetry}>
            重试读取
          </button>
        </div>
      )}
    </div>
  );
}

/** 历史入口：能力关闭或不可用时也必须保留（§11.1、§15.2）。 */
export function LineageHistoryLinks() {
  return (
    <nav aria-label="血缘历史入口" className={styles.actions}>
      <a href="#/lineage/imports">导入任务历史</a>
      <a href="#/lineage/conflicts">矛盾列表</a>
      <a href="#/lineage">新查询入口</a>
    </nav>
  );
}

/**
 * 能力状态横幅。
 *
 * - loading：只提示正在读取，不提供新操作。
 * - unavailable：不能判断能力，禁止新写操作，保留历史入口并可重读。
 * - disabled：显示原因，保留历史入口；取消任务等允许的动作由页面决定。
 * - ready：显示命令版本/水位/补登记状态；索引落后时给出 503 预警。
 */
export function CapabilityBanner({
  load,
}: {
  load: CapabilityLoad;
}) {
  const { status } = load;
  if (status.state === "loading") {
    return (
      <p className={`${styles.notice} ${styles.noticeInfo}`} role="status">
        正在读取血缘能力（capability）…
      </p>
    );
  }
  if (status.state === "unavailable") {
    return (
      <section className="card" role="alert">
        <h2>无法读取血缘能力</h2>
        <p>{status.reason}</p>
        <p className={styles.hint}>
          能力未知时不发起新查询或新导入；历史入口仍在下方。服务端能力关闭（409 lineage_disabled）
          与网络失败是两种状态，本页不把前者当成后者。
        </p>
        <div className={styles.actions}>
          <button type="button" onClick={load.reload} disabled={load.loading}>
            重新读取能力
          </button>
        </div>
        <LineageHistoryLinks />
      </section>
    );
  }
  if (status.state === "disabled") {
    return (
      <section className="card" role="status">
        <h2>血缘能力已关闭</h2>
        <p>{status.reason}</p>
        <p className={styles.hint}>
          关闭由管理员控制（POST /v1/admin/features/lineage，需要 admin）；本页不提供绕过入口。
          历史查询报告、证据与导入任务仍可读取，取消在途任务与清理旧报告仍可用。
        </p>
        <div className={styles.actions}>
          <button type="button" onClick={load.reload} disabled={load.loading}>
            重新读取能力
          </button>
        </div>
        <LineageHistoryLinks />
      </section>
    );
  }
  return (
    <div className={styles.notice} role="status">
      <strong>血缘能力已启用</strong>
      <div>
        命令版本 cv{status.commandVersion ?? "?"} · 登记水位{" "}
        {status.registrationSeq ?? "未知"} · 索引水位 {status.indexWatermark ?? "未知"} · 内部补登记{" "}
        {status.backfillState ?? "未知"}
      </div>
      {status.indexLagging && (
        <div>
          注意：索引水位 {status.indexWatermark ?? "未知"} 落后于登记水位{" "}
          {status.registrationSeq ?? "未知"}。查询尚未被索引覆盖的水位会返回 503
          lineage_index_not_ready；请改用不大于索引水位的历史水位。
        </div>
      )}
      {!status.canImport && status.importReason !== null && <div>{status.importReason}</div>}
    </div>
  );
}

// ---------------------------------------------------------------------------
// 计数与分页
// ---------------------------------------------------------------------------

/** 一组成对展示的计数（值一律由调用方转成文本，未知不要写成 0）。 */
export interface CountItem {
  label: string;
  value: string;
  note?: string;
}

/** 计数网格。 */
export function CountGrid({ items }: { items: CountItem[] }) {
  return (
    <div className={styles.summaryGrid}>
      {items.map((item) => (
        <div className={styles.summaryItem} key={item.label}>
          <div className={styles.summaryLabel}>{item.label}</div>
          <div className={styles.summaryValue}>{item.value}</div>
          {item.note !== undefined && <div className={styles.summaryNote}>{item.note}</div>}
        </div>
      ))}
    </div>
  );
}

/**
 * 游标分页控件（只追加，不推算总量）。
 *
 * @param hasNext 服务端 has_next_page。
 * @param cursor 服务端 next_cursor。
 * @param loading 正在读取下一页。
 * @param loadedLabel 已载入说明。
 * @param onMore 继续读取。
 * @param onRestart 从第一页重读。
 */
export function CursorPager({
  hasNext,
  cursor,
  loading,
  loadedLabel,
  onMore,
  onRestart,
}: {
  hasNext: boolean;
  cursor: string | null;
  loading: boolean;
  loadedLabel?: string;
  onMore: () => void;
  onRestart: () => void;
}) {
  return (
    <div className={styles.pager}>
      <button type="button" onClick={onMore} disabled={!hasNext || loading || cursor === null}>
        {loading ? "读取中…" : "继续读取下一页"}
      </button>
      <button type="button" onClick={onRestart} disabled={loading}>
        从第一页重读
      </button>
      <span className={styles.hint}>
        {hasNext
          ? "还有后续页；有后续页不等于证据缺失，截断与资料缺口分别标记。"
          : "已到报告/列表末尾（游标绑定项目、过滤条件与偏移）。"}
      </span>
      {loadedLabel !== undefined && <span className={styles.hint}>{loadedLabel}</span>}
    </div>
  );
}

/** 加载占位。 */
export function LoadingCard({ text }: { text: string }) {
  return (
    <p className={styles.hint} role="status">
      {text}
    </p>
  );
}
