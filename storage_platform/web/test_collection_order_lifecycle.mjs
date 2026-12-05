// 执行单生命周期（Phase 2B）的纯逻辑与客户端契约。
//
// 覆盖：
//   1) 替换链解析：旧单真实状态、superseded、cancel_status/request_id；
//   2) 替换/取消请求/取消确认表单与请求体（执行单 id 只在路径，旧 ref 在正文）；
//   3) 真实 cancel_received 事件可用性：缺 cancel_request_id/未持久化/请求不匹配；
//   4) ApiClient 路径、幂等键、CSRF 与本地拒绝；
//   5) capability order_lifecycle_enabled 独立闸门与页面懒加载。
//
// 运行：node web/test_collection_order_lifecycle.mjs
import { strict as assert } from "node:assert";
import { execFileSync } from "node:child_process";
import { existsSync, mkdtempSync, readdirSync, readFileSync, statSync, writeFileSync } from "node:fs";
import { tmpdir } from "node:os";
import { join } from "node:path";
import { fileURLToPath, pathToFileURL } from "node:url";

const kRoot = new URL(".", import.meta.url).pathname;
const dir = mkdtempSync(join(tmpdir(), "sp-collection-order-lifecycle-"));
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
const strOrderPath = findModule(strCollectionDir, "orderLifecycle.js");
const strHandoverPath = findModule(strCollectionDir, "handover.js");
const strTaskApiPath = findModule(strCollectionDir, "taskApi.js");
const strModelPath = join(strCollectionDir, "model.js");
assert.ok(strClientPath !== null && strOrderPath !== null && strHandoverPath !== null && strTaskApiPath !== null &&
  existsSync(strModelPath), "未找到编译产物");
const { ApiClient } = await import(pathToFileURL(strClientPath).href);
const O = await import(pathToFileURL(strOrderPath).href);
const H = await import(pathToFileURL(strHandoverPath).href);
const M = await import(pathToFileURL(strModelPath).href);
const { CollectionTaskApi, probeCapability } = await import(pathToFileURL(strTaskApiPath).href);

let nFailed = 0;
const check = (bCond, strWhat) => {
  if (bCond) console.log(`  ok  ${strWhat}`);
  else { nFailed += 1; console.error(`  FAIL ${strWhat}`); }
};

const kTaskId = "a1b2c3d4e5f60718293a4b5c6d7e8f90";
const kOldOrder = "0".repeat(31) + "1";
const kNewOrder = "0".repeat(31) + "2";
const kRequestId = "cancel-request-20261126_01";
const kOldRef = { execution_order_id: kOldOrder, revision: 1, sha256: "a".repeat(64) };
const kNewRef = { execution_order_id: kNewOrder, revision: 2, sha256: "b".repeat(64) };
const kTaskRef = { collection_task_id: kTaskId, revision: 2, sha256: "c".repeat(64) };

// ---- 1) 替换链 ----

console.log("替换链：旧单状态、superseded 与取消状态");
const jsListRaw = {
  collection_task_id: kTaskId,
  execution_order_id: kOldOrder,
  items: [
    {
      execution_order_id: kOldOrder, ref: kOldRef, task_revision: 1, status: "open",
      superseded: true, cancel_status: "requested", cancel_request_id: kRequestId,
      operator_id: "old-op", robot_id: "old-robot", allocated_count: 2,
      planned_start_at: "2026-11-26T08:00:00Z", planned_end_at: null,
      created_at: "2026-11-26T07:00:00Z",
      supersedes: null, supersedes_order_id: "", change_reason: "initial",
      disposition: null, state_version: 5,
    },
    {
      execution_order_id: kNewOrder, ref: kNewRef, task_revision: 2, status: "cancelled",
      superseded: false, cancel_status: "confirmed", cancel_request_id: kRequestId,
      operator_id: "new-op", robot_id: "new-robot", allocated_count: 3,
      planned_start_at: null, planned_end_at: "2026-11-26T12:00:00Z",
      created_at: "2026-11-26T09:00:00Z",
      supersedes: kOldRef, supersedes_order_id: kOldOrder, change_reason: "换机器人",
      disposition: "cancel_confirmed", state_version: 9,
      observed_attempt_count: 4,
      reported_attempt_count: 3,
      reported_saved_count: 2,
      coverage: "partial",
      reported_at: "2026-11-26T11:00:00Z",
      report_record_id: "robot-one/recorder/report/1",
      remaining_allocated_count: 0,
    },
  ],
};
const list = O.readOrderRevisionList(jsListRaw);
check(list.collection_task_id === kTaskId && list.execution_order_id === kOldOrder &&
      list.items.length === 2, "替换链外壳与条目读取");
