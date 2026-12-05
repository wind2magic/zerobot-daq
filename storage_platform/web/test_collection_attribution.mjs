// Phase 4/5 Web 契约：归属差异审计列表、hold/no_credit 审计与精确纠正端点。
//
// 覆盖：
//   1) difference event/page、watermark/issuer、subject/review 的安全读取；
//   2) registered episode pin / receipt item subject 构造与校验；
//   3) hold/no_credit 审计请求体、supersedes/record_id 校验；
//   4) 分页 stale 重读第一页语义、客户端路径/查询/幂等键/CSRF；
//   5) attribution_enabled 独立闸门、lazy section 与 per-order 观察/报告字段展示；
//   6) attribution_resolve_enabled 闸门、`attribution-corrections` 独立路由；
//      resolve 三枚引用（原始任务/原始执行单/当前生效修订）全部必填；
//      最新 resolved 覆盖 → correction，明确无覆盖 → audit，未知 → blocked；
//      不发送 actual/资格/计数覆盖/自填 support pin。
//   7) attribution_receipt_resolve_enabled 增量闸门：回执 item 的候选
//      resolved 引用从已授权 revision GET 的 orders 派生（无 episode 行也可选）；
//      外层 reported refs 仅对照，服务端按 nested Episode 证据复核；credit
//      仍固定当前生效修订，prior audit 需显式 current pointer。
//
// 运行：node web/test_collection_attribution.mjs
import { strict as assert } from "node:assert";
import { execFileSync } from "node:child_process";
import { mkdtempSync, readdirSync, readFileSync, statSync, writeFileSync } from "node:fs";
import { tmpdir } from "node:os";
import { join } from "node:path";
import { fileURLToPath, pathToFileURL } from "node:url";

const kRoot = new URL(".", import.meta.url).pathname;
const dir = mkdtempSync(join(tmpdir(), "sp-collection-attribution-"));
execFileSync(
  process.execPath,
  [
    fileURLToPath(new URL("./node_modules/typescript/bin/tsc", import.meta.url)),
    new URL("./src/api/client.ts", import.meta.url).pathname,
    new URL("./src/collection/model.ts", import.meta.url).pathname,
    new URL("./src/collection/transferId.ts", import.meta.url).pathname,
    new URL("./src/collection/revisions.ts", import.meta.url).pathname,
    new URL("./src/collection/handover.ts", import.meta.url).pathname,
    new URL("./src/collection/orderLifecycle.ts", import.meta.url).pathname,
    new URL("./src/collection/planSource.ts", import.meta.url).pathname,
    new URL("./src/collection/planFeedback.ts", import.meta.url).pathname,
    new URL("./src/collection/attribution.ts", import.meta.url).pathname,
    new URL("./src/collection/taskApi.ts", import.meta.url).pathname,
    "--outDir", dir,
    "--module", "esnext", "--target", "es2022", "--moduleResolution", "bundler", "--skipLibCheck",
  ],
  { cwd: kRoot, stdio: "inherit" },
);

