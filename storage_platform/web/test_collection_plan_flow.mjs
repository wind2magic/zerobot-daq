// Phase 3 Web 契约：主动学习计划来源 + 结项计划反馈。
//
// 覆盖：
//   1) 权威 plan_ref 读取、任务/场景匹配、正复采目标；不计算 sha、不跨组求和；
//   2) 计划列表/详情、来源详情展示模型；
//   3) 结项导出 batch、反馈模板/回执、固定 artifact 校验与请求体；
//   4) ApiClient 路径、batch 查询、幂等键/CSRF 与本地拒绝；
//   5) plan_source_enabled / plan_feedback_enabled 独立能力闸门与页面懒加载。
//
// 运行：node web/test_collection_plan_flow.mjs
import { strict as assert } from "node:assert";
import { execFileSync } from "node:child_process";
import { mkdtempSync, readdirSync, readFileSync, statSync, writeFileSync } from "node:fs";
import { tmpdir } from "node:os";
import { join } from "node:path";
import { fileURLToPath, pathToFileURL } from "node:url";

const kRoot = new URL(".", import.meta.url).pathname;
const dir = mkdtempSync(join(tmpdir(), "sp-collection-plan-flow-"));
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
const strPlanSourcePath = findModule(strCollectionDir, "planSource.js");
const strPlanFeedbackPath = findModule(strCollectionDir, "planFeedback.js");
const strTaskApiPath = findModule(strCollectionDir, "taskApi.js");
assert.ok(strClientPath !== null && strPlanSourcePath !== null &&
  strPlanFeedbackPath !== null && strTaskApiPath !== null, "未找到编译产物");
const { ApiClient } = await import(pathToFileURL(strClientPath).href);
const PS = await import(pathToFileURL(strPlanSourcePath).href);
const PF = await import(pathToFileURL(strPlanFeedbackPath).href);
const { CollectionTaskApi, probeCapability } = await import(pathToFileURL(strTaskApiPath).href);

let nFailed = 0;
const check = (bCond, strWhat) => {
  if (bCond) console.log(`  ok  ${strWhat}`);
  else { nFailed += 1; console.error(`  FAIL ${strWhat}`); }
};

const kTaskId = "a1b2c3d4e5f60718293a4b5c6d7e8f90";
const kPlanId = "b".repeat(32);
const kClosureId = "c".repeat(32);
const kPlanRef = { plan_id: kPlanId, revision: 3, sha256: "d".repeat(64) };
const kArtifact = {
  package_id: "e".repeat(32),
  version: 1,
  manifest_digest: "f".repeat(64),
  path: "plan-feedback.json",
  sha256: "1".repeat(64),
};

// ---- 1) 计划来源 ----

console.log("计划来源：权威 plan_ref、分组匹配、正目标");
const jsDetailRaw = {
  plan_id: kPlanId,
  revision: 3,
  status: "confirmed",
  confirmed_revision: 3,
  plan_ref: kPlanRef,
  groups: [
    { task_id: "pick_cup", scene_id: "table_01", recollection_target: 2, annotation_quota: 0 },
    { task_id: "pick_cup", scene_id: "table_02", recollection_target: 0, annotation_quota: 0 },
  ],
};
const detail = PS.readPlanDetail(jsDetailRaw);
check(detail !== null && detail.plan_ref !== null &&
      detail.plan_ref.sha256 === kPlanRef.sha256, "计划详情读取权威 plan_ref");
check(detail.groups.length === 2 && detail.groups[0].recollection_target === 2 &&
      detail.groups[1].recollection_target === 0, "分组目标逐个读取，不求和");
check(PS.planRefJson(detail.plan_ref) === JSON.stringify(kPlanRef, null, 2),
  "plan_ref JSON 原样使用服务端字段");
check(PS.readPlanDetail({ ...jsDetailRaw, plan_ref: undefined })?.plan_ref === null,
  "草稿/未确认版本没有 plan_ref，不能伪造");
check(!PS.isPlanId("bad") && !PS.isPlanId(kPlanId.toUpperCase()), "计划编号形状校验");

const match = PS.selectionFromPlanGroup(detail, detail.groups[0]);
check(match !== null && PS.validatePlanSourceSelection(match, "pick_cup", "table_01").ok,
  "匹配任务/场景且正目标通过客户端引导");
check(match !== null && !PS.validatePlanSourceSelection(match, "pick_cup", "other_scene").ok,
  "任务/场景不匹配被拒绝");
const zero = PS.selectionFromPlanGroup(detail, detail.groups[1]);
check(zero !== null && !PS.validatePlanSourceSelection(zero, "pick_cup", "table_02").ok,
  "复采目标 0 被拒绝");
const jsSource = PS.taskSourceFromSelection(match);
check(jsSource !== null && jsSource.kind === "active_learning" &&
      jsSource.plan_ref.sha256 === kPlanRef.sha256 && jsSource.group === undefined,
  "创建来源只含 kind + 权威 plan_ref，不带本地分组");
