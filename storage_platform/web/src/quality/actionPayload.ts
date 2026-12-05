/**
 * 质检流转动作请求体与问题分页的纯函数。
 *
 * 约束：
 * - 新版（schema=2）必须携带 `generation`：服务端用它拒绝跨代次的审核；
 *   漏带会让所有审核 422，因此单独抽成纯函数便于行为测试。
 * - `qc_ref` 与租约原样透传，不在前端改写身份。
 * - 问题分页必须带当前 `qc_ref`：服务端用其中的 `report_sha256` 绑定报告，
 *   缺失一律 409 `qc_stale`；分页不齐时由调用方阻断审核，不能"看不见就通过"。
 */
export interface QualityFlowIdentity {
  revision: number;
  round: number;
  package_id?: string;
  episode_index?: number;
  generation?: number;
  qc_ref?: Record<string, unknown>;
  issue_summary?: { count: number; must_handle_count: number; by_rule?: Record<string, number>; id_digest?: string };
}

export interface QualityActionPayload {
  expected_revision: number;
  round: number;
  reason: string;
  lease_token: string;
  qc_ref: Record<string, unknown>;
  generation?: number;
  [strKey: string]: unknown;
}

/** 转成非负整数下标；缺省、非数值、负数与超过安全整数一律返回 `optDefault`。 */
export function typedIndex(value: unknown, optDefault: number): number {
  if (typeof value !== "number" || !Number.isFinite(value) || value < 0
      || !Number.isSafeInteger(value)) return optDefault;
  return value;
}

function textValue(value: unknown): string {
  if (value === null || value === undefined) return "";
  return typeof value === "string" ? value : JSON.stringify(value);
}

export function buildQualityActionPayload(
  jsFlow: QualityFlowIdentity,
  strLeaseToken: string | null,
  strReason: string,
  jsBody: Record<string, unknown> = {},
): QualityActionPayload {
  const jsPayload: QualityActionPayload = {
    expected_revision: jsFlow.revision,
    round: jsFlow.round,
    reason: strReason,
    lease_token: strLeaseToken ?? "",
    qc_ref: jsFlow.qc_ref ?? {},
    ...jsBody,
  };
  // generation 为 0 也显式发送：旧流转没有该字段，服务端按旧模式处理；新版必须带值。
  if (typeof jsFlow.generation === "number") jsPayload.generation = jsFlow.generation;
  return jsPayload;
}

/**
 * 把流转的 qc_ref 转成问题分页查询值。
 *
 * - 只接受 64 位小写十六进制报告摘要，并以紧凑摘要发送（请求行 4096 字节上限）。
 * - 摘要缺失或非法返回 null，调用方必须放弃分页；不退回发送完整 JSON 对象，
 *   否则前端会绕过"缺摘要即过期"的判定。
 */
export function issuesQcRefQuery(jsQcRef: Record<string, unknown> | undefined): string | null {
  const strSha = jsQcRef?.report_sha256;
  if (typeof strSha !== "string" || !/^[0-9a-f]{64}$/.test(strSha)) return null;
  return strSha;
}

/** 对 qc_ref 做键序稳定的序列化；无法序列化时退化为类型标记，不抛错。 */
export function stableQcRefText(jsQcRef: Record<string, unknown> | undefined): string {
  const fnCanon = (value: unknown): unknown => {
    if (Array.isArray(value)) return value.map(fnCanon);
    if (value !== null && typeof value === "object") {
      const jsOut: Record<string, unknown> = {};
      for (const strKey of Object.keys(value as Record<string, unknown>).sort()) {
        jsOut[strKey] = fnCanon((value as Record<string, unknown>)[strKey]);
      }
      return jsOut;
    }
    if (typeof value === "number" && !Number.isFinite(value)) return String(value);
    return value === undefined ? null : value;
  };
  try {
    return JSON.stringify(fnCanon(jsQcRef ?? {})) ?? "{}";
  } catch {
    return "<unserializable>";
  }
}

