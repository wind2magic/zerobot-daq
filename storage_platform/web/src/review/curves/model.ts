/**
 * 整集审核曲线（`qc/episodes/NNNNNN.curves.json`）的只读模型与校验。
 *
 * 这一层是**纯函数**，不碰网络、不碰 React，便于在 node 下直接回归：
 *
 * - 输入只能来自当前 schema=2 报告里已核验的 `curves_ref`；没有 ref 一律不猜路径。
 * - 报告身份（项目 / 包 / 集号 / QC 固定版本 / 报告摘要 / 代次）每次校验都要带上，
 *   任何一项变化都判失败（陈旧），调用方据此丢弃旧曲线，不展示过期数据。
 * - 侧车结构按契约逐条验：schema 版本、集号、时间轴单位与三项非空来源字段、
 *   `t_us`（≥2 个非负安全整数、首项 0、严格递增）、`gaps_us`（已核验时依时间有序、
 *   不重叠、落在这集的采样范围内）、`series`（1..8 条、流枚举、同类不重复、
 *   `dims` 1..64 个唯一非空名、`values` 与 `t_us` 等长且每行等于 `dims`），
 *   与报告侧 `coverage[]` 里唯一的 `{stream:"time_axis", rule:"MM-T02"}` 覆盖项及预览帧
 *   时间的一致性由本模块比对。
 *
 * 首版约束：不降采样、不重排、不插值、不补零；`gaps_us === null` 时只画采样点、
 * 不连线，界面必须显式说明"连续性未核验"。
 *
 * 流/种类/原因这些枚举一律按**自有键**判断（`Object.hasOwn`），
 * `constructor`、`__proto__` 之类的原型名不会因为"看起来像字符串"就通过。
 */

import type { SpApiError } from "../../api/models/common";

/** 曲线侧车的固定路径（逐集，六位补零，紧跟 `qc/episodes/`）。 */
export const kCurvesPathPrefix = "qc/episodes/";

/** 曲线体积上限（字节）：契约 1..2097152。超限直接判失败，不发读取请求。 */
export const kCurvesMaxBytes = 2 * 1024 * 1024;

/** 质检报告体积上限（字节）：与服务端"超过 4MiB 按不可读处理"同一口径。 */
export const kReportMaxBytes = 4 * 1024 * 1024;

/** 侧车 schema 版本：本端只认 1。 */
export const kCurvesSchemaVersion = 1;

/** 采样时间轴单位：本端只认微秒。 */
export const kCurvesTimeUnit = "us";

/** 允许出现的流；记录与目标分开成组，绝不互相回填。 */
export const kCurveStreams = ["arm/left", "arm/right", "gripper/left", "gripper/right"] as const;
export type CurveStream = (typeof kCurveStreams)[number];

/** 曲线种类：实测记录 / 下发的目标。 */
export const kCurveKinds = ["recorded", "command"] as const;
export type CurveKind = (typeof kCurveKinds)[number];

/** 没有曲线时报告给出的原因枚举（与报告层一致，只认这几个）。 */
export type CurvesUnavailableReason =
  | "timebase_unavailable"
  | "time_axis_invalid"
  | "insufficient_samples"
  | "no_streams"
  | "budget_exceeded";

const kCurvesUnavailableReasons = [
  "timebase_unavailable", "time_axis_invalid", "insufficient_samples",
  "no_streams", "budget_exceeded",
] as const;

const kCurvesUnavailableReasonText: Record<CurvesUnavailableReason, string> = {
  timebase_unavailable: "没有可核对的时间基准",
  time_axis_invalid: "时间轴不满足要求",
  insufficient_samples: "有效采样不足",
  no_streams: "没有可用的曲线数据",
  budget_exceeded: "数据量超出预算",
};

/** 固定路径：`qc/episodes/{episode:06d}.curves.json`。 */
export function curvesPathForEpisode(nEpisode: number): string {
  return `${kCurvesPathPrefix}${String(nEpisode).padStart(6, "0")}.curves.json`;
}

/**
 * 缺口落在哪两个采样之间（下标 = 右端点）。
 *
 * 相邻源帧时间对 `[start, end]` 覆盖的这段区间里没有采样可画：只要相邻两个采样
 * 恰好落在这段的左右两侧（`t[i] <= start && t[i+1] >= end`），这条线就必须断开，
 * 不允许跨缺口连线。
 *
 * 复杂度：`t_us` 严格递增、缺口依时间有序且不重叠（侧车校验已保证），
 * 因此单指针推进即可，整体 **O(n + g)**。旧实现是每个缺口扫一遍全部采样
 * （O(n × g)），在上限侧车（2 MiB、数百个缺口）下会卡住渲染线程。
 *
 * @param arrT 采样时间（严格递增）。
 * @param vsGaps 已核验的缺口，依时间有序、互不重叠。
 * @returns 需要断开的位置集合（下标 = 右侧采样）。
 */
export function buildCutSet(
  arrT: readonly number[], vsGaps: readonly [number, number][],
): Set<number> {
  const setCut = new Set<number>();
  if (vsGaps.length === 0 || arrT.length < 2) return setCut;
  let nGap = 0;
  for (let i = 0; i + 1 < arrT.length; i += 1) {
    const nLeft = arrT[i];
    const nRight = arrT[i + 1];
    // 跳过已经完全落在左侧的缺口（终点不晚于本采样）。
    while (nGap < vsGaps.length && vsGaps[nGap][1] <= nLeft) nGap += 1;
    if (nGap >= vsGaps.length) break;
    const [nStart, nEnd] = vsGaps[nGap];
    if (nLeft <= nStart && nRight >= nEnd) setCut.add(i + 1);
  }
  return setCut;
}

/**
 * 渲染边界的缺口投影：整份侧车只算一次，所有通道共用。
 *
 * - `vsGaps === null`（连续性未核验）→ `null`：界面只画点、不连线；
 * - 否则返回一次 O(n + g) 扫描得到的不连续位置集合。
 */
export function cutSetOf(
  arrT: readonly number[], vsGaps: readonly [number, number][] | null,
): Set<number> | null {
  return vsGaps === null ? null : buildCutSet(arrT, vsGaps);
}