function rewriteEsmExtensions(strDir) {
  for (const strEntry of readdirSync(strDir)) {
    const strPath = join(strDir, strEntry);
    if (statSync(strPath).isDirectory()) { rewriteEsmExtensions(strPath); continue; }
    if (!strEntry.endsWith(".js")) continue;
    const strSrc = readFileSync(strPath, "utf8");
    const strOut = strSrc.replace(
      /(from\s+|import\()(['"])(\.\.?\/[^'"]+?)(['"])/g,
      (m, p1, q1, spec, q2) => (spec.endsWith(".js") ? m : `${p1}${q1}${spec}.js${q2}`),
    );
    if (strOut !== strSrc) writeFileSync(strPath, strOut);
  }
}
rewriteEsmExtensions(dir);

const findModule = (strDir, strName) => {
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
};
const strClientPath = findModule(dir, "client.js");
const strCollectionDir = join(dir, "collection");
const strAttributionPath = findModule(strCollectionDir, "attribution.js");
const strTaskApiPath = findModule(strCollectionDir, "taskApi.js");
assert.ok(strClientPath !== null && strAttributionPath !== null && strTaskApiPath !== null,
  "未找到编译产物");
const { ApiClient } = await import(pathToFileURL(strClientPath).href);
const A = await import(pathToFileURL(strAttributionPath).href);
const { CollectionTaskApi, probeCapability } = await import(pathToFileURL(strTaskApiPath).href);

let nFailed = 0;
const check = (bCond, strWhat) => {
  if (bCond) console.log(`  ok  ${strWhat}`);
  else { nFailed += 1; console.error(`  FAIL ${strWhat}`); }
};

const kTaskId = "a1b2c3d4e5f60718293a4b5c6d7e8f90";
const kRecordId = "diff-record-20261126-01";
const kEpisodeId = "robot_007/batch-a/attempt-000001";
const kTransferId = "return-20261126-01";
const kSha = "a".repeat(64);

// ---- 1) 列表/事件解析 ----

console.log("差异列表：事件、subject/review、watermark/issuer");
const jsPageRaw = {
  items: [
    {
      kind: "collection_attribution_difference",
      record_id: kRecordId,
      episode_id: kEpisodeId,
      supersedes_record_id: "diff-record-previous",
      content_sha256: "b".repeat(64),
      actor: "owner-1",
      decided_at: "2026-11-26T10:00:00Z",
      subject: { kind: "registered_episode_pin", episode_id: kEpisodeId, source_group_id: null },
      review: { decision: "hold", reason: "等待核对现场交接" },
      actual: null,
    },
    {
      kind: "collection_attribution_difference",
      record_id: "diff-record-2",
      episode_id: "episode-2",
      subject: { kind: "receipt_item", transfer_id: kTransferId, episode_id: "episode-2", item_sha256: kSha },
      review: { decision: "no_credit", reason: "来源范围不一致，仅留审计" },
      actor: "owner-1",
      decided_at: "2026-11-26T10:05:00Z",
    },
  ],
  next_cursor: "cursor-2",
  has_more: true,
  authoritative_watermark: "42",
  issuer: "owner-1",
};
const page = A.readAssignmentDifferencePage(jsPageRaw);
check(page.items.length === 2 && page.next_cursor === "cursor-2" && page.has_more === true,
  "分页 items/next_cursor/has_more");
check(page.authoritative_watermark === "42" && page.issuer === "owner-1",
  "authoritative watermark 与 issuer 原样读取");
check(page.items[0].supersedes_record_id === "diff-record-previous" &&
      page.items[0].content_sha256 === "b".repeat(64) &&
      page.items[0].actor === "owner-1" && page.items[0].decided_at === "2026-11-26T10:00:00Z",
  "record/supersedes/content/actor/time 可审计");
check(page.items[0].subject !== null &&
      page.items[0].subject.kind === "registered_episode_pin" &&
      page.items[0].subject.episode_id === kEpisodeId,
  "registered episode pin subject 读取");
check(page.items[1].subject !== null &&
      page.items[1].subject.kind === "receipt_item" &&
      page.items[1].subject.transfer_id === kTransferId &&
      page.items[1].subject.item_sha256 === kSha,
  "receipt item subject 读取");
check(page.items[0].review.decision === "hold" &&
      page.items[1].review.decision === "no_credit" &&
      page.items[1].review.reason.includes("审计"),
  "review decision/reason 原样读取");
check(A.readAssignmentDifferencePage({ items: [{ record_id: "bad/id" }, null] }).items.length === 0,
  "非法 record_id 条目不进入列表");
check(!A.isAttributionRecordId("bad/id") && A.isAttributionRecordId() === false,
  "attribution record_id 形状拒绝斜杠/空值");

console.log("POST 响应：status/affects_counts/state_version");
const response = A.readRecordDifferenceResponse({
  status: "stored",
  event: jsPageRaw.items[0],
  state_version: 43,
  affects_counts: false,
});
check(response.status === "stored" && response.state_version === 43 &&
      response.affects_counts === false && response.event !== null,
  "记录响应读取 status/event/state_version/affects_counts");
const responseUnknown = A.readRecordDifferenceResponse({ status: "replayed", event: null });
check(responseUnknown.affects_counts === null && responseUnknown.event === null,
  "缺失 affects_counts/event 按未知处理");
check(A.isStaleWatermarkFailure(409) && !A.isStaleWatermarkFailure(200),
  "stale 水位错误识别为 409");

// ---- 2) subject ----

console.log("subject：registered pin / receipt item");
const registered = A.registeredEpisodeSubject(kEpisodeId);
check(registered !== null && registered.kind === "registered_episode_pin" &&
      registered.episode_id === kEpisodeId && registered.source_group_id === "",
  "已登记 episode subject 只含稳定身份");
const registeredWithSource = A.registeredEpisodeSubject(kEpisodeId, kSha);
check(registeredWithSource !== null && registeredWithSource.source_group_id === kSha,
  "可选 source_group_id 保留");
const receiptSubject = A.receiptItemSubject(kTransferId, { episode_id: "episode-2", sha256: kSha });
check(receiptSubject !== null && receiptSubject.kind === "receipt_item" &&
      receiptSubject.transfer_id === kTransferId && receiptSubject.item_sha256 === kSha,
  "真实回执 item subject");
check(A.receiptItemSubject("bad/id", { episode_id: "e", sha256: kSha }) === null,
  "非法 transfer_id 不生成 subject");
check(A.receiptItemSubject(kTransferId, { episode_id: "e", sha256: "bad" }) === null,
  "非法 item SHA 不生成 subject");
check(A.validateAttributionSubject(registered) === "" &&
      A.validateAttributionSubject(receiptSubject) === "",
  "两类 subject 通过客户端校验");
check(A.validateAttributionSubject(null) !== "", "未选择 subject 被拒");
check(A.subjectSummary(receiptSubject).includes(kTransferId), "subject 摘要只描述身份");

// ---- 3) 记录表单/请求体 ----

console.log("记录表单：只允许 hold/no_credit，无 resolve/credit 字段");
const goodForm = {
  record_id: kRecordId,
  supersedes_record_id: "diff-record-previous",
  decision: "hold",
  reason: "等待核对现场交接",
};
check(A.validateDifferenceRecordForm(goodForm, registered).ok, "完整 hold 表单通过");
const noCreditForm = { ...goodForm, decision: "no_credit" };
check(A.validateDifferenceRecordForm(noCreditForm, receiptSubject).ok, "no_credit 表单通过");
check(!A.validateDifferenceRecordForm({ ...goodForm, decision: "resolve" }, registered).ok,
  "resolve 被本地拒绝");
check(!A.validateDifferenceRecordForm({ ...goodForm, record_id: "bad/id" }, registered).ok,
  "非法 record_id 被拒");
check(!A.validateDifferenceRecordForm({ ...goodForm, supersedes_record_id: kRecordId }, registered).ok,
  "supersedes 不能等于 record_id");
check(!A.validateDifferenceRecordForm({ ...goodForm, reason: "" }, registered).ok,
  "缺原因被拒");
check(!A.validateDifferenceRecordForm(goodForm, null).ok, "缺 subject 被拒");
const jsBody = A.buildDifferenceRecordBody(goodForm, registered, 43);
check(jsBody.expected_state_version === 43 && jsBody.record_id === kRecordId &&
      jsBody.supersedes_record_id === "diff-record-previous" &&
      jsBody.review.decision === "hold" && jsBody.review.reason === "等待核对现场交接",
  "记录请求体含 version/record/supersedes/review");
check(JSON.stringify(jsBody.subject) === JSON.stringify({
  kind: "registered_episode_pin", episode_id: kEpisodeId,
}), "registered subject 只发送身份字段，不带空 transfer/item");
const receiptBody = A.buildDifferenceRecordBody(noCreditForm, receiptSubject, 43);
check(JSON.stringify(receiptBody.subject) === JSON.stringify({
  kind: "receipt_item", transfer_id: kTransferId, episode_id: "episode-2", item_sha256: kSha,
}), "receipt subject 只发送 receipt 字段，不带空 source_group_id");
check(!("actual" in jsBody) && !("resolved_task_ref" in jsBody) &&
      !("credit_task_ref" in jsBody), "不发送 actual/resolve/credit 字段");
const noSupersedes = A.buildDifferenceRecordBody({ ...goodForm, supersedes_record_id: "" }, registered, 43);
check(!("supersedes_record_id" in noSupersedes), "空 supersedes 不提交");
check(A.decisionLabel("hold") === "暂缓核对" && A.decisionLabel("no_credit") === "不纳入本次归因",
  "hold/no_credit 文案");
check(A.decisionTone("hold") === "orange" && A.decisionTone("no_credit") === "gray",
  "hold/no_credit 色调");

// ---- 4) 客户端路径/查询/幂等 ----

console.log("客户端：差异列表/记录路径、watermark 查询与幂等");
const calls = [];
globalThis.fetch = async (url, init) => {
  calls.push([url, init]);
  return { ok: true, status: 200, json: async () => ({}) };
};
const client = new ApiClient({
  endpoint: "https://storage.test", project: "p", user: "u", csrfToken: "csrf",
  onCsrfFailed() {}, onUnauthorized() {},
});
const api = new CollectionTaskApi(client);

await api.listAssignmentDifferences(kTaskId, { limit: 50, cursor: "cursor-1", expectedWatermark: "42" });
await api.recordAssignmentDifference(kTaskId, jsBody, "idem-difference");

check(calls.every(([, req]) => req.headers["X-Project-ID"] === "p" && req.credentials === "include"),
  "所有请求绑定当前项目会话");
check(calls[0][0].endsWith(`/v1/collection-tasks/${kTaskId}/assignment-differences?limit=50&cursor=cursor-1&expected_watermark=42`),
  "列表 GET 路径与 limit/cursor/expected_watermark 查询");
check(calls[0][1].headers["Idempotency-Key"] === undefined, "列表 GET 不带幂等键");
check(calls[1][0].endsWith(`/v1/collection-tasks/${kTaskId}/assignment-differences`),
  "记录 POST 路径");
check(calls[1][1].headers["Idempotency-Key"] === "idem-difference" &&
      calls[1][1].headers["X-CSRF-Token"] === "csrf", "记录 POST 带幂等键与 CSRF");
check(JSON.stringify(JSON.parse(calls[1][1].body)) === JSON.stringify(jsBody),
  "记录正文原样发送，无 resolve/credit");
check(calls.length === 2, "只发出上述 2 个请求");

await assert.rejects(api.listAssignmentDifferences("bad"), TypeError);
await assert.rejects(api.listAssignmentDifferences(kTaskId, { limit: 0 }), TypeError);
await assert.rejects(api.recordAssignmentDifference(kTaskId,
  { ...jsBody, review: { decision: "resolve", reason: "x" } }, "k"), TypeError);
await assert.rejects(api.recordAssignmentDifference(kTaskId,
  { ...jsBody, review: { decision: "hold", reason: "" } }, "k"), TypeError);
await assert.rejects(api.recordAssignmentDifference(kTaskId,
  { ...jsBody, record_id: "" }, "k"), TypeError);
check(calls.length === 2, "非法归属调用在本地被拒，不发请求");

// ---- 4b) CV21 resolve 引用/请求体 ----

console.log("CV21 resolve：只从不可变 GET 引用、无自填摘要");
const kTaskRef = { collection_task_id: kTaskId, revision: 1, sha256: "c".repeat(64) };
const kTaskRef2 = { collection_task_id: kTaskId, revision: 2, sha256: "d".repeat(64) };
const kOrderRef = { execution_order_id: "b".repeat(32), revision: 1, sha256: "e".repeat(64) };
const kOtherTaskRef = { collection_task_id: "f".repeat(32), revision: 1, sha256: "a".repeat(64) };
check(A.readExactTaskRef(kTaskRef) !== null && A.isExactTaskRef(kTaskRef),
  "任务固定引用按不可变 GET 形状读取");
check(A.readExactOrderRef(kOrderRef) !== null && A.isExactOrderRef(kOrderRef),
  "执行单固定引用按不可变 GET 形状读取");
check(A.readExactTaskRef({ ...kTaskRef, sha256: "bad" }) === null &&
      A.readExactTaskRef({ collection_task_id: kTaskId, revision: 1 }) === null,
  "自填/缺失摘要的任务引用被拒");
check(A.readExactOrderRef({ ...kOrderRef, execution_order_id: "bad/id" }) === null,
  "非法执行单身份被拒");
check(A.readExactTaskRef(kOrderRef) === null && A.readExactOrderRef(kTaskRef) === null,
  "任务/执行单引用不能互相冒充");

const resolveReviewEvent = {
  ...jsPageRaw.items[0],
  review: {
    decision: "resolve",
    reason: "人工核对历史执行版本",
    resolved_task_ref: kTaskRef,
    resolved_order_ref: kOrderRef,
    credit_task_ref: kTaskRef2,
  },
};
const parsedResolve = A.readAssignmentDifference(resolveReviewEvent);
check(parsedResolve.review.decision === "resolve" &&
      parsedResolve.review.resolved_task_ref?.revision === 1 &&
      parsedResolve.review.resolved_order_ref?.execution_order_id === kOrderRef.execution_order_id &&
      parsedResolve.review.credit_task_ref?.revision === 2,
  "历史 resolve 评审的固定引用可读");

const resolveForm = {
  record_id: kRecordId,
  supersedes_record_id: "diff-record-previous",
  reason: "人工核对历史执行版本，保留原始声明",
  resolved_task_ref: kTaskRef,
  resolved_order_ref: kOrderRef,
  credit_task_ref: kTaskRef2,
};
check(A.validateResolveDifferenceForm(resolveForm, registered, kTaskId, kTaskRef2).ok,
  "完整 resolve 表单通过（原始任务/执行单 + 当前生效修订）");
check(!A.validateResolveDifferenceForm({ ...resolveForm, resolved_task_ref: null }, registered, kTaskId, kTaskRef2).ok,
  "缺原始执行任务被拒");
check(!A.validateResolveDifferenceForm({ ...resolveForm, resolved_task_ref: kOtherTaskRef }, registered, kTaskId, kTaskRef2).ok,
  "原始执行任务跨当前任务被拒");
check(!A.validateResolveDifferenceForm({ ...resolveForm, resolved_order_ref: null }, registered, kTaskId, kTaskRef2).ok,
  "缺原始执行单被拒");
check(!A.validateResolveDifferenceForm({ ...resolveForm, credit_task_ref: null }, registered, kTaskId, kTaskRef2).ok,
  "缺当前生效修订被拒");
check(!A.validateResolveDifferenceForm({ ...resolveForm, credit_task_ref: kTaskRef }, registered, kTaskId, kTaskRef2).ok,
  "credit 不是当前生效修订被拒");
check(!A.validateResolveDifferenceForm({ ...resolveForm, credit_task_ref: kOtherTaskRef }, registered, kTaskId, kTaskRef2).ok,
  "credit 跨当前任务被拒");
check(!A.validateResolveDifferenceForm({ ...resolveForm, reason: "" }, registered, kTaskId, kTaskRef2).ok,
  "resolve 缺原因被拒");

const resolveBody = A.buildResolveCorrectionBody(resolveForm, registered, 43);
check(resolveBody !== null && resolveBody.review.decision === "resolve" &&
      resolveBody.review.reason === resolveForm.reason &&
      JSON.stringify(resolveBody.review.resolved_task_ref) === JSON.stringify(kTaskRef) &&
      JSON.stringify(resolveBody.review.resolved_order_ref) === JSON.stringify(kOrderRef) &&
      JSON.stringify(resolveBody.review.credit_task_ref) === JSON.stringify(kTaskRef2),
  "resolve 请求体包含原始任务/执行单与当前生效修订，全部必填");
check(resolveBody !== null && !("actual" in resolveBody) && !("support_pins" in resolveBody),
  "resolve 不提交 actual 或自填 support pin");
check(A.buildResolveCorrectionBody(
  { ...resolveForm, resolved_order_ref: { ...kOrderRef, sha256: "bad" } }, registered, 43) === null,
  "摘要不完整的原始执行单不生成纠正请求体");
check(A.buildResolveCorrectionBody(
  { ...resolveForm, credit_task_ref: { ...kTaskRef2, sha256: "bad" } }, registered, 43) === null,
  "摘要不完整的当前生效修订不生成纠正请求体");

console.log("CV21 纠正路由：最新 resolved 覆盖 → correction；无覆盖 → audit；未知 → blocked");
const routeNone = A.selectDifferenceWriteRoute("hold", { status: "none" });
const routeResolved = A.selectDifferenceWriteRoute("no_credit", {
  status: "resolved", record_id: "prior-resolve-1",
});
const routeUnknown = A.selectDifferenceWriteRoute("hold", {
  status: "unknown", reason: "缺少 attribution_overlay",
});
check(routeNone.route === "audit", "明确无 resolved 覆盖时 hold 走审计端点");
check(routeResolved.route === "correction" &&
      routeResolved.prior_resolved_record_id === "prior-resolve-1",
  "存在最新 resolved 覆盖时 no_credit 走纠正端点并固定 supersedes");
check(routeUnknown.route === "blocked" && routeUnknown.reason.includes("attribution_overlay"),
  "覆盖未知时阻塞，不推断为 audit");
check(A.selectDifferenceWriteRoute("hold", null).route === "blocked",
  "缺少覆盖表示时阻塞");
check(A.selectDifferenceWriteRoute("resolve", { status: "unknown", reason: "x" }).route === "correction",
  "resolve 不依赖已存覆盖仍走 correction");

check(A.readLatestOverlayFromEpisode({
  attribution_current: { status: "resolved", record_id: "prior-resolve-1" },
}).status === "resolved", "attribution_current resolved + record_id 读取为 resolved");
check(A.readLatestOverlayFromEpisode({ attribution_current: null }).status === "none",
  "attribution_current=null 读取为无覆盖（audit 端点）");
check(A.readLatestOverlayFromEpisode({
  attribution_current: { status: "no_credit", record_id: "prior-no-credit" },
}).status === "none", "attribution_current no_credit 读取为无 resolved 覆盖");
check(A.readLatestOverlayFromEpisode({
  attribution_current: { status: "resolved" },
}).status === "unknown", "resolved 覆盖缺 record_id 时为 unknown");
check(A.readLatestOverlayFromEpisode({
  attribution_current: { status: "weird" },
}).status === "unknown", "未知覆盖状态为 unknown，不推断");
check(A.readLatestOverlayFromEpisode({
  attribution_overlay: true, credit_record_id: "prior-resolve-1",
}).status === "resolved", "旧 attribution_overlay + credit_record_id 仍可读");
check(A.readLatestOverlayFromEpisode({}).status === "unknown",
  "缺少归属投影字段时为 unknown");
const originalRefs = A.readOriginalRefsFromRecord({
  collection_task_ref: kTaskRef,
  execution_order_ref: kOrderRef,
});
check(originalRefs.task_ref?.revision === 1 &&
      originalRefs.order_ref?.execution_order_id === kOrderRef.execution_order_id,
  "原始执行引用只从显式 collection_task_ref/execution_order_ref 读取");
check(A.readOriginalRefsFromRecord({}).task_ref === null &&
      A.readOriginalRefsFromRecord({}).order_ref === null,
  "缺原始引用时不构造");
check(A.readOriginalRefsFromRecord({
  attribution_overlay: true,
  collection_task_ref: kTaskRef,
  execution_order_ref: kOrderRef,
}).task_ref?.revision === 1,
  "覆盖行显式 collection_task_ref 是原始执行引用，不是当前 credit 目标");
check(A.readOriginalRefsFromRecord({
  attribution_current: {
    status: "resolved",
    credit_task_ref: kTaskRef2,
  },
  collection_task_ref: kTaskRef,
}).task_ref?.revision === 1,
  "attribution_current.credit_task_ref 不会被当作原始执行任务");

const declineBody = A.buildDeclineCorrectionBody(
  { record_id: "decline-1", decision: "no_credit", reason: "撤销当前归属信用" },
  registered, 43, "prior-resolve-1");
check(declineBody !== null && declineBody.supersedes_record_id === "prior-resolve-1" &&
      declineBody.review.decision === "no_credit",
  "hold/no_credit 纠正请求体固定最新 resolved 记录");
check(A.buildDeclineCorrectionBody(
  { record_id: "decline-1", decision: "no_credit", reason: "撤销" },
  registered, 43, "") === null,
  "缺最新 resolved 记录时不生成纠正请求体");

console.log("CV21 能力闸门：attribution_resolve_enabled");
check(A.isAttributionResolveEnabled({ attribution_enabled: true, attribution_resolve_enabled: true }),
  "resolve 仅在显式同时开启时可用");
check(!A.isAttributionResolveEnabled({ attribution_enabled: true, attribution_resolve_enabled: false }),
  "attribution_resolve_enabled=false 时保持审计模式");
check(!A.isAttributionResolveEnabled({ attribution_resolve_enabled: true }),
  "缺 attribution_enabled 时不开放 resolve");

const nCallsBeforeResolve = calls.length;
await assert.rejects(api.recordAssignmentDifference(kTaskId, resolveBody, "k"), TypeError);
check(calls.length === nCallsBeforeResolve, "审计端点本地拒绝 resolve，不发请求");
await api.recordAttributionCorrection(kTaskId, resolveBody, "idem-correction-resolve");
check(calls.length === nCallsBeforeResolve + 1, "合法 resolve 只发一次 correction POST");
check(calls[nCallsBeforeResolve][0].endsWith(`/v1/collection-tasks/${kTaskId}/attribution-corrections`) &&
      calls[nCallsBeforeResolve][1].headers["Idempotency-Key"] === "idem-correction-resolve",
  "resolve 使用 attribution-corrections 路径与幂等键");
check(JSON.parse(calls[nCallsBeforeResolve][1].body).review.decision === "resolve",
  "correction 正文包含 review.decision=resolve");

await api.recordAttributionCorrection(kTaskId, declineBody, "idem-correction-decline");
check(calls.length === nCallsBeforeResolve + 2 && calls[nCallsBeforeResolve + 1][0]
  .endsWith(`/v1/collection-tasks/${kTaskId}/attribution-corrections`),
  "hold/no_credit 撤销也走同一 correction 路径");
check(JSON.parse(calls[nCallsBeforeResolve + 1][1].body).supersedes_record_id === "prior-resolve-1",
  "撤销正文固定最新 resolved 记录");

await assert.rejects(api.recordAttributionCorrection(kTaskId,
  { ...resolveBody, review: { ...resolveBody.review, resolved_task_ref: kOtherTaskRef } }, "k"), TypeError);
await assert.rejects(api.recordAttributionCorrection(kTaskId,
  { ...resolveBody, review: { ...resolveBody.review, resolved_order_ref: null } }, "k"), TypeError);
await assert.rejects(api.recordAttributionCorrection(kTaskId,
  { ...resolveBody, review: { ...resolveBody.review, credit_task_ref: kOtherTaskRef } }, "k"), TypeError);
await assert.rejects(api.recordAttributionCorrection(kTaskId,
  { ...declineBody, supersedes_record_id: undefined }, "k"), TypeError);
check(calls.length === nCallsBeforeResolve + 2, "非法 correction 在本地被拒，不发请求");


// ---- 4c) 回执 item resolve：证据 pin 来自 revision GET，不采信外层上报 ----

console.log("CV21+ 回执 resolve：revision GET 证据 pin / 外层 reported 分离");
const kWrongOrderRef = {
  execution_order_id: "9".repeat(32), revision: 1, sha256: "f".repeat(64),
};
const kReceiptRaw = {
  collection_task_ref: kTaskRef,
  execution_order_ref: kWrongOrderRef,
};
const reportedRefs = A.readOriginalRefsFromRecord(kReceiptRaw);
check(reportedRefs.task_ref?.revision === 1 &&
      reportedRefs.order_ref?.execution_order_id === kWrongOrderRef.execution_order_id,
  "外层回执 reported refs 可单独读取（仅对照）");
const kRevisionDetail = {
  revision: 1,
  ref: kTaskRef,
  orders: [{ execution_order_id: kOrderRef.execution_order_id, ref: kOrderRef }],
  episodes: [],
};
check(A.readReceiptEpisodeOrderId(kRevisionDetail, "episode-2") === "",
  "无 episode 登记行时不预选执行单");
const candidateRefs = A.readReceiptCandidateRefsFromRevisionDetail(
  kRevisionDetail, kOrderRef.execution_order_id);
check(candidateRefs.task_ref?.revision === 1 &&
      candidateRefs.order_ref?.execution_order_id === kOrderRef.execution_order_id,
  "候选原始执行单来自 revision GET 的 orders（无需 episode 行）");
check(candidateRefs.order_ref?.execution_order_id !== reportedRefs.order_ref?.execution_order_id,
  "外层写错的执行单不会进入候选 resolved 引用");
check(A.readReceiptCandidateRefsFromRevisionDetail(kRevisionDetail, "missing-order").order_ref === null,
  "未选择的执行单不构造固定引用");

const kEpisodeRevisionDetail = {
  ...kRevisionDetail,
  episodes: [{ episode_id: "episode-2", execution_order_id: kOrderRef.execution_order_id }],
};
check(A.readReceiptEpisodeOrderId(kEpisodeRevisionDetail, "episode-2") === kOrderRef.execution_order_id,
  "已有 episode 登记行时可按行预选执行单");
check(A.readReceiptEpisodeOrderId(kEpisodeRevisionDetail, "missing-episode") === "",
  "找不到 episode 行时不猜预选执行单");

const receiptResolveForm = {
  record_id: "receipt-resolve-1",
  supersedes_record_id: "",
  reason: "回执证据 pin 与原始执行单精确一致",
  resolved_task_ref: candidateRefs.task_ref,
  resolved_order_ref: candidateRefs.order_ref,
  credit_task_ref: kTaskRef2,
};
check(A.validateResolveDifferenceForm(receiptResolveForm, receiptSubject, kTaskId, kTaskRef2).ok,
  "回执 resolve 表单通过：候选任务/执行单 + 当前生效修订");
const receiptResolveBody = A.buildResolveCorrectionBody(receiptResolveForm, receiptSubject, 43);
check(receiptResolveBody !== null &&
      receiptResolveBody.review.resolved_task_ref.revision === 1 &&
      receiptResolveBody.review.resolved_order_ref.execution_order_id === kOrderRef.execution_order_id &&
      receiptResolveBody.review.credit_task_ref.revision === 2,
  "回执 resolve 请求体使用候选 server refs，credit 固定当前生效修订");
check(receiptResolveBody !== null &&
      receiptResolveBody.review.resolved_order_ref.execution_order_id !== kWrongOrderRef.execution_order_id,
  "回执 resolve 不提交外层上报的写错执行单");

check(A.readAttributionCurrentPointer({
  attribution_current: { status: "hold", record_id: "prior-audit-1" },
})?.record_id === "prior-audit-1",
  "prior hold/no_credit 也暴露服务端 current pointer");
check(A.readAttributionCurrentPointer({ attribution_current: null }) === null,
  "无 current pointer 时不声明 predecessor");
const kServerAdvanced = {
  attribution_current: { status: "hold", record_id: "server-current-2" },
};
check(A.selectLatestOverlay(kServerAdvanced, "session-resolve-1").status === "none",
  "服务端 known current 优先于旧 session resolved");
check(A.selectRequiredSupersedes(kServerAdvanced, "session-resolve-1") === "server-current-2",
  "服务端 known current 作为显式 predecessor，不沿用旧 session");
const kServerResolved = {
  attribution_current: { status: "resolved", record_id: "server-resolved-2" },
};
check(A.selectLatestOverlay(kServerResolved, "session-resolve-1").record_id === "server-resolved-2" &&
      A.selectRequiredSupersedes(kServerResolved, "session-resolve-1") === "server-resolved-2",
  "服务端 resolved current 覆盖旧 session 记录");
check(A.selectLatestOverlay({ attribution_current: null }, "session-resolve-1").status === "none" &&
      A.selectRequiredSupersedes({ attribution_current: null }, "session-resolve-1") === "",
  "服务端明确无 current 时不回退旧 session");
check(A.selectLatestOverlay({}, "session-resolve-1").record_id === "session-resolve-1" &&
      A.selectRequiredSupersedes({}, "session-resolve-1") === "session-resolve-1",
  "仅在无 active 投影字段时回退本会话 resolved");
check(A.selectDifferenceWriteRoute("hold", { status: "unknown", reason: "无投影" }, false).route === "blocked",
  "通用模式：未知覆盖仍 deny-by-default 阻塞");
check(A.selectDifferenceWriteRoute("hold", { status: "unknown", reason: "无投影" }, true).route === "audit",
  "回执模式：无服务端投影时 hold/no_credit 允许审计端点且不推断覆盖");
check(A.selectDifferenceWriteRoute("no_credit", { status: "resolved", record_id: "prior-resolve-1" }, true)
  .prior_resolved_record_id === "prior-resolve-1",
  "回执模式：已 resolved 覆盖仍固定 prior resolved 记录");

check(A.isAttributionReceiptResolveEnabled({
  attribution_enabled: true, attribution_receipt_resolve_enabled: true,
}), "回执 resolve 仅在显式 attribution_receipt_resolve_enabled 时开放");
check(!A.isAttributionReceiptResolveEnabled({
  attribution_enabled: true, attribution_resolve_enabled: true,
}), "通用 attribution_resolve_enabled 不能冒充回执 resolve");
check(!A.isAttributionReceiptResolveEnabled({
  attribution_receipt_resolve_enabled: true,
}), "缺 attribution_enabled 时不开放回执 resolve");
check(!A.isAttributionReceiptResolveEnabled(null) &&
      !A.isAttributionReceiptResolveEnabled({ attribution_enabled: true }),
  "回执 resolve capability 缺省时 deny-by-default");

console.log("能力闸门：attribution_enabled 独立");
for (const [jsBody, bExpect] of [
  [{ enabled: false, attribution_enabled: true }, true],
  [{ attribution_enabled: true }, true],
  [{ attribution_enabled: "true" }, false],
  [{ attribution_enabled: false, attribution_resolve_enabled: false }, false],
  [{}, false],
]) {
  globalThis.fetch = async () => ({ ok: true, status: 200, json: async () => jsBody });
  check(await probeCapability(client) === bExpect, `能力响应 ${JSON.stringify(jsBody)} → ${bExpect}`);
}

console.log("页面/组件：lazy gate、CV21 resolve 闸门、per-order 观察/报告字段");
const strPage = readFileSync(new URL("./src/pages/CollectionTask.tsx", import.meta.url), "utf8");
const strSection = readFileSync(new URL("./src/collection/AttributionDifferencesSection.tsx", import.meta.url), "utf8");
const strTaskApi = readFileSync(new URL("./src/collection/taskApi.ts", import.meta.url), "utf8");
const strModel = readFileSync(new URL("./src/collection/model.ts", import.meta.url), "utf8");
check(/lazy\(\(\)\s*=>\s*import\("\.\.\/collection\/AttributionDifferencesSection"\)\)/.test(strPage),
  "归属差异 section 通过 React.lazy 独立加载");
check(/attribution_enabled\s*===\s*true/.test(strPage) && /<AttributionDifferencesSection/.test(strPage),
  "页面按 attribution_enabled === true 渲染");
check(/attribution_resolve_enabled\?: boolean/.test(strModel),
  "能力类型保留 attribution_resolve_enabled");
check(/attribution_current\?:/.test(strModel) && /attribution_effective\?:/.test(strModel),
  "Episode 类型包含 attribution_current/attribution_effective 投影");
check(/attribution_current\?\.status === "resolved"/.test(strPage) &&
      /attribution_effective\?\.credited === true/.test(strPage),
  "当前详情行按服务端投影展示最新归属覆盖");
check(/selectLatestOverlay\(/.test(strSection) &&
      /attribution_current\?:/.test(strModel),
  "页面读取服务端 attribution_current 投影而非推断列表顺序");
check(/const bAttributionResolveEnabled = bAttributionEnabled &&[\s\S]{0,80}attribution_resolve_enabled === true/.test(strPage) &&
      /bResolveEnabled=\{bAttributionResolveEnabled\}/.test(strPage),
  "页面独立按 attribution_resolve_enabled 传入 resolve 闸门");
check(/attribution_receipt_resolve_enabled\?: boolean/.test(strModel),
  "能力类型保留 attribution_receipt_resolve_enabled");
check(/const bAttributionReceiptResolveEnabled = bAttributionEnabled &&[\s\S]{0,120}attribution_receipt_resolve_enabled === true/.test(strPage) &&
      /bReceiptResolveEnabled=\{bAttributionReceiptResolveEnabled\}/.test(strPage),
  "页面独立按 attribution_receipt_resolve_enabled 传入回执 resolve 闸门");
check(/readReceiptCandidateRefsFromRevisionDetail\(/.test(strSection) &&
      /readReceiptEpisodeOrderId\(/.test(strSection) &&
      /attribution-receipt-revision/.test(strSection) &&
      /attribution-receipt-order/.test(strSection) &&
      /attribution-receipt-reported/.test(strSection),
  "回执 resolve 从 revision GET 选择候选任务/执行单，并单独展示外层 reported refs");
check(/外层回执上报/.test(strSection) && /support_pin_missing/.test(strSection) &&
      /候选原始执行单/.test(strSection),
  "UI 标明外层上报仅对照、候选不等于确认，并展示服务端证据 pin 不匹配错误");
check(/selectRequiredSupersedes\(/.test(strSection) &&
      /strRequiredSupersedes/.test(strSection),
  "回执追加使用服务端 current pointer 作为显式 predecessor");
check(/bReceiptResolveEnabled/.test(strSection) &&
      !/recordAttributionCorrection\(.*optReceipt/.test(strSection),
  "回执 resolve 走独立能力闸门，不直接提交回执 raw");
check(/\{bResolveAvailable && <option value="resolve">/.test(strSection),
  "resolve 选项只在当前 subject 模式能力可用时出现");
check(/bResolveAvailable && form\.decision === "resolve"/.test(strSection) &&
      /validateDifferenceRecordForm\(effectiveForm, subject\)/.test(strSection),
  "能力关闭时仍走原有 hold/no_credit 审计校验");
check(/记录 hold \/ no_credit \/ resolve/.test(strSection) &&
      /记录 hold \/ no_credit/.test(strSection),
  "表单标题按能力切换，不改变审计默认文案");
const nResolveStart = strSection.indexOf("写入端点与最新覆盖");
const nResolveEnd = strSection.indexOf("评审原因", nResolveStart);
const strResolveBlock = nResolveStart >= 0 && nResolveEnd > nResolveStart
  ? strSection.slice(nResolveStart, nResolveEnd) : "";
check(strResolveBlock !== "" && !/<input\b/.test(strResolveBlock) &&
      !/<select\b/.test(strResolveBlock),
  "resolve 引用只读展示，不提供手填输入或任意修订选择");
check(/readOriginalRefsFromRecord\(/.test(strSection) &&
      /selectLatestOverlay\(/.test(strSection),
  "原始引用与最新覆盖只从显式记录字段读取");
check(/listRevisions\(strTask\)/.test(strSection) &&
      /selectOriginalRevision\(/.test(strSection) &&
      /readOriginalRefsFromRevisionDetail\(/.test(strSection) &&
      !/credit-target/.test(strSection),
  "原始 episode 可从 revision 历史选择，但 credit 仍固定当前生效修订，无 credit 目标选择");
check(/attribution-original-task-ref/.test(strSection) &&
      /attribution-original-order-ref/.test(strSection) &&
      /attribution-current-credit-ref/.test(strSection),
  "原始任务/原始执行单/当前生效修订以只读引用展示");
check(/selectDifferenceWriteRoute\(form\.decision, latestOverlay, bReceiptResolve\)/.test(strSection) &&
      /writeRoute\.route === "blocked"/.test(strSection),
  "hold/no_credit 按最新覆盖选择端点，回执模式未知时仍不推断覆盖");
check(/attribution-corrections/.test(strSection) &&
      /recordAttributionCorrection\(/.test(strSection),
  "resolve/撤销使用独立 correction 端点");
check(/attribution-corrections/.test(strTaskApi) &&
      /审计端点只接受 hold \/ no_credit/.test(strTaskApi),
  "客户端分离审计与纠正端点");
check(/原始执行任务|原始执行单/.test(strSection) && /当前生效修订/.test(strSection) &&
      /不能选择其他 later\/same 修订/.test(strSection),
  "UI 标注原始/当前引用语义，不提供 later/same 选择");
check(/不改原执行单|不改写原始采集声明/.test(strSection) && /实际 QC/.test(strSection),
  "UI 明确人工纠正不改原执行单、不决定实际 QC");
check(/affects_counts/.test(strSection),
  "affects_counts 按服务端返回值展示");
check(!/support_pins/.test(strSection),
  "本页不提交自填 verified support pin（后端 wire 未确认）");
check(/resolve\/credit 入口未开放/.test(strSection),
  "能力关闭时仍明确 resolve/credit 未开放且不声称计数变化");
check(/observed_attempt_count/.test(strPage) && /reported_attempt_count/.test(strPage) &&
      /remaining_allocated_count/.test(strPage) && /coverage/.test(strPage),
  "执行单展示平台观察/执行方报告/覆盖/剩余分配的暴露字段");
check(/不推算现场工作|不据此建议补派/.test(strPage), "不猜测现场工作或给补派建议");

console.log(nFailed === 0 ? "\n全部通过" : `\n存在失败：${nFailed} 项`);
process.exit(nFailed === 0 ? 0 : 1);