/**
 * 审核提交身份：任一字段变化，旧确认框的结论都不能再提交。
 *
 * - 覆盖 api 作用域（端点/项目/用户）、包、集、轮次、代次与**完整 qc_ref**；
 *   只比报告摘要会漏掉任务、标注摘要或配置变化。
 * - qc_ref 按键序稳定序列化，字段顺序不同但内容相同的描述得到同一身份。
 */
export function reviewScopeKey(strApiScope: string, jsFlow: QualityFlowIdentity): string {
  return [strApiScope, jsFlow.package_id, jsFlow.episode_index, jsFlow.round,
          jsFlow.generation ?? "legacy", stableQcRefText(jsFlow.qc_ref)].join("|");
}

/** 问题分页的一页响应；`next_cursor` 为 null/缺省表示服务端声明已到末页。 */
export interface IssuesPage {
  items?: Array<{ issue_id?: unknown; must_handle?: unknown; [strKey: string]: unknown }>;
  next_cursor?: string | null;
  total?: number;
}

/**
 * 取一页问题响应的下一页游标。
 *
 * - 只有 `next_cursor` 是**非空字符串**才算"还有下一页"；`null`、缺省、`""` 与其它
 *   类型都按末页处理。调用方不能在末页继续翻页，否则会重复请求同一批问题。
 */
export function nextIssuesCursor(jsPage: { next_cursor?: unknown } | null | undefined): string | null {
  const vNext = jsPage?.next_cursor;
  return typeof vNext === "string" && vNext !== "" ? vNext : null;
}

export interface MustHandleCollectState {
  items: Array<{ issue_id?: unknown; must_handle?: unknown; [strKey: string]: unknown }>;
  /** 已收编号（内联 ∪ 分页），用于最终集合比对。 */
  setSeen: Set<string>;
  /** 已经在**分页**里出现过的编号：再出现才算跨页重复，与内联无关。
   *  "只在内联里出现过"等价于 `setSeen.has(id) && !setPageIds.has(id)`，无需单独集合。 */
  setPageIds: Set<string>;
  setCursors: Set<string>;
  bDone: boolean;
}

export interface MustHandleCollectResult {
  ok: boolean;
  state: MustHandleCollectState;
  reason?: string;
}

/** 新建收集器；`items` 为流转内联的 must_handle，去重基准与补齐结果合并。 */
export function createMustHandleCollect(
  vInline: Array<{ issue_id?: unknown; must_handle?: unknown; [strKey: string]: unknown }>,
): MustHandleCollectState {
  const state: MustHandleCollectState = {
    items: [], setSeen: new Set<string>(), setPageIds: new Set<string>(),
    setCursors: new Set<string>(), bDone: false,
  };
  for (const jsIssue of vInline) {
    if (jsIssue?.must_handle === false) continue;
    const strId = jsIssue?.issue_id;
    if (typeof strId !== "string" || strId === "" || state.setSeen.has(strId)) continue;
    state.setSeen.add(strId);
    state.items.push(jsIssue);
  }
  return state;
}

const kMaxPages = 1000;

/**
 * 核对"必须处理集合"的来源声明，供分页补齐与 ACCEPT 共用**同一口径**。
 *
 * - 旧格式（schema 1）的判定标准是**两份声明都缺**：`issue_summary.must_handle_count`
 *   与 `must_handle_ids` 都没有。只有这时才返回 `legacy: true`，由调用方走原有逐项逻辑。
 * - 只要出现其中任一字段就按新结构核对：
 *   - `must_handle_ids` 必须是数组（服务端生产字段恒为数组）。`null` 虽在 JSON 里合法，
 *     但它既不是缺省也不是列表，**一律判畸形**（旁边有没有合法摘要都不放行）；
 *     元素不是非空字符串、或编号重复同样 `ok: false`。以上都**不能退回 legacy**，
 *     否则畸形声明会被当成"没有集合可核对"而放行 ACCEPT。
 *   - `issue_summary.must_handle_count` 必须是安全非负整数；缺该值时退回
 *     `must_handle_ids` 长度（文档口径：两者都描述 M）。
 *   - 摘要与 ID 列表同时存在却不一致（长度不等）同样 `ok: false`：不能任取其一。
 * - 返回值 `nExpected` 只在 `ok` 时有效；`ids` 为校验通过的声明编号（缺省时为 `null`）。
 */