check(list.items[0].execution_order_id === kOldOrder && list.items[0].superseded === true,
  "旧单真实保留并标记已被替换");
check(list.items[0].ref !== null && list.items[0].ref.execution_order_id === kOldOrder &&
      list.items[0].ref.sha256 === kOldRef.sha256, "旧单固定引用按对象读取");
check(list.items[0].cancel_status === "requested" && list.items[0].cancel_request_id === kRequestId,
  "待确认取消与 request_id 可读取");
check(list.items[1].supersedes_order_id === kOldOrder && list.items[1].supersedes !== null &&
      list.items[1].supersedes.sha256 === kOldRef.sha256, "替换单引用旧单固定引用");
check(list.items[1].cancel_status === "confirmed" && list.items[1].disposition === "cancel_confirmed",
  "取消已确认状态与旧处置字段可读取");
check(list.items[0].reported_attempt_count === null &&
      list.items[0].reported_saved_count === null &&
      list.items[0].coverage === "" &&
      list.items[0].reported_at === "" &&
      list.items[0].report_record_id === "",
  "缺报告的执行单字段保持 null/空，不变成 0");
check(list.items[1].reported_attempt_count === 3 &&
      list.items[1].reported_saved_count === 2 &&
      list.items[1].coverage === "partial" &&
      list.items[1].reported_at === "2026-11-26T11:00:00Z" &&
      list.items[1].report_record_id === "robot-one/recorder/report/1",
  "执行方报告尝试/保存/覆盖/时间/记录身份可读取");
check(list.items[1].observed_attempt_count === 4 &&
      list.items[1].reported_attempt_count === 3 &&
      list.items[1].reported_saved_count === 2,
  "平台观察与执行方报告保持独立列");
check(M.countText(list.items[0].reported_saved_count) === "未知" &&
      M.countText(0) === "0",
  "null 报告保存显示未知，显式 0 仍显示 0");
check(M.coverageText("complete").includes("完整") &&
      M.coverageText("partial").includes("部分") &&
      M.coverageText("unknown").includes("未知") &&
      M.coverageText("") === "未知" &&
      M.coverageText("weird") === "weird",
  "覆盖文案区分完整/部分/未知，未知码原样");
check(O.readOrderRevisionList({ items: [{ execution_order_id: "" }, null, { execution_order_id: kNewOrder }] })
      .items.length === 1, "空/畸形条目安全丢弃");
check(O.isOrderId(kOldOrder) && !O.isOrderId("bad/id") && !O.isOrderId("a".repeat(31)),
  "执行单精确 pin 按 32 位小写十六进制校验");

console.log("生命周期状态文案：待确认取消 vs 取消已确认");
check(O.orderLifecycleStatusLabel(list.items[0]) === "待确认取消", "requested 显示待确认取消");
check(O.orderLifecycleStatusLabel({
  status: "open", disposition: "", cancel_status: "requested", cancel_request_id: "",
}) === "待确认取消（缺少 request_id，不能确认）", "缺 request_id 明确不能确认");
check(O.orderLifecycleStatusLabel(list.items[1]) === "取消已确认", "confirmed 显示取消已确认");
check(O.orderLifecycleStatusLabel({
  status: "cancelled", disposition: "cancel_unconfirmed", cancel_status: "none", cancel_request_id: "",
}) === "待确认取消", "旧人工取消未确认不被说成已确认");
check(O.cancelStatusLabel("requested", kRequestId) === "待确认取消" &&
      O.cancelStatusLabel("confirmed") === "取消已确认" &&
      O.cancelStatusLabel("weird") === "weird", "取消状态已知中文、未知原样");