const taskSource = PS.readTaskSource({
  kind: "active_learning", plan_ref: kPlanRef,
  group: { task_id: "pick_cup", scene_id: "table_01", recollection_target: 2 },
});
check(taskSource !== null && taskSource.group.recollection_target === 2,
  "任务详情 source 的分组可读取");

console.log("计划列表：确认版查找");
const arrPlans = PS.readPlanList({
  items: [
    { plan_id: kPlanId, revision: 4, status: "draft", confirmed_revision: 3 },
    { plan_id: "1".repeat(32), revision: 1, status: "confirmed", confirmed_revision: 1 },
    { plan_id: "bad", revision: 1, status: "confirmed", confirmed_revision: 1 },
  ],
});
check(arrPlans.length === 2 && arrPlans[0].confirmed_revision === 3,
  "计划列表读取确认修订，非法计划编号丢弃");

// ---- 2) 结项批次与反馈模板/回执 ----

console.log("结项批次：只取固定导出里的真实 collection_batch_id");
const arrBatchIds = PF.readClosureBatchIds({
  episodes: [
    { episode_id: "e1", collection_batch_id: "batch-a" },
    { episode_id: "e2", collection_batch_id: "batch-b" },
    { episode_id: "e3", collection_batch_id: "batch-a" },
    { episode_id: "e4", collection_batch_id: "" },
    null,
  ],
});
check(arrBatchIds.length === 2 && arrBatchIds[0] === "batch-a" && arrBatchIds[1] === "batch-b",
  "batch 去重且保持真实导出顺序");
check(PF.readClosureBatchIds({ episodes: [] }).length === 0, "没有 episode 时不伪造 batch");

console.log("反馈模板/回执：artifact 原样、record_seq、AL 与 CT 分离");
const jsTemplateRaw = {
  collection_task_id: kTaskId,
  closure_id: kClosureId,
  batch_id: "batch-a",
  plan_ref: kPlanRef,
  artifact: { schema_version: 1, kind: "recollection", groups: [] },
};
const template = PF.readPlanFeedbackTemplate(jsTemplateRaw);
check(template !== null && template.batch_id === "batch-a" &&
      template.plan_ref !== null && template.artifact !== undefined,
  "模板读取 batch/plan_ref/artifact");
check(PF.readPlanFeedbackTemplate({ ...jsTemplateRaw, batch_id: "" }) === null,
  "空 batch 的模板不当作有效响应");

const jsReceiptRaw = {
  plan_id: kPlanId,
  revision: 3,
  record_seq: 7,
  kind: "recollection",
  counts_toward_target: true,
  batch_id: "batch-a",
  closure_id: kClosureId,
  credit: { credited: [{ episode_id: "e1" }], unverified: [{ episode_id: "e2" }] },
  recollection_progress: [{
    task_id: "pick_cup", scene_id: "table_01", recollection_target: 2,
    historical_qualified_count: 1, historical_remaining_target: 1,
    current_valid_count: 1, current_invalid_count: 0, current_unknown_count: 0,
    qualified_count: 1, remaining_target: 1,
  }],
};
const receipt = PF.readPlanFeedbackReceipt(jsReceiptRaw);
check(receipt !== null && receipt.record_seq === 7 && receipt.counts_toward_target === true,
  "回执 record_seq 与 AL 计入标志");
check(receipt.credited_count === 1 && receipt.unverified_count === 1,
  "回执入账/未核验条数分开读取");
check(receipt.progress.length === 1 && receipt.progress[0].historical_qualified_count === 1 &&
      receipt.progress[0].current_valid_count === 1,
  "AL 历史入账与当前有效分开读取");
check(receipt.progress[0].recollection_target === 2, "单个分组目标原样，不求和");

console.log("反馈表单：固定 artifact 与原因");
const goodForm = {
  batch_id: "batch-a",
  artifact_raw: JSON.stringify(kArtifact),
  reason: "按冻结结项批次回填 AL 复采结果",
};
const jsCheck = PF.validatePlanFeedbackForm(goodForm);
check(jsCheck.ok && jsCheck.artifact !== undefined && jsCheck.artifact.sha256 === kArtifact.sha256,
  "完整反馈表单通过");
check(!PF.validatePlanFeedbackForm({ ...goodForm, batch_id: "" }).ok, "空 batch 被拒");
check(!PF.validatePlanFeedbackForm({ ...goodForm, artifact_raw: "{}" }).ok, "缺固定 artifact 被拒");
check(!PF.validatePlanFeedbackForm({ ...goodForm, reason: "" }).ok, "缺原因被拒");
const jsFeedbackBody = PF.buildPlanFeedbackBody("batch-a", jsCheck.artifact, goodForm.reason);
check(jsFeedbackBody.batch_id === "batch-a" && jsFeedbackBody.artifact === jsCheck.artifact &&
      jsFeedbackBody.reason === goodForm.reason, "反馈请求体只含 batch/artifact/reason");