export interface MustHandleDecl {
  ok: boolean;
  legacy: boolean;
  nExpected: number;
  ids: string[] | null;
  reason?: string;
}

export function mustHandleDecl(
  jsFlow: QualityFlowIdentity & { must_handle_ids?: unknown },
): MustHandleDecl {
  const vRawIds = jsFlow.must_handle_ids;
  // 存在性按"字段是否出现"判断：`null` 是合法 JSON 值，与 `undefined`（缺省）不是一回事。
  const bHasIdsField = Object.prototype.hasOwnProperty.call(jsFlow, "must_handle_ids")
    && vRawIds !== undefined;
  // 只有"连 issue_summary 都没出现"才算 legacy；`must_handle_ids: null` 属于声明了字段但形状畸形。
  if (!bHasIdsField && jsFlow.issue_summary === undefined) {
    return { ok: false, legacy: true, nExpected: -1, ids: null,
             reason: "流转没有声明必须处理集合，按旧格式逐项处理" };
  }
  let vIds: string[] | null = null;
  if (bHasIdsField) {
    // 服务端生产字段恒为数组：`null` 不是"缺省"也不是合法列表，一律按畸形声明拒绝，
    // 绝不因为旁边有合法摘要就放行——那等于让缺失的编号清单蒙混过关。
    if (vRawIds === null) {
      return { ok: false, legacy: false, nExpected: -1, ids: null,
               reason: "must_handle_ids 为 null（畸形），必须处理编号清单缺失，无法核对集合" };
    }
    if (!Array.isArray(vRawIds)) {
      return { ok: false, legacy: false, nExpected: -1, ids: null,
               reason: "must_handle_ids 不是数组，无法核对必须处理集合" };
    }
    const setIds = new Set<string>();
    for (const jsId of vRawIds) {
      if (typeof jsId !== "string" || jsId === "") {
        return { ok: false, legacy: false, nExpected: -1, ids: null,
                 reason: "必须处理编号非法：" + textValue(jsId) };
      }
      if (setIds.has(jsId)) {
        return { ok: false, legacy: false, nExpected: -1, ids: null,
                 reason: "必须处理编号重复：" + jsId };
      }
      setIds.add(jsId);
    }
    vIds = vRawIds as string[];
  }
  const optSummary = jsFlow.issue_summary?.must_handle_count;
  let nExpected: number;
  if (optSummary === undefined) {
    // 只有 issue_summary 却没有数量：无声明数可核对，不按 0 处理。
    // （有 ids 时按 ids 长度核对；但 summary 存在而缺 count 属于口径不一致，不据此放行）
    if (vIds === null || jsFlow.issue_summary !== undefined) {
      return { ok: false, legacy: false, nExpected: -1, ids: null,
               reason: "流转没有声明合法的必须处理数量，无法核对完整性" };
    }
    nExpected = vIds.length;
  } else {
    nExpected = typedIndex(optSummary, -1);
    if (nExpected < 0) {
      return { ok: false, legacy: false, nExpected, ids: vIds,
               reason: "流转没有声明合法的必须处理数量，无法核对完整性" };
    }
    if (vIds !== null && vIds.length !== nExpected) {
      return { ok: false, legacy: false, nExpected, ids: vIds,
               reason: "必须处理编号 " + vIds.length + " 个，与摘要声明的 " + nExpected + " 条不符" };
    }
  }
  return { ok: true, legacy: false, nExpected, ids: vIds };
}