/**
 * 把一条通道的采样切成连续段。
 *
 * - 已知缺口（`gaps_us` 数组）落在两个采样之间的位置一律断开；
 * - `gaps_us === null` 视为连续性未核验：不产生任何线段（只画采样点）；
 * - `null`（缺值）本身也断开：缺值两侧不连。
 *
 * @returns 每段是下标数组（按时间顺序、长度 ≥2），段与段之间不连。
 */
export function segmentsForChannel(
  arrT: readonly number[],
  vsGaps: readonly [number, number][] | null,
  arrValues: readonly (number | null)[],
): number[][] {
  if (vsGaps === null) return [];
  return segmentsWithCutSet(arrT, cutSetOf(arrT, vsGaps), arrValues);
}

/**
 * 用已算好的断点集合切段：每条通道只剩一次 O(n) 遍历。
 *
 * @param arrT 采样时间（决定下标范围）。
 * @param setCut `null` 表示连续性未核验（不产生线段）。
 */
export function segmentsWithCutSet(
  arrT: readonly number[], setCut: ReadonlySet<number> | null, arrValues: readonly (number | null)[],
): number[][] {
  if (setCut === null) return [];
  const vsSegments: number[][] = [];
  let arrCurrent: number[] = [];
  const fnFlush = () => {
    if (arrCurrent.length >= 2) vsSegments.push(arrCurrent);
    arrCurrent = [];
  };
  for (let i = 0; i < arrT.length; i += 1) {
    const value = arrValues[i];
    if (value === null || value === undefined) {
      fnFlush();
      continue;
    }
    if (setCut.has(i)) fnFlush();
    arrCurrent.push(i);
  }
  fnFlush();
  return vsSegments;
}

// ---------------------------------------------------------------------------
// 报告侧曲线引用 + 包清单 + 实际字节
// ---------------------------------------------------------------------------

/**
 * 报告里可选的曲线引用（`curves_ref`），字段名与线上 JSON 一致。
 *
 * 只保留读取后真正会用到的四项：`blob_id` 可选（出现就必须与清单条目逐字相同），
 * `schema_version` 已在读取时校验为 1，不再往下传。
 */
export interface CurvesRef {
  path: string;
  sha256: string;
  size: number;
  /** 报告没写 `blob_id` 时为 `null`。 */
  blobId: string | null;
}

/** 调用方（页面）持有的身份快照：任何一项不同都算换了数据。 */
export interface CurvesIdentity {
  strPackageId: string;
  nVersion: number;
  nEpisode: number;
  /** QC 固定版本（不跟随 latest）。 */
  strQcPackageId: string;
  nQcVersion: number;
  /** 报告摘要，来自流转的 `qc_ref.report_sha256`。 */
  strReportSha256: string | null;
  /** 检查代次，来自流转的 `generation`。 */
  nGeneration: number | null;
}

/** 报告里曲线相关字段的子集。 */
export interface ReportCurvesFields {
  curves_ref?: unknown;
  curves_unavailable_reason?: unknown;
  /** 报告侧覆盖项集合；时间轴覆盖项按 `stream:"time_axis"` + `rule:"MM-T02"` 唯一匹配。 */
  coverage?: unknown;
}

/** 曲线在 QC 包清单里的角色（auxiliary 附件）。 */
export const kCurvesEntryRole = "auxiliary";

/** 包清单里的条目子集（`getVersion().manifest.entries`）。 */
export interface ManifestEntryView {
  path: string;
  role: string;
  blob_id: string;
  size?: number;
  sha256?: string;
  /** 服务端在清单里给出的提交状态；不是 `committed` 一律不可读。 */
  committed?: boolean;
}

/** 本机 SHA-256（64 位小写 hex）。 */
export type CurvesHasher = (bytes: ArrayBuffer) => Promise<string>;

/**
 * 已核验的曲线（只有走到这里的数据才允许画）。
 *
 * `strAlignment` 是"与预览帧时间是否逐帧一致"的结论，三条互斥：
 * - `aligned`：逐帧相差 ≤1µs，可以画游标、可以定位视频；
 * - `misaligned`：有帧时间但对不上，静态展示且禁止定位；
 * - `unavailable`：还没有帧时间，同样静态展示、禁止定位（不是"未验证失败"）。
 * 帧时间迟到时可以只重算这一步（{@link resolveAlignment}），不必重读文件。
 */
export interface VerifiedCurves {
  identity: CurvesIdentity;
  ref: CurvesRef;
  sidecar: CurvesSidecar;
  /** 缺口是否已核验（报告显式 `null` 时为 `false`，界面只画点）。 */
  bGapsKnown: boolean;
  strAlignment: CurveAlignment;
}

/** 与真实帧时间的一致性。 */
export type CurveAlignment = "aligned" | "misaligned" | "unavailable";

/** 报告与曲线绑定的结论：`legacy`（历史报告，无任何曲线字段）单独成支。 */
export type CurvesLoadResult =
  | { kind: "none" }
  | { kind: "legacy" }
  | { kind: "unavailable"; strReason: string }
  | { kind: "unverified"; strReason: string }
  | { kind: "failed"; strReason: string }
  | { kind: "loaded"; verified: VerifiedCurves }

/** 默认摘要实现：hash-wasm，与上传/传输摘要同一实现（WebCrypto 在非安全上下文不可用）。 */
export async function defaultSha256(bytes: ArrayBuffer): Promise<string> {
  const { createSHA256 } = await import("hash-wasm");
  const hasher = await createSHA256();
  hasher.init();
  hasher.update(new Uint8Array(bytes));
  return hasher.digest("hex");
}

/** 可读摘要的数据形状（结构化失败时的出口）。 */
export interface CurvesSidecar {
  schema_version: number;
  episode_index: number;
  timebase: { unit: string; clock_domain: string; timestamp_kind: string; reference_stream: string };
  t_us: number[];
  gaps_us: [number, number][] | null;
  series: { stream: CurveStream; kind: CurveKind; dims: string[]; values: (number | null)[][] }[];
}

