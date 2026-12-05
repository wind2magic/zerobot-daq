/**
 * QC 派生包的发现与缓存（设计 §8.2）。
 *
 * 发现集中在模块内做一次，按端点、认证/项目、源包 ID、源包版本分桶缓存；同一上下文的
 * 在途请求合并，页面与 QC 读取共用同一结果。
 *
 * - Worker 写入 `source_package` / `source_version` 检索标签，服务端按三标签 AND 过滤
 *   把结果集缩到候选；标签不是权威，选用前仍按页逐个 `getVersion`（最多 4 并发）核对
 *   权威 `source` 与可读的 PUBLISHED 状态。
 * - 升级前发布的包没有这两个标签：同时执行一次仅 `converted_by` 的查询，对无 source
 *   标签的历史候选按页核对；已带其它 source 标签的包不重复读取。存量审计确认标签覆盖
 *   完整之前，回退扫描不能关掉。
 * - 候选按 `published_at` 降序取最新，相同则按 `package_id`、`version` 排序。无效时间值
 *   是发现错误，不靠包 ID 推断时间。
 * - 读取失败分三态：`getVersion` 的 404 表示该版本确定不存在，可跳过；网络、503、401、
 *   403、超时等无法证明候选不存在的错误必须让整轮发现保持 error，不缓存为 absent，也
 *   不能在最新候选读不到时静默选旧候选。
 * - 100 页上限不得静默返回 null：达到预算而仍有 `next_cursor` 时返回可重试的发现错误。
 * - 成功 TTL 30 秒，空结果 TTL 5 秒，失败不缓存；LRU 最多 128 个上下文；支持显式失效。
 *
 * 模块不依赖 React 与浏览器 API，时间与并发可注入，供 node 契约测试直接驱动。
 */

import type { PackageSummary, VersionInfo } from "../api/client";
import {
  matchesQcSource,
  qcSearchTags,
  selectLatestQcCandidate,
  type QcCandidate,
} from "./model";

/** 发现结果三态：found 确定找到，absent 确定没有，error 读取失败仍属未确定。 */
export type QcDiscoverOutcome =
  | { kind: "found"; qcPackageId: string; qcVersion: number }
  | { kind: "absent" }
  | { kind: "error"; message: string };

/** 发现所需的最小客户端表面；测试可注入。 */
export interface QcDiscoveryDeps {
  // 只读所需的最小 ApiClient 表面，便于测试注入。
  listPackages: (params: {
    tags?: Record<string, string>;
    limit?: number;
    cursor?: string;
    signal?: AbortSignal;
  }) => Promise<{ items: PackageSummary[]; next_cursor: string | null }>;
  getVersion: (packageId: string, version: number, signal?: AbortSignal) => Promise<VersionInfo>;
  // 归属标识（端点 + 项目 + 用户）；用于缓存上下文隔离。
  scopeId: string;
}

// 成功结果缓存 30 秒，空结果缓存 5 秒；失败不缓存。
const kSuccessTtlMs = 30_000;
const kEmptyTtlMs = 5_000;
const kMaxContexts = 128;
// 单次发现最多翻 100 页，每页 50 条。
const kMaxPages = 100;
const kPageLimit = 50;
const kFallbackConcurrency = 4;

/** 一条带过期时刻的缓存记录。 */
interface CacheEntry {
  outcome: QcDiscoverOutcome;
  tpExpires: number;
}

/** 一个缓存上下文：结果表与在途请求表。 */
interface Context {
  map: Map<string, CacheEntry>;
  inflight: Map<string, Promise<QcDiscoverOutcome>>;
}

// 按上下文（scopeId）分桶；桶内按 `strSourcePackageId/version` 键。LRU 淘汰最旧桶。
const s_mapContexts = new Map<string, Context>();

/**
 * 取上下文桶，命中则刷新其 LRU 位置。
 *
 * @param strScopeId 归属标识。
 * @returns 该上下文的缓存桶；新建时淘汰最旧桶。
 */
function contextFor(strScopeId: string): Context {
  const existing = s_mapContexts.get(strScopeId);
  if (existing !== undefined) {
    // 命中即刷新 LRU 位置。
    s_mapContexts.delete(strScopeId);
    s_mapContexts.set(strScopeId, existing);
    return existing;
  }
  const ctx: Context = { map: new Map(), inflight: new Map() };
  s_mapContexts.set(strScopeId, ctx);
  while (s_mapContexts.size > kMaxContexts) {
    const oldest = s_mapContexts.keys().next().value as string | undefined;
    if (oldest === undefined) break;
    s_mapContexts.delete(oldest);
  }
  return ctx;
}