/**
 * 把一页必须处理的问题并入收集状态。
 *
 * - `must_handle=false` 的条目不并入：服务端按同一口径过滤，混入会让集合与摘要不符。
 * - 服务端分页是稳定的非重复序列（游标前进即不回头）。**内联投影则可能横跨多页**：
 *   某个编号先出现在内联、再首次出现在第 N 页，是合法补齐，不算跨页重复。
 *   因此另记"已出现在分页里的编号"（`setPageIds`）：
 *   - 本页某编号已在**分页**里出现过 → 跨页重复；
 *   - 本页某编号只在**内联**里出现过（`setSeen` 有、`setPageIds` 无）→ 允许，作为补齐项并入。
 * - 后续页零进展即"无进展"，判失败，避免服务端反复返回同一页却给出新游标的死循环。
 *   **进展 = 新编号（nAdded）+ 首次补上的内联编号（nFromInline）**；只数 nAdded 会把
 *   "整页都是内联首次编号"误判成无进展。纯跨页重复的一页仍然是零进展。单页内重复同样失败。
 * - 缺 `issue_id` 直接判失败并保留已收内容；`kMaxPages` 只兜底异常游标，不是截断。
 * - `items` 为 `null` 的 JSON 数组元素、以及 `items` 本身不是数组，一律判失败：
 *   JSON 里 `null` 是合法值，页面模型不一定受类型约束，不能靠解引用崩掉面板。
 * - **跨页重复混新增**：本页既有分页里已读的编号、又有新编号，判失败——
 *   说明游标不稳定；不能靠静默去重掩盖（去重不能代替源校验）。
 */
export function collectMustHandlePage(state: MustHandleCollectState, jsPage: IssuesPage,
                                      strCursor: string | null): MustHandleCollectResult {
  if (state.bDone) return { ok: false, state, reason: "分页已结束，仍有未校验的页" };
  if (strCursor !== null) {
    if (state.setCursors.has(strCursor)) {
      return { ok: false, state, reason: "分页游标重复，服务端可能返回了同一页" };
    }
    state.setCursors.add(strCursor);
    if (state.setCursors.size > kMaxPages) {
      return { ok: false, state, reason: `分页超过 ${kMaxPages} 页仍未结束` };
    }
  }
  if (jsPage === null || jsPage === undefined || !Array.isArray(jsPage.items)) {
    return { ok: false, state, reason: "分页响应缺少问题列表，无法核对集合" };
  }
  const setThisPage = new Set<string>();
  let nAdded = 0;
  /** 与**分页**里已见过的编号重复（跨页重复）。 */
  let nRepeated = 0;
  /** 只在内联里见过、分页首次给出的编号：合法补齐。 */
  let nFromInline = 0;
  for (const jsIssue of jsPage.items) {
    if (jsIssue === null || jsIssue === undefined) {
      return { ok: false, state, reason: "分页返回了空条目（null），无法核对集合" };
    }
    if (jsIssue.must_handle === false) continue;
    const strId = jsIssue.issue_id;
    if (typeof strId !== "string" || strId === "") {
      return { ok: false, state, reason: "分页返回了缺少问题编号的条目" };
    }
    if (setThisPage.has(strId)) {
      return { ok: false, state, reason: `分页内问题编号重复：${strId}` };
    }
    setThisPage.add(strId);
    if (state.setPageIds.has(strId)) {
      // 分页已经给过这个编号：跨页重复（稳定分页不应回头）。
      nRepeated += 1;
      continue;
    }
    state.setPageIds.add(strId);
    if (state.setSeen.has(strId)) {
      // 只在内联里出现过：内联投影横跨多页，首次在任一页出现都合法。
      nFromInline += 1;
      continue;
    }
    state.setSeen.add(strId);
    state.items.push(jsIssue);
    nAdded += 1;
  }
  // 首页允许与内联全量重叠；其后任一页零进展即视为无进展，不能继续翻。
  // 进展 = 本页带来新编号（nAdded）+ 本页首次补上的内联编号（nFromInline）。
  // 只数 nAdded 会把"整页都是内联首次编号"误判成无进展（内联投影横跨多页是合法的）。
  if (nAdded + nFromInline === 0 && strCursor !== null) {
    return { ok: false, state, reason: "分页没有新进展，服务端可能重复返回已读内容" };
  }
  // 后续页里"分页已读编号 + 新增"混排：游标不稳定，不能靠静默去重掩盖。
  if (nRepeated > 0 && (nAdded > 0 || nFromInline > 0) && strCursor !== null) {
    return { ok: false, state,
             reason: `分页第 ${state.setCursors.size} 页重复返回了 ${nRepeated} 条此前分页已给出的编号，同时还有新增内容，游标可能不稳定` };
  }
  const strNext = jsPage.next_cursor;
  if (strNext === null || strNext === undefined || strNext === "") {
    state.bDone = true;
    return { ok: true, state };
  }
  if (typeof strNext !== "string" || state.setCursors.has(strNext)) {
    return { ok: false, state, reason: "下一页游标非法或与已读游标重复" };
  }
  return { ok: true, state };
}