const kSha256Re = /^[0-9a-f]{64}$/;
const kSafeMax = Number.MAX_SAFE_INTEGER;

function isPlainObject(v: unknown): v is Record<string, unknown> {
  return typeof v === "object" && v !== null && !Array.isArray(v);
}

/** 自有键枚举判断：只认字面量白名单，原型链上的名字一律不算。 */
function isEnumMember<T extends string>(arrAllowed: readonly T[], v: unknown): v is T {
  return typeof v === "string" && arrAllowed.some((strItem) => strItem === v);
}

function isNonEmptyString(v: unknown): v is string {
  return typeof v === "string" && v.trim() !== "";
}

function isSafeNonNegative(v: unknown): v is number {
  return typeof v === "number" && Number.isSafeInteger(v) && v >= 0;
}

function isFiniteNumber(v: unknown): v is number {
  return typeof v === "number" && Number.isFinite(v);
}

/**
 * 校验报告里的 `curves_ref`。
 *
 * - 有 ref 时四项必须齐全且合法（固定路径、小写 64 位 hex、1..上限字节、schema=1），
 *   否则整条引用作废，**退回裸路径**的猜测一律不做。
 * - 可选的 `blob_id` 若出现必须是非空字符串；出现即必须与清单条目相同（本函数只做形状）。
 * - 返回 `null` 表示报告没给 ref（历史报告合法，不读曲线）。
 * - 返回字符串表示 ref 存在但非法（调用方按失败展示，不展示任何曲线）。
 */
export function readCurvesRef(jsReport: unknown, nEpisode: number): CurvesRef | null | string {
  if (!isPlainObject(jsReport) || !("curves_ref" in jsReport) || jsReport.curves_ref === undefined) {
    return null;
  }
  const jsRef = jsReport.curves_ref;
  if (!isPlainObject(jsRef)) return "曲线引用不是对象";
  const strPath = jsRef.path;
  if (strPath !== curvesPathForEpisode(nEpisode)) return "曲线路径不是本集的固定路径";
  const strSha256 = jsRef.sha256;
  if (typeof strSha256 !== "string" || !kSha256Re.test(strSha256)) return "曲线摘要不是 64 位小写十六进制";
  const nSize = jsRef.size;
  if (!Number.isSafeInteger(nSize) || (nSize as number) < 1 || (nSize as number) > kCurvesMaxBytes) {
    return "曲线文件大小超出允许范围";
  }
  if (jsRef.schema_version !== kCurvesSchemaVersion) return "曲线引用格式版本未知";
  let strBlobId: string | null = null;
  if (jsRef.blob_id !== undefined) {
    if (!isNonEmptyString(jsRef.blob_id)) return "曲线引用的文件编号不是非空字符串";
    strBlobId = jsRef.blob_id;
  }
  return { path: strPath, sha256: strSha256, size: nSize as number, blobId: strBlobId };
}

/**
 * 读报告里的 `curves_unavailable_reason`。
 *
 * @returns `no-field`（历史报告，合法）、`value`（枚举内的原因）或 `invalid`（给了但不在枚举里）。
 *          用标签而不是"字符串/枚举"二选一：枚举值本身就是字符串，
 *          为上层省掉"把合法原因误判成错误"的分支。
 */
export type UnavailableReasonRead =
  | { kind: "no-field" }
  | { kind: "value"; reason: CurvesUnavailableReason }
  | { kind: "invalid"; detail: string };

export function readUnavailableReason(jsReport: unknown): UnavailableReasonRead {
  if (!isPlainObject(jsReport) || jsReport.curves_unavailable_reason === undefined) {
    return { kind: "no-field" };
  }
  const value = jsReport.curves_unavailable_reason;
  if (!isEnumMember(kCurvesUnavailableReasons, value)) {
    return { kind: "invalid", detail: "不可用原因不是约定取值" };
  }
  return { kind: "value", reason: value };
}

/** 不可用原因是枚举里的短句（`useReviewCurves` 只会把枚举值放进 `strReason`）。 */
export function unavailableReasonText(strReason: string): string {
  return kCurvesUnavailableReasonText[strReason as CurvesUnavailableReason] ?? strReason;
}

/** `qc_ref` 里的报告摘要：缺失或形状不对一律 `null`（调用方不得退到其它摘要）。 */
export function reportDigestOf(jsQcRef: unknown): string | null {
  if (!isPlainObject(jsQcRef)) return null;
  const strDigest = jsQcRef.report_sha256;
  return typeof strDigest === "string" && kSha256Re.test(strDigest) ? strDigest : null;
}

/** 由流转与路由拼出的身份快照。 */
export function identityKey(jsId: CurvesIdentity): string {
  return [jsId.strPackageId, jsId.nVersion, jsId.nEpisode, jsId.strQcPackageId,
    jsId.nQcVersion, jsId.strReportSha256 ?? "-", jsId.nGeneration ?? "-"].join("|");
}

/**
 * 在包清单里找到曲线条目。
 *
 * - 必须**恰好一条**；零条或多条都判失败（多条目无法确定读哪一份）。
 * - 条目的 `sha256`、`size` 都必须存在且等于引用（契约要求清单给出精确字节数，
 *   缺省不再放行）；引用了 `blob_id` 时还必须逐字相同。
 * - `committed` 明确为 `false` 判失败（不可读的对象不读）。
 * - 条目的 `role` 不是 auxiliary 类附件也判失败：曲线只能来自包内附件，
 *   不能借任何通用条目的编号去读任意文件。
 */
export function findCurvesEntry(
  arrEntries: readonly ManifestEntryView[] | null | undefined, jsRef: CurvesRef,
): ManifestEntryView | string {
  if (!Array.isArray(arrEntries)) return "包清单缺少条目列表";
  const vHits = arrEntries.filter((jsEntry) => isPlainObject(jsEntry) && jsEntry.path === jsRef.path);
  if (vHits.length === 0) return "包清单里没有本集的曲线文件";
  if (vHits.length > 1) return "包清单里同一个曲线路径出现多条";
  const jsEntry = vHits[0];
  if (jsEntry.committed === false) return "曲线文件尚未提交完成";
  if (!isNonEmptyString(jsEntry.blob_id)) return "曲线条目缺少文件编号";
  if (jsEntry.role !== kCurvesEntryRole) return "曲线条目的角色不是包内附件";
  if (!Number.isSafeInteger(jsEntry.size)) return "包清单没有给出曲线的确切大小";
  if (jsEntry.size !== jsRef.size) return "包清单大小与报告引用不一致";
  if (jsEntry.sha256 !== jsRef.sha256) return "包清单摘要与报告引用不一致";
  if (jsRef.blobId !== null && jsEntry.blob_id !== jsRef.blobId) {
    return "包清单文件编号与报告引用不一致";
  }
  return jsEntry;
}