check(O.orderBaseStatusLabel({ status: "closed", disposition: "reported_done" }) === "已报告结束" &&
      O.orderBaseStatusLabel({ status: "cancelled", disposition: "cancel_confirmed" }) === "已取消",
  "执行单自身状态与取消状态分开显示");
check(O.orderBaseStatusLabel({ status: "cancelled", disposition: "cancel_unconfirmed" }) === "待确认取消",
  "旧人工取消失败仍显示待确认");

console.log("取消请求闸门：open 与迁移 cancelled + cancel_unconfirmed");
const jsLegacyItem = O.readOrderRevisionItem({
  execution_order_id: kOldOrder,
  ref: kOldRef,
  task_revision: 1,
  status: "cancelled",
  disposition: "cancel_unconfirmed",
  cancel_status: "none",
  operator_id: "old-op",
  robot_id: "old-robot",
  allocated_count: 1,
});
check(jsLegacyItem.status === "cancelled" &&
      jsLegacyItem.disposition === "cancel_unconfirmed" &&
      jsLegacyItem.cancel_status === "none",
  "OrderRevisionItem 读取后端 disposition/cancel_status 投影");
check(O.isLegacyUnconfirmedCancellation(jsLegacyItem),
  "识别迁移遗留的未确认取消组合");
const jsLegacyGate = O.cancelRequestGate(jsLegacyItem, true);
check(jsLegacyGate.allowed && jsLegacyGate.continuation,
  "cancelled + cancel_unconfirmed + cancel_status=none 允许继续登记取消请求");
check(O.kLegacyCancelContinuationNotice.includes("继续") &&
      O.kLegacyCancelContinuationNotice.includes("不代表机器人已停止") &&
      O.kLegacyCancelContinuationNotice.includes("不是取消已确认"),
  "继续请求文案明确未确认取消且不声称设备停止");
const jsOpenGate = O.cancelRequestGate({
  status: "open", disposition: "", cancel_status: "none", ref: kOldRef,
}, true);
check(jsOpenGate.allowed && !jsOpenGate.continuation,
  "open + cancel_status=none 执行单仍允许普通取消请求");
check(!O.cancelRequestGate(jsLegacyItem, false).allowed,
  "不可写状态下不允许登记取消请求");
check(!O.cancelRequestGate({ ...jsLegacyItem, ref: null }, true).allowed,
  "缺少精确固定引用时不允许登记取消请求");
check(!O.cancelRequestGate({ ...jsLegacyItem, cancel_status: "requested" }, true).allowed &&
      !O.cancelRequestGate({ ...jsLegacyItem, cancel_status: "confirmed" }, true).allowed,
  "已有取消请求或已确认时不允许再次请求");
check(!O.cancelRequestGate({ ...jsLegacyItem, disposition: "cancel_confirmed" }, true).allowed,
  "cancelled + cancel_confirmed 不允许请求");
check(!O.cancelRequestGate({
  status: "closed", disposition: "reported_done", cancel_status: "none", ref: kOldRef,
}, true).allowed,
  "其他 closed/reported_done 执行单不允许请求");
check(!O.cancelRequestGate(null, true).allowed,
  "未选择执行单时不允许请求");

// ---- 2) 表单与请求体 ----

console.log("替换执行单：旧 ref 在正文、执行单 id 只在路径");
const reviseForm = O.orderReviseFormFrom(list.items[1]);
check(reviseForm.operator_id === "new-op" && reviseForm.allocated_count === 3 &&
      reviseForm.reason === "", "替换表单从真实旧单预填字段但原因保持空");
