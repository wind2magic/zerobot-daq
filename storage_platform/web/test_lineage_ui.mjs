// 血缘 Web UI 纯逻辑与客户端契约测试（无浏览器、无后端、无网络）。
//
// 覆盖（docs/data-lineage-design.md §7.1、§11、§13.3、§15.2、§17.6）：
//   - 报告分页按 node_id/relation_id 合并，计数取服务端 counts，陈旧页不并入；
//   - capability 门控（loading/ready/disabled/unavailable）与关闭时的历史入口/取消；
//   - “声明交付 / 已确认使用 / 其余未知”语义：未知绝不渲染成 0 或成功；
//   - 节点/缺口/截断/依据的渲染规则（文字标记）；
//   - JSON/CSV 导出 URL 与文件名（32hex + 十进制水位）；
//   - §11.2 错误映射（按 code 分支、details 摊平）；
//   - 用 mock fetch 断言真实客户端的方法、路径、查询参数、X-Project-ID、CSRF、
//     稳定幂等键与 401 回调；
//   - 请求代际丢弃旧响应；CAS 处理体校验；导入任务轮询与动作门控。
//
// 运行：node web/test_lineage_ui.mjs

import { strict as assert } from "node:assert";
import { execFileSync } from "node:child_process";
import { mkdtempSync, readdirSync, readFileSync, statSync, writeFileSync } from "node:fs";
import { tmpdir } from "node:os";
import { join } from "node:path";
import { fileURLToPath, pathToFileURL } from "node:url";

const kRoot = fileURLToPath(new URL(".", import.meta.url));
const kDir = mkdtempSync(join(tmpdir(), "sp-lineage-ui-"));

// 只编译纯逻辑入口：model.ts 会带上 api/lineage.ts 及其类型依赖（models/*）。
execFileSync(
  process.execPath,
  [
    join(kRoot, "node_modules/typescript/bin/tsc"),
    join(kRoot, "src/pages/lineage/model.ts"),
    "--outDir",
    kDir,
    "--module",
    "esnext",
    "--target",
    "es2022",
    "--moduleResolution",
    "bundler",
    "--skipLibCheck",
    "--strict",
  ],
  { cwd: kRoot, stdio: "inherit" },
);