/**
 * 校验实际读到的字节：长度与摘要都要对得上。
 *
 * @returns 解析后的侧车对象；任何不符都返回原因字符串（调用方不展示任何曲线）。
 */
export async function parseVerifiedCurves(
  bytes: ArrayBuffer | null | undefined, jsRef: CurvesRef, fnHash: CurvesHasher,
): Promise<CurvesSidecar | string> {
  if (!(bytes instanceof ArrayBuffer)) return "没有读到曲线文件";
  // `CurvesRef` 的字段就是报告里的线上形态（path/sha256/size），这里按同一套读写。
  if (bytes.byteLength !== jsRef.size) return "曲线文件大小与报告引用不一致";
  if (bytes.byteLength > kCurvesMaxBytes) return "曲线文件大小超出允许范围";
  let strDigest: string;
  try {
    strDigest = await fnHash(bytes);
  } catch {
    return "无法计算曲线文件摘要";
  }
  if (typeof strDigest !== "string" || strDigest.toLowerCase() !== jsRef.sha256) {
    return "曲线文件摘要与报告引用不一致";
  }
  let jsParsed: unknown;
  try {
    const strText = new TextDecoder("utf-8", { fatal: true }).decode(bytes);
    jsParsed = JSON.parse(strText);
  } catch {
    return "曲线文件不是合法 JSON";
  }
  return jsParsed as CurvesSidecar | string;
}

/** 时间轴覆盖项的固定标识（与 QC 报告 `coverage[]` 的写法一致）。 */
export const kTimeAxisStream = "time_axis";
export const kTimeContinuityRule = "MM-T02";

/**
 * 从报告 `coverage[]` 里取唯一的时间轴覆盖项。
 *
 * 只认 `stream === "time_axis" && rule === "MM-T02"` 的精确匹配：报告没有这一项、
 * 或出现多条，都返回 `null`（视为"没有可核对的覆盖项"），绝不按字段猜。
 *
 * @param jsReport 当前 schema=2 报告。
 * @returns 唯一的覆盖项（含 `sample_count` / `gaps_us`），否则 `null`。
 */
export function mmT02Coverage(jsReport: ReportCurvesFields | null | undefined):
  { sample_count?: unknown; gaps_us?: unknown } | null {
  if (jsReport === null || jsReport === undefined) return null;
  const vCoverage = jsReport.coverage;
  if (!Array.isArray(vCoverage)) return null;
  const vHits = vCoverage.filter((jsItem) => isPlainObject(jsItem)
    && jsItem.stream === kTimeAxisStream && jsItem.rule === kTimeContinuityRule);
  return vHits.length === 1 ? (vHits[0] as { sample_count?: unknown; gaps_us?: unknown }) : null;
}

/**
 * 校验缺口数组的**自身形状**：每项是 `[t[i], t[i+1]]` 这样的两个非负安全整数，
 * 依时间有序且不重叠。它是否正好等于相邻采样对由 {@link checkGapsAdjacent} 负责。
 *
 * @returns 已核验的缺口数组；`null` 表示"未核验"；字符串表示非法。
 */
function parseGaps(vGaps: unknown): [number, number][] | null | string {
  if (vGaps === null) return null;
  if (!Array.isArray(vGaps)) return "缺口区间不是数组";
  const vsOut: [number, number][] = [];
  let nPrevEnd = -1;
  for (const pair of vGaps) {
    if (!Array.isArray(pair) || pair.length !== 2) return "缺口区间不是成对时间";
    const [nStart, nEnd] = pair;
    if (!isSafeNonNegative(nStart) || !isSafeNonNegative(nEnd)) return "缺口时间不是非负整数";
    if (nStart >= nEnd) return "缺口区间起点不小于终点";
    // 依时间有序、不重叠：下一段起点不得早于上一段终点。
    if (nStart < nPrevEnd) return "缺口区间重叠或未按时间排序";
    nPrevEnd = nEnd;
    vsOut.push([nStart, nEnd]);
  }
  return vsOut;
}

/**
 * 缺口必须是**相邻两个采样**的时间对（`[t[i], t[i+1]]`，逐项线性查找）。
 *
 * 这保证断线位置唯一确定：缺口两侧恰好各有一个采样，画线时只断这一处。
 * 用一个 `t_us` 值 → 下标的表来判断，因此对离线/乱序时间也成立，且不需要假设等间隔。
 *
 * @returns `null` 表示全部满足；否则给出第一处不满足的原因。
 */
function checkGapsAdjacent(arrT: readonly number[], vsGaps: readonly [number, number][]): string | null {
  if (vsGaps.length === 0) return null;
  const mapNext = new Map<number, number>();
  for (let i = 0; i + 1 < arrT.length; i += 1) mapNext.set(arrT[i], arrT[i + 1]);
  let nPrevStart = -1;
  for (const [nStart, nEnd] of vsGaps) {
    if (mapNext.get(nStart) !== nEnd) return "缺口不是相邻两帧之间的时间对";
    if (nStart <= nPrevStart) return "缺口区间未按时间递增";
    nPrevStart = nStart;
  }
  return null;
}

/** 报告覆盖项里缺口字段的判读结果。 */
export type ReportGapsRead =
  | { kind: "absent" }
  | { kind: "unknown" }
  | { kind: "known"; vsGaps: [number, number][] }
  | { kind: "invalid"; detail: string };