check(O.validateOrderReviseForm(reviseForm).ok === false, "缺替换原因不通过");
const goodRevise = { ...reviseForm, reason: "换更合适的机器人", planned_start_at: "", planned_end_at: "" };
check(O.validateOrderReviseForm(goodRevise).ok, "完整替换表单通过");
const jsRevise = O.buildOrderReviseBody(kNewRef, goodRevise, 7);
check(jsRevise.expected_state_version === 7 && jsRevise.execution_order_ref === kNewRef &&
      jsRevise.reason === "换更合适的机器人", "替换正文含状态版本、旧 ref 与原因");
check(jsRevise.execution_order_id === undefined, "替换正文不发送执行单 id（只走路径）");
check(jsRevise.planned_start_at === undefined && jsRevise.planned_end_at === undefined,
  "空计划时间不提交");
check(!O.validateOrderReviseForm({ ...goodRevise, allocated_count: 0 }).ok, "分配数量 0 被拒");

console.log("取消请求与确认：request_id / producer / occurred_at");
const cancelRequest = O.emptyCancelRequestForm(kRequestId);
check(!O.validateCancelRequestForm(cancelRequest).ok, "缺取消原因不通过");
check(O.validateCancelRequestForm({ ...cancelRequest, reason: "现场要求取消" }).ok, "完整取消请求通过");
const jsCancelRequest = O.buildCancelRequestBody(kOldRef, { ...cancelRequest, reason: "现场要求取消" }, 8);
check(jsCancelRequest.execution_order_ref === kOldRef &&
      jsCancelRequest.request_id === kRequestId && jsCancelRequest.reason === "现场要求取消",
  "取消请求正文含旧 ref、request_id 与原因");
check(jsCancelRequest.execution_order_id === undefined, "取消请求不发送执行单 id");

const confirmForm = O.emptyCancelConfirmForm();
check(!O.validateCancelConfirmForm(confirmForm).ok, "空取消确认不通过");
const goodConfirm = {
  cancel_record_id: "robot-one/recorder/cancel/1",
  producer_component: "robot-one/recorder",
  producer_version: "1",
  occurred_at: "2026-11-26T10:00:00Z",
  reason: "核对执行方取消回执",
};
check(O.validateCancelConfirmForm(goodConfirm).ok, "完整取消确认通过");
const jsConfirm = O.buildCancelConfirmBody(kOldRef, kRequestId, goodConfirm, 9);
check(jsConfirm.request_id === kRequestId && jsConfirm.cancel_record_id === goodConfirm.cancel_record_id &&
      jsConfirm.producer.component === "robot-one/recorder" && jsConfirm.producer.version === "1" &&
      jsConfirm.occurred_at === goodConfirm.occurred_at,
  "取消确认正文含 request_id、record_id、producer 与 occurred_at");
check(jsConfirm.execution_order_id === undefined, "取消确认不发送执行单 id");

// ---- 3) 真实 cancel_received 事件 ----

console.log("真实 cancel_received：缺 request_id / 未持久化 / 不匹配");
const jsReceiptRaw = {
  transfer_id: "return-cancel-1",
  status: "partial",
  items: [],
  execution_events: [
    {
      record_id: "robot-one/recorder/cancel/1",
      producer: { component: "robot-one/recorder", version: "1" },
      event_type: "cancel_received",
      event_seq: 3,
      occurred_at: "2026-11-26T10:00:00Z",
      status: "accepted",
      cancel_request_id: kRequestId,
    },
    {
      record_id: "robot-one/recorder/cancel/old",
      producer: { component: "robot-one/recorder", version: "1" },
      event_type: "cancel_received",
      event_seq: 4,
      occurred_at: "2026-11-26T10:05:00Z",
      status: "accepted",
    },
    {
      record_id: "robot-one/recorder/cancel/conflict",
      producer: { component: "robot-one/recorder", version: "1" },
      event_type: "cancel_received",
      event_seq: 5,
      occurred_at: "2026-11-26T10:10:00Z",
      status: "conflict",
      cancel_request_id: kRequestId,
    },
    {
      record_id: "robot-one/recorder/reported/1",
      producer: { component: "robot-one/recorder", version: "1" },
      event_type: "reported_done",
      event_seq: 6,
      occurred_at: "2026-11-26T11:00:00Z",
      status: "accepted",
    },
  ],
};
const receipt = H.readReturnReceipt(jsReceiptRaw);
const choices = O.cancelReceivedChoices(receipt);
check(choices.length === 3, "只提取 cancel_received 事件");
check(choices[0].usable && choices[0].requestId === kRequestId, "字段齐全且已持久化的事件可用");
check(!choices[1].usable && choices[1].reason.includes("cancel_request_id"),
  "缺 cancel_request_id 的旧回执不可确认");