check(!("expected_state_version" in jsFeedbackBody), "结项反馈不发送状态版本");
check(PF.isBatchId("batch-a") && !PF.isBatchId("") && !PF.isBatchId("a".repeat(129)) &&
      !PF.isBatchId("bad\nbatch"), "batch_id 形状校验");

// ---- 3) 客户端路径与写请求 ----

console.log("客户端：计划反馈路径、batch 查询、幂等键与 CSRF");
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

await api.getPlanFeedbackTemplate(kTaskId, kClosureId, "batch-a");
await api.getPlanFeedbackReceipt(kTaskId, kClosureId, "batch-a");
await api.submitPlanFeedback(kTaskId, kClosureId, jsFeedbackBody, "idem-plan-feedback");

check(calls.every(([, req]) => req.headers["X-Project-ID"] === "p" && req.credentials === "include"),
  "所有请求绑定当前项目会话");
check(calls[0][0].endsWith(`/v1/collection-tasks/${kTaskId}/closures/${kClosureId}/plan-feedback/template?batch_id=batch-a`),
  "模板 GET 路径与唯一 batch_id 查询");
check(calls[0][1].headers["Idempotency-Key"] === undefined, "模板 GET 不带幂等键");
check(calls[1][0].endsWith(`/v1/collection-tasks/${kTaskId}/closures/${kClosureId}/plan-feedback?batch_id=batch-a`),
  "回执 GET 路径与 batch_id 查询");
check(calls[2][0].endsWith(`/v1/collection-tasks/${kTaskId}/closures/${kClosureId}/plan-feedback`),
  "反馈 POST 路径");
check(calls[2][1].headers["Idempotency-Key"] === "idem-plan-feedback" &&
      calls[2][1].headers["X-CSRF-Token"] === "csrf", "反馈 POST 带幂等键与 CSRF");
check(JSON.stringify(JSON.parse(calls[2][1].body)) === JSON.stringify(jsFeedbackBody),
  "反馈正文原样发送，无状态版本");
check(calls.length === 3, "只发出上述 3 个请求");

await assert.rejects(api.getPlanFeedbackTemplate("bad", kClosureId, "batch-a"), TypeError);
await assert.rejects(api.getPlanFeedbackTemplate(kTaskId, "bad", "batch-a"), TypeError);
await assert.rejects(api.getPlanFeedbackTemplate(kTaskId, kClosureId, "bad\nbatch"), TypeError);
await assert.rejects(api.submitPlanFeedback(kTaskId, kClosureId,
  { ...jsFeedbackBody, artifact: null }, "k"), TypeError);
await assert.rejects(api.submitPlanFeedback(kTaskId, kClosureId,
  { ...jsFeedbackBody, reason: "" }, "k"), TypeError);
check(calls.length === 3, "非法计划反馈调用在本地被拒，不发请求");

console.log("能力闸门：plan_source_enabled / plan_feedback_enabled 独立");
for (const [jsBody, bExpect] of [
  [{ enabled: false, plan_source_enabled: true }, true],
  [{ plan_feedback_enabled: true }, true],
  [{ plan_source_enabled: "true" }, false],
  [{ plan_feedback_enabled: false }, false],
  [{}, false],
]) {
  globalThis.fetch = async () => ({ ok: true, status: 200, json: async () => jsBody });
  check(await probeCapability(client) === bExpect, `能力响应 ${JSON.stringify(jsBody)} → ${bExpect}`);
}

console.log("页面集成：计划来源/反馈懒加载与详情来源展示");
const strPage = readFileSync(new URL("./src/pages/CollectionTask.tsx", import.meta.url), "utf8");
check(/lazy\(\(\)\s*=>\s*import\("\.\.\/collection\/PlanSourcePicker"\)\)/.test(strPage),
  "计划来源选择器通过 React.lazy 独立加载");
check(/lazy\(\(\)\s*=>\s*import\("\.\.\/collection\/PlanFeedbackSection"\)\)/.test(strPage),
  "计划反馈 mini section 通过 React.lazy 独立加载");
check(/plan_source_enabled\s*===\s*true/.test(strPage) &&
      /plan_feedback_enabled\s*===\s*true/.test(strPage), "页面按两个独立能力闸门显示");
check(/<PlanSourcePicker/.test(strPage) && /<PlanFeedbackSection/.test(strPage),
  "新建表单接入计划来源，结项记录接入反馈 mini section");
check(/readTaskSource/.test(strPage) && /href="#active-learning"/.test(strPage),
  "任务详情展示 source 计划引用并安全链接现有 AL 页面");

console.log(nFailed === 0 ? "\n全部通过" : `\n存在失败：${nFailed} 项`);
process.exit(nFailed === 0 ? 0 : 1);