/**
 * 读报告时间轴覆盖项里的 `gaps_us`。
 *
 * 三种状态必须分开：字段**缺失**（旧写入路径，无法核对连续性）与显式 `null`
 * （已核验为"未知，只画点"）不是一回事——前者判失败，不接受"看起来像 null"的缺省。
 */
export function readReportGaps(jsCoverage: { gaps_us?: unknown } | null): ReportGapsRead {
  if (jsCoverage === null) return { kind: "absent" };
  if (!("gaps_us" in jsCoverage) || jsCoverage.gaps_us === undefined) return { kind: "absent" };
  if (jsCoverage.gaps_us === null) return { kind: "unknown" };
  const vsGaps = parseGaps(jsCoverage.gaps_us);
  if (typeof vsGaps === "string" || vsGaps === null) {
    return { kind: "invalid", detail: "报告缺口区间不合法" };
  }
  return { kind: "known", vsGaps };
}

/** 侧车自身的结构校验结果：与可选预览帧时间无关，预览缺失不影响这一步。 */
export interface SidecarCheck {
  sidecar: CurvesSidecar;
  /** 报告覆盖项与侧车共同证明的连续性：`known` 有缺口、`unknown` 只画点。 */
  bGapsKnown: boolean;
}

/**
 * 校验侧车结构与报告侧的共享约束（**不看预览帧时间**）。
 *
 * 除自身形状外，必须满足：
 * - 报告 `coverage[]` 里有**唯一**的 `{stream:"time_axis", rule:"MM-T02"}` 覆盖项；
 * - 其 `sample_count === t_us.length`；
 * - 其 `gaps_us` **必须存在**，并与侧车逐项相同；显式 `null` 表示两侧都未核验连续性；
 * - 已核验的缺口必须是相邻采样对（`[t[i], t[i+1]]`），否则断线位置无法确定。
 *
 * 预览帧时间是另一件可选的事：没有它只是"未验证视频对齐"，不否定侧车本身。
 *
 * @returns 校验通过的结构；任意一条不满足就返回原因字符串。
 */
export function validateCurvesSidecar(
  parsed: unknown, jsIdentity: CurvesIdentity,
  jsReport: ReportCurvesFields | null | undefined,
): SidecarCheck | string {
  if (!isPlainObject(parsed)) return "曲线文件不是对象";
  if (parsed.schema_version !== kCurvesSchemaVersion) return "曲线文件格式版本未知";
  if (!isSafeNonNegative(parsed.episode_index) || parsed.episode_index !== jsIdentity.nEpisode) {
    return "曲线文件的集号不是当前集";
  }
  const jsBase = parsed.timebase;
  if (!isPlainObject(jsBase)) return "曲线文件缺少时间基准";
  if (jsBase.unit !== kCurvesTimeUnit) return "时间轴单位不是微秒";
  for (const strField of ["clock_domain", "timestamp_kind", "reference_stream"] as const) {
    if (!isNonEmptyString(jsBase[strField])) return "时间基准缺少冻结配置字段";
  }
  const arrT = parsed.t_us;
  if (!Array.isArray(arrT) || arrT.length < 2) return "采样时间少于两个点";
  if (arrT[0] !== 0) return "首个采样时间不是 0";
  for (let i = 0; i < arrT.length; i += 1) {
    const nValue = arrT[i];
    if (!isSafeNonNegative(nValue) || nValue > kSafeMax) return "采样时间不是非负安全整数";
    if (i > 0 && !(nValue > arrT[i - 1])) return "采样时间没有严格递增";
  }

  // 系列放在共享约束之前：结构本身不合法时，不必去看报告缺了什么字段。
  const arrSeries = parsed.series;
  if (!Array.isArray(arrSeries) || arrSeries.length === 0) return "曲线文件没有可用曲线";
  if (arrSeries.length > 8) return "曲线数量超出允许范围";
  const setSeen = new Set<string>();
  const vsSeries: CurvesSidecar["series"] = [];
  for (const jsItem of arrSeries) {
    if (!isPlainObject(jsItem)) return "曲线项不是对象";
    const strStream = jsItem.stream;
    if (!isEnumMember(kCurveStreams, strStream)) return "曲线所属流未知";
    const strKind = jsItem.kind;
    if (!isEnumMember(kCurveKinds, strKind)) return "曲线种类未知";
    const strKey = `${strStream}|${strKind}`;
    if (setSeen.has(strKey)) return "同一条流与种类重复出现";
    setSeen.add(strKey);
    const arrDims = jsItem.dims;
    if (!Array.isArray(arrDims) || arrDims.length === 0 || arrDims.length > 64) return "通道数量超出允许范围";
    const setDims = new Set<string>();
    for (const strDim of arrDims) {
      // 只空白也算空名：这类名字在表格与图例里会显示成一个看不见的列。
      if (!isNonEmptyString(strDim)) return "通道名不能为空";
      if (setDims.has(strDim)) return "同一曲线里通道名重复";
      setDims.add(strDim);
    }
    const arrRows = jsItem.values;
    if (!Array.isArray(arrRows) || arrRows.length !== arrT.length) return "曲线行数与采样数量不一致";
    let bAnyValue = false;
    for (const arrRow of arrRows) {
      if (!Array.isArray(arrRow) || arrRow.length !== arrDims.length) return "曲线行长度与通道数量不一致";
      for (const value of arrRow) {
        if (value === null) continue;
        if (!isFiniteNumber(value)) return "曲线数值不是有限数字";
        bAnyValue = true;
      }
    }
    // 契约：没有可用数值的流应当被省略。整条流全是 null 属于产物不合法，不静默画空白。
    if (!bAnyValue) return "曲线没有任何可用数值";
    vsSeries.push({
      stream: strStream, kind: strKind, dims: [...arrDims] as string[],
      values: (arrRows as (number | null)[][]).map((arrRow) => [...arrRow]),
    });
  }

  // 与报告共享的 MM-T02 覆盖项：唯一、数量一致、缺口必须存在且一致。
  const jsCoverage = mmT02Coverage(jsReport);
  if (jsCoverage === null) return "报告里没有唯一的时间轴覆盖项";
  if (jsCoverage.sample_count !== arrT.length) return "采样数量与报告覆盖项不一致";
  const jsReportGaps = readReportGaps(jsCoverage);
  if (jsReportGaps.kind === "absent") return "报告覆盖项没有缺口字段";
  if (jsReportGaps.kind === "invalid") return jsReportGaps.detail;
  const vsGaps = jsReportGaps.kind === "known" ? jsReportGaps.vsGaps : null;
  // 侧车缺口是**产物字段**：报告说未知时它必须是 null，报告说已知时它必须逐项相同。
  if (parsed.gaps_us !== undefined && typeof parsed.gaps_us === "string") return "缺口区间不是数组";
  if (vsGaps === null && parsed.gaps_us !== null) return "侧车缺口与报告的不一致";
  if (vsGaps !== null) {
    const vsSidecarGaps = parseGaps(parsed.gaps_us);
    if (typeof vsSidecarGaps === "string" || vsSidecarGaps === null) return "侧车缺口区间不合法";
    if (JSON.stringify(vsSidecarGaps) !== JSON.stringify(vsGaps)) return "缺口区间与报告覆盖项不一致";
    const strAdjacent = checkGapsAdjacent(arrT, vsGaps);
    if (strAdjacent !== null) return strAdjacent;
  }

  return {
    sidecar: {
      schema_version: kCurvesSchemaVersion,
      episode_index: jsIdentity.nEpisode,
      timebase: {
        unit: kCurvesTimeUnit,
        clock_domain: jsBase.clock_domain as string,
        timestamp_kind: jsBase.timestamp_kind as string,
        reference_stream: jsBase.reference_stream as string,
      },
      t_us: [...arrT] as number[],
      gaps_us: vsGaps,
      series: vsSeries,
    },
    bGapsKnown: vsGaps !== null,
  };
}