check(!choices[2].usable && choices[2].reason.includes("conflict"),
  "冲突事件未持久化为可用回执");
const formFromEvent = O.cancelConfirmFormFromEvent(choices[0].event);
check(formFromEvent.cancel_record_id === "robot-one/recorder/cancel/1" &&
      formFromEvent.producer_component === "robot-one/recorder" &&
      formFromEvent.producer_version === "1" &&
      formFromEvent.occurred_at === "2026-11-26T10:00:00Z",
  "真实事件可填入确认表单");
const mismatched = choices.filter((choice) => choice.requestId !== kRequestId);
check(mismatched.every((choice) => !choice.usable),
  "request_id 不匹配或缺失的事件一律不可选");

// ---- 4) 客户端路径与写请求 ----

console.log("客户端：执行单生命周期路径、幂等键与 CSRF");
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

await api.listOrderRevisions(kTaskId, kOldOrder);
await api.reviseOrder(kTaskId, kOldOrder, jsRevise, "idem-revise");
await api.requestOrderCancel(kTaskId, kOldOrder, jsCancelRequest, "idem-cancel-request");
await api.confirmOrderCancel(kTaskId, kOldOrder, jsConfirm, "idem-cancel-confirm");

check(calls.every(([, req]) => req.headers["X-Project-ID"] === "p" && req.credentials === "include"),
  "所有请求绑定当前项目会话");
check(calls[0][0].endsWith(`/v1/collection-tasks/${kTaskId}/orders/${kOldOrder}/revisions`),
  "替换链 GET 路径");
check(calls[0][1].headers["Idempotency-Key"] === undefined, "GET 不带幂等键");
check(calls[1][0].endsWith(`/v1/collection-tasks/${kTaskId}/orders/${kOldOrder}/revisions`),
  "替换 POST 路径");
check(calls[1][1].headers["Idempotency-Key"] === "idem-revise" &&
      calls[1][1].headers["X-CSRF-Token"] === "csrf", "替换带幂等键与 CSRF");
check(JSON.stringify(JSON.parse(calls[1][1].body)) === JSON.stringify(jsRevise),
  "替换正文原样发送（无执行单 id）");
check(calls[2][0].endsWith(`/v1/collection-tasks/${kTaskId}/orders/${kOldOrder}/cancel-request`),
  "取消请求 POST 路径");
check(calls[2][1].headers["Idempotency-Key"] === "idem-cancel-request", "取消请求带幂等键");
check(calls[3][0].endsWith(`/v1/collection-tasks/${kTaskId}/orders/${kOldOrder}/cancel-confirm`),
  "取消确认 POST 路径");
check(calls[3][1].headers["Idempotency-Key"] === "idem-cancel-confirm", "取消确认带幂等键");
check(calls.length === 4, "只发出上述 4 个请求");

await assert.rejects(api.listOrderRevisions("bad", kOldOrder), TypeError);
await assert.rejects(api.listOrderRevisions(kTaskId, "bad"), TypeError);
await assert.rejects(api.reviseOrder(kTaskId, kOldOrder,
  { ...jsRevise, expected_state_version: 0 }, "k"), TypeError);
await assert.rejects(api.reviseOrder(kTaskId, kOldOrder,
  { ...jsRevise, reason: "" }, "k"), TypeError);
await assert.rejects(api.reviseOrder(kTaskId, kOldOrder,
  { ...jsRevise, execution_order_ref: null }, "k"), TypeError);
await assert.rejects(api.requestOrderCancel(kTaskId, kOldOrder,
  { ...jsCancelRequest, request_id: "bad/id" }, "k"), TypeError);