/**
 * 生成缓存键。
 *
 * @param strSourcePackageId 源包 ID。
 * @param nSourceVersion 源包版本号。
 * @returns `包ID/版本` 形式的键。
 */
function cacheKey(strSourcePackageId: string, nSourceVersion: number): string {
  return `${strSourcePackageId}/${nSourceVersion}`;
}

/**
 * 取该结果对应的缓存存活时间。
 *
 * @param outcome 发现结果；error 不会被缓存，因此这里只区分 found 与 absent。
 * @returns 毫秒数。
 */
function ttlFor(outcome: QcDiscoverOutcome): number {
  return outcome.kind === "absent" ? kEmptyTtlMs : kSuccessTtlMs;
}

/** 清空全部缓存；用于测试与端点切换。 */
export function resetQcDiscoveryCache(): void {
  s_mapContexts.clear();
}

/**
 * 显式失效缓存与在途请求，使下一次发现重新查询。
 *
 * @param strScopeId 目标上下文；省略时清空全部。
 */
export function invalidateQcDiscovery(strScopeId?: string): void {
  if (strScopeId === undefined) {
    s_mapContexts.clear();
    return;
  }
  s_mapContexts.delete(strScopeId);
}

/**
 * 翻完查询的所有页（最多 100 页）。
 *
 * - 还有下一页就继续，直到 `next_cursor` 为空。
 *
 * @param deps 发现依赖。
 * @param tags 服务端标签过滤条件。
 * @param signal 取消信号，可选。
 * @returns 汇总条目，或超出页预算的可重试错误。
 */
async function collectPages(
  deps: QcDiscoveryDeps,
  tags: Record<string, string>,
  signal?: AbortSignal,
): Promise<{ kind: "ok"; items: PackageSummary[] } | { kind: "error"; error: string }> {
  const vItems: PackageSummary[] = [];
  let strCursor: string | undefined;
  for (let nPage = 0; nPage < kMaxPages; nPage += 1) {
    const page = await deps.listPackages({ tags, limit: kPageLimit, cursor: strCursor, signal });
    vItems.push(...page.items);
    if (!page.next_cursor) return { kind: "ok", items: vItems };
    strCursor = page.next_cursor;
  }
  // 达到预算但仍有下一页：不得静默当成"没有 QC 包"（那是确定 absent），必须可重试。
  return { kind: "error", error: `QC 包检索超过 ${kMaxPages} 页预算，结果可能不完整` };
}

/**
 * 并发受限的 map，结果保持输入顺序。
 *
 * @param vItems 输入数组。
 * @param nLimit 并发上限。
 * @param fn 逐项处理函数。
 * @returns 与输入等长的结果数组。
 */
async function mapLimit<T, R>(vItems: T[], nLimit: number,
                              fn: (item: T) => Promise<R>): Promise<R[]> {
  const vOut = new Array<R>(vItems.length);
  let nNext = 0;
  const worker = async () => {
    for (;;) {
      const nIdx = nNext;
      nNext += 1;
      if (nIdx >= vItems.length) return;
      vOut[nIdx] = await fn(vItems[nIdx]);
    }
  };
  const vWorkers: Promise<void>[] = [];
  for (let i = 0; i < Math.min(nLimit, vItems.length); i += 1) vWorkers.push(worker());
  await Promise.all(vWorkers);
  return vOut;
}

/**
 * 判断错误能否证明候选版本确定不存在。
 *
 * - 只有 404 算确定不存在；网络、5xx、权限等错误不能证明，必须让整轮发现保持 error。
 *
 * @param err 捕获到的错误。
 * @returns 为 404 时返回 true。
 */
function isDefinitiveCandidateAbsence(err: unknown): boolean {
  return typeof err === "object" && err !== null &&
    (err as { status?: unknown }).status === 404;
}

/**
 * 把任意错误转成可展示的文案。
 *
 * @param err 捕获到的错误。
 * @returns Error 的 message，否则字符串化结果。
 */
function candidateReadFailure(err: unknown): string {
  return err instanceof Error ? err.message : String(err);
}

