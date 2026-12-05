// P1 采集任务验收环节：待验收/返回/取消闸门、观察导出版本 pin、迟到响应、
// pending_reference 重试键与固定引用复用。
//
// 运行：node web/test_collection_acceptance.mjs
import { strict as assert } from "node:assert";
import { execFileSync } from "node:child_process";
import { mkdtempSync, readdirSync, readFileSync, statSync, writeFileSync } from "node:fs";
import { tmpdir } from "node:os";
import { join } from "node:path";
import { fileURLToPath, pathToFileURL } from "node:url";

const kRoot = new URL(".", import.meta.url).pathname;
const kFiles = [
  "./src/api/client.ts",
  "./src/collection/model.ts",
  "./src/collection/taskApi.ts",
  "./src/collection/handover.ts",
  "./src/collection/observation.ts",
].map((p) => new URL(p, import.meta.url).pathname);
const dir = mkdtempSync(join(tmpdir(), "sp-collection-acceptance-"));
execFileSync(
  process.execPath,
  [fileURLToPath(new URL("./node_modules/typescript/bin/tsc", import.meta.url)), ...kFiles,
    "--outDir", dir, "--module", "esnext", "--target", "es2022",
    "--moduleResolution", "bundler", "--skipLibCheck"],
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

const M = await import(pathToFileURL(findModule(join(dir, "collection"), "model.js")).href);
const H = await import(pathToFileURL(findModule(join(dir, "collection"), "handover.js")).href);
const O = await import(pathToFileURL(findModule(join(dir, "collection"), "observation.js")).href);
const { CollectionTaskApi, probeCapability } = await import(
  pathToFileURL(findModule(join(dir, "collection"), "taskApi.js")).href);

let nFailed = 0;
const check = (bCond, strWhat) => {
  if (bCond) console.log(`  ok  ${strWhat}`);
  else { nFailed += 1; console.error(`  FAIL ${strWhat}`); }
};

const kTaskId = "a1b2c3d4e5f60718293a4b5c6d7e8f90";
const kArtifact = {
  package_id: "a".repeat(32), version: 2, manifest_digest: "b".repeat(64),
  path: "raw/return.hdf5", sha256: "c".repeat(64),
};

console.log("待验收闸门：权限、显式 false/缺失、状态");
const jsReadOnly = M.actionGate(true, false, 3, "pending_acceptance");
check(Object.values(jsReadOnly).every((v) => v === false), "只读会话没有任何待验收写动作");
const jsOff = M.actionGate(false, true, 3, "in_progress");
check(Object.values(jsOff).every((v) => v === false), "能力关闭时没有待验收写动作");
const jsNoVersion = M.actionGate(true, true, null, "pending_acceptance");
check(Object.values(jsNoVersion).every((v) => v === false), "状态版本缺失时不发待验收动作");
const jsPending = M.actionGate(true, true, 4, "pending_acceptance");
check(jsPending.resume && !jsPending.beginAcceptance && jsPending.cancel,
      "待验收只可返回/取消，不能重复登记现场结束");
check(jsPending.refresh && jsPending.register && jsPending.close && jsPending.dispose,
      "待验收仍可刷新/登记/处置/结项");
check(!jsPending.assign, "待验收不显示分配执行单入口");
const jsProgress = M.actionGate(true, true, 3, "in_progress");
check(jsProgress.beginAcceptance && jsProgress.cancel && !jsProgress.resume,
      "进行中可登记现场结束或取消，不能返回");
const jsCancelled = M.actionGate(true, true, 5, "cancelled");
check(Object.values(jsCancelled).every((v) => v === false), "已取消任务没有写动作");

console.log("能力位：只认显式 true，缺失/false 不开启");
const calls = [];
const client = {
  send: async (strMethod, strPath, jsOptions = {}) => {
    calls.push([strMethod, strPath, jsOptions]);
    return {};
  },
};
const api = new CollectionTaskApi(client);
await api.beginAcceptance(kTaskId, { expected_state_version: 7, reason: "现场工作已结束" }, "idem-begin");
await api.resumeTask(kTaskId, { expected_state_version: 8, reason: "返回进行中" }, "idem-resume");
await api.cancelTask(kTaskId, { expected_state_version: 9, reason: "未达标结束" }, "idem-cancel");
check(calls[0][0] === "POST" && calls[0][1].endsWith(`/v1/collection-tasks/${kTaskId}/pending-acceptance`),
      "登记现场结束走 pending-acceptance 路径");
check(calls[1][1].endsWith(`/v1/collection-tasks/${kTaskId}/resume`), "返回进行中走 resume 路径");
check(calls[2][1].endsWith(`/v1/collection-tasks/${kTaskId}/cancel`), "取消任务走 cancel 路径");
check(calls.every(([, , opt]) => JSON.parse(JSON.stringify(opt.json)).reason !== ""), "生命周期正文都带理由");
check(calls[0][2].json.expected_state_version === 7 &&
      calls[1][2].json.expected_state_version === 8 &&
      calls[2][2].json.expected_state_version === 9, "每个写动作都钉住自己的状态版本");
check(calls[0][2].idempotencyKey === "idem-begin" &&
      calls[1][2].idempotencyKey === "idem-resume" &&
      calls[2][2].idempotencyKey === "idem-cancel", "每个写动作复用调用方给的稳定幂等键");

const nBefore = calls.length;
await assert.rejects(api.beginAcceptance(kTaskId, { expected_state_version: 0, reason: "x" }, "k"), TypeError);
await assert.rejects(api.beginAcceptance(kTaskId, { expected_state_version: 1, reason: " " }, "k"), TypeError);
await assert.rejects(api.beginAcceptance("a/b", { expected_state_version: 1, reason: "x" }, "k"), TypeError);
check(calls.length === nBefore, "非法版本/空理由/非法身份在本地拒绝，不发请求");

console.log("观察导出：版本 pin、迟到响应与固定 schema");
await api.exportObservation(kTaskId, 11);
const callExport = calls[calls.length - 1];
check(callExport[0] === "GET" &&
      callExport[1].endsWith(`/v1/collection-tasks/${kTaskId}/observation/export?expected_state_version=11`),
      "观察导出按状态版本 pin 读取");
check(callExport[2].idempotencyKey === undefined, "只读观察导出不带幂等键");
await assert.rejects(api.exportObservation(kTaskId, 0), TypeError);
await assert.rejects(api.exportObservation(kTaskId, 1.5), TypeError);
check(calls[calls.length - 1] === callExport, "非法版本不发出观察导出请求");

const jsCurrent = { collection_task_id: kTaskId, revision: 2, state_version: 11 };
check(O.isCurrentObservationResponse(jsCurrent, kTaskId, 2, 11), "同一任务/修订/版本可下载");
check(!O.isCurrentObservationResponse({ ...jsCurrent, collection_task_id: "f".repeat(32) }, kTaskId, 2, 11),
      "切换任务后旧响应不下载");
check(!O.isCurrentObservationResponse({ ...jsCurrent, state_version: 12 }, kTaskId, 2, 11),
      "任务被改动后旧观察响应不下载");
check(!O.isCurrentObservationResponse({ ...jsCurrent, revision: 3 }, kTaskId, 2, 11),
      "修订变化后旧观察响应不下载");
check(O.isObservationStaleCode("state_version_conflict") && O.isObservationStaleCode("observation_stale"),
      "版本冲突/观察过期都按 stale 提示");
check(!O.isObservationStaleCode("not_found"), "其它错误不冒充观察过期");
check(O.isObservationExport({ schema_version: 1, kind: "observation" }), "schema 1 + kind observation 可下载");
check(!O.isObservationExport({ schema_version: 1, kind: "closure" }), "结项记录不会冒充观察导出");
check(!O.isObservationExport({ kind: "observation" }), "缺 schema_version 不下载");
check(O.observationExportFileName(kTaskId, 2, 11) === `collection-observation-${kTaskId}-r2-sv11.json`,
      "观察导出文件名可识别任务/修订/版本");
check(O.observationExportFileName(kTaskId, null, 11).includes("runknown"), "未知修订不伪造版本号");
check(O.canExportObservation(true, true, 11), "能力开启且可写/有版本时可导出");
check(!O.canExportObservation(false, true, 11), "能力显式 false 时不导出");
check(!O.canExportObservation(true, false, 11), "只读会话不提供导出入口");
check(!O.canExportObservation(true, true, null), "状态版本未知时不导出");

console.log("pending_reference：只显示服务端状态与固定引用");
const jsReceipt = {
  transfer_id: "retry-return-1",
  status: "partial",
  artifact: kArtifact,
  items: [
    { episode_id: "ep-1", status: "pending_reference", code: "missing_dependency",
      missing_dependency: "qc_report", artifact: { ...kArtifact, path: "raw/ep-1.hdf5" } },
    { episode_id: "ep-2", status: "accepted", code: "", path: "raw/ep-2.hdf5" },
  ],
};
const receipt = H.readReturnReceipt(jsReceipt);
check(receipt !== null && receipt.artifact?.package_id === kArtifact.package_id, "读取整包固定引用");
check(receipt.items[0].status === "pending_reference" && receipt.items[0].missingDependency === "qc_report",
      "读取待补引用与缺失依赖码");
check(receipt.items[0].artifact?.path === "raw/ep-1.hdf5", "逐项固定引用原样保留");
const jsRetry = H.returnRetrySummary(receipt);
check(jsRetry.pendingReference === 1 && jsRetry.rejected === 0, "汇总只按服务端逐项状态计数");
check(jsRetry.hint.includes("不按最新版补齐"), "提示不按最新版补齐");
check(H.returnItemLabel("pending_reference") === "待补齐引用", "待补引用有中文徽标文案");
check(H.returnItemTone("pending_reference") === "orange", "待补引用为橙色提示");

console.log("重试：同一固定引用、新复核键、键在重试内稳定");
const jsLastPin = { ...kArtifact };
check(H.retryReturnArtifact(receipt, jsLastPin) === jsLastPin, "优先复用最近一次提交的固定引用");
const jsReceiptPin = H.retryReturnArtifact(receipt, null);
check(jsReceiptPin === receipt.artifact, "没有提交记录时用回执固定引用");
check(H.canRetryPendingReturn(true, true, jsRetry, receipt.artifact), "能力开启且有待补 pin 时可重试");
check(!H.canRetryPendingReturn(false, true, jsRetry, receipt.artifact), "能力显式 false 时不显示重试");
check(!H.canRetryPendingReturn(true, false, jsRetry, receipt.artifact), "只读/不可写时不显示重试");
check(!H.canRetryPendingReturn(true, true, jsRetry, null), "没有整包 pin 时不显示重试");
const mapKeys = new Map();
let nSeq = 0;
const fnNew = () => `retry-${++nSeq}`;
const jsBody = { artifact: jsLastPin };
const kInitial = M.intentKey(mapKeys, `/v1/collection-tasks/${kTaskId}/returns`, jsBody, fnNew);
const kRetry1 = M.intentKey(mapKeys, `/v1/collection-tasks/${kTaskId}/returns#retry`, jsBody, fnNew);
const kRetry2 = M.intentKey(mapKeys, `/v1/collection-tasks/${kTaskId}/returns#retry`, jsBody, fnNew);
check(kRetry1.key !== kInitial.key, "待补引用复核用新的幂等键，不复用首次登记");
check(kRetry1.key === kRetry2.key, "同一复核动作失败重试复用同一键");
const kOtherPin = M.intentKey(mapKeys, `/v1/collection-tasks/${kTaskId}/returns#retry`,
  { artifact: { ...jsLastPin, version: 3 } }, fnNew);
check(kOtherPin.key !== kRetry1.key, "固定引用变化才是新意图");

console.log("侧栏闸门：新能力缺失/false 不显示页面");
for (const [jsBody, bExpect] of [
  [{ task_lifecycle_enabled: true }, true],
  [{ pending_returns_enabled: true }, true],
  [{ observation_export_enabled: true }, true],
  [{ task_lifecycle_enabled: false }, false],
  [{ pending_returns_enabled: "true" }, false],
  [{ observation_export_enabled: 1 }, false],
  [{ enabled: false }, false],
  [{}, false],
]) {
  const probeSender = { send: async () => jsBody };
  check(await probeCapability(probeSender) === bExpect, `能力响应 ${JSON.stringify(jsBody)} → ${bExpect}`);
}

console.log(nFailed === 0 ? "\n全部通过" : `\n存在失败：${nFailed} 项`);
process.exit(nFailed === 0 ? 0 : 1);