/**
 * 判断预览帧时间能否与侧车逐帧对齐（±1µs，两模块取整顺序可差 1µs）。
 *
 * @param arrPreviewFrames 预览 `frame_timestamps_us`；缺失时返回 `"unavailable"`。
 * @returns `aligned`（逐帧相差 ≤1µs）、`misaligned`（对不上）、`unavailable`（没有帧时间）。
 */
export function checkFrameAlignment(
  arrT: readonly number[], arrPreviewFrames: readonly unknown[] | null | undefined,
): "aligned" | "misaligned" | "unavailable" {
  if (!Array.isArray(arrPreviewFrames) || arrPreviewFrames.length === 0) return "unavailable";
  if (arrPreviewFrames.length !== arrT.length) return "misaligned";
  for (let i = 0; i < arrT.length; i += 1) {
    const nFrame = arrPreviewFrames[i];
    if (typeof nFrame !== "number" || !Number.isFinite(nFrame)) return "misaligned";
    if (Math.abs(arrT[i] - nFrame) > 1) return "misaligned";
  }
  return "aligned";
}

// ---------------------------------------------------------------------------
// 报告侧：把"流转声明的报告摘要"与"实际报告字节"对上
// ---------------------------------------------------------------------------

/** 流转里与报告身份相关的字段（只读这几项，其余一概不看）。 */
export interface QcRefReportFields {
  report_sha256: string;
  report_blob_id: string | null;
}

/**
 * 从流转 `qc_ref` 取报告身份。
 *
 * - `report_sha256` 必须存在且是 64 位小写 hex：它是缓存身份与内容核对的唯一依据，
 *   缺了就**不能**读曲线（否则同一包/集换一份报告时无从发现）。
 * - `report_blob_id` 可选；出现时必须是非空字符串，并会与清单条目逐字核对。
 *
 * @returns 报告身份，或说明为什么不可用（字符串）。
 */
export function readQcRefReportFields(jsQcRef: unknown): QcRefReportFields | string {
  if (!isPlainObject(jsQcRef)) return "流转没有绑定质检报告摘要（qc_ref.report_sha256）";
  const strSha256 = jsQcRef.report_sha256;
  if (typeof strSha256 !== "string" || !kSha256Re.test(strSha256)) {
    return "流转没有绑定质检报告摘要（qc_ref.report_sha256）";
  }
  let strBlobId: string | null = null;
  if (jsQcRef.report_blob_id !== undefined) {
    if (!isNonEmptyString(jsQcRef.report_blob_id)) return "流转里的报告文件编号不是非空字符串";
    strBlobId = jsQcRef.report_blob_id;
  }
  return { report_sha256: strSha256, report_blob_id: strBlobId };
}

/** 报告路径：逐集六位补零（与写入口径一致，唯一写法）。 */
export function reportPathOf(nEpisode: number): string {
  return `qc/episodes/${String(nEpisode).padStart(6, "0")}.json`;
}

/** schema=2 报告的固定模式码（`worker/qc/report/mm_report.py` 的 `k_mode_annotated_multimodal_v1`）。 */
export const kReportMode = "annotated_multimodal_v1";

/**
 * 核对"这份报告就是本集、本代次的那一份"。
 *
 * 身份字段的语义（与 Worker `_v2_identity`、`mm_report.k_identity_fields` 一致）：
 * - `identity.package_id` 是**被检查的源数据包**，不是质检结果包——结果包只由
 *   `qc_ref.package_id`/`version` 与清单地址确定，两者本就不同，不能互相比。
 * - `identity.episode_index`、`identity.generation` 必须**存在且相等**；缺字段不是"匹配"，
 *   而是无法证明归属（历史路径里 identity 可能整体缺失，这种报告不允许被曲线信任）。
 * - `schema_version` 必须显式为 2 且与 `mode=annotated_multimodal_v1` 相符。
 *
 * @param jsReport 已通过摘要/长度核验的报告对象。
 * @param jsIdentity 当前身份（源包 = `strPackageId`）。
 * @returns `null` 表示一致；否则给出不采信的原因。
 */