/**
 * 判定收集结果是否覆盖流转声明的必须处理集合。
 *
 * - 期望数取 `issue_summary.must_handle_count`；缺摘要时退回 `must_handle_ids` 长度，
 *   两者都必须是安全非负整数，非整数/负数不按 0 处理。
 * - 分页未结束、数量不等、ID 列表含重复或非字符串、ID 未收集到，都判失败。
 */
export function finishMustHandleCollect(
  state: MustHandleCollectState,
  jsFlow: QualityFlowIdentity & { must_handle_ids?: unknown },
): { ok: boolean; items: MustHandleCollectState["items"]; nExpected: number; reason?: string } {
  if (!state.bDone) {
    return { ok: false, items: state.items, nExpected: -1, reason: "分页未结束，问题集合不完整" };
  }
  // 声明口径与 ACCEPT 共用 mustHandleDecl：畸形 ids 不被当成 legacy，摘要与列表不一致直接失败。
  const jsDecl = mustHandleDecl(jsFlow);
  if (!jsDecl.ok) {
    return { ok: false, items: state.items, nExpected: jsDecl.nExpected,
             reason: jsDecl.reason ?? "无法核对必须处理集合" };
  }
  const nExpected = jsDecl.nExpected;
  if (state.items.length !== nExpected) {
    return { ok: false, items: state.items, nExpected,
             reason: `必须处理问题应为 ${nExpected} 条，实际取到 ${state.items.length} 条` };
  }
  for (const strId of jsDecl.ids ?? []) {
    if (!state.setSeen.has(strId)) {
      return { ok: false, items: state.items, nExpected,
               reason: `缺少必须处理的问题编号 ${strId}` };
    }
  }
  return { ok: true, items: state.items, nExpected };
}

/**
 * 流转内联"必须处理问题"的**原始**选择：先验形，再决定怎么并。
 *
 * - 判"字段是否声明"看类型与存在性，不看真值：`must_handle_issues: null`、字符串、对象
 *   都是**声明了但形状畸形**，不是"没有内联"。按真值退回 `flow.issues` 会把畸形投影
 *   换成另一份集合，等于把源异常洗成"看起来正常"。
 * - 只有两份都缺（`undefined`：字段不存在，或值恰为 undefined）才回落
 *   `flow.issues`；`flow.issues` 不是数组时按空集合处理（旧流转没有该字段）。
 * - `malformed` 时调用方**不得**回退到 `flow.issues`：那一层可能恰好合法，会掩盖源异常。
 * - `rows` 与 `rawLength` 都是**原始**条目，不做过滤/去重：`null`、原始值、缺编号、重复
 *   编号必须留给后续逐项校验判失败，不能被"只留对象"这类过滤抹平。
 */
export type MustHandleInlineSelection = {
  /** 实际参与逐项表单的原始条目（未过滤、未去重）。 */
  rows: unknown[];
  /** 原始条目数；与 `rows.length` 相同，便于调用方比对。 */
  rawLength: number;
  /** 是否来自 `flow.issues`（内联两份都缺，属旧投影）。 */
  fromFlowIssues: boolean;
  /** 内联挑选失败（`must_handle_issues` 或回落目标 `flow.issues` 显式声明为 null/非数组）。 */
  malformed: boolean;
  /** 畸形说明；未畸形时为 null。 */
  reason: string | null;
};

