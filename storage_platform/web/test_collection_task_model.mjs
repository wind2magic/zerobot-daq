// 采集任务管理（首版人工流程）的纯逻辑与客户端契约。
//
// 覆盖：
//   1) 新建/分配表单校验与请求体拼装（未知计划时间显式 null，不占位设备）；
//   2) 固定引用解析与 episode 登记的归属校验；
//   3) 状态/状态版本的动作闸门（达标不自动结项、只读不出写入口）；
//   4) 计数口径文案：有全量观察 vs 只有逐条登记 vs 都没有（不声称实时）；
//   5) 逐执行单汇总与分组（未绑定 episode 单列，不并入任何一单）；
//   6) ApiClient 的路径、编码、幂等键与 CSRF，以及非法动作/身份被本地拒绝。
//
// 运行：node web/test_collection_task_model.mjs
import { strict as assert } from "node:assert";
import { execFileSync } from "node:child_process";
import { mkdtempSync, readdirSync, readFileSync, statSync, writeFileSync } from "node:fs";
import { tmpdir } from "node:os";
import { join } from "node:path";
import { fileURLToPath, pathToFileURL } from "node:url";

const kRoot = new URL(".", import.meta.url).pathname;
const kSrc = new URL("./src/api/client.ts", import.meta.url).pathname;
// client.ts 不依赖 collection/model.ts，故两份入口一起编译（model 的产物用于校验与汇总测试）。
const kModelSrc = new URL("./src/collection/model.ts", import.meta.url).pathname;
// 采集任务端点已从 ApiClient 拆到按路由加载的 taskApi（P1-10 预算），一并编译。
const kTaskApiSrc = new URL("./src/collection/taskApi.ts", import.meta.url).pathname;
const dir = mkdtempSync(join(tmpdir(), "sp-collection-task-"));
execFileSync(
  process.execPath,
  [fileURLToPath(new URL("./node_modules/typescript/bin/tsc", import.meta.url)), kSrc, kModelSrc, kTaskApiSrc, "--outDir", dir,
   "--module", "esnext", "--target", "es2022", "--moduleResolution", "bundler", "--skipLibCheck"],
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
// 目录里同时有 annotation/model.js 与 collection/model.js：按目录限定，避免拿错模块。
const strModelPath = findModule(join(dir, "collection"), "model.js");
assert.ok(strClientPath !== null && strModelPath !== null, "未找到编译产物");
const { ApiClient } = await import(pathToFileURL(strClientPath).href);
const { CollectionTaskApi, isCollectionTaskId, probeCapability } = await import(
  pathToFileURL(findModule(join(dir, "collection"), "taskApi.js")).href);
const M = await import(pathToFileURL(strModelPath).href);

let nFailed = 0;
const check = (bCond, strWhat) => {
  if (bCond) console.log(`  ok  ${strWhat}`);
  else { nFailed += 1; console.error(`  FAIL ${strWhat}`); }
};

// ---- 1) 新建任务 ----

console.log("新建任务：校验与请求体");
const kGoodCreate = {
  task_id: "pick_cup", scene_id: "table_01", instruction: "将杯子放到指定托盘",
  target_count: 3, owner_id: "collection_owner_001", reason: "主动学习 pick_cup × table_01 分组补采",
};
const jsGood = M.validateCreateTask(kGoodCreate);
check(jsGood.ok && Object.keys(jsGood.fields).length === 0, "完整表单通过");
const jsBody = M.buildCreateTaskBody(kGoodCreate);
check(jsBody.target_count === 3 && typeof jsBody.target_count === "number", "目标是数字");
check(jsBody.source_kind === undefined && jsBody.status === undefined, "不发送 status/source 等由服务端管理的字段");
check(Object.keys(jsBody).sort().join(",") === "instruction,owner_id,reason,scene_id,target_count,task_id",
      "请求体只含人工字段");

const jsMissing = M.validateCreateTask({ ...kGoodCreate, task_id: "", scene_id: "", instruction: "", target_count: "", owner_id: "", reason: "" });
check(!jsMissing.ok, "空表单不通过");
check(["task_id", "scene_id", "instruction", "target_count", "owner_id", "reason"].every((k) => typeof jsMissing.fields[k] === "string"),
      "每个必填项都有对应提示");
check(!M.validateCreateTask({ ...kGoodCreate, task_id: "a b" }).ok, "编号含空格被拒");
check(!M.validateCreateTask({ ...kGoodCreate, scene_id: "a/b" }).ok, "编号含 / 被拒");
check(!M.validateCreateTask({ ...kGoodCreate, target_count: 0 }).ok, "目标 0 被拒");
check(!M.validateCreateTask({ ...kGoodCreate, target_count: 1.5 }).ok, "目标非整数被拒");
check(!M.validateCreateTask({ ...kGoodCreate, instruction: "x".repeat(4097) }).ok, "超长指令被拒");

// ---- 2) 分配执行单 ----

console.log("分配执行单：时间与时区");
const kGoodAssign = {
  operator_id: "operator_001", robot_id: "robot_007", allocated_count: 3,
  planned_start_at: "2026-10-16T13:00+08:00", planned_end_at: "",
};
check(M.validateAssignOrder(kGoodAssign).ok, "合法分配通过");
const jsAssignBody = M.buildAssignOrderBody(kGoodAssign);
check(jsAssignBody.planned_start_at === "2026-10-16T13:00+08:00", "计划开始原样透传");
check(jsAssignBody.planned_end_at === null, "未知计划结束显式 null（不放占位）");
check(!M.validateAssignOrder({ ...kGoodAssign, planned_start_at: "2026-10-16 13:00" }).ok, "无时区时间被拒");
check(!M.validateAssignOrder({ ...kGoodAssign, allocated_count: 0 }).ok, "分配数量 0 被拒");
check(!M.validateAssignOrder({ ...kGoodAssign, planned_end_at: "2026-10-15T13:00+08:00" }).ok, "结束早于开始被拒");
check(M.validateAssignOrder({ ...kGoodAssign, planned_end_at: "2026-10-17T13:00+08:00" }).ok, "结束晚于开始通过");

// ---- 3) 固定引用与 episode 登记 ----

console.log("固定引用：五项齐全才登记");
const kArtifact = {
  package_id: "a".repeat(32), version: 1, manifest_digest: "b".repeat(64),
  path: "raw/a01.hdf5", sha256: "c".repeat(64),
};
const jsParsed = M.parseArtifact(JSON.stringify({ ...kArtifact, extra: "ignored" }));
check(jsParsed.value !== undefined && jsParsed.value.path === "raw/a01.hdf5", "多余字段被忽略，路径保留");
check(M.parseArtifact(JSON.stringify({ ...kArtifact, sha256: "C".repeat(64) })).value === undefined, "大写摘要被拒");
check(M.parseArtifact("not json").error !== undefined, "非 JSON 给出错误");
const jsEp = M.validateRegisterEpisode(
  { execution_order_id: "collect-order-a", artifact_raw: JSON.stringify(kArtifact), reason: "" },
  ["collect-order-a"],
);
check(jsEp.ok && jsEp.artifact !== undefined, "归属既有执行单的 episode 通过");
check(!M.validateRegisterEpisode(
  { execution_order_id: "collect-order-x", artifact_raw: JSON.stringify(kArtifact), reason: "" }, ["collect-order-a"],
).ok, "不属于本任务的执行单被拒");

// ---- 4) 动作闸门 ----

console.log("动作闸门：能力/写权限/状态版本/状态");
const jsReadOnly = M.actionGate(true, false, 3, "confirmed");
check(Object.values(jsReadOnly).every((v) => v === false), "只读会话没有任何写动作");
const jsNoCap = M.actionGate(false, true, 3, "in_progress");
check(Object.values(jsNoCap).every((v) => v === false), "能力未开启时没有任何写动作");
const jsNoVersion = M.actionGate(true, true, null, "in_progress");
check(Object.values(jsNoVersion).every((v) => v === false), "状态版本未知时不发动作（防陈旧）");
const jsDraft = M.actionGate(true, true, 1, "draft");
check(jsDraft.confirm && !jsDraft.assign && !jsDraft.close && !jsDraft.reopen, "草稿只能确认");
const jsProgress = M.actionGate(true, true, 2, "in_progress");
check(jsProgress.assign && jsProgress.register && jsProgress.refresh && jsProgress.close && jsProgress.dispose,
      "进行中可分配/登记/刷新/处置/结项");
check(jsProgress.beginAcceptance && !jsProgress.resume && jsProgress.cancel,
      "进行中可登记现场结束，不能返回进行中，可取消任务");
check(!jsProgress.confirm && !jsProgress.reopen, "进行中不能再确认，也不能重新开启");
const jsPending = M.actionGate(true, true, 3, "pending_acceptance");
check(jsPending.register && jsPending.refresh && jsPending.close && jsPending.dispose,
      "待验收仍可登记/刷新/处置/结项");
check(!jsPending.assign, "待验收不能继续分配执行单");
check(jsPending.resume && !jsPending.beginAcceptance && jsPending.cancel,
      "待验收可返回进行中或取消，不能重复登记现场结束");
const jsDone = M.actionGate(true, true, 3, "completed");
check(jsDone.reopen && jsDone.dispose && !jsDone.close, "已结项可重新开启与处置，不再结项");
check(!M.actionGate(true, true, 3, "completed").refresh, "已结项不提供刷新计数入口");
const jsCancelled = M.actionGate(true, true, 4, "cancelled");
check(Object.values(jsCancelled).every((v) => v === false), "已取消任务没有任何写动作");

console.log("状态版本与达标");
check(M.stateVersionOf({ state_version: 2 }) === 2, "正整数状态版本可读");
check(M.stateVersionOf({ state_version: 0 }) === null, "0 不是有效状态版本");
check(M.stateVersionOf(null) === null, "未打开任务时为 null");
check(M.targetMetText({ target_met: true, status: "in_progress" })?.includes("达标不等于已完成") === true,
      "达标提示明确不等同结项");
check(M.targetMetText({ target_met: false, status: "in_progress" }) === null, "未达标不显示达标提示");
check(M.targetMetText({ target_met: true, status: "completed" })?.includes("已结项") === true, "结项后改口径说明");
check(M.countReachedTarget({ target_count: 3, qualified_count: 3 }) && !M.countReachedTarget({ target_count: 3, qualified_count: 2 }),
      "本地达标判据只用于提示");
check(!M.countReachedTarget({ target_count: null, qualified_count: 3 }), "未知目标不判达标");

// ---- 5) 计数口径文案 ----

console.log("计数口径：全量完成 / 部分核验 / 仅逐条登记 / 都没有");
const mkEp = (n) => Array.from({ length: n }, (_, i) => ({ episode_id: `e${i}`, delivered: true, qualification: "qualified", reason_codes: [] }));
const strComplete = M.countsBasisText({ observed_at: "2026-10-17T14:00:00Z", observation_complete: true, observation_status: "complete", episodes: mkEp(4) });
check(strComplete.includes("全量核验完成") && strComplete.includes("不是实时值"), "全量完成说明核验时点，不称实时");
const strPartial = M.countsBasisText({
  observed_at: "2026-10-17T14:00:00Z", observation_complete: false, observation_status: "partial",
  episodes: [...mkEp(2), { episode_id: "e9", delivered: true, qualification: "pending", reason_codes: [], observation_status: "unavailable" }],
});
check(strPartial.includes("部分核验") && strPartial.includes("暂不可核验") && strPartial.includes("不等于实时总数"),
      "部分核验明确标注未核验条目，不暗示实时总数");
check(!strPartial.includes("全量核验完成"), "部分核验不会被说成全量");
const strOnlyReg = M.countsBasisText({ observed_at: null, episodes: mkEp(3) });
check(strOnlyReg.includes("尚未全量核验") && strOnlyReg.includes("逐条登记") && strOnlyReg.includes("3"),
      "无 observed_at 但有登记：只说明逐条结果、尚未全量核验");
check(strOnlyReg.includes("不能视为实时"), "逐条登记明确否认实时，而不是说成实时值");
const strNone = M.countsBasisText({ observed_at: null, episodes: [] });
check(strNone.includes("尚无计数快照"), "两者都没有时不展示推算");
check(M.countsBasisText(null).includes("尚无计数快照"), "未打开任务时同样不推算");
check(M.observationLabel("verified") === "已核验" && M.observationLabel("unavailable") === "暂不可核验",
      "逐条证据核验状态有中文文案");
check(M.observationLabel("") === "未核验" && M.observationLabel("weird") === "weird", "缺失写未核验、未知原样");
check(M.countText(null) === "未知", "缺计数显示未知而非 0");
check(M.countText(0) === "0", "真实 0 照常显示");

// ---- 6) 逐执行单汇总与分组 ----

console.log("逐执行单汇总");
const arrEpisodes = [
  { episode_id: "e1", execution_order_id: "order-a", delivered: true, qualification: "qualified", reason_codes: [] },
  { episode_id: "e2", execution_order_id: "order-a", delivered: true, qualification: "pending", reason_codes: [] },
  { episode_id: "e3", execution_order_id: "order-b", delivered: true, qualification: "rejected", reason_codes: ["review_reject"] },
  { episode_id: "e4", execution_order_id: "order-a", delivered: false, qualification: "excluded", reason_codes: ["not_saved"] },
  { episode_id: "e5", execution_order_id: "", delivered: true, qualification: "qualified", reason_codes: [] },
];
const rollA = M.rollupOrder(arrEpisodes, "order-a");
check(rollA.total === 3 && rollA.delivered === 2 && rollA.pendingDelivery === 1, "order-a 交付统计正确");
check(rollA.qualified === 1 && rollA.pending === 1 && rollA.excluded === 1, "order-a 结论分桶正确");
const rollB = M.rollupOrder(arrEpisodes, "order-b");
check(rollB.total === 1 && rollB.rejected === 1, "order-b 只统计自己的 episode");
check(M.rollupOrder(arrEpisodes, "order-missing").total === 0, "没有 episode 的执行单得到空汇总");

const arrGroups = M.groupEpisodesByOrder(arrEpisodes, ["order-a", "order-b"]);
check(arrGroups.length === 3, "两单 + 未绑定组");
check(arrGroups[0].executionOrderId === "order-a" && arrGroups[0].items.length === 3, "按单顺序分组，order-a 在前");
check(arrGroups[2].executionOrderId === null && arrGroups[2].items.length === 1, "未绑定 episode 单列，不并入任何一单");
check(arrGroups[2].rollup.qualified === 1, "未绑定组也有自己的汇总");
const arrNoOrphan = M.groupEpisodesByOrder(arrEpisodes.slice(0, 3), ["order-a", "order-b"]);
check(arrNoOrphan.length === 2, "没有未绑定 episode 时不伪造空组");

console.log("固定引用：完整 JSON 才可用于绑定");
const strSha = "d".repeat(64);
const kTaskHex = "a1b2c3d4e5f60718293a4b5c6d7e8f90";
const kOrderHex = "f0e1d2c3b4a5968778695a4b3c2d1e0f";
const jsTaskRef = { collection_task_id: kTaskHex, revision: 1, sha256: strSha };
const jsOrderRef = { execution_order_id: kOrderHex, revision: 1, sha256: "e".repeat(64) };
const strTaskRefJson = M.refJson(jsTaskRef);
check(strTaskRefJson !== null, "确认后的任务固定引用可序列化");
const jsParsedTaskRef = JSON.parse(strTaskRefJson);
check(Object.keys(jsParsedTaskRef).join(",") === "collection_task_id,revision,sha256",
      "任务固定引用含 identity/revision/sha256，顺序固定");
check(jsParsedTaskRef.sha256 === strSha && jsParsedTaskRef.revision === 1, "摘要与修订原样保留");
const jsParsedOrderRef = JSON.parse(M.refJson(jsOrderRef));
check(Object.keys(jsParsedOrderRef).join(",") === "execution_order_id,revision,sha256",
      "执行单固定引用用 execution_order_id 作身份字段");
check(JSON.stringify(jsParsedTaskRef) === JSON.stringify(jsTaskRef),
      "不夹带额外字段（如凭据）");
check(M.refJson(null) === null, "草稿任务 ref 为 null，不生成固定引用");
check(M.refJson(undefined) === null, "缺失 ref 不生成固定引用");
check(M.refJson({ collection_task_id: "x", revision: 1, sha256: "short" }) === null, "摘要不全时不可绑定");
check(M.refJson({ collection_task_id: "", revision: 1, sha256: strSha }) === null, "缺身份时不可绑定");
check(M.isBindableRef(jsTaskRef) && M.isBindableRef(jsOrderRef), "完整任务的两种固定引用都可绑定");
check(!M.isBindableRef(null) && !M.isBindableRef({ collection_task_id: "x", revision: 0, sha256: strSha }),
      "缺失或非法修订不可绑定");
check(M.formatTaskRef(kTaskHex, 1) === `${kTaskHex}@r1`,
      "id@rN 仍是人类可读标签（绑定不以它为准）");

console.log("执行单状态与处置文案：处置独立，不写已取消/已停采");
check(M.orderStatusLabel("open") === "待处理", "open → 待处理");
check(M.orderStatusLabel("closed") === "已报告结束", "closed → 已报告结束");
check(M.orderStatusLabel("cancelled") === "待确认取消", "cancelled → 待确认取消（不写已取消）");
for (const strStatus of ["closed", "cancelled"]) {
  check(!M.orderStatusLabel(strStatus).includes("已停采"), `${strStatus} 状态不声称停采`);
}
check(M.dispositionLabel("reported_done") === "报告本轮结束", "reported_done 文案");
check(M.dispositionLabel("cancel_unconfirmed") === "取消（未确认）", "cancel_unconfirmed 明确未确认");
check(M.dispositionLabel("cancel_confirmed") === "取消已确认", "cancel_confirmed 显示取消已确认");
check(!M.dispositionLabel("cancel_unconfirmed").includes("已取消"), "取消处置不写成已取消");
check(M.dispositionLabel(null) === "", "无处置时不渲染");
check(M.kDispositions.every((d) => d.label === M.dispositionLabel(d.value)), "表单处置标签与展示文案一致");

console.log("结项记录：按后端字段读取");
const jsClosure = {
  closure_id: "c".repeat(32), closure_seq: 2, kind: "closure", reason: "核实达标后结项", by: "owner",
  at: "2026-10-18T02:00:00Z", observed_at: "2026-10-18T02:00:00Z",
  counts: { target_count: 3, qualified_count: 3, shortfall: 0, pending_count: 0, delivered_count: 3 },
  remaining_order_dispositions: [{ execution_order_id: "collect-order-a", status: "closed", disposition: "reported_done", reason: "本轮完成" }],
};
check(jsClosure.kind === "closure" && jsClosure.closure_seq === 2, "结项记录只认 kind=closure 与 closure_seq");
check(Array.isArray(jsClosure.remaining_order_dispositions) && jsClosure.remaining_order_dispositions.length === 1,
      "剩余执行单处置随结项保留");
check(M.countText(jsClosure.counts.qualified_count) === "3" && M.countText(undefined) === "未知",
      "结项时计数缺失写未知");

console.log("其他读取工具");
check(M.statusLabel("in_progress") === "进行中" && M.statusLabel("weird") === "weird", "已知状态中文，未知原样");
check(M.orderStatusLabel("open") === "待处理", "执行单 open 显示待处理");
check(M.formatTaskRef("collect-demo-001", 1) === "collect-demo-001@r1", "任务固定引用可读");
check(M.formatOrderRef("collect-order-a", 2) === "collect-order-a@r2", "执行单固定引用带版本");
check(M.formatOrderRef("collect-order-a", null) === "collect-order-a", "缺版本时只显示编号");

// ---- 7) 客户端路径与写请求 ----

console.log("客户端：路径、编码、幂等键");
const calls = [];
globalThis.fetch = async (url, init) => {
  calls.push([url, init]);
  return { ok: true, status: 200, json: async () => ({ enabled: true, items: [], next_cursor: null }) };
};
const client = new ApiClient({
  endpoint: "https://storage.test", project: "p", user: "u", csrfToken: "csrf",
  onCsrfFailed() {}, onUnauthorized() {},
});
// 端点集合经 ApiClient 的 send 转发口发出；这里换成同一个真实客户端，验证头与路径。
const api = new CollectionTaskApi(client);
// 后端 validateId() 要求 32 位小写十六进制，测试用同形身份。
const kTaskId = "a1b2c3d4e5f60718293a4b5c6d7e8f90";
await api.capability();
await api.list({ limit: 50, cursor: "c1" });
await api.get(kTaskId);
await api.write(null, "create", { task_id: "t" }, "idem-create");
await api.write(kTaskId, "confirm", { expected_state_version: 1 }, "idem-confirm");
await api.write(kTaskId, "orders", { expected_state_version: 2, allocated_count: 3 }, "idem-order");
check(calls.every(([, req]) => req.headers["X-Project-ID"] === "p" && req.credentials === "include"),
      "所有请求绑定当前项目会话");
check(calls[0][0].endsWith("/v1/collection-tasks/capability"), "能力路径");
check(calls[1][0].endsWith("/v1/collection-tasks?limit=50&cursor=c1"), "列表分页参数");
check(calls[2][0].endsWith(`/v1/collection-tasks/${kTaskId}`), "详情路径用不透明 ID");
check(calls[3][1].headers["Idempotency-Key"] === "idem-create" && calls[3][1].headers["X-CSRF-Token"] === "csrf",
      "新建携带幂等键与 CSRF");
check(calls[4][1].headers["Idempotency-Key"] === "idem-confirm", "任务动作携带幂等键");
check(calls[4][0].endsWith(`/v1/collection-tasks/${kTaskId}/confirm`), "确认路径");
check(JSON.parse(calls[4][1].body).expected_state_version === 1, "动作正文带 expected_state_version");
check(calls.length === 6, "只发出上述 6 个请求");

// 非法输入在本地被拒，不落到服务端。
await assert.rejects(api.write(kTaskId, "nuke", {}, "k"), TypeError);
await assert.rejects(api.write("a/b", "confirm", {}, "k"), TypeError);
await assert.rejects(api.get(""), TypeError);
check(isCollectionTaskId(kTaskId), "32 位小写十六进制是合法任务身份（与后端 validateId 一致）");
check(!isCollectionTaskId("a b") && !isCollectionTaskId("a/b") && !isCollectionTaskId(""),
      "空/空格/斜杠被拒");
check(!isCollectionTaskId("A1B2C3D4E5F60718293A4B5C6D7E8F90"), "大写十六进制被拒（后端要求小写）");
check(!isCollectionTaskId("a".repeat(31)) && !isCollectionTaskId("a".repeat(33)),
      "长度不是 32 被拒");
check(!isCollectionTaskId("collect-demo-20261015-001"), "人读编号形状不是合法路径身份");
check(calls.length === 6, "非法调用不发请求");
await assert.rejects(api.write(null, "confirm", {}, "k"), TypeError);
check(calls.length === 6, "非新建动作必须指向任务（本地拒绝）");

calls.length = 0;
await api.beginAcceptance(kTaskId, { expected_state_version: 5, reason: "现场工作已结束" }, "idem-begin");
await api.resumeTask(kTaskId, { expected_state_version: 6, reason: "返回进行中" }, "idem-resume");
await api.cancelTask(kTaskId, { expected_state_version: 7, reason: "未达标结束" }, "idem-cancel");
await api.exportObservation(kTaskId, 8);
check(calls[0][0].endsWith(`/v1/collection-tasks/${kTaskId}/pending-acceptance`), "登记现场结束路径");
check(calls[1][0].endsWith(`/v1/collection-tasks/${kTaskId}/resume`), "返回进行中路径");
check(calls[2][0].endsWith(`/v1/collection-tasks/${kTaskId}/cancel`), "取消任务路径");
check(JSON.parse(calls[0][1].body).expected_state_version === 5 &&
      JSON.parse(calls[0][1].body).reason === "现场工作已结束", "生命周期正文带状态版本与理由");
check(calls[0][1].headers["Idempotency-Key"] === "idem-begin" &&
      calls[1][1].headers["Idempotency-Key"] === "idem-resume" &&
      calls[2][1].headers["Idempotency-Key"] === "idem-cancel", "生命周期写请求各带稳定幂等键");
check(calls[3][0].endsWith(`/v1/collection-tasks/${kTaskId}/observation/export?expected_state_version=8`),
      "观察导出使用状态版本 pin 查询");
check(calls[3][1].headers["Idempotency-Key"] === undefined, "GET 观察导出不带幂等键");
const nCallsBeforeReject = calls.length;
await assert.rejects(api.exportObservation(kTaskId, 0), TypeError);
await assert.rejects(api.beginAcceptance(kTaskId, { expected_state_version: 0, reason: "x" }, "k"), TypeError);
await assert.rejects(api.beginAcceptance(kTaskId, { expected_state_version: 1, reason: "  " }, "k"), TypeError);
check(calls.length === nCallsBeforeReject, "非法版本/空理由/非法身份在本地拒绝");

console.log("侧栏闸门：能力只认显式 true（交接独立于主能力）");
for (const [jsBody, bExpect] of [
  [{ enabled: true }, true],
  [{ enabled: false }, false],
  [{ enabled: false, handover_enabled: true }, true],
  [{ handover_enabled: true }, true],
  [{ task_lifecycle_enabled: true }, true],
  [{ pending_returns_enabled: true }, true],
  [{ observation_export_enabled: true }, true],
  [{ task_lifecycle_enabled: "true" }, false],
  [{ pending_returns_enabled: 1 }, false],
  [{ observation_export_enabled: false }, false],
  [{ enabled: "yes" }, false],
  [{ handover_enabled: "true" }, false],
  [{}, false],
  [null, false],
]) {
  globalThis.fetch = async () => ({ ok: true, status: 200, json: async () => jsBody });
  check(await probeCapability(client) === bExpect, `能力响应 ${JSON.stringify(jsBody)} → ${bExpect}`);
}
// 读取失败（旧端点 404）不抛错、不显示入口。
globalThis.fetch = async () => ({ ok: false, status: 404, json: async () => ({ error: { code: "not_found" } }) });
check(await probeCapability(client) === false, "能力接口不可用时返回 false（侧栏不显示入口，也不抛错）");
globalThis.fetch = async () => { throw new Error("boom"); };
check(await probeCapability(client) === false, "网络错误同样按不可用处理");

console.log("幂等键按意图复用");
const mapKeys = new Map();
let nSeq = 0;
const fnNew = () => `k${++nSeq}`;
const k1 = M.intentKey(mapKeys, `/v1/collection-tasks/${kTaskId}/refresh`, { expected_state_version: 3 }, fnNew);
const k2 = M.intentKey(mapKeys, `/v1/collection-tasks/${kTaskId}/refresh`, { expected_state_version: 3 }, fnNew);
const k3 = M.intentKey(mapKeys, `/v1/collection-tasks/${kTaskId}/refresh`, { expected_state_version: 4 }, fnNew);
check(k1.key === k2.key, "同一意图重试复用同一键");
check(k3.key !== k1.key, "正文变化（状态版本推进）落到新键");
check(k1.fingerprint === k2.fingerprint, "指纹稳定");

console.log(nFailed === 0 ? "\n全部通过" : `\n存在失败：${nFailed} 项`);
process.exit(nFailed === 0 ? 0 : 1);