export function checkReportIdentity(jsReport: unknown, jsIdentity: CurvesIdentity): string | null {
  if (!isPlainObject(jsReport)) return "本集报告不是对象";
  if (jsReport.schema_version !== 2) return "报告不是 schema=2 格式";
  if (jsReport.mode !== kReportMode) return "报告模式不是标注多模态检查";
  const jsId = jsReport.identity;
  if (!isPlainObject(jsId)) return "报告缺少身份字段";
  // 源数据包：与当前路由的包相同。
  if (!isNonEmptyString(jsId.package_id)) return "报告缺少源数据包编号";
  if (jsId.package_id !== jsIdentity.strPackageId) return "报告不属于当前数据包";
  // 集号：必须存在且相等（不允许用"字段缺失"通过）。
  if (!isSafeNonNegative(jsId.episode_index)) return "报告缺少集号";
  if (jsId.episode_index !== jsIdentity.nEpisode) return "报告里的集号不是当前集";
  // 代次：必须存在且等于流转的检查代次（重跑后旧报告不得被当成新结果）。
  if (!isSafeNonNegative(jsId.generation)) return "报告缺少检查代次";
  if (jsIdentity.nGeneration === null) return "流转没有给出检查代次";
  if (jsId.generation !== jsIdentity.nGeneration) return "报告的检查代次与当前流转不一致";
  return null;
}

/** 报告核验的入参：同一固定版本清单 + 已按 4MiB 上限读取的原文。 */
export interface ReportPayload {
  entries: ManifestEntryView[] | null | undefined;
  bytes: ArrayBuffer | null | undefined;
}

/**
 * 核验"流转声明的报告"就是"固定版本清单里那份报告"。
 *
 * 五个条件缺一不可：固定路径条目存在且唯一、条目是包内附件（或报告角色）、
 * 清单摘要与 `qc_ref.report_sha256` 相同、`qc_ref` 若带 `report_blob_id` 则逐字相同、
 * 实际字节的 SHA-256 与声明一致（长度不超过 4MiB 由读取方保证）。
 *
 * @returns 解析后的报告对象；任何不符都返回原因字符串（调用方不得使用该报告）。
 */
export async function parseVerifiedReport(
  jsPayload: ReportPayload, jsReportRef: QcRefReportFields, jsIdentity: CurvesIdentity,
  fnHash: CurvesHasher,
): Promise<unknown | string> {
  const arrEntries = jsPayload.entries;
  if (!Array.isArray(arrEntries)) return "质检包清单缺少条目列表";
  const strPath = reportPathOf(jsIdentity.nEpisode);
  const vHits = arrEntries.filter((jsEntry) => isPlainObject(jsEntry) && jsEntry.path === strPath);
  if (vHits.length !== 1) return "固定版本清单里没有唯一的本集报告";
  const jsEntry = vHits[0];
  if (jsEntry.committed === false) return "本集报告尚未提交完成";
  // 报告与曲线附件在包清单里都是 auxiliary。
  if (jsEntry.role !== kCurvesEntryRole) return "本集报告条目的角色不是包内附件";
  if (!isNonEmptyString(jsEntry.blob_id)) return "本集报告条目缺少文件编号";
  if (jsEntry.sha256 !== jsReportRef.report_sha256) return "本集报告摘要与流转声明不一致";
  if (jsReportRef.report_blob_id !== null && jsEntry.blob_id !== jsReportRef.report_blob_id) {
    return "本集报告的文件编号与流转声明不一致";
  }
  const bytes = jsPayload.bytes;
  if (!(bytes instanceof ArrayBuffer)) return "没有读到本集报告";
  if (bytes.byteLength > kReportMaxBytes) return "本集报告超过 4MiB 读取上限";
  if (Number.isSafeInteger(jsEntry.size) && jsEntry.size !== bytes.byteLength) {
    return "本集报告大小与清单不一致";
  }
  let strDigest: string;
  try {
    strDigest = await fnHash(bytes);
  } catch {
    return "无法计算本集报告摘要";
  }
  if (typeof strDigest !== "string" || strDigest.toLowerCase() !== jsReportRef.report_sha256) {
    return "本集报告摘要与流转声明不一致";
  }
  let jsParsed: unknown;
  try {
    jsParsed = JSON.parse(new TextDecoder("utf-8", { fatal: true }).decode(bytes));
  } catch {
    return "本集报告不是合法 JSON";
  }
  return checkReportIdentity(jsParsed, jsIdentity) ?? jsParsed;
}

/**
 * 只重算"与真实帧时间是否一致"（帧时间迟到时无需重读文件）。
 *
 * @param verified 已通过结构校验的曲线。
 * @param arrPreviewFrames 预览 `frame_timestamps_us`；`null` 表示还没有帧时间。
 * @returns 对齐结论变化时返回新对象，否则原样返回（避免无谓重渲染）。
 */
export function resolveAlignment(
  verified: VerifiedCurves, arrPreviewFrames: readonly unknown[] | null | undefined,
): VerifiedCurves {
  const strAlignment = checkFrameAlignment(verified.sidecar.t_us, arrPreviewFrames);
  return strAlignment === verified.strAlignment ? verified : { ...verified, strAlignment };
}

// ---------------------------------------------------------------------------
// 展示层：坐标与对齐
// ---------------------------------------------------------------------------

/** 坐标系：把微秒映射到 0..1 的相对位置。 */
export interface CurveScale {
  nT0: number;
  nSpan: number;
}

/** 由采样时间构造量程；量程为 0 时返回 `null`（不画）。 */
export function curveScaleOf(arrT: readonly number[]): CurveScale | null {
  if (arrT.length < 2) return null;
  const nT0 = arrT[0];
  const nSpan = arrT[arrT.length - 1] - nT0;
  return nSpan > 0 ? { nT0, nSpan } : null;
}

/** 微秒 → 0..1；超出量程按端点钳制。 */
export function relativePosition(jsScale: CurveScale, nUs: number): number {
  const nRatio = (nUs - jsScale.nT0) / jsScale.nSpan;
  return nRatio < 0 ? 0 : nRatio > 1 ? 1 : nRatio;
}

/**
 * 播放头对齐的结果。
 *
 * - `aligned`：侧车已通过逐帧校验（含 1µs 容差），播放头按 `t_us` 精确定位；
 *   数值未变时返回同一个对象，避免高频播放头更新引发无谓重渲染。
 * - `unaligned`：没有可核对的真实帧时间或逐帧偏差超限；界面可以静态显示采样，
 *   但必须明确"未验证视频对齐"，**禁止**用曲线定位视频/同步游标。
 */