/** `undefined` 是"缺省"；JSON 里的 `null` 是"声明了但畸形"。 */
function isAbsent(vValue: unknown): boolean {
  return vValue === undefined;
}

export function selectInlineMustHandle(
  jsFlow: { must_handle_issues?: unknown; issues?: unknown },
): MustHandleInlineSelection {
  const vInline = jsFlow.must_handle_issues;
  if (!isAbsent(vInline)) {
    if (Array.isArray(vInline)) {
      return { rows: vInline, rawLength: vInline.length, fromFlowIssues: false,
               malformed: false, reason: null };
    }
    return { rows: [], rawLength: 0, fromFlowIssues: false, malformed: true,
             reason: vInline === null
               ? "流转的 must_handle_issues 为 null（畸形），待处理问题清单缺失，无法核对集合"
               : `流转的 must_handle_issues 不是数组（${typeof vInline}），待处理问题清单无法核对` };
  }
  const vFlowIssues = jsFlow.issues;
  if (isAbsent(vFlowIssues)) {
    // 两份都缺（字段不存在）才是缺省：允许"只靠分页补齐"的输入。
    return { rows: [], rawLength: 0, fromFlowIssues: true, malformed: false, reason: null };
  }
  if (!Array.isArray(vFlowIssues)) {
    // 显式声明的 null/非数组不是"空集合"：M=0 时按空集合会假过 ACCEPT，必须判畸形。
    return { rows: [], rawLength: 0, fromFlowIssues: false, malformed: true,
             reason: vFlowIssues === null
               ? "流转的 issues 为 null（畸形），无法核对必须处理集合"
               : `流转的 issues 不是数组（${typeof vFlowIssues}），无法核对必须处理集合` };
  }
  return { rows: vFlowIssues, rawLength: vFlowIssues.length, fromFlowIssues: true,
           malformed: false, reason: null };
}

/**
 * 校验**原始**内联条目并返回首个问题的说明；干净时返回 null。
 *
 * - 与 `fnBadSourceRow` 同口径：`null`/`undefined`、原始值、缺编号、空串、非字符串、
 *   重复编号都判失败。必须在任何过滤/去重**之前**跑，否则"原数恰好"或
 *   `[合法行, null]` 这类输入会被洗成"恰好 N 条"。
 * - 与去重基准共用一个 `setSeen`：先跑它，再把 `rows` 交给收集器。
 */
export function validateInlineMustRows(
  vRows: ReadonlyArray<unknown>, setSeen: Set<string> = new Set<string>(),
): string | null {
  for (const vRow of vRows) {
    if (vRow === null || vRow === undefined || typeof vRow !== "object") {
      return `空条目（${vRow === null ? "null" : typeof vRow}）`;
    }
    const strId = (vRow as { issue_id?: unknown }).issue_id;
    if (typeof strId !== "string" || strId === "") return "缺少问题编号";
    if (setSeen.has(strId)) return `重复编号 ${strId}`;
    setSeen.add(strId);
  }
  return null;
}

/**
 * 用"当前表单里已有的必须处理集合"核对是否齐备（严格模式）。
 *
 * - 先校验**原输入**再谈去重：非对象条目、缺 `issue_id`、空串、非字符串、重复 `issue_id`
 *   一律直接拒绝。不能用 `createMustHandleCollect` 先去重——它静默丢弃坏条目，
 *   剩余条数可能恰好等于期望数，于是把"源集合异常"洗成"校验通过"。
 * - 条目里的 `null`/`undefined`/原始值只能落在"非法问题编号"分支：取字段前先判是对象，
 *   源集合异常必须是可解释的失败，而不是解引用崩溃。
 * - 只判 ID 集合与期望集合（`issue_summary.must_handle_count` 与全量 `must_handle_ids`），
 *   不判分页是否读到末页：`bDone` 置真只是复用条数/缺失校验，**不表示分页已读完**；
 *   集合少于期望时文案说明"尚未取全"，不声称已校验通过。
 * - 没有新结构声明（`must_handle_count` 与 `must_handle_ids` 都缺）时返回
 *   `applicable: false`：这是旧 schema 流转，无集合可核对，由调用方按原有逐项逻辑处理。
 *   这种情况**不得**伪称"已核对完整"。`must_handle_ids` 存但是 `null`/非数组、或与摘要长度
 *   不一致时**不是** legacy，而是 `applicable: true` + `ok: false`，ACCEPT fail closed。
 */