/**
 * 执行一轮不带缓存的发现。
 *
 * - 先做严格三标签查询，再做仅 `converted_by` 的回退查询，两批候选合并后选出最新。
 * - 任一候选的读取失败（404 除外）都让整轮返回 error。
 *
 * @param deps 发现依赖。
 * @param strSourcePackageId 源包 ID。
 * @param nSourceVersion 源包版本号。
 * @param signal 取消信号，可选。
 * @returns 发现结果。
 */
async function discoverUncached(
  deps: QcDiscoveryDeps,
  strSourcePackageId: string,
  nSourceVersion: number,
  signal?: AbortSignal,
): Promise<QcDiscoverOutcome> {
  // 1) 严格三标签查询：Worker 新写的包（source_package/source_version 标签齐全）。
  const strict = await collectPages(deps, qcSearchTags(strSourcePackageId, nSourceVersion), signal);
  if (strict.kind === "error") return { kind: "error", message: strict.error };

  const vCandidates: QcCandidate[] = [];
  const setStrictIds = new Set<string>();
  const vStrictTagged: PackageSummary[] = [];
  for (const item of strict.items) {
    // 就地核对检索标签：
    // - 旧服务端可能忽略未知过滤键，把别的源的包也返回。
    // - 不匹配者不能当严格候选，否则会误选别的源的 QC 包。
    // - 也不进 setStrictIds，去留交给回退扫描按自身标签与权威 source 判断。
    if (item.tags?.source_package !== strSourcePackageId ||
        item.tags?.source_version !== String(nSourceVersion)) continue;
    // 标签只缩小候选：选用前仍逐个 getVersion 核对权威 source 与可读 PUBLISHED。
    setStrictIds.add(`${item.package_id}/${item.version}`);
    vStrictTagged.push(item);
  }
  // 严格候选的权威核验（bounded parallel，最多 4 并发）：标签不是权威，服务端按标签
  // 过滤不保证与版本 source 一致。404 可跳过；其它读取失败使整轮发现保持未确定。
  const jsStrictReadError: { message: string | null } = { message: null };
  const vStrictChecked = await mapLimit(vStrictTagged, kFallbackConcurrency, async (item) => {
    let info: VersionInfo;
    try {
      info = await deps.getVersion(item.package_id, item.version, signal);
    } catch (err) {
      if (!isDefinitiveCandidateAbsence(err)) {
        jsStrictReadError.message = `QC 候选 ${item.package_id}/${item.version} 读取失败，`
          + `无法确认是否仍是最新：${candidateReadFailure(err)}`;
      }
      return null;
    }
    if (info.state !== "PUBLISHED") return null;
    if (!matchesQcSource(info.source, strSourcePackageId, nSourceVersion)) return null;
    return {
      strPackageId: item.package_id,
      nVersion: item.version,
      optPublishedAt: info.published_at ?? item.published_at,
    } as QcCandidate;
  });
  if (jsStrictReadError.message !== null) {
    return { kind: "error", message: jsStrictReadError.message };
  }
  for (const c of vStrictChecked) if (c !== null) vCandidates.push(c);

  // 2) 兼容旧无 source 标签包：同一发现内再执行一次仅 converted_by 查询，核对无标签历史
  //    候选。已带其它 source 标签的包（含严格命中的）不重复读取。
  const broad = await collectPages(deps, { converted_by: qcSearchTags(strSourcePackageId, nSourceVersion).converted_by }, signal);
  if (broad.kind === "error") return { kind: "error", message: broad.error };

  const vUntagged: PackageSummary[] = [];
  for (const item of broad.items) {
    if (setStrictIds.has(`${item.package_id}/${item.version}`)) continue;
    const strTag = item.tags?.source_package;
    if (strTag !== undefined && strTag !== "") continue; // 带其它 source 标签：不重复读取
    vUntagged.push(item);
  }

  // bounded parallel getVersion 核对（最多 4 并发），保留可读 PUBLISHED 且 source 一致者。
  // 同样只把 404 当"确定不合格"；其它失败让整轮发现 error，绝不静默选旧候选。
  const jsBroadReadError: { message: string | null } = { message: null };
  const vChecked = await mapLimit(vUntagged, kFallbackConcurrency, async (item) => {
    let info: VersionInfo;
    try {
      info = await deps.getVersion(item.package_id, item.version, signal);
    } catch (err) {
      if (!isDefinitiveCandidateAbsence(err)) {
        jsBroadReadError.message = `QC 历史候选 ${item.package_id}/${item.version} 读取失败，`
          + `无法确认是否仍是最新：${candidateReadFailure(err)}`;
      }
      return null;
    }
    if (info.state !== "PUBLISHED") return null;
    if (!matchesQcSource(info.source, strSourcePackageId, nSourceVersion)) return null;
    return {
      strPackageId: item.package_id,
      nVersion: item.version,
      optPublishedAt: info.published_at ?? item.published_at,
    } as QcCandidate;
  });
  if (jsBroadReadError.message !== null) {
    return { kind: "error", message: jsBroadReadError.message };
  }
  for (const c of vChecked) if (c !== null) vCandidates.push(c);

  const selection = selectLatestQcCandidate(vCandidates);
  if (selection.kind === "error") return { kind: "error", message: selection.error };
  if (selection.optCandidate === null) return { kind: "absent" };
  return {
    kind: "found",
    qcPackageId: selection.optCandidate.strPackageId,
    qcVersion: selection.optCandidate.nVersion,
  };
}