export type CurveCursor =
  | { kind: "none" }
  | { kind: "aligned"; nTUs: number; nIndex: number }
  | { kind: "unaligned" };

/**
 * 解析当前播放头在这集采样上的对应点。
 *
 * @param bAligned 侧车的逐帧对齐是否已由 `validateCurves` 证明。
 * @param arrT 侧车的 `t_us`（未对齐时也允许传入，用于静态展示）。
 * @param nUs 当前播放头（微秒）。
 * @returns 对齐点、`none`（无曲线/无播放头）或 `unaligned`。
 */
export function resolveCurveCursor(
  bAligned: boolean, arrT: readonly number[] | null | undefined, nUs: number,
): CurveCursor {
  if (!bAligned) return { kind: "unaligned" };
  if (!Array.isArray(arrT) || arrT.length < 2 || !Number.isFinite(nUs)) return { kind: "none" };
  if (nUs < arrT[0] || nUs > arrT[arrT.length - 1]) return { kind: "none" };
  let nLow = 0;
  let nHigh = arrT.length - 1;
  while (nLow < nHigh) {
    const nMid = (nLow + nHigh) >> 1;
    if (arrT[nMid] < nUs) nLow = nMid + 1;
    else nHigh = nMid;
  }
  const nIndex = arrT[nLow] - nUs <= nUs - arrT[Math.max(0, nLow - 1)] ? nLow : Math.max(0, nLow - 1);
  return { kind: "aligned", nTUs: arrT[nIndex], nIndex };
}

/** 点击图形返回的数据下标（最近一帧）；无数据返回 `null`。 */
export function sampleIndexAt(
  arrT: readonly number[], nUs: number,
): number | null {
  if (arrT.length === 0 || !Number.isFinite(nUs)) return null;
  let nLow = 0;
  let nHigh = arrT.length - 1;
  while (nLow < nHigh) {
    const nMid = (nLow + nHigh) >> 1;
    if (arrT[nMid] < nUs) nLow = nMid + 1;
    else nHigh = nMid;
  }
  if (nLow === 0) return 0;
  return arrT[nLow] - nUs <= nUs - arrT[nLow - 1] ? nLow : nLow - 1;
}

/** 键盘步进：停机格上按 ←/→ 得到相邻帧的采样时间。 */
export function stepSample(
  arrT: readonly number[], nUs: number, nStep: number,
): number | null {
  if (arrT.length === 0) return null;
  const nIndex = sampleIndexAt(arrT, nUs);
  if (nIndex === null) return null;
  const nNext = Math.min(arrT.length - 1, Math.max(0, nIndex + (nStep >= 0 ? 1 : -1)));
  return arrT[nNext];
}

/**
 * 播放头因活跃会话过期而退回：已有更快/更新的读取在跑时，旧结果的落库一律拒绝。
 *
 * @param strStarted 请求发出时的身份键。
 * @param strCurrent 响应到达时的身份键（ref 里读取的最新值）。
 * @returns 是否应丢弃该响应。
 */
export function isStaleCurvesResult(strStarted: string, strCurrent: string): boolean {
  return strStarted !== strCurrent;
}

/** 从 API 错误里提取可判定的状态码与错误码（令牌不足不等同于文件不存在）。 */
export function apiErrorCode(err: unknown): { bNotFound: boolean; strLabel: string } {
  const jsErr = err as Partial<SpApiError> | null;
  if (jsErr && typeof jsErr === "object" && typeof jsErr.status === "number") {
    const bNotFound = jsErr.status === 404 && jsErr.code === "not_found";
    return { bNotFound, strLabel: `${jsErr.status} ${jsErr.code ?? ""}`.trim() };
  }
  return { bNotFound: false, strLabel: String(err) };
}

/**
 * 有上限地读取响应正文。
 *
 * - 先看 `Content-Length`：声明超限就**不读正文**，直接拒绝；
 * - 没有声明长度时按 `ReadableStream` 逐块累积，累计一旦超限就 `cancel()` 读端并拒绝，
 *   不会先把整段正文收进内存再判断（`arrayBuffer()` 没有这个能力）；
 * - 没有流式读端的环境退回到 `arrayBuffer()`，并在事后核对长度。
 *
 * @param res 已成功的响应。
 * @param nMaxBytes 允许的最大字节数。
 * @returns 原始字节。
 * @throws Error 超出上限。
 */
export async function readBoundedBody(res: Response, nMaxBytes: number): Promise<ArrayBuffer> {
  const strLength = res.headers.get("content-length");
  if (strLength !== null && Number(strLength) > nMaxBytes) {
    throw new Error("文件超出允许的体积上限");
  }
  const jsBody = res.body as ReadableStream<Uint8Array> | null | undefined;
  if (!jsBody || typeof jsBody.getReader !== "function") {
    const vWhole = await res.arrayBuffer();
    if (vWhole.byteLength > nMaxBytes) throw new Error("文件超出允许的体积上限");
    return vWhole;
  }
  const reader = jsBody.getReader();
  const vChunks: Uint8Array[] = [];
  let nTotal = 0;
  try {
    for (;;) {
      const jsStep = await reader.read();
      if (jsStep.done) break;
      const vChunk = jsStep.value;
      nTotal += vChunk.byteLength;
      if (nTotal > nMaxBytes) {
        // 超限立即断开：剩下的正文不再下载。
        await reader.cancel().catch(() => undefined);
        throw new Error("文件超出允许的体积上限");
      }
      vChunks.push(vChunk);
    }
  } finally {
    reader.releaseLock?.();
  }
  const vOut = new Uint8Array(nTotal);
  let nAt = 0;
  for (const vChunk of vChunks) {
    vOut.set(vChunk, nAt);
    nAt += vChunk.byteLength;
  }
  return vOut.buffer;
}

/** 微秒时间的中文短格式（秒 + 毫秒，用于刻度与游标读数）。 */
export function formatCurveUs(nUs: number): string {
  return `${(nUs / 1e6).toFixed(3)} s`;
}