export function collectCompleteness(
  vIssues: ReadonlyArray<unknown>,
  jsFlow: QualityFlowIdentity & { must_handle_ids?: unknown },
): { ok: boolean; applicable: boolean; nExpected: number; nActual: number; reason?: string } {
  // legacy 只看"两份声明是否都缺"。`must_handle_ids: null`（合法 JSON）或非数组并非旧格式，
  // 按旧格式放行会把畸形声明洗成"没有集合可核对"。
  const jsDecl = mustHandleDecl(jsFlow);
  if (jsDecl.legacy) {
    return { ok: false, applicable: false, nExpected: -1, nActual: vIssues.length,
             reason: jsDecl.reason };
  }
  if (!jsDecl.ok) {
    return { ok: false, applicable: true, nExpected: jsDecl.nExpected, nActual: vIssues.length,
             reason: jsDecl.reason };
  }
  const setSeen = new Set<string>();
  for (const vIssue of vIssues) {
    // 先挡 null/undefined/原始值：数组元素可以是任意 JSON 值，取字段前不能假设是对象。
    const strId = vIssue === null || vIssue === undefined || typeof vIssue !== "object"
      ? undefined
      : (vIssue as { issue_id?: unknown }).issue_id;
    if (typeof strId !== "string" || strId === "") {
      return { ok: false, applicable: true, nExpected: -1, nActual: vIssues.length,
               reason: `必须处理集合含非法问题编号：${textValue(strId)}` };
    }
    if (setSeen.has(strId)) {
      return { ok: false, applicable: true, nExpected: -1, nActual: vIssues.length,
               reason: `必须处理集合存在重复问题编号：${strId}` };
    }
    setSeen.add(strId);
  }
  // 原输入已确认干净，此时才允许按同一口径去重并比对条数。
  const jsState = createMustHandleCollect(vIssues as MustHandleCollectState["items"]);
  const nActual = jsState.items.length;
  const res = finishMustHandleCollect({ ...jsState, bDone: true }, jsFlow);
  if (res.ok) return { ok: true, applicable: true, nExpected: res.nExpected, nActual };
  if (res.nExpected > nActual) {
    return { ok: false, applicable: true, nExpected: res.nExpected, nActual,
             reason: `必须处理问题应为 ${res.nExpected} 条，当前只显示 ${nActual} 条且未取全` };
  }
  return { ok: false, applicable: true, nExpected: res.nExpected, nActual, reason: res.reason };
}

/**
 * 过滤流转动作按钮。
 *
 * - 服务端标记 `quality_issue_set_not_retryable` 时只隐藏 retry 与 restore，
 *   其它动作的可见性不变；前端不因此获得任何新动作。
 */
export function filterFlowActions(vActions: unknown, bNotRetryable: boolean): string[] {
  const vList = Array.isArray(vActions) ? vActions.map(String) : [];
  if (!bNotRetryable) return vList;
  return vList.filter((strAction) => strAction !== "retry" && strAction !== "restore");
}

/**
 * 流转是否被服务端标为"问题集合过大、不可重试"。
 *
 * - `quality_issue_set_not_retryable` 标记与同名 `error_code` 任一路径都算。
 * - 只影响 retry/restore 的可见性，不改变其它动作与权限判定。
 */
export function isFlowNotRetryable(jsFlow: {
  quality_issue_set_not_retryable?: unknown; error_code?: unknown;
}): boolean {
  return jsFlow.quality_issue_set_not_retryable === true
    || jsFlow.error_code === "quality_issue_set_not_retryable";
}