// Node ESM 要求相对说明符带扩展名；tsc 产物不带，统一补 `.js`。
function rewriteEsmExtensions(strDir) {
  for (const strEntry of readdirSync(strDir)) {
    const strPath = join(strDir, strEntry);
    if (statSync(strPath).isDirectory()) {
      rewriteEsmExtensions(strPath);
      continue;
    }
    if (!strEntry.endsWith(".js")) continue;
    const strSrc = readFileSync(strPath, "utf8");
    const strOut = strSrc.replace(
      /(from\s+|import\()(['"])(\.\.?\/[^'"]+?)(['"])/g,
      (m, p1, q1, spec, q2) => (spec.endsWith(".js") ? m : `${p1}${q1}${spec}.js${q2}`),
    );
    if (strOut !== strSrc) writeFileSync(strPath, strOut);
  }
}
rewriteEsmExtensions(kDir);

function findModule(strDir, strName) {
  for (const strEntry of readdirSync(strDir)) {
    const strPath = join(strDir, strEntry);
    if (statSync(strPath).isDirectory()) {
      const strFound = findModule(strPath, strName);
      if (strFound !== null) return strFound;
    } else if (strEntry === strName) {
      return strPath;
    }
  }
  return null;
}

const strApiPath = findModule(kDir, "lineage.js");
const strModelPath = findModule(kDir, "model.js");
assert.ok(strApiPath !== null, "未找到编译产物 api/lineage.js");
assert.ok(strModelPath !== null, "未找到编译产物 pages/lineage/model.js");
const api = await import(pathToFileURL(strApiPath).href);
const model = await import(pathToFileURL(strModelPath).href);

let nFailed = 0;
const check = (bCond, strWhat) => {
  if (bCond) console.log(`  ok  ${strWhat}`);
  else {
    nFailed += 1;
    console.error(`FAIL ${strWhat}`);
  }
};
const section = (strTitle) => console.log(`\n${strTitle}`);

const ID = (strChar) => strChar.repeat(32);
const SHA = (strChar) => strChar.repeat(64);

// ---------------------------------------------------------------------------
// 测试夹具
// ---------------------------------------------------------------------------

const kBareCoverage = {
  scope: "REGISTERED_EVIDENCE",
  native_backfill_state: "PARTIAL",
  usage: "partial",
  known_training_members: 100,
  confirmed_training_members: 80,
  unconfirmed_training_members: 20,
  reasons: ["USAGE_PARTIAL"],
};

const mkNode = (strId, strKind = "episode", strState = "KNOWN") => ({
  node_id: strId,
  ref: { kind: strKind, id: `biz-${strId.slice(0, 4)}` },
  state: strState,
});

const mkEdge = (strId, strFrom, strTo, strType = "consumed_by_run") => ({
  relation_id: strId,
  type: strType,
  from_node_id: strFrom,
  to_node_id: strTo,
  evidence_ids: [ID("e")],
  fact_sha256: SHA("f"),
  scope: "RUN",
  input_roles: ["OBSERVATION"],
  valid_from_seq: 1,
  valid_to_seq: null,
});

const mkImpact = (strId, strClassification = "DECLARED_SOURCE", strTraining = "DECLARED") => ({
  entity: { kind: "run", id: `run-${strId.slice(0, 4)}` },
  classification: strClassification,
  training_basis: strTraining,
  runtime_basis: "NOT_APPLICABLE",
  is_inherited: false,
  input_roles: ["OBSERVATION"],
  path: [ID("c")],
  evidence_ids: [ID("d")],
  gap_codes: ["USAGE_PARTIAL"],
});

const mkPage = (jsOverrides = {}) => ({
  query_id: ID("a"),
  project_id: ID("1"),
  direction: "TRACE",
  root: { kind: "release", id: "release-1" },
  purposes: ["source", "snapshot", "train"],
  as_of_registration_seq: 10,
  observed_at: "2026-11-10T00:00:00Z",
  nodes: [],
  edges: [],
  gaps: [],
  impacts: [],
  coverage: { ...kBareCoverage },
  counts: { nodes: 0, edges: 0, gaps: 0, impacts: 0 },
  truncated: false,
  truncation_reasons: [],
  revision: 1,
  report_sha256: SHA("b"),
  next_cursor: null,
  has_next_page: false,
  availability_overlay: { checked_at: "2026-11-10T00:00:00Z", items: [] },
  ...jsOverrides,
});

const mkImportTask = (jsOverrides = {}) => ({
  import_id: ID("4"),
  project_id: ID("1"),
  revision: 1,
  state: "QUEUED",
  source_ref: { package_id: ID("2"), version: 1, manifest_digest: SHA("3") },
  transfer_id: "transfer-basic-001",
  processed: 0,
  total: 5,
  initial_counts: {
    accepted: 0,
    already_received: 0,
    pending_reference: 0,
    invalid: 0,
    conflict: 0,
    unsupported: 0,
    canceled: 0,
  },
  current_counts: {
    accepted: 0,
    already_received: 0,
    pending_reference: 0,
    invalid: 0,
    conflict: 0,
    unsupported: 0,
    canceled: 0,
  },
  attempt: 0,
  max_attempts: 3,
  cancel_requested: false,
  last_error_code: null,
  created_at: "2026-11-10T00:00:00Z",
  started_at: null,
  completed_at: null,
  ...jsOverrides,
});

const mkImportItem = (nOrdinal, strInitial, strStatus, strReason = null) => ({
  import_id: ID("4"),
  index_ordinal: nOrdinal,
  record_type: "run",
  record_id: `run-${nOrdinal}`,
  initial_status: strInitial,
  status: strStatus,
  reason_code: strReason,
  record_sha256: SHA("a"),
  evidence_id: ID("e"),
  registration_seq: 3,
  revision: 1,
});

const mkCapability = (jsOverrides = {}) => ({
  enabled: true,
  command_version: 11,
  automatic_registration: true,
  external_import: true,
  supported_kinds: ["episode", "package", "annotation"],
  limits: {
    max_depth_default: 16,
    max_depth: 32,
    max_nodes_default: 1000,
    max_nodes: 5000,
    max_edges_default: 5000,
    max_edges: 20000,
    max_scan_edges: 100000,
    query_timeout_ms: 2000,
    max_report_bytes: 16777216,
    max_index_bytes: 8388608,
    max_records_per_import: 10000,
  },
  registration_seq: 10,
  index_watermark: 10,
  backfill_state: "PARTIAL",
  ...jsOverrides,
});

// ---------------------------------------------------------------------------
// 1. 分页合并
// ---------------------------------------------------------------------------

section("分页合并：按 node_id / relation_id 去重，计数取服务端 counts");
{
  const n1 = mkNode(ID("1"));
  const n2 = mkNode(ID("2"), "snapshot");
  const e1 = mkEdge(ID("3"), ID("1"), ID("2"));
  const e2 = mkEdge(ID("4"), ID("2"), ID("1"), "produced_checkpoint");
  const g1 = { node_id: ID("1"), evidence_id: null, code: "USAGE_UNKNOWN", message: "实际使用名单尚未回传" };
  const i1 = mkImpact(ID("5"));
  const i2 = mkImpact(ID("6"), "CONFIRMED_TRAIN_USE", "CONFIRMED");
  const page1 = mkPage({
    nodes: [n1],
    edges: [e1],
    gaps: [g1],
    impacts: [i1],
    counts: { nodes: 2, edges: 2, gaps: 1, impacts: 2 },
    next_cursor: "cursor-1",
    has_next_page: true,
  });
  // 第二页重复端点/关系/缺口/影响（影响换了 path，但去重键不含 path）。
  const page2 = mkPage({
    nodes: [n1, n2],
    edges: [e1, e2],
    gaps: [g1],
    impacts: [{ ...i1, path: [ID("9")] }, i2],
    next_cursor: null,
    has_next_page: false,
  });
  // 陈旧页：另一次查询（query_id/report_sha256 不同），不得并入。
  const stale = mkPage({
    query_id: ID("c"),
    report_sha256: SHA("d"),
    nodes: [mkNode(ID("7"))],
    next_cursor: "stale-cursor",
    has_next_page: true,
  });
  const merged = model.mergeQueryPages([page1, page2, stale]);
  check(merged.nodes.length === 2, "节点按 node_id 合并（重复端点不重复计数）");
  check(merged.edges.length === 2, "关系按 relation_id 合并");
  check(merged.gaps.length === 1, "缺口按 code+node+evidence 去重");
  check(merged.impacts.length === 2, "影响按 (端点,分类,依据,继承,角色) 去重，path 不参与键");
  check(merged.counts.nodes === 2 && merged.counts.edges === 2, "计数取服务端 counts，不从已载入条数推算");
  check(merged.loadedPages === 2 && merged.ignoredPages === 1, "陈旧页被丢弃并计数");
  check(!merged.nodes.some((node) => node.node_id === ID("7")), "陈旧页的节点没有混入");
  check(merged.nextCursor === null && merged.hasNextPage === false, "游标/后续页取最后一张有效页（不是陈旧页）");
  check(merged.availabilityCheckedAt === "2026-11-10T00:00:00Z", "可读性覆层的核查时间来自报告首页");
  const loaded = model.loadedCounts(merged);
  check(loaded.note === undefined && loaded.text.includes("已载入 2 页"), "已载入页数单独陈述");
  check(loaded.text.includes("/2") || loaded.text.includes("/ 2"), "文本同时给出已载入与报告计数分母");
  let bThrew = false;
  try {
    model.mergeQueryPages([]);
  } catch {
    bThrew = true;
  }
  check(bThrew, "空页数组直接报错，不伪造空报告");
}

// ---------------------------------------------------------------------------
// 2. capability 门控
// ---------------------------------------------------------------------------

section("capability：先读能力；关闭保留历史入口；未知不冒充关闭");
{
  const loading = model.capabilityStatus(null, null);
  check(loading.state === "loading" && !loading.canQuery && !loading.canImport, "读取中：不提供新查询/导入");
  check(loading.historyAvailable === false && loading.canCancel === false, "读取中：不宣称历史可用或可取消");

  const disabled = model.capabilityStatus(mkCapability({ enabled: false }), null);
  check(disabled.state === "disabled" && disabled.reason !== null, "enabled=false → disabled 且有原因");
  check(!disabled.canQuery && !disabled.canImport, "关闭时禁止新查询/新导入");
  check(disabled.historyAvailable === true, "关闭时历史任务/证据/报告仍可读");
  check(disabled.canCancel === true, "关闭时仍允许取消历史任务（§11.1）");
  check(disabled.queryWatermarkLimit === null, "关闭时不提供查询水位入口");
  check(disabled.supportedKinds.length === 3, "关闭时仍展示服务端支持的类型（只读信息）");

  const noImport = model.capabilityStatus(mkCapability({ external_import: false }), null);
  check(noImport.state === "ready" && noImport.canQuery === true, "启用但未开外部导入：仍可查询");
  check(noImport.canImport === false && typeof noImport.importReason === "string", "未开外部导入：禁止创建任务并给出原因");

  const lagging = model.capabilityStatus(
    mkCapability({ registration_seq: 12, index_watermark: 9 }),
    null,
  );
  check(lagging.indexLagging === true, "登记水位高于索引水位 → indexLagging");
  check(lagging.queryWatermarkLimit === 9, "查询水位提示取索引水位（503 预警）");
  check(lagging.commandVersion === 11, "命令版本随能力展示");

  const unavailable = model.capabilityStatus(null, new Error("boom"));
  check(unavailable.state === "unavailable" && unavailable.reason.includes("boom"), "能力读取失败 → unavailable（与关闭区分）");
  check(!unavailable.canQuery && !unavailable.canCancel, "能力未知时不做任何新操作");
}

// ---------------------------------------------------------------------------
// 3. 声明交付 / 已确认使用 / 其余未知
// ---------------------------------------------------------------------------

section("使用口径：未知不得渲染成 0 或成功");
{
  const unknownUse = model.usageSummary({
    ...kBareCoverage,
    usage: "unknown",
    known_training_members: 100,
    confirmed_training_members: null,
    unconfirmed_training_members: null,
  });
  check(unknownUse.summary.includes("声明交付 100 条"), "SOURCE_100：显示声明交付 100 条");
  check(unknownUse.summary.includes("未知"), "SOURCE_100：确认口径显示未知");
  check(!unknownUse.summary.includes("已确认使用 0 条"), "没有消费记录时绝不显示 0 条已使用");
  check(unknownUse.confirmedUnknown === true, "confirmed=null 标记为未知口径");

  const partialUse = model.usageSummary(kBareCoverage);
  check(partialUse.summary.includes("已确认使用 80 条"), "USAGE_80：显示已确认使用 80 条");
  check(partialUse.summary.includes("其余 20 条未知"), "USAGE_80：其余 20 条未知");

  const completeUse = model.usageSummary({
    ...kBareCoverage,
    usage: "complete",
    known_training_members: 100,
    confirmed_training_members: 100,
    unconfirmed_training_members: 0,
  });
  check(completeUse.remainingText.includes("其余 0 条（全部已确认）"), "完整口径下才允许其余 0 条");
  check(completeUse.confirmedUnknown === false, "完整口径 confirmed 不是未知");

  const derived = model.usageSummary({
    ...kBareCoverage,
    usage: "partial",
    known_training_members: 100,
    confirmed_training_members: 80,
    unconfirmed_training_members: null,
  });
  check(derived.remainingText.includes("按报告计数推算"), "服务端未单列时明确标注为推算");

  const notApplicable = model.usageSummary({
    ...kBareCoverage,
    usage: "not_applicable",
    known_training_members: 0,
    confirmed_training_members: 0,
    unconfirmed_training_members: 0,
  });
  check(notApplicable.summary.includes("不适用"), "not_applicable 显示不适用");
  check(!notApplicable.summary.includes("已确认使用 0 条"), "not_applicable 不借用 0 条已使用");

  const coverageText = model.coverageNotice(kBareCoverage);
  check(coverageText.includes("平台已登记证据"), "覆盖说明限定平台已登记范围");
  check(coverageText.includes("部分"), "覆盖说明保留 usage=partial");
}

// ---------------------------------------------------------------------------
// 4. 状态标记与未知渲染
// ---------------------------------------------------------------------------

section("渲染规则：KNOWN / PENDING_REFERENCE / CONFLICT 与未知都有文字");
{
  const known = model.nodeStateMarker("KNOWN");
  const pending = model.nodeStateMarker("PENDING_REFERENCE");
  const conflict = model.nodeStateMarker("CONFLICT");
  const weird = model.nodeStateMarker("SOMETHING_NEW");
  check(known.text.length > 0 && pending.text.length > 0 && conflict.text.length > 0, "三种节点状态都有可见文字");
  check(new Set([known.text, pending.text, conflict.text]).size === 3, "三种状态的文字互不相同（不只靠颜色）");
  check(pending.text.includes("待补") && conflict.text.includes("冲突"), "待补证与冲突语义明确");
  check(weird.key === "unknown" && weird.text.includes("未识别状态"), "未知状态不静默映射成 KNOWN");

  check(model.gapMarker({ code: "USAGE_UNKNOWN" }).key === "pending", "USAGE_UNKNOWN 缺口标为待补证");
  check(model.gapMarker({ code: "IMMUTABLE_CONFLICT" }).key === "conflict", "冲突缺口标为冲突");
  check(model.gapMarker({ code: "OTHER_THING" }).key === "unknown", "未知缺口代码标为未知");
  check(model.gapMarker({ code: "USAGE_UNKNOWN" }).text.includes("未计入关系"), "缺口文字说明不进入关系");

  check(model.trainingBasisLabel("UNKNOWN") === "未知", "training_basis=UNKNOWN 显示未知（不是“无”）");
  check(model.trainingBasisLabel("CONFIRMED") === "已确认", "CONFIRMED 显示已确认");
  check(model.classificationLabel("CONFIRMED_TRAIN_USE").includes("已确认训练使用"), "训练使用分类有中文标签");
  check(model.classificationLabel("NEW_CLASS").includes("未识别分类"), "未知分类保留原值并标注未识别");
  check(model.relationTypeLabel("loaded_by_service").includes("服务加载"), "关系类型有中文标签");
  check(model.inputRoleLabel("ADMISSION") === "准入", "ADMISSION 与使用角色分开");

  const declaredOnly = model.usageEvidence(mkImpact(ID("5"), "DECLARED_SOURCE", "DECLARED"));
  const confirmed = model.usageEvidence(mkImpact(ID("6"), "CONFIRMED_TRAIN_USE", "CONFIRMED"));
  const neither = model.usageEvidence(mkImpact(ID("7"), "SOURCE", "UNKNOWN"));
  check(declaredOnly.text.includes("仅声明交付"), "仅有声明 → 标记“仅声明交付”");
  check(confirmed.key === "confirmed" && confirmed.text.includes("已确认"), "有使用记录 → 已确认");
  check(neither.text.includes("未知"), "没有使用记录 → 未知（不代表未使用）");

  const truncated = model.truncationNotice({
    truncated: true,
    truncation_reasons: ["DEPTH_LIMIT", "NODE_LIMIT"],
  });
  check(truncated.text.includes("已截断") && truncated.text.includes("DEPTH_LIMIT"), "截断显示原因");
  check(truncated.text.includes("不能视为"), "截断明确不能视为“没有影响”");
  const full = model.truncationNotice({ truncated: false, truncation_reasons: [] });
  check(!full.text.includes("已截断") && full.text.includes("平台已登记证据"), "未截断仍限定覆盖范围");

  check(model.formatTimestamp(null) === "未知", "缺失时间显示未知");
  check(model.formatTimestamp("not-a-time") === "not-a-time", "无法解析的时间保留原文（不显示 Invalid Date）");
  check(model.unknownText(0) === "0" && model.unknownText(null) === "未知", "0 保持 0，null 显示未知");
  check(model.integrityLabel("unavailable").text.includes("不是通过"), "校验不可用不显示为通过");
  check(model.availabilityLabel("deleted").text.includes("历史摘要仍保留"), "文件删除不改写历史摘要关系");
  check(model.entityRefLabel({ kind: "package", id: ID("2"), version: 6 }).includes("v6"), "实体标签带固定版本");
}

// ---------------------------------------------------------------------------
// 5. 导出 URL
// ---------------------------------------------------------------------------

section("导出：JSON/CSV URL 与文件名（固定水位）");
{
  const strId = ID("a");
  check(api.queryExportPath(strId, "json") === `/v1/lineage/queries/${strId}/export?format=json`, "JSON 导出路径");
  check(api.queryExportPath(strId, "csv") === `/v1/lineage/queries/${strId}/export?format=csv`, "CSV 导出路径");
  check(api.queryExportUrl("", strId, "json") === `/v1/lineage/queries/${strId}/export?format=json`, "空端点 → 同源相对 URL");
  check(
    api.queryExportUrl("https://api.test/", strId, "csv") === `https://api.test/v1/lineage/queries/${strId}/export?format=csv`,
    "端点尾斜杠不产生双斜杠",
  );
  check(api.queryExportFilename(strId, 10, "json") === `lineage-${strId}-10.json`, "文件名：lineage-{32hex}-{水位}.json");
  check(api.queryExportFilename(strId, 0, "csv") === `lineage-${strId}-0.csv`, "水位 0（空图）也是合法文件名");
  const links = model.queryExportLinks("https://api.test", strId, 10);
  check(links.json.url === api.queryExportUrl("https://api.test", strId, "json"), "页面链接与客户端 URL 构造一致（JSON）");
  check(links.csv.filename === api.queryExportFilename(strId, 10, "csv"), "页面链接与客户端文件名一致（CSV）");

  let bBadId = false;
  try {
    api.queryExportUrl("", "..", "json");
  } catch {
    bBadId = true;
  }
  check(bBadId, "非 32hex query_id 直接抛错（不拼进 URL）");
  let bBadFormat = false;
  try {
    api.queryExportPath(strId, "xlsx");
  } catch {
    bBadFormat = true;
  }
  check(bBadFormat, "非法导出格式抛错");
  let bBadSeq = false;
  try {
    api.queryExportFilename(strId, -1, "json");
  } catch {
    bBadSeq = true;
  }
  check(bBadSeq, "负水位文件名抛错");
}

// ---------------------------------------------------------------------------
// 6. 错误映射
// ---------------------------------------------------------------------------

section("错误映射：按 code 分支，details 摊平，文案可操作");
{
  const revision = api.mapLineageError(
    409,
    {
      error: { code: "lineage_revision_conflict", message: "记录已更新，请重新读取" },
      details: { current_revision: 2 },
    },
  );
  check(revision.code === "lineage_revision_conflict" && revision.status === 409, "409 revision 冲突保留业务码");
  check(revision.details?.current_revision === 2, "details 内层字段可直读（current_revision）");
  check(api.isLineageRevisionConflict(revision) === true, "isLineageRevisionConflict 命中");
  const revisionInfo = api.describeLineageError(revision);
  check(revisionInfo.hint.includes("刷新 revision") || revisionInfo.hint.includes("保留"), "revision 冲突给出“保留输入 + 刷新 revision”的下一步");
  check(revisionInfo.retryable === false, "409 不是可自动重试的瞬时失败");

  const watermark = api.mapLineageError(
    400,
    {
      error: { code: "lineage_watermark_out_of_range", message: "请求水位超过当前已提交水位" },
      details: { requested_registration_seq: 11, current_registration_seq: 10 },
    },
  );
  check(api.isLineageWatermarkOutOfRange(watermark) === true, "400 水位越界按 code 命中");
  const watermarkInfo = api.describeLineageError(watermark);
  check(watermarkInfo.hint.includes("11") && watermarkInfo.hint.includes("10"), "水位提示带 requested/current");
  check(!watermarkInfo.hint.includes("重试读取"), "水位越界不提示盲目重试");

  const purged = api.mapLineageError(410, {
    error: { code: "lineage_query_purged", message: "报告已清理" },
  });
  check(api.isLineageQueryPurged(purged) === true, "410 报告清理可判定");
  check(api.describeLineageError(purged).hint.includes("另发新查询"), "已清理报告提示另发新查询（不悄悄重跑）");

  const disabled = api.mapLineageError(409, {
    error: { code: "lineage_disabled", message: "能力关闭" },
  });
  check(api.isLineageDisabled(disabled) === true, "409 lineage_disabled 可判定");
  check(api.describeLineageError(disabled).hint.includes("历史任务"), "关闭提示历史仍可读");

  const unknown = api.mapLineageError(418, { error: { code: "mystery", message: "???" } });
  check(api.describeLineageError(unknown).hint.includes("未识别"), "未知 code 不猜测原因");

  // 只按 code 分支：message 相同不会改变判定。
  const lookalike = api.mapLineageError(409, {
    error: { code: "lineage_invalid_state", message: "记录已更新，请重新读取" },
  });
  check(api.isLineageRevisionConflict(lookalike) === false, "相同 message 但不同 code 不误判为 revision 冲突");
  check(api.isLineageInvalidState(lookalike) === true, "lineage_invalid_state 单独判定");

  const nw = api.describeLineageError(new Error("断网"));
  check(nw.status === 0 && nw.retryable === true && nw.hint.length > 0, "非 SpApiError 归为网络失败并可重试");
  check(api.isLineageNotFound(api.mapLineageError(404, {})) === true, "404 判定为不可见/不存在");
}

// ---------------------------------------------------------------------------
// 7. 客户端请求路径（mock fetch）
// ---------------------------------------------------------------------------

section("客户端：方法/路径/头/幂等键/401 回调");
{
  const vCalls = [];
  let jsNext = { status: 200, body: mkCapability() };
  let nUnauthorized = 0;
  globalThis.fetch = async (strUrl, jsInit) => {
    vCalls.push({ url: String(strUrl), init: jsInit });
    const jsBody = jsNext.body;
    const nStatus = jsNext.status;
    return {
      ok: nStatus >= 200 && nStatus < 300,
      status: nStatus,
      json: async () => jsBody,
    };
  };

  const client = new api.LineageClient({
    endpoint: "https://api.test",
    project: ID("1"),
    user: "user-1",
    csrfToken: "csrf-token",
    onUnauthorized: () => {
      nUnauthorized += 1;
    },
  });

  const cap = await client.capability();
  check(cap.enabled === true && cap.command_version === 11, "capability 返回解析后的类型化对象");
  const callCap = vCalls.at(-1);
  check(callCap.url === "https://api.test/v1/lineage/capability", "GET capability 路径正确");
  check(callCap.init.method === "GET", "capability 使用 GET");
  check(callCap.init.headers["X-Project-ID"] === ID("1"), "每个请求固定本页项目");
  check(callCap.init.headers["X-User-ID"] === "user-1", "每个请求固定登录用户");
  check(callCap.init.headers["Idempotency-Key"] === undefined, "GET 不带幂等键");
  check(callCap.init.headers["X-CSRF-Token"] === undefined, "GET 不带 CSRF 头");
  check(callCap.init.credentials === "include", "Cookie 会话请求携带 credentials");

  // 可选全局标记：旧响应可省略，新响应原样解析；写请求缺省不发送该字段。
  jsNext = { status: 200, body: mkCapability({ atomic_outbox: true }) };
  const capWithMarker = await client.capability();
  check(capWithMarker.atomic_outbox === true, "capability 可选 atomic_outbox 原样解析");

  jsNext = {
    status: 200,
    body: { revision: 2, enabled: true, atomic_outbox: true },
  };
  const featureWithMarker = await client.setFeature(true, 1, "feature-atomic", true);
  check(featureWithMarker.atomic_outbox === true, "feature_record 可选 atomic_outbox 原样返回");
  const callFeature = vCalls.at(-1);
  check(
    callFeature.url === "https://api.test/v1/admin/features/lineage",
    "POST features/lineage 路径正确",
  );
  check(callFeature.init.method === "POST", "feature 写请求使用 POST");
  const jsFeatureBody = JSON.parse(callFeature.init.body);
  check(jsFeatureBody.atomic_outbox === true, "显式 atomic_outbox 进入请求体");
  check(
    jsFeatureBody.expected_revision === 1 && jsFeatureBody.enabled === true,
    "feature 写请求保留 CAS revision 与开关值",
  );
  check(
    callFeature.init.headers["Idempotency-Key"] === "feature-atomic",
    "feature 写请求使用调用方提供的幂等键",
  );

  jsNext = { status: 200, body: { revision: 3, enabled: false } };
  await client.setFeature(false, 2, "feature-default");
  const jsFeatureDefaultBody = JSON.parse(vCalls.at(-1).init.body);
  check(
    !("atomic_outbox" in jsFeatureDefaultBody),
    "未提供原子标记时不发送 atomic_outbox（兼容旧服务端）",
  );

  jsNext = { status: 202, body: mkImportTask() };
  const jsImportBody = {
    source_ref: { package_id: ID("2"), version: 1, manifest_digest: SHA("3") },
    index_path: "lineage-index.json",
    index_sha256: SHA("4"),
    transfer_manifest_path: "manifest.json",
    transfer_manifest_sha256: SHA("5"),
    transfer_id: "transfer-basic-001",
  };
  const created = await client.createImport(jsImportBody);
  check(created.state === "QUEUED", "202 的 import_task 被原样返回");
  const callCreate = vCalls.at(-1);
  check(callCreate.url === "https://api.test/v1/lineage/imports", "POST imports 路径正确");
  check(callCreate.init.method === "POST", "创建导入使用 POST");
  check(callCreate.init.headers["Content-Type"] === "application/json", "写请求带 JSON Content-Type");
  check(callCreate.init.headers["X-CSRF-Token"] === "csrf-token", "非安全方法带 CSRF");
  const strKey1 = callCreate.init.headers["Idempotency-Key"];
  check(typeof strKey1 === "string" && strKey1.startsWith("web-lineage-"), "写请求带稳定幂等键");
  await client.createImport(jsImportBody);
  const strKey2 = vCalls.at(-1).init.headers["Idempotency-Key"];
  check(strKey1 === strKey2, "同一意图重试复用同一个幂等键");
  await client.createImport({ ...jsImportBody, index_path: "other-index.json" });
  const strKey3 = vCalls.at(-1).init.headers["Idempotency-Key"];
  check(strKey1 !== strKey3, "输入变化落到新幂等键");

  jsNext = { status: 200, body: mkPage() };
  await client.trace(
    { root: { kind: "episode", id: "robot/batch/attempt-1" } },
    { idempotencyKey: "web-lineage-trace-explicit" },
  );
  check(vCalls.at(-1).url === "https://api.test/v1/lineage/trace", "trace 走固定 POST 路由");
  check(
    vCalls.at(-1).init.headers["Idempotency-Key"] === "web-lineage-trace-explicit",
    "页面可为一次提交意图显式指定幂等键（重试复用、另查换新）",
  );
  await client.impact({ root: { kind: "episode", id: "robot/batch/attempt-1" } });
  check(vCalls.at(-1).url === "https://api.test/v1/lineage/impact", "impact 走固定 POST 路由（方向由路由定）");

  jsNext = { status: 200, body: { items: [], next_cursor: null, watermark: 3, observed_at: "t", truncated: false } };
  await client.listImportItems(ID("4"), { status: "conflict", limit: 7, cursor: "c1" });
  const urlItems = new URL(vCalls.at(-1).url);
  check(urlItems.pathname === `/v1/lineage/imports/${ID("4")}/items`, "逐项列表路径正确");
  check(urlItems.searchParams.get("status") === "conflict", "逐项状态过滤下发");
  check(urlItems.searchParams.get("limit") === "7" && urlItems.searchParams.get("cursor") === "c1", "limit/cursor 原样下发");

  jsNext = {
    status: 200,
    body: {
      conflict_id: ID("9"),
      project_id: ID("1"),
      revision: 2,
      subject: { kind: "release", id: "release-1" },
      state: "RESOLVED",
      reason_code: "IMMUTABLE_CONFLICT",
      variants: [],
      history: [],
      created_at: "2026-11-10T00:00:00Z",
    },
  };
  await client.resolveConflict(ID("9"), {
    expected_revision: 1,
    decision: "REJECT_ALL",
    selected_record_sha256: null,
    reason: "拒绝全部声明",
  });
  check(
    vCalls.at(-1).url === `https://api.test/v1/lineage/conflicts/${ID("9")}/resolve`,
    "矛盾处理走固定 resolve 路由",
  );
  check(
    JSON.parse(vCalls.at(-1).init.body).decision === "REJECT_ALL",
    "处理决定原样发送",
  );

  jsNext = {
    status: 409,
    body: {
      error: { code: "lineage_revision_conflict", message: "记录已更新，请重新读取" },
      details: { current_revision: 2 },
    },
  };
  let jsCaught = null;
  try {
    await client.cancelImport(ID("4"), { expected_revision: 1, reason: "取消" });
  } catch (e) {
    jsCaught = e;
  }
  check(jsCaught !== null && jsCaught.code === "lineage_revision_conflict", "409 以 SpApiError 抛出业务码");
  check(jsCaught.details?.current_revision === 2, "409 details 可直读 current_revision");
  check(api.lineageCurrentRevision(jsCaught) === 2, "lineageCurrentRevision 提取当前 revision");

  jsNext = { status: 401, body: { error: { code: "unauthorized", message: "会话失效" } } };
  let bUnauthorizedThrown = false;
  try {
    await client.capability();
  } catch {
    bUnauthorizedThrown = true;
  }
  check(bUnauthorizedThrown && nUnauthorized === 1, "401 抛出错误并通知上层清理会话");

  const nBeforeInvalid = vCalls.length;
  let bInvalidId = false;
  try {
    await client.getEvidence("../etc");
  } catch (e) {
    bInvalidId = e instanceof TypeError;
  }
  check(bInvalidId, "非法 evidence_id 在发请求前抛 TypeError");
  check(vCalls.length === nBeforeInvalid, "非法 ID 没有产生 fetch 调用");

  const kFirst = api.freshLineageKey("trace");
  const kSecond = api.freshLineageKey("trace");
  check(/^web-lineage-trace-[0-9a-f]+$/.test(kFirst), "显式查询幂等键为可打印 ASCII 且带用途前缀");
  check(kFirst !== kSecond, "“现在再查一次”生成新键，服务端不会重放旧报告");
  check(kFirst.length <= 128, "幂等键长度在服务端 1–128 约束内");

  const nBeforeExport = vCalls.length;
  const strExport = client.queryExportUrl(ID("a"), "csv");
  check(strExport.endsWith("/export?format=csv"), "导出 URL 构造仍可用于诊断/复制链接");
  check(vCalls.length === nBeforeExport, "只构造 URL 时不发请求");
}

// ---------------------------------------------------------------------------
// 7-b. 导出：真实 fetch 取字节 + 下载元信息 + 错误码
// ---------------------------------------------------------------------------

section("导出：带会话/项目头取字节，失败按 error.code 说明（不是裸链接）");
{
  const kBody = '{"report":{"query_id":"' + ID("a") + '"},"report_sha256":"' + SHA("b") + '","availability_overlay":{"checked_at":"t","items":[]}}';
  const vExportCalls = [];
  let jsExportNext = null;
  const mkRes = (nStatus, byBody, mapHeaders = {}) => ({
    ok: nStatus >= 200 && nStatus < 300,
    status: nStatus,
    headers: new Headers(mapHeaders),
    arrayBuffer: async () => new TextEncoder().encode(byBody).buffer,
    json: async () => JSON.parse(byBody),
  });
  const exportClient = new api.LineageClient({
    endpoint: "https://api.test",
    project: ID("1"),
    user: "user-1",
    fetchImpl: async (strUrl, jsInit) => {
      vExportCalls.push({ url: String(strUrl), init: jsInit });
      return jsExportNext;
    },
  });

  jsExportNext = mkRes(200, kBody, {
    "Content-Type": "application/json; charset=utf-8",
    "Content-Disposition": `attachment; filename="lineage-${ID("a")}-10.json"`,
  });
  const exportJson = await exportClient.exportQuery(ID("a"), "json", { asOfRegistrationSeq: 10 });
  const callExport = vExportCalls.at(-1);
  check(callExport.url === `https://api.test/v1/lineage/queries/${ID("a")}/export?format=json`, "导出走固定 export 路由");
  check(callExport.init.method === "GET", "导出是 GET");
  check(callExport.init.headers["X-Project-ID"] === ID("1"), "导出带本页项目头（与写请求同口径）");
  check(callExport.init.headers["X-User-ID"] === "user-1", "导出带登录用户头");
  check(callExport.init.headers["Idempotency-Key"] === undefined, "导出不带幂等键");
  check(callExport.init.credentials === "include", "导出携带 Cookie 会话");
  check(exportJson.body.length === new TextEncoder().encode(kBody).length, "导出返回原始字节长度一致");
  check(new TextDecoder().decode(exportJson.body) === kBody, "导出字节逐字节一致（不做 JSON 解码/重编码）");
  check(exportJson.contentType === "application/json; charset=utf-8", "Content-Type 透传");
  check(exportJson.fileName === `lineage-${ID("a")}-10.json`, "文件名取服务端 Content-Disposition");
  check(exportJson.fromServerFileName === true, "标记文件名来自服务端");

  jsExportNext = mkRes(200, "row_type,query_id\r\nREPORT," + ID("a") + "\r\n", {
    "Content-Type": "text/csv; charset=utf-8",
  });
  const exportCsv = await exportClient.exportQuery(ID("a"), "csv", { asOfRegistrationSeq: 10 });
  check(vExportCalls.at(-1).url.endsWith("/export?format=csv"), "CSV 导出带 format=csv");
  check(exportCsv.fromServerFileName === false, "服务端未给 Content-Disposition 时回落本地命名");
  check(exportCsv.fileName === `lineage-${ID("a")}-10.csv`, "回落文件名遵循 §17.6 形状");

  jsExportNext = mkRes(200, "{}", {
    "Content-Disposition": 'attachment; filename="../../etc/passwd.json"',
  });
  const unsafe = await exportClient.exportQuery(ID("a"), "json", { asOfRegistrationSeq: 10 });
  check(unsafe.fromServerFileName === false, "非平台形状的服务端文件名不被采用");

  for (const [nStatus, strCode] of [
    [401, "unauthorized"],
    [403, "forbidden"],
    [410, "lineage_query_purged"],
  ]) {
    jsExportNext = mkRes(nStatus, JSON.stringify({ error: { code: strCode, message: "定位用" } }), {
      "Content-Type": "application/json",
    });
    let jsErr = null;
    try {
      await exportClient.exportQuery(ID("a"), "json");
    } catch (e) {
      jsErr = e;
    }
    check(jsErr !== null && jsErr.code === strCode && jsErr.status === nStatus, `导出 ${nStatus} ${strCode} 抛出 SpApiError 而不是当成正文`);
  }

  jsExportNext = mkRes(403, JSON.stringify({ error: { code: "forbidden", message: "无权限" } }));
  let nPermCallback = 0;
  const permClient = new api.LineageClient({
    endpoint: "https://api.test",
    project: ID("1"),
    fetchImpl: async () => jsExportNext,
    onPermissionsChanged: () => {
      nPermCallback += 1;
    },
  });
  try {
    await permClient.exportQuery(ID("a"), "json");
  } catch {
    // 已在上面覆盖
  }
  check(nPermCallback === 1, "导出 403 同样触发权限回调（撤权可被上层感知）");

  let bBadId = false;
  try {
    await exportClient.exportQuery("../x", "json");
  } catch (e) {
    bBadId = e instanceof TypeError;
  }
  check(bBadId, "非法 query_id 在发请求前抛 TypeError（不拼进 URL）");

  jsExportNext = mkRes(200, "{}", {
    "Content-Disposition": `attachment; filename*=UTF-8''lineage-${ID("a")}-7.json`,
  });
  const rfc = await exportClient.exportQuery(ID("a"), "json");
  check(rfc.fileName === `lineage-${ID("a")}-7.json`, "filename*（RFC 5987）也能取到文件名");
}

// ---------------------------------------------------------------------------
// 8. 请求代际 / CAS 处理体 / 实体与查询表单 / 导入表单
// ---------------------------------------------------------------------------

section("请求代际：旧响应令牌失效");
{
  const gen = model.createRequestGeneration();
  const t1 = gen.begin();
  check(gen.isCurrent(t1) === true, "首个令牌有效");
  const t2 = gen.begin();
  check(gen.isCurrent(t1) === false, "切换 root/报告后旧令牌失效");
  check(gen.isCurrent(t2) === true && gen.current() === 2, "新令牌有效且代际递增");
}

section("矛盾处理体：SELECT/REJECT、revision、理由字节上限");
{
  const validSelect = model.buildConflictResolution({
    expectedRevision: 1,
    decision: "SELECT_DECLARATION",
    selectedRecordSha256: SHA("a"),
    reason: "核对隔离机原始记录后选用此声明",
  });
  check(validSelect.ok === true && validSelect.body.selected_record_sha256 === SHA("a"), "SELECT 带所选摘要");
  check(validSelect.body.expected_revision === 1, "CAS revision 原样进入请求体");

  const missingSha = model.buildConflictResolution({
    expectedRevision: 1,
    decision: "SELECT_DECLARATION",
    selectedRecordSha256: "",
    reason: "理由",
  });
  check(missingSha.ok === false && model.fieldError(missingSha.errors, "selectedRecordSha256") !== null, "SELECT 缺摘要被拒绝");

  const rejectWithSha = model.buildConflictResolution({
    expectedRevision: 1,
    decision: "REJECT_ALL",
    selectedRecordSha256: SHA("b"),
    reason: "理由",
  });
  check(rejectWithSha.ok === false, "REJECT_ALL 携带摘要被拒绝");

  const rejectOk = model.buildConflictResolution({
    expectedRevision: 2,
    decision: "REJECT_ALL",
    selectedRecordSha256: null,
    reason: "两个分支都不可信",
  });
  check(rejectOk.ok === true && rejectOk.body.selected_record_sha256 === null, "REJECT_ALL 选中为 null");

  const emptyReason = model.buildConflictResolution({
    expectedRevision: 1,
    decision: "REJECT_ALL",
    reason: "   ",
  });
  check(emptyReason.ok === false && model.fieldError(emptyReason.errors, "reason") !== null, "理由必填");

  const longReason = model.buildConflictResolution({
    expectedRevision: 1,
    decision: "REJECT_ALL",
    reason: "x".repeat(513),
  });
  check(longReason.ok === false, "理由超过 512 UTF-8 字节被拒绝");
  check(model.utf8ByteLength("中") === 3, "UTF-8 字节长度按字节而不是字符计数");
  const longChinese = model.buildConflictResolution({
    expectedRevision: 1,
    decision: "REJECT_ALL",
    reason: "中".repeat(200),
  });
  check(longChinese.ok === false, "200 个中文字符（600 字节）超过上限");

  const badRevision = model.buildConflictResolution({
    expectedRevision: 0,
    decision: "REJECT_ALL",
    reason: "理由",
  });
  check(badRevision.ok === false, "revision 必须是正整数");

  const manage = model.canResolveConflict(
    { conflict_id: ID("9"), project_id: ID("1"), revision: 1, subject: {}, state: "OPEN", reason_code: "IMMUTABLE_CONFLICT", variants: [], history: [], created_at: "t" },
    false,
  );
  check(manage.allowed === false && manage.reason.includes("data.manage"), "无 manage 权限不出现处理入口");
  const manageOk = model.canResolveConflict(
    { conflict_id: ID("9"), project_id: ID("1"), revision: 1, subject: {}, state: "RESOLVED", reason_code: "IMMUTABLE_CONFLICT", variants: [], history: [], created_at: "t" },
    true,
  );
  check(manageOk.allowed === true, "有 manage 权限可追加新 revision 决定");
}

section("实体引用与查询表单：精确身份、省略与范围");
{
  const pkg = model.parseEntityRef("package", { id: ID("2"), version: "6", digest: "" });
  check(pkg.ok === true && pkg.ref.kind === "package" && pkg.ref.version === 6, "package 按固定版本解析");
  const badPkg = model.parseEntityRef("package", { id: "ABCDEF", version: "6" });
  check(badPkg.ok === false && model.fieldError(badPkg.errors, "id") !== null, "非 32hex package_id 被拒绝");
  const ann = model.parseEntityRef("annotation", {
    id: ID("2"),
    version: "1",
    episode_index: "0",
    digest: "",
  });
  check(ann.ok === false && model.fieldError(ann.errors, "digest") !== null, "annotation 摘要必填");
  const cp = model.parseEntityRef("checkpoint", {
    run_id: "run-1",
    attempt_id: "attempt-1",
    step: "-1",
    digest: SHA("a"),
  });
  check(cp.ok === false && model.fieldError(cp.errors, "step") !== null, "checkpoint step 必须非负");
  const named = model.parseEntityRef("episode", { id: "bad\u0000id" });
  check(named.ok === false, "业务 ID 含控制字符被拒绝");
  check(model.entityRefFields("package").length === 3, "package 表单含 id/version/可选摘要");
  check(model.entityRefFields("checkpoint").some((spec) => spec.key === "digest" && spec.required), "checkpoint 摘要必填");

  const none = model.buildQueryCreate({
    kind: "episode",
    refValues: { id: "robot/batch/attempt-1" },
    direction: "TRACE",
    purposes: [],
    maxDepth: "",
    maxNodes: "",
    maxEdges: "",
    limit: "",
    asOf: "",
  });
  check(none.ok === true, "最简查询合法");
  check(!("purposes" in none.body) && !("as_of_registration_seq" in none.body), "全不选用途/空水位：省略而不是补 0/空数组");
  check(!("max_depth" in none.body), "空白遍历限制省略（服务端默认）");

  const asOfZero = model.buildQueryCreate({
    kind: "episode",
    refValues: { id: "robot/batch/attempt-1" },
    direction: "IMPACT",
    purposes: ["train", "val", "train"],
    maxDepth: "",
    maxNodes: "",
    maxEdges: "",
    limit: "200",
    asOf: "0",
  });
  check(asOfZero.ok === true && asOfZero.body.as_of_registration_seq === 0, "as_of=0 表示空图并保留");
  check(asOfZero.body.purposes.length === 2 && asOfZero.body.purposes[0] === "train", "用途去重并按固定顺序发送");
  check(asOfZero.body.limit === 200 && asOfZero.body.purposes !== undefined, "limit 上限 200 合法");

  const tooDeep = model.buildQueryCreate({
    kind: "episode",
    refValues: { id: "robot/batch/attempt-1" },
    direction: "TRACE",
    purposes: ["source"],
    maxDepth: "33",
    maxNodes: "",
    maxEdges: "",
    limit: "",
    asOf: "",
  });
  check(tooDeep.ok === false && model.fieldError(tooDeep.errors, "maxDepth") !== null, "max_depth>32 被拒绝");

  const planning = model.buildQueryCreate({
    kind: "episode",
    refValues: { id: "robot/batch/attempt-1" },
    direction: "TRACE",
    purposes: ["planning"],
    maxDepth: "",
    maxNodes: "",
    maxEdges: "",
    limit: "",
    asOf: "",
  });
  check(planning.ok === false, "planning 用途首版被拒绝");

  const unsupported = model.buildQueryCreate({
    kind: "service",
    refValues: { id: "service-1" },
    direction: "TRACE",
    purposes: [],
    maxDepth: "",
    maxNodes: "",
    maxEdges: "",
    limit: "",
    asOf: "",
    supportedKinds: ["episode", "package"],
  });
  check(unsupported.ok === false && model.fieldError(unsupported.errors, "kind") !== null, "服务端不支持的类型在提交前拦下");
}

section("导入表单：路径/摘要/版本校验");
{
  const valid = model.buildImportCreate({
    packageId: ID("2"),
    version: "1",
    manifestDigest: SHA("3"),
    indexPath: "lineage-index.json",
    indexSha256: SHA("4"),
    manifestPath: "manifest.json",
    manifestSha256: SHA("5"),
    transferId: "transfer-basic-001",
  });
  check(valid.ok === true && valid.body.index_path === "lineage-index.json", "合法导入表单构造 import_create");
  check(valid.body.source_ref.manifest_digest === SHA("3"), "source_ref 固定版本与 Manifest 摘要");

  for (const [strPath, strLabel] of [
    ["../escape.json", "上跳路径被拒绝"],
    ["/abs.json", "绝对路径被拒绝"],
    ["a\\b.json", "反斜杠被拒绝"],
    ["a:b.json", "冒号被拒绝"],
    ["a//b.json", "空段被拒绝"],
    ["a/./b.json", "点段被拒绝"],
  ]) {
    const r = model.buildImportCreate({
      packageId: ID("2"),
      version: "1",
      manifestDigest: SHA("3"),
      indexPath: strPath,
      indexSha256: SHA("4"),
      manifestPath: "manifest.json",
      manifestSha256: SHA("5"),
      transferId: "transfer-x",
    });
    check(r.ok === false && model.fieldError(r.errors, "indexPath") !== null, strLabel);
  }

  const badVersion = model.buildImportCreate({
    packageId: ID("2"),
    version: "0",
    manifestDigest: SHA("3"),
    indexPath: "index.json",
    indexSha256: SHA("4"),
    manifestPath: "manifest.json",
    manifestSha256: SHA("5"),
    transferId: "transfer-x",
  });
  check(badVersion.ok === false && model.fieldError(badVersion.errors, "version") !== null, "版本 0 被拒绝");
}

// ---------------------------------------------------------------------------
// 8-b. 报告清理（purge）：revision 来源 / 理由 / 墓碑
// ---------------------------------------------------------------------------

section("报告清理：CAS 基准取已读报告的 revision（真实 query_page 形状）");
{
  // 干净的 query_page fixture：只有 Schema 里的必需字段，没有 expected_revision。
  const page = mkPage();
  check("expected_revision" in page === false, "fixture 里没有响应字段 expected_revision（Schema 无此字段）");
  check(typeof page.revision === "number" && page.revision >= 1, "query_page 自带必需 revision");
  const merged = model.mergeQueryPages([page]);
  check(merged.revision === 1, "合并后 revision 来自报告本身，可用于 purge CAS");

  const ok = model.buildPurgeAction({ expectedRevision: merged.revision, reason: "  按保留期导出后清理  " });
  check(ok.ok === true && ok.body.expected_revision === 1, "clearing 用报告的 revision 作为 expected_revision");
  check(ok.body.reason === "按保留期导出后清理", "理由去首尾空白后发送（服务端只要求非空）");

  const noReason = model.buildPurgeAction({ expectedRevision: 1, reason: "" });
  check(noReason.ok === false && noReason.errors[0].field === "reason", "理由必填");
  const tooLong = model.buildPurgeAction({ expectedRevision: 1, reason: "中".repeat(200) });
  check(tooLong.ok === false, "理由超过 512 UTF-8 字节被拒绝");
  const badRev = model.buildPurgeAction({ expectedRevision: 0, reason: "理由" });
  check(badRev.ok === false && badRev.errors[0].field === "expectedRevision", "revision 必须是正整数");

  // 多页续读：下一个副本仍是同一 report_sha256，revision 一致。
  const page2 = mkPage({ next_cursor: null, has_next_page: false, nodes: [mkNode(ID("f"))] });
  const merged2 = model.mergeQueryPages([page, page2]);
  check(merged2.revision === merged.revision, "多页合并后 revision 仍固定为同一份报告");

  // 墓碑 → 后续 GET/导出 410 的判定。
  const tombstoneErr = api.mapLineageError(410, { error: { code: "lineage_query_purged", message: "报告已清理" } });
  check(api.isLineageQueryPurged(tombstoneErr) === true, "清理后 410 可被页面识别为墓碑");
  check(api.describeLineageError(tombstoneErr).hint.includes("另发新查询"), "墓碑提示另发新查询而不是悄悄重跑");

  // 409 revision 冲突：保留输入并取服务端 current_revision 供人复核。
  const conflict = api.mapLineageError(409, {
    error: { code: "lineage_revision_conflict", message: "记录已更新" },
    details: { current_revision: 3 },
  });
  check(api.lineageCurrentRevision(conflict) === 3, "409 后能读到 current_revision，页面据此刷新而不自动重提");
  check(api.describeLineageError(conflict).retryable === false, "409 不进入自动重试");
}

// ---------------------------------------------------------------------------
// 8-c. 导入重试门控：只有暂时错误码可 retry
// ---------------------------------------------------------------------------

section("重试门控：FAILED + 暂时错误码 + attempt<max");
{
  check(api.isLineageRetryableErrorCode("lineage_storage_unavailable") === true, "存储不可用可重试");
  check(api.isLineageRetryableErrorCode("lineage_source_temporarily_unavailable") === true, "源暂时不可用可重试");
  for (const strCode of ["FILE_MISSING", "HASH_MISMATCH", "INVALID_PAYLOAD", "UNSUPPORTED_PARSER", "REFERENCE_MISSING"]) {
    check(api.isLineageRetryableErrorCode(strCode) === false, `${strCode} 不是暂时错误，重跑无意义`);
  }
  check(api.isLineageRetryableErrorCode(null) === false, "没有错误码不等于暂时错误");

  const retryable = model.taskActions(
    mkImportTask({ state: "FAILED", attempt: 1, last_error_code: "lineage_storage_unavailable" }),
  );
  check(retryable.canRetry === true, "暂时错误 + 未达上限 → 可重试");
  const permanent = model.taskActions(
    mkImportTask({ state: "FAILED", attempt: 1, last_error_code: "HASH_MISMATCH" }),
  );
  check(permanent.canRetry === false && permanent.retryReason.includes("HASH_MISMATCH"), "材料错误即使 FAILED 也不给重试");
  const noCode = model.taskActions(mkImportTask({ state: "FAILED", attempt: 1, last_error_code: null }));
  check(noCode.canRetry === false && noCode.retryReason.includes("暂时错误码"), "未给暂时错误码时不猜测可重试");
  const exhausted = model.taskActions(
    mkImportTask({ state: "FAILED", attempt: 3, last_error_code: "lineage_storage_unavailable" }),
  );
  check(exhausted.canRetry === false, "达到 max_attempts 后即使暂时错误也不能重试");
  const disabledCap = model.taskActions(
    mkImportTask({ state: "FAILED", attempt: 1, last_error_code: "lineage_storage_unavailable" }),
    { processingAllowed: false },
  );
  check(disabledCap.canRetry === false, "能力关闭时禁止新处理（重试）");
  const cancelStill = model.taskActions(mkImportTask({ state: "RUNNING" }), { processingAllowed: false });
  check(cancelStill.canCancel === true, "能力关闭时仍可取消历史任务");
}

// ---------------------------------------------------------------------------
// 8-d. 维护动作与清理的幂等键：新操作新键、瞬时失败复用同键
// ---------------------------------------------------------------------------

section("幂等键生命周期：用户新操作 vs 网络重试");
{
  const k1 = model.beginLineageAction("backfill");
  const k2 = model.beginLineageAction("backfill");
  check(k1.startsWith("web-lineage-backfill-"), "维护动作键带用途前缀");
  check(k1 !== k2, "第二次人工发起是新操作 → 新键（不会被服务端重放旧任务）");
  check(k1.length <= 128 && /^[\x21-\x7e]+$/.test(k1), "键为可打印 ASCII 且长度合规");

  // 网络/超时（status 0）：网络异常不是 SpApiError，应复用旧键重试同一操作。
  check(model.shouldReuseActionKeyOnError(new Error("断网")) === true, "网络失败复用同一个键");
  const unavailable = api.mapLineageError(503, { error: { code: "database_unavailable", message: "暂时不可用" } });
  check(model.shouldReuseActionKeyOnError(unavailable) === true, "503 复用同一个键");
  const tooMany = api.mapLineageError(429, { error: { code: "lineage_queue_full", message: "队列满" } });
  check(model.shouldReuseActionKeyOnError(tooMany) === true, "429 复用同一个键");
  const revisionConflict = api.mapLineageError(409, {
    error: { code: "lineage_revision_conflict", message: "记录已更新" },
    details: { current_revision: 2 },
  });
  check(model.shouldReuseActionKeyOnError(revisionConflict) === false, "409 是终态：换新意图，不复用旧键");
  const invalidState = api.mapLineageError(409, { error: { code: "lineage_invalid_state", message: "非法状态" } });
  check(model.shouldReuseActionKeyOnError(invalidState) === false, "409 invalid_state 不复用旧键");
  const disabled = api.mapLineageError(409, { error: { code: "lineage_disabled", message: "能力关闭" } });
  check(model.shouldReuseActionKeyOnError(disabled) === false, "能力关闭不复用旧键（重开是新操作）");
}

// ---------------------------------------------------------------------------
// 8-e. 轮询：单飞、过滤移出、迟到响应不落地
// ---------------------------------------------------------------------------

section("导入轮询：单飞、按条落地、离开过滤条件即移除");
{
  const strRunning = ID("4");
  const strQueued = ID("5");
  const vLoaded = [
    mkImportTask({ import_id: strRunning, state: "RUNNING" }),
    mkImportTask({ import_id: strQueued, state: "QUEUED" }),
  ];
  const vSucceeded = vLoaded.map((task) => ({ ...task, state: "SUCCEEDED", revision: 2 }));

  // 无过滤：终态行保留（用户仍关心它的结果），只是不再轮询它。
  const kept = model.applyPolledTasks(vLoaded, vSucceeded, "");
  check(kept.length === 2, "不过滤时终态行仍留在列表（结果可读）");
  check(kept.every((task) => task.state === "SUCCEEDED"), "逐条更新为服务端最新状态");
  check(kept.every((task) => model.shouldPollTask(task.state) === false), "终态后不再轮询这些行");

  // RUNNING 过滤：跑到成功就离开当前视图。
  const filtered = model.applyPolledTasks(vLoaded, vSucceeded, "RUNNING");
  check(filtered.length === 0, "过滤 RUNNING 时，转成功的任务被移出视图（不塞回旧行）");
  const stillRunning = model.applyPolledTasks(vLoaded, [vLoaded[0]], "RUNNING");
  check(stillRunning.length === 1 && stillRunning[0].import_id === strRunning, "仍在过滤条件下的行保留");

  // 轮询不新增行、不改顺序。
  const extra = mkImportTask({ import_id: ID("6"), state: "RUNNING" });
  const noInsert = model.applyPolledTasks(vLoaded, [extra], "");
  check(noInsert.length === 2, "轮询不插入未载入的行（不混入服务端首页）");
  check(noInsert[0].import_id === vLoaded[0].import_id, "轮询保持既有顺序");

  // 单飞：页面在上一 tick 未回时不发下一 tick（由 effect 内 bInFlight 保证，这里校验
  // 依赖的谓词：只有活动态才轮询）。
  check(vLoaded.filter((task) => model.shouldPollTask(task.state)).length === 2, "活动任务才进轮询集合");

  // 详情页：旧 revision 的迟到响应不得覆盖新状态。
  const newer = mkImportTask({ state: "FAILED", revision: 3, last_error_code: "lineage_storage_unavailable" });
  const older = mkImportTask({ state: "RUNNING", revision: 2 });
  check(model.applyPolledTask(newer, older).state === "FAILED", "迟到旧 revision 被拒绝（倒序响应不覆盖）");
  check(model.applyPolledTask(older, newer).revision === 3, "新 revision 正常落地");
  check(model.applyPolledTask(null, older) === older, "首次读取直接落地");
  check(model.applyPolledTask(older, mkImportTask({ import_id: ID("9"), revision: 9 })) === older, "跨任务的响应不落地");
}

// ---------------------------------------------------------------------------
// 9. 导入任务：轮询 / 动作 / 合并 / 逐项对比
// ---------------------------------------------------------------------------

section("导入任务：3 秒轮询只在活动态，终态停止");
{
  for (const strState of ["QUEUED", "RUNNING"]) {
    check(model.shouldPollTask(strState) === true, `${strState} 需要轮询`);
  }
  for (const strState of ["SUCCEEDED", "PARTIAL", "FAILED", "CANCELED"]) {
    check(model.shouldPollTask(strState) === false, `${strState} 终态立即停止轮询`);
  }
  check(model.kImportPollIntervalMs === 3000, "轮询间隔为 3 秒");

  const queued = mkImportTask();
  const queuedActions = model.taskActions(queued);
  check(queuedActions.canCancel === true, "QUEUED 可以取消");
  check(queuedActions.canRetry === false && queuedActions.retryReason.includes("FAILED"), "非 FAILED 不能重试");
  const cancelRequested = model.taskActions(mkImportTask({ cancel_requested: true }));
  check(cancelRequested.canCancel === false && cancelRequested.cancelReason.includes("已请求取消"), "已请求取消后按钮禁用并说明原因");
  // §12.2：FAILED 只是必要条件；只有"暂时错误"（源/存储不可用）才允许显式 retry。
  const failedTemporary = model.taskActions(
    mkImportTask({ state: "FAILED", attempt: 1, last_error_code: "lineage_storage_unavailable" }),
  );
  check(failedTemporary.canRetry === true, "FAILED + 暂时错误码 + 未达上限 → 可重试");
  // 负例：FAILED 但没有暂时错误码（fixture 默认 null）不得重试，材料问题重跑不会变好。
  const failedNoCode = model.taskActions(mkImportTask({ state: "FAILED", attempt: 1 }));
  check(failedNoCode.canRetry === false, "FAILED 但未给暂时错误码（null）不可重试");
  check(failedNoCode.retryReason.includes("暂时错误码"), "无暂时错误码时说明原因而不是笼统禁用");
  const failedPermanent = model.taskActions(
    mkImportTask({ state: "FAILED", attempt: 1, last_error_code: "HASH_MISMATCH" }),
  );
  check(failedPermanent.canRetry === false, "FAILED + 永久错误码不可重试");
  const exhausted = model.taskActions(mkImportTask({ state: "FAILED", attempt: 3 }));
  check(exhausted.canRetry === false && exhausted.retryReason.includes("最大尝试次数"), "达到 3 次后禁止重试");
  const retryWhenDisabled = model.taskActions(mkImportTask({ state: "FAILED", attempt: 0 }), {
    processingAllowed: false,
  });
  check(retryWhenDisabled.canRetry === false, "能力关闭时不允许发起新处理（重试）");
  const cancelWhenDisabled = model.taskActions(mkImportTask(), { processingAllowed: false });
  check(cancelWhenDisabled.canCancel === true, "能力关闭时仍允许取消历史任务");

  check(model.importProgressText(mkImportTask({ processed: 2, total: 5 })).includes("2/5"), "进度文案保留 processed/total");
  check(model.taskStateLabel("PARTIAL") === "部分成功", "任务状态有中文标签");
  check(model.itemStatusLabel("pending_reference") === "待补引用", "逐项状态有中文标签");
  check(model.itemReasonLabel(null) === "无", "reason=null 显示无（不是错误码）");
  check(model.itemReasonLabel("HASH_MISMATCH") === "摘要不符", "逐项原因码有中文标签");

  const changed = model.itemStatusDiff(mkImportItem(0, "pending_reference", "accepted"));
  check(changed.changed === true && changed.text.includes("首次 待补引用 → 当前 已接收"), "逐项首次→当前状态分开显示");
  const unchanged = model.itemStatusDiff(mkImportItem(1, "accepted", "accepted"));
  check(unchanged.changed === false && unchanged.text.includes("首次与当前一致"), "未变化的逐项明确写“一致”");
  const withReason = model.itemStatusDiff(mkImportItem(2, "invalid", "conflict", "PARALLEL_CORRECTION"));
  check(withReason.text.includes("并行更正冲突"), "当前状态附带原因码说明");

  const mergedTasks = model.mergeImportTasks(
    [mkImportTask({ import_id: ID("1"), created_at: "2026-11-10T00:00:00Z" })],
    [
      mkImportTask({ import_id: ID("1"), state: "RUNNING", revision: 2, created_at: "2026-11-10T00:00:00Z" }),
      mkImportTask({ import_id: ID("2"), created_at: "2026-11-10T00:00:01Z" }),
    ],
  );
  check(mergedTasks.length === 2 && mergedTasks[0].state === "RUNNING", "任务列表按 import_id 合并，后读覆盖");
  check(mergedTasks[0].import_id < mergedTasks[1].import_id, "同创建时间按 import_id 稳定排序");

  const mergedItems = model.mergeImportItems(
    [mkImportItem(1, "accepted", "accepted")],
    [mkImportItem(1, "pending_reference", "accepted"), mkImportItem(0, "accepted", "accepted")],
  );
  check(mergedItems.length === 2 && mergedItems[0].index_ordinal === 0, "逐项按 index_ordinal 合并且升序");
  check(mergedItems[1].initial_status === "pending_reference", "同一序号的逐项被后读覆盖");
}

// ---------------------------------------------------------------------------
// 10. 路由注册（App.tsx 静态检查）
// ---------------------------------------------------------------------------

section("路由注册：七条血缘路由都是懒加载，ID 段由 readHash 校验");
{
  const strEntry = readFileSync(join(kRoot, "src/pages/lineage/LineageEntry.tsx"), "utf8");
  check(
    strEntry.includes("freshLineageKey") && strEntry.includes("attemptKeyRef"),
    "入口页按提交意图复用幂等键、输入变化后轮换",
  );
  const strApp = readFileSync(join(kRoot, "src/App.tsx"), "utf8");
  for (const strModule of [
    "LineageEntry",
    "LineageReport",
    "LineageImports",
    "LineageImportDetail",
    "LineageEvidence",
    "LineageConflicts",
  ]) {
    check(
      strApp.includes(`import("./pages/lineage/${strModule}")`),
      `${strModule} 页按需加载（不并回入口 chunk）`,
    );
  }
  for (const strNeedle of [
    '"lineage/queries/"',
    '"lineage/imports/"',
    '"lineage/evidence/"',
    '"lineage/conflicts/"',
    'page: "lineage-query"',
    'page: "lineage-import"',
    'page: "lineage-evidence"',
    'page: "lineage-conflict"',
  ]) {
    check(strApp.includes(strNeedle), `App.tsx 注册血缘路由片段 ${strNeedle}（含 32hex 校验）`);
  }
  check(strApp.includes('lineageId'), "路由把血缘 ID 作为独立上下文字段传递");
}


// ---------------------------------------------------------------------------
// 11. 真实 fetch 生命周期：purge CAS / 410 / 导出字节 / 401-403
//     这一节不读源码文本，全部经 LineageClient 的真实请求路径 + 编译器产出的
//     model 纯函数，断言"发出的请求体/头/字节"与"读回的模型状态"。
// ---------------------------------------------------------------------------

const mkFetchRes = (nStatus, byBody, mapHeaders = {}) => ({
  ok: nStatus >= 200 && nStatus < 300,
  status: nStatus,
  headers: new Headers(mapHeaders),
  arrayBuffer: async () => new TextEncoder().encode(byBody).buffer,
  json: async () => (byBody === "" ? undefined : JSON.parse(byBody)),
});

/** 服务端真实 query_page（backend buildPage：revision 恒为 1，无 expected_revision）。 */
function realQueryPage(jsOverrides = {}) {
  return {
    query_id: ID("a"),
    project_id: ID("1"),
    direction: "TRACE",
    root: { kind: "release", id: "release-1" },
    purposes: ["source"],
    as_of_registration_seq: 10,
    observed_at: "2026-11-10T00:00:00Z",
    nodes: [mkNode(ID("1"))],
    edges: [],
    gaps: [],
    impacts: [],
    coverage: { ...kBareCoverage },
    counts: { nodes: 1, edges: 0, gaps: 0, impacts: 0 },
    truncated: false,
    truncation_reasons: [],
    revision: 1,
    report_sha256: SHA("b"),
    next_cursor: null,
    has_next_page: false,
    availability_overlay: { checked_at: "2026-11-10T00:00:00Z", items: [] },
    ...jsOverrides,
  };
}

section("真实 fetch：purge 用 query_page.revision 作 CAS，不接受自造响应字段");
{
  const vCalls = [];
  let jsNext = mkFetchRes(200, JSON.stringify(realQueryPage()));
  const client = new api.LineageClient({
    endpoint: "https://api.test",
    project: ID("1"),
    user: "user-1",
    fetchImpl: async (strUrl, jsInit) => {
      vCalls.push({ url: String(strUrl), init: jsInit });
      return jsNext;
    },
  });

  const page = await client.getQueryPage(ID("a"));
  check(page.revision === 1, "GET query_page 读回必需 revision=1");
  check("expected_revision" in page === false, "query_page 响应不含 expected_revision（Schema 无此字段）");
  const merged = model.mergeQueryPages([page]);
  check(merged.revision === 1, "合并视图的 revision 来自页面本身，不是 pages[0] 之外的猜测");

  const built = model.buildPurgeAction({ expectedRevision: merged.revision, reason: "按保留期导出后清理" });
  check(built.ok === true && built.body.expected_revision === 1, "purge 请求体 expected_revision 取页面 revision");

  // 服务端墓碑记录原样回传（含内部字段 schema_version/purged）。
  const jsTombstoneWire = {
    schema_version: 1,
    query_id: ID("a"),
    revision: 2,
    purged: true,
    purged_at: "2026-11-17T00:00:00Z",
    reason: "按保留期导出后清理",
  };
  jsNext = mkFetchRes(200, JSON.stringify(jsTombstoneWire));
  const tombstone = await client.purgeQuery(ID("a"), built.body, api.freshLineageKey("purge"));
  const callPurge = vCalls.at(-1);
  check(callPurge.url === `https://api.test/v1/lineage/queries/${ID("a")}/purge`, "purge 走固定路由");
  check(callPurge.init.method === "POST", "purge 是 POST");
  check(JSON.parse(callPurge.init.body).expected_revision === 1, "线上请求体带 expected_revision=1");
  check(callPurge.init.headers["Idempotency-Key"] !== undefined, "purge 必带幂等键");
  check(callPurge.init.headers["X-CSRF-Token"] === undefined || typeof callPurge.init.headers["X-CSRF-Token"] === "string", "CSRF 头只在配置时出现");
  check(tombstone.query_id === ID("a") && tombstone.revision === 2, "墓碑按 query_tombstone 收窄后返回");
  check(tombstone.purged_at === "2026-11-17T00:00:00Z", "purged_at 为 Schema 字段");
  check(!("schema_version" in tombstone) && !("purged" in tombstone), "内部字段 schema_version/purged 不进模型类型");

  // 响应不合契约：缺 revision 时必须报错，而不是把 undefined 渲染成墓碑。
  for (const jsBad of [
    { query_id: ID("a"), purged_at: "t", reason: "r" },
    { query_id: ID("a"), revision: 0, purged_at: "t", reason: "r" },
    { query_id: ID("b"), revision: 2, purged_at: "t", reason: "r" },
    42,
  ]) {
    jsNext = mkFetchRes(200, JSON.stringify(jsBad));
    let jsErrT = null;
    try {
      await client.purgeQuery(ID("a"), built.body, api.freshLineageKey("purge"));
    } catch (e) {
      jsErrT = e;
    }
    check(jsErrT instanceof TypeError, `purge 响应不合 query_tombstone 时抛 TypeError（${JSON.stringify(jsBad).slice(0, 40)}）`);
  }

  // 409 revision 冲突：页面按 current_revision 重读并保留输入。
  jsNext = mkFetchRes(
    409,
    JSON.stringify({
      error: { code: "lineage_revision_conflict", message: "报告 revision 已变化" },
      details: { current_revision: 3 },
    }),
  );
  let jsConflict = null;
  try {
    await client.purgeQuery(ID("a"), built.body, api.freshLineageKey("purge"));
  } catch (e) {
    jsConflict = e;
  }
  check(jsConflict !== null && jsConflict.status === 409, "purge 409 抛 SpApiError");
  check(api.lineageCurrentRevision(jsConflict) === 3, "409 读到 current_revision=3，可作下次 CAS 基准");
  check(model.shouldReuseActionKeyOnError(jsConflict) === false, "409 不复用旧幂等键（换新人工意图）");

  // 410：报告已清理，页面识别为墓碑态。
  jsNext = mkFetchRes(410, JSON.stringify({ error: { code: "lineage_query_purged", message: "报告已清理" } }));
  let jsGone = null;
  try {
    await client.getQueryPage(ID("a"));
  } catch (e) {
    jsGone = e;
  }
  check(api.isLineageQueryPurged(jsGone) === true, "GET 410 识别为 lineage_query_purged");

  // 网络失败：fetch 本身抛 TypeError → status 0，同一意图复用键。
  let bNetFail = true;
  const netClient = new api.LineageClient({
    endpoint: "https://api.test",
    project: ID("1"),
    fetchImpl: async () => {
      if (bNetFail) throw new TypeError("fetch failed");
      return jsNext;
    },
  });
  let jsNet = null;
  try {
    await netClient.purgeQuery(ID("a"), built.body, "web-lineage-purge-fixed");
  } catch (e) {
    jsNet = e;
  }
  check(jsNet !== null && jsNet.status === 0, "网络失败映射为 status 0");
  check(model.shouldReuseActionKeyOnError(jsNet) === true, "网络失败复用同一幂等键（响应丢失不重复清理）");
  bNetFail = false;
  jsNext = mkFetchRes(200, JSON.stringify(jsTombstoneWire));
  const netRetry = await netClient.purgeQuery(ID("a"), built.body, "web-lineage-purge-fixed");
  check(netRetry.revision === 2, "同一键重试后正常返回墓碑");
}

section("真实 fetch：导出字节、Content-Disposition 与 401/403 回调");
{
  const vCalls = [];
  let jsNext = null;
  let nUnauthorized = 0;
  let nPerm = 0;
  const client = new api.LineageClient({
    endpoint: "https://api.test",
    project: ID("1"),
    user: "user-1",
    fetchImpl: async (strUrl, jsInit) => {
      vCalls.push({ url: String(strUrl), init: jsInit });
      return jsNext;
    },
    onUnauthorized: () => {
      nUnauthorized += 1;
    },
    onPermissionsChanged: () => {
      nPerm += 1;
    },
  });

  const strJson = '{"report":{"query_id":"' + ID("a") + '"},"report_sha256":"' + SHA("b") + '"}';
  jsNext = mkFetchRes(200, strJson, {
    "Content-Type": "application/json; charset=utf-8",
    "Content-Disposition": `attachment; filename="lineage-${ID("a")}-10.json"`,
  });
  const exported = await client.exportQuery(ID("a"), "json", { asOfRegistrationSeq: 10 });
  const callExport = vCalls.at(-1);
  check(callExport.init.credentials === "include", "导出带 Cookie 会话（不是裸 <a download>）");
  check(callExport.init.headers["X-Project-ID"] === ID("1"), "导出带项目头");
  check(
    callExport.init.headers["Accept"] === "*/*",
    "导出按字节协商（Accept: */*），不是 Accept: application/json",
  );
  check(new TextDecoder().decode(exported.body) === strJson, "导出字节逐字节一致");
  check(exported.fileName === `lineage-${ID("a")}-10.json` && exported.fromServerFileName === true, "文件名取 Content-Disposition");

  const vCsvBytes = new Uint8Array([0x72, 0x6f, 0x77, 0x0d, 0x0a, 0xff, 0xfe]);
  jsNext = {
    ok: true,
    status: 200,
    headers: new Headers({ "Content-Type": "text/csv; charset=utf-8" }),
    arrayBuffer: async () => vCsvBytes.buffer,
  };
  const csv = await client.exportQuery(ID("a"), "csv", { asOfRegistrationSeq: 10 });
  check(csv.body.length === 7 && csv.body[5] === 0xff, "CSV 非 UTF-8 字节原样返回（不重编码）");
  check(csv.fromServerFileName === false && csv.fileName === `lineage-${ID("a")}-10.csv`, "缺头时按本地规则命名");

  jsNext = mkFetchRes(401, JSON.stringify({ error: { code: "unauthorized", message: "会话失效" } }));
  let js401 = null;
  try {
    await client.exportQuery(ID("a"), "json");
  } catch (e) {
    js401 = e;
  }
  check(js401 !== null && js401.status === 401 && nUnauthorized === 1, "导出 401 抛错并触发 unauthorized 回调");

  jsNext = mkFetchRes(403, JSON.stringify({ error: { code: "forbidden", message: "无权限" } }));
  let js403 = null;
  try {
    await client.exportQuery(ID("a"), "json");
  } catch (e) {
    js403 = e;
  }
  check(js403 !== null && js403.status === 403 && nPerm === 1, "导出 403 抛错并触发权限变更回调");

  jsNext = mkFetchRes(410, JSON.stringify({ error: { code: "lineage_query_purged", message: "报告已清理" } }));
  let js410 = null;
  try {
    await client.exportQuery(ID("a"), "json");
  } catch (e) {
    js410 = e;
  }
  check(api.isLineageQueryPurged(js410) === true, "导出 410 识别为墓碑，不当正文下载");
}

section("轮询单飞：model.createPollLoop + 真实 mock fetch（页面实际复用的同一实现）");
{
  const mkDeferred = () => {
    let resolve = null;
    let reject = null;
    const promise = new Promise((res, rej) => {
      resolve = res;
      reject = rej;
    });
    return { promise, resolve, reject };
  };
  const mkClient = (fnFetch) =>
    new api.LineageClient({ endpoint: "https://api.test", project: ID("1"), fetchImpl: fnFetch });

  // 1) 真实挂起：第一 tick 的 fetch 未放行时，第二 tick 不发请求（共 1 次 fetch）。
  const vCalls = [];
  const gate = mkDeferred();
  const jsTask = mkImportTask({ state: "RUNNING", revision: 2 });
  const client = mkClient(async (strUrl, jsInit) => {
    vCalls.push({ url: String(strUrl), init: jsInit });
    await gate.promise;
    return mkFetchRes(200, JSON.stringify(jsTask));
  });

  let nLanded = 0;
  let bCurrent = true;
  const loop = model.createPollLoop({
    intervalMs: 0,
    isCurrent: () => bCurrent,
    read: () => client.getImport(ID("4")),
    onChange: () => {
      nLanded += 1;
    },
  });

  const pFirst = loop.tick();
  await new Promise((r) => setTimeout(r, 0));
  check(loop.isInFlight() === true, "第一 tick 真的在途（fetch 已挂起）");
  check(vCalls.length === 1, "第一 tick 只发了一次请求");

  const pSecond = await loop.tick();
  check(pSecond === null, "在途时第二 tick 直接返回 null（被单飞挡住）");
  check(vCalls.length === 1, "在途时不发第二个请求");

  gate.resolve();
  const firstValue = await pFirst;
  check(firstValue !== null && firstValue.import_id === ID("4"), "放行后第一 tick 落地结果");
  check(nLanded === 1, "onChange 只落地一次");
  check(loop.isInFlight() === false, "落地后在途标记清除");

  // 2) 代际失效：在途期间切任务，迟到结果不落地。
  const gate2 = mkDeferred();
  const vCalls2 = [];
  const client2 = mkClient(async () => {
    vCalls2.push(1);
    await gate2.promise;
    return mkFetchRes(200, JSON.stringify(jsTask));
  });
  let nLanded2 = 0;
  let bCurrent2 = true;
  const loop2 = model.createPollLoop({
    intervalMs: 0,
    isCurrent: () => bCurrent2,
    read: () => client2.getImport(ID("4")),
    onChange: () => {
      nLanded2 += 1;
    },
  });
  const p3 = loop2.tick();
  await new Promise((r) => setTimeout(r, 0));
  bCurrent2 = false;
  gate2.resolve();
  const staleValue = await p3;
  check(staleValue === null, "代际失效后的迟到响应不返回给调用方");
  check(nLanded2 === 0, "切任务后迟到响应不写界面");

  // 3) stop()：停止后不再发起新的 tick，且进行中的结果不落地。
  const gate3 = mkDeferred();
  let nRead3 = 0;
  const loop3 = model.createPollLoop({
    intervalMs: 0,
    isCurrent: () => true,
    read: async () => {
      nRead3 += 1;
      await gate3.promise;
      return mkImportTask({ state: "RUNNING", revision: 5 });
    },
    onChange: () => undefined,
  });
  const p4 = loop3.tick();
  await new Promise((r) => setTimeout(r, 0));
  loop3.stop();
  gate3.resolve();
  const afterStop = await p4;
  check(afterStop === null, "stop() 后仍在途的读取不落地");
  const afterStopTick = await loop3.tick();
  check(afterStopTick === null && nRead3 === 1, "stop() 后不再发起新读取");

  // 4) 错误不打断后续 tick。
  let nErr = 0;
  let nOk = 0;
  let nAttempt = 0;
  const loop4 = model.createPollLoop({
    intervalMs: 0,
    isCurrent: () => true,
    read: async () => {
      nAttempt += 1;
      if (nAttempt === 1) throw new Error("boom");
      return mkImportTask({ state: "RUNNING", revision: 4 });
    },
    onChange: () => {
      nOk += 1;
    },
    onError: () => {
      nErr += 1;
    },
  });
  check((await loop4.tick()) === null, "首次读取失败：tick 返回 null");
  check(nErr === 1 && nOk === 0, "失败走 onError，不写界面");
  check((await loop4.tick()) !== null, "下一次 tick 照常工作（单飞未卡死）");

  // 页面确实复用同一实现（组件挂载属 task-9 浏览器验收，这里只证明"没有第二份单飞实现"）。
  // 产品代码按类型标注写成 `createPollLoop<T>(...)`；断言要同时接受泛型与非泛型调用，
  // 而不是为了通过就删掉正向断言。
  // 覆盖 `createPollLoop(`、`createPollLoop<T>(`、`createPollLoop<T[]>(`、`model.createPollLoop<T>(`。
  const kPollLoopCall = /\bcreatePollLoop\s*(?:<[^<>()]*>)?\s*\(/g;
  const countPollLoopCalls = (strSrc) => (strSrc.match(kPollLoopCall) ?? []).length;
  for (const strPage of ["LineageImports.tsx", "LineageImportDetail.tsx"]) {
    const strSrc = readFileSync(join(kRoot, "src/pages/lineage", strPage), "utf8");
    const nCalls = countPollLoopCalls(strSrc);
    check(nCalls >= 1, `${strPage} 的轮询走 model.createPollLoop（找到 ${nCalls} 处调用，含泛型写法）`);
    check(!/let bInFlight/.test(strSrc), `${strPage} 不再自带第二份单飞布尔量`);
    check(!/setInterval\(/.test(strSrc), `${strPage} 不再自建 setInterval 轮询`);
  }
  {
    const strSrc = readFileSync(join(kRoot, "src/pages/lineage/LineageImports.tsx"), "utf8");
    check(
      countPollLoopCalls(strSrc) === 2,
      "维护任务(backfill/rebuild)轮询也有单飞（列表 + 维护两处调用 createPollLoop）",
    );
  }

  // 5) 过滤移出（页面在 onChange 里用 applyPolledTasks 落地）。
  const vLoaded = [
    mkImportTask({ import_id: ID("4"), state: "RUNNING", revision: 2 }),
    mkImportTask({ import_id: ID("5"), state: "RUNNING", revision: 2 }),
  ];
  const vPolled = [
    { ...vLoaded[0], state: "SUCCEEDED", revision: 3 },
    { ...vLoaded[1], state: "RUNNING", revision: 3 },
  ];
  const vAfter = model.applyPolledTasks(vLoaded, vPolled, "RUNNING");
  check(vAfter.length === 1 && vAfter[0].import_id === ID("5"), "终态任务离开 RUNNING 过滤视图");
  check(vAfter[0].revision === 3, "留下的行采用服务端新 revision");
  check(model.applyPolledTasks(vLoaded, vPolled, "").length === 2, "无过滤时终态行保留");

  // 6) revision 不倒退：单飞挡不住"这一轮 vs 分页重读/其他刷新"的晚到旧响应。
  const vNew5 = [mkImportTask({ import_id: ID("4"), state: "RUNNING", revision: 5 })];
  const vOld4 = [mkImportTask({ import_id: ID("4"), state: "RUNNING", revision: 4 })];
  const vKept = model.applyPolledTasks(vNew5, vOld4, "");
  check(vKept.length === 1 && vKept[0].revision === 5, "RUNNING rev5 收到旧 RUNNING rev4：不倒退，保留 rev5");
  check(vKept[0].state === "RUNNING", "被拒绝的旧响应不改状态");

  // 旧 SUCCEEDED 晚到：不能按旧响应的终态把行移出 RUNNING 过滤（应以已载入 rev5 为准）。
  const vOldSucceeded = [mkImportTask({ import_id: ID("4"), state: "SUCCEEDED", revision: 4 })];
  const vStillThere = model.applyPolledTasks(vNew5, vOldSucceeded, "RUNNING");
  check(
    vStillThere.length === 1 && vStillThere[0].revision === 5 && vStillThere[0].state === "RUNNING",
    "RUNNING rev5 收到旧 SUCCEEDED rev4：不误移出 RUNNING 过滤",
  );
  // 对照：同 revision 的 SUCCEEDED（或更新）必须照常移出。
  const vSameRevDone = [{ ...vNew5[0], state: "SUCCEEDED" }];
  check(model.applyPolledTasks(vNew5, vSameRevDone, "RUNNING").length === 0, "同 revision 的终态响应正常移出过滤");
  const vNewer6 = [mkImportTask({ import_id: ID("4"), state: "SUCCEEDED", revision: 6 })];
  check(model.applyPolledTasks(vNew5, vNewer6, "RUNNING").length === 0, "更新 revision 的终态响应正常移出过滤");
  check(
    model.applyPolledTasks(vNew5, vNewer6, "")[0].revision === 6,
    "更新 revision 的非过滤视图正常采用",
  );
}

section("purge 幂等键：只有同一次请求体才复用网络失败保留的 key");
{
  const vCalls = [];
  let bNetFail = true;
  let jsNext = mkFetchRes(200, JSON.stringify({
    schema_version: 1,
    query_id: ID("a"),
    revision: 2,
    purged: true,
    purged_at: "2026-11-17T00:00:00Z",
    reason: "第一次理由",
  }));
  const client = new api.LineageClient({
    endpoint: "https://api.test",
    project: ID("1"),
    fetchImpl: async (strUrl, jsInit) => {
      vCalls.push({ url: String(strUrl), init: jsInit });
      if (bNetFail) throw new TypeError("fetch failed");
      return jsNext;
    },
  });

  // 与 LineageReport.onPurge 相同的键语义：键与请求体一起保存，同体才复用。
  let jsPending = null;
  const submitPurge = async (body) => {
    const strKey =
      jsPending !== null && model.purgeActionBodyEquals(jsPending.body, body)
        ? jsPending.key
        : model.beginLineageAction("purge");
    jsPending = { key: strKey, body };
    try {
      const next = await client.purgeQuery(ID("a"), body, strKey);
      jsPending = null;
      return { ok: true, next };
    } catch (e) {
      if (!model.shouldReuseActionKeyOnError(e)) jsPending = null;
      return { ok: false, e };
    }
  };

  const jsBody1 = { expected_revision: 1, reason: "第一次理由" };
  const r1 = await submitPurge(jsBody1);
  check(r1.ok === false && r1.e.status === 0, "第一次清理网络失败");
  const strKey1 = vCalls.at(-1).init.headers["Idempotency-Key"];
  check(typeof strKey1 === "string" && jsPending !== null && jsPending.key === strKey1, "网络失败后保留键与请求体");

  // 同一次意图的响应丢失：桩恢复成功后再提交，键与 body 都必须保持不变。
  bNetFail = false;
  const r2 = await submitPurge({ ...jsBody1 });
  check(r2.ok === true, "同一请求体重试成功（网络恢复）");
  check(vCalls.at(-1).init.headers["Idempotency-Key"] === strKey1, "同 body 重试复用同一 key（响应丢失不重复清理）");
  const jsRetryBody = JSON.parse(vCalls.at(-1).init.body);
  check(
    jsRetryBody.expected_revision === jsBody1.expected_revision && jsRetryBody.reason === jsBody1.reason,
    "同 body 重试的请求体逐字段不变（指纹一致，服务端才按同一意图重放）",
  );
  check(r2.next.revision === 2, "重试成功返回墓碑");

  // 人工改了理由 = 新意图：必须换新 key，不能拿旧指纹重放。
  bNetFail = true;
  jsPending = null;
  const jsBody2 = { expected_revision: 1, reason: "第一次理由" };
  await submitPurge(jsBody2);
  const strKeyA = vCalls.at(-1).init.headers["Idempotency-Key"];
  const jsBody3 = { expected_revision: 1, reason: "改过的理由" };
  await submitPurge(jsBody3);
  const strKeyB = vCalls.at(-1).init.headers["Idempotency-Key"];
  check(strKeyA !== strKeyB, "reason 改了 → 换新 key（不会按旧指纹重放旧意图）");
  check(JSON.parse(vCalls.at(-1).init.body).reason === "改过的理由", "改过的理由原样发出");

  // revision 因重读而变化，同样是新意图。
  jsPending = null;
  bNetFail = true;
  await submitPurge({ expected_revision: 1, reason: "同一段文字" });
  const strKeyC = vCalls.at(-1).init.headers["Idempotency-Key"];
  await submitPurge({ expected_revision: 3, reason: "同一段文字" });
  check(vCalls.at(-1).init.headers["Idempotency-Key"] !== strKeyC, "revision 变化 → 换新 key");

  // 键比较是逐字段的，不做 trim：前后空格不同也是不同意图。
  check(model.purgeActionBodyEquals({ expected_revision: 1, reason: "a" }, { expected_revision: 1, reason: "a " }) === false, "理由尾随空格不视为同一意图");
  check(model.purgeActionBodyEquals({ expected_revision: 1, reason: "a" }, { expected_revision: 1, reason: "a" }) === true, "完全相同的体才视为同一意图");
  check(model.purgeActionBodyEquals({ expected_revision: 1, reason: "a" }, { expected_revision: 2, reason: "a" }) === false, "revision 不同不是同一意图");
}

section("真实 fetch：maintenance 网络失败复用同一 key，成功后下次是新意图");
{
  const vCalls = [];
  let nAttempt = 0;
  const client = new api.LineageClient({
    endpoint: "https://api.test",
    project: ID("1"),
    fetchImpl: async (strUrl, jsInit) => {
      vCalls.push({ url: String(strUrl), init: jsInit });
      nAttempt += 1;
      if (nAttempt === 1) throw new TypeError("fetch failed");
      return mkFetchRes(202, JSON.stringify({ maintenance_id: ID("7"), kind: "BACKFILL", state: "QUEUED", revision: 1 }));
    },
  });

  // 与 LineageImports.onStartMaintenance 相同的键语义。
  let jsKeyRef = null;
  const start = async (strKind) => {
    const strKey =
      jsKeyRef !== null && jsKeyRef.kind === strKind
        ? jsKeyRef.key
        : model.beginLineageAction(strKind === "BACKFILL" ? "backfill" : "rebuild");
    jsKeyRef = { kind: strKind, key: strKey };
    try {
      const next =
        strKind === "BACKFILL"
          ? await client.createBackfill(strKey)
          : await client.createRebuild("1".repeat(32), strKey);
      jsKeyRef = null;
      return { ok: true, next };
    } catch (e) {
      if (!model.shouldReuseActionKeyOnError(e)) jsKeyRef = null;
      return { ok: false, e };
    }
  };

  const r1 = await start("BACKFILL");
  check(r1.ok === false, "第一次维护请求网络失败");
  const strKey1 = vCalls.at(-1).init.headers["Idempotency-Key"];
  check(typeof strKey1 === "string" && /^web-lineage-backfill-[0-9a-f]+$/.test(strKey1), "维护意图键带用途前缀");

  const r2 = await start("BACKFILL");
  check(r2.ok === true, "重试同一意图成功");
  const strKey2 = vCalls.at(-1).init.headers["Idempotency-Key"];
  check(strKey2 === strKey1, "网络失败后重试复用同一幂等键（服务端不会开第二个任务）");
  check(vCalls.at(-1).url === "https://api.test/v1/lineage/backfills", "backfill 走固定路由");

  const r3 = await start("BACKFILL");
  const strKey3 = vCalls.at(-1).init.headers["Idempotency-Key"];
  check(r3.ok === true && strKey3 !== strKey1, "成功后再次发起是新人工意图（新键，不复用旧任务）");

  // 409 的维护失败不复用键：人需要刷新后重新决定。
  const vConflict = [];
  const conflictClient = new api.LineageClient({
    endpoint: "https://api.test",
    project: ID("1"),
    fetchImpl: async (strUrl, jsInit) => {
      vConflict.push({ url: String(strUrl), init: jsInit });
      return mkFetchRes(409, JSON.stringify({ error: { code: "lineage_revision_conflict", message: "已变化" } }));
    },
  });
  let jsKeyR = { kind: "REBUILD", key: "web-lineage-rebuild-abc" };
  const rebuild = async () => {
    try {
      await conflictClient.createRebuild("1".repeat(32), jsKeyR.key);
      jsKeyR = null;
    } catch (e) {
      if (!model.shouldReuseActionKeyOnError(e)) jsKeyR = null;
    }
  };
  await rebuild();
  check(jsKeyR === null, "409 后清掉维护意图键，下次是新的 CAS 尝试");
}

// ---------------------------------------------------------------------------
// 汇总
// ---------------------------------------------------------------------------

console.log("");
if (nFailed === 0) {
  console.log("全部通过");
  process.exit(0);
} else {
  console.error(`失败 ${nFailed} 项`);
  process.exit(1);
}