await assert.rejects(api.requestOrderCancel(kTaskId, kOldOrder,
  { ...jsCancelRequest, reason: "" }, "k"), TypeError);
await assert.rejects(api.confirmOrderCancel(kTaskId, kOldOrder,
  { ...jsConfirm, producer: { component: "", version: "1" } }, "k"), TypeError);
await assert.rejects(api.confirmOrderCancel(kTaskId, kOldOrder,
  { ...jsConfirm, occurred_at: "" }, "k"), TypeError);
check(calls.length === 4, "非法生命周期调用在本地被拒，不发请求");

console.log("能力闸门：order_lifecycle_enabled 独立");
for (const [jsBody, bExpect] of [
  [{ enabled: false, order_lifecycle_enabled: true }, true],
  [{ order_lifecycle_enabled: true }, true],
  [{ order_lifecycle_enabled: "true" }, false],
  [{ order_lifecycle_enabled: false }, false],
]) {
  globalThis.fetch = async () => ({ ok: true, status: 200, json: async () => jsBody });
  check(await probeCapability(client) === bExpect, `能力响应 ${JSON.stringify(jsBody)} → ${bExpect}`);
}

console.log("页面集成：生命周期面板懒加载与能力闸门");
const strPage = readFileSync(new URL("./src/pages/CollectionTask.tsx", import.meta.url), "utf8");
const strSection = readFileSync(new URL("./src/collection/OrderLifecycleSection.tsx", import.meta.url), "utf8");
const strOrderSource = readFileSync(new URL("./src/collection/orderLifecycle.ts", import.meta.url), "utf8");
const strModel = readFileSync(new URL("./src/collection/model.ts", import.meta.url), "utf8");
check(/lazy\(\(\)\s*=>\s*import\("\.\.\/collection\/OrderLifecycleSection"\)\)/.test(strPage),
  "生命周期面板通过 React.lazy 独立加载");
check(/order_lifecycle_enabled\s*===\s*true/.test(strPage), "页面按 order_lifecycle_enabled === true 闸门");
check(/<OrderLifecycleSection/.test(strPage) && /arrOrders=\{arrOrders\}/.test(strPage),
  "页面为每个任务详情接入生命周期面板与真实执行单列表");
check(/reported_saved_count/.test(strSection) &&
      /reported_at/.test(strSection) &&
      /report_record_id/.test(strSection) &&
      /coverageText/.test(strSection),
  "生命周期面板展示报告保存/时间/记录身份与覆盖说明");
check(/kReportedCountRows/.test(strPage) &&
      /coverageText\(optDetail\.counts\?\.coverage\)/.test(strPage) &&
      /执行方报告（外部汇总）/.test(strPage),
  "任务计数区分平台观察与执行方报告汇总");
check(/reported_saved_count\?: number \| null/.test(strModel) &&
      /reported_at\?: string \| null/.test(strModel) &&
      /report_record_id\?: string \| null/.test(strModel) &&
      /coverage\?: string \| null/.test(strModel),
  "模型保留报告保存/时间/记录身份与覆盖字段");
check(/disposition: string;/.test(strOrderSource) &&
      /cancel_status: string;/.test(strOrderSource) &&
      /disposition: text\(js\.disposition\)/.test(strOrderSource) &&
      /cancel_status: text\(js\.cancel_status\)/.test(strOrderSource),
  "Orders 模型保留后端 disposition 与 cancel_status 投影");
check(/cancelRequestGate\(jsActionItem, bWrite\)/.test(strSection) &&
      !/status === "open"/.test(strSection),
  "取消请求不在 section 硬编码 open，改由 Orders 模型闸门判定");
check(/bLegacyUnconfirmedCancellation \? "继续登记取消请求"/.test(strSection) &&
      /kLegacyCancelContinuationNotice/.test(strSection),
  "迁移未确认取消使用“继续登记取消请求”并与设备已停止语义分离");

console.log(nFailed === 0 ? "\n全部通过" : `\n存在失败：${nFailed} 项`);
process.exit(nFailed === 0 ? 0 : 1);