/**
 * 发现源包版本对应的 QC 包，带缓存与在途合并。
 *
 * - `bRefresh` 为 true 时跳过缓存并失效在途，强制重新查询。
 * - 成功与空结果写缓存；失败不缓存。
 * - 调用方的 signal 不转交给共享发现：一次在途发现可能被多个调用方共用（StrictMode
 *   双挂载、审核队列与工作台同时发现），把第一个调用方的 `AbortSignal` 接到共享
 *   请求上，它一中止其余调用方就会收到 AbortError，把服务正常误报成无法连接服务端。
 *   调用方中止只表示它不再关心结果，各自由代次或序号丢弃迟到响应；发现本身有页数
 *   与并发预算，不因单个调用方取消。
 *
 * @param deps 发现依赖。
 * @param strSourcePackageId 源包 ID。
 * @param nSourceVersion 源包版本号。
 * @param opt `bRefresh` 强制刷新；`signal` 不接共享请求。
 * @returns 发现结果。
 */
export async function discoverQcPackage(
  deps: QcDiscoveryDeps,
  strSourcePackageId: string,
  nSourceVersion: number,
  opt: { bRefresh?: boolean; signal?: AbortSignal } = {},
): Promise<QcDiscoverOutcome> {
  const ctx = contextFor(deps.scopeId);
  const strKey = cacheKey(strSourcePackageId, nSourceVersion);

  if (opt.bRefresh === true) {
    ctx.map.delete(strKey);
    ctx.inflight.delete(strKey);
  } else {
    const hit = ctx.map.get(strKey);
    if (hit !== undefined && hit.tpExpires > Date.now()) return hit.outcome;
    if (hit !== undefined) ctx.map.delete(strKey);
  }

  const pending = ctx.inflight.get(strKey);
  if (pending !== undefined) return pending;

  // 用 holder 承接自身 Promise：内部回调需要与"仍在途的请求"比较同一身份，闭包直接引用
  // 尚未赋值的 pRun 会被 TS 判为 used-before-assigned。
  const holder: { p?: Promise<QcDiscoverOutcome> } = {};
  const pRun: Promise<QcDiscoverOutcome> = (async () => {
    let outcome: QcDiscoverOutcome;
    try {
      outcome = await discoverUncached(deps, strSourcePackageId, nSourceVersion);
    } catch (err) {
      // 列表请求等未捕获异常同样是"无法确定"：必须转成 error 而不是让在途 Promise
      // 永久拒绝——否则后续重试会一直拿到同一个拒绝，且拒绝态不会被清理。
      outcome = { kind: "error", message: candidateReadFailure(err) };
    }
    // 迟到结果：只有仍是当前在途项时才写缓存；期间被失效或刷新过就不落地。
    if (outcome.kind !== "error" && ctx.inflight.get(strKey) === holder.p) {
      ctx.map.set(strKey, { outcome, tpExpires: Date.now() + ttlFor(outcome) });
    }
    if (ctx.inflight.get(strKey) === holder.p) ctx.inflight.delete(strKey);
    return outcome;
  })();
  holder.p = pRun;
  ctx.inflight.set(strKey, pRun);
  return pRun;
}
