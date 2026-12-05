// 采集任务不可变修订（Phase 2A）的纯逻辑与客户端契约。
//
// 覆盖：
//   1) 修订条解析、状态文案与固定引用；
//   2) 起草表单：不复制旧版数量、any subset 请求体、字段校验；
//   3) ApiClient 路径（?revision=N、/revisions、activate/discard、closures export）、
//      幂等键、CSRF 与本地拒绝；
//   4) capability 的 revisions_enabled 独立闸门。
//
// 运行：node web/test_collection_revisions.mjs
import { strict as assert } from "node:assert";
import { execFileSync } from "node:child_process";
import { mkdtempSync, readdirSync, readFileSync, statSync, writeFileSync } from "node:fs";
import { tmpdir } from "node:os";
import { join } from "node:path";
import { fileURLToPath, pathToFileURL } from "node:url";

const kRoot = new URL(".", import.meta.url).pathname;
const dir = mkdtempSync(join(tmpdir(), "sp-collection-revisions-"));
execFileSync(
  process.execPath,
  [
    fileURLToPath(new URL("./node_modules/typescript/bin/tsc", import.meta.url)),
    new URL("./src/api/client.ts", import.meta.url).pathname,
    new URL("./src/collection/model.ts", import.meta.url).pathname,
    new URL("./src/collection/transferId.ts", import.meta.url).pathname,
    new URL("./src/collection/revisions.ts", import.meta.url).pathname,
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
const strRevisionsPath = findModule(strCollectionDir, "revisions.js");
const strTaskApiPath = findModule(strCollectionDir, "taskApi.js");
assert.ok(strClientPath !== null && strRevisionsPath !== null && strTaskApiPath !== null, "未找到编译产物");
const { ApiClient } = await import(pathToFileURL(strClientPath).href);
const R = await import(pathToFileURL(strRevisionsPath).href);
const { CollectionTaskApi, probeCapability } = await import(pathToFileURL(strTaskApiPath).href);

let nFailed = 0;
const check = (bCond, strWhat) => {
  if (bCond) console.log(`  ok  ${strWhat}`);
  else { nFailed += 1; console.error(`  FAIL ${strWhat}`); }
};

const kTaskId = "a1b2c3d4e5f60718293a4b5c6d7e8f90";
const kClosureId = "c".repeat(32);

// ---- 1) 修订列表 ----

console.log("修订列表：解析、排序、状态与引用");
const kRef = { collection_task_id: kTaskId, revision: 2, sha256: "d".repeat(64) };
const jsListRaw = {
  active_revision: 2,
  items: [
    { revision: 3, status: "draft", ref: null, change_reason: "放宽目标" },
    { revision: 1, status: "superseded", ref: { collection_task_id: kTaskId, revision: 1, sha256: "e".repeat(64) }, change_reason: "初始" },
    { revision: 2, status: "active", ref: kRef, change_reason: "调整场景" },
    { revision: 0, status: "draft", ref: null },
    { revision: "bad", status: "draft", ref: null },
    { revision: 4, status: "discarded", ref: null, change_reason: "不再需要" },
  ],
};
const list = R.readRevisionList(jsListRaw);
check(list.active_revision === 2, "active_revision 可读取");
check(list.items.length === 4 && list.items.map((i) => i.revision).join(",") === "1,2,3,4",
  "非法 revision 被丢弃，列表按 revision 升序");
check(list.items[1].ref !== null && list.items[1].ref.revision === 2 &&
      list.items[1].ref.collection_task_id === kTaskId,
  "活动修订的固定引用按对象读取");
check(list.items[0].status === "superseded" && list.items[0].change_reason === "初始",
  "状态与修订原因原样读取");
check(R.readRevisionList({ items: [{ revision: 1, status: "active" }] }).active_revision === null,
  "缺失 active_revision 时为 null，不猜");
check(R.readRevisionList(null).items.length === 0, "空响应安全返回空列表");
check(R.readFixedRef({ collection_task_id: kTaskId, revision: 0, sha256: "d".repeat(64) }) === null,
  "非法固定引用不伪造");
check(R.revisionStatusLabel("active") === "当前版本" && R.revisionStatusLabel("weird") === "weird",
  "修订状态已知中文、未知原样");
check(R.revisionChangeReasonText("initial") === "初始版本" &&
      R.revisionChangeReasonText("放宽目标") === "放宽目标",
  "服务端 initial 原因显示为初始版本，其余原样");
check(R.revisionStatusTone("active") === "green" && R.revisionStatusTone("draft") === "orange" &&
      R.revisionStatusTone("weird") === "gray",
  "修订状态色调不把未知画成当前");
check(R.isClosureId(kClosureId) && !R.isClosureId("bad"), "closure_id 形状校验");

// ---- 2) 起草表单 ----

console.log("起草修订：不复制旧版数量、any subset、校验");
const empty = R.emptyRevisionDraft();
check(empty.target_count === "" && empty.task_id === "" && empty.scene_id === "" &&
      empty.instruction === "" && empty.owner_id === "" && empty.reason === "",
  "空草稿所有字段为空，target_count 不是旧版数量");
check(!R.validateRevisionDraft(empty).ok, "空草稿不通过");
const onlyReason = R.validateRevisionDraft({ ...empty, reason: "只想改原因" });
check(!onlyReason.ok && typeof onlyReason.fields._form === "string",
  "只填原因但没有要求字段时明确要求至少改一项");
const badTarget = R.validateRevisionDraft({ ...empty, reason: "调整目标", target_count: 0 });
check(!badTarget.ok && typeof badTarget.fields.target_count === "string", "目标 0 被拒");
const badTask = R.validateRevisionDraft({ ...empty, reason: "改任务", task_id: "a b" });
check(!badTask.ok && typeof badTask.fields.task_id === "string", "任务编号含空格被拒");
const badBlankInstr = R.validateRevisionDraft({ ...empty, reason: "改指令", instruction: "   " });
check(!badBlankInstr.ok && typeof badBlankInstr.fields.instruction === "string", "空白指令被拒");
const good = R.validateRevisionDraft({ ...empty, reason: "调整目标", target_count: 5 });
check(good.ok && Object.keys(good.fields).length === 0, "只改目标 + 原因通过");

const jsBody = R.buildRevisionBody({ ...empty, reason: "调整目标", target_count: 5 }, 3);
check(jsBody.expected_state_version === 3 && jsBody.reason === "调整目标" && jsBody.target_count === 5,
  "请求体含状态版本、原因与实际数量");
check(jsBody.task_id === undefined && jsBody.scene_id === undefined &&
      jsBody.instruction === undefined && jsBody.owner_id === undefined,
  "空字段不提交（any subset），不从旧版复制");
const jsInstrBody = R.buildRevisionBody({
  ...empty, reason: "改场景", scene_id: "table_02", instruction: "将杯子放到左侧托盘",
}, 4);
check(JSON.stringify(jsInstrBody) === JSON.stringify({
  expected_state_version: 4, reason: "改场景", scene_id: "table_02", instruction: "将杯子放到左侧托盘",
}), "只提交实际填写的字段，字段值为 trim 后文本");

// ---- 3) 客户端路径与写请求 ----

console.log("客户端：修订路径、精确 revision、幂等键与 CSRF");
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

await api.get(kTaskId);
await api.get(kTaskId, 2);
await api.listRevisions(kTaskId);
await api.createRevision(kTaskId, jsBody, "idem-revision");
await api.activateRevision(kTaskId, 3, { expected_state_version: 4, reason: "启用草稿" }, "idem-activate");
await api.discardRevision(kTaskId, 4, { expected_state_version: 5, reason: "丢弃草稿" }, "idem-discard");
await api.exportClosure(kTaskId, kClosureId);

check(calls.every(([, req]) => req.headers["X-Project-ID"] === "p" && req.credentials === "include"),
  "所有请求绑定当前项目会话");
check(calls[0][0].endsWith(`/v1/collection-tasks/${kTaskId}`), "无 revision 时读取活动详情");
check(calls[1][0].endsWith(`/v1/collection-tasks/${kTaskId}?revision=2`), "?revision=N 读取精确修订");
check(calls[2][0].endsWith(`/v1/collection-tasks/${kTaskId}/revisions`), "修订列表路径");
check(calls[3][0].endsWith(`/v1/collection-tasks/${kTaskId}/revisions`), "起草修订 POST 路径");
check(calls[3][1].headers["Idempotency-Key"] === "idem-revision" &&
      calls[3][1].headers["X-CSRF-Token"] === "csrf",
  "起草修订带幂等键与 CSRF");
check(JSON.stringify(JSON.parse(calls[3][1].body)) === JSON.stringify(jsBody),
  "起草正文原样发送（any subset）");
check(calls[4][0].endsWith(`/v1/collection-tasks/${kTaskId}/revisions/3/activate`), "激活路径");
check(JSON.parse(calls[4][1].body).expected_state_version === 4 &&
      JSON.parse(calls[4][1].body).reason === "启用草稿",
  "激活正文含状态版本与原因");
check(calls[5][0].endsWith(`/v1/collection-tasks/${kTaskId}/revisions/4/discard`), "丢弃路径");
check(calls[5][1].headers["Idempotency-Key"] === "idem-discard", "丢弃带幂等键");
check(calls[6][0].endsWith(`/v1/collection-tasks/${kTaskId}/closures/${kClosureId}/export`), "结项证据导出路径");
check(calls[6][1].headers["Idempotency-Key"] === undefined, "导出是 GET，不带幂等键");
check(calls.length === 7, "只发出上述 7 个请求");

await assert.rejects(api.get(kTaskId, 0), TypeError);
await assert.rejects(api.get("bad", 1), TypeError);
await assert.rejects(api.createRevision(kTaskId, { expected_state_version: 0, reason: "x", target_count: 1 }, "k"), TypeError);
await assert.rejects(api.createRevision(kTaskId, { expected_state_version: 1, reason: "  " }, "k"), TypeError);
await assert.rejects(api.createRevision(kTaskId, { expected_state_version: 1, reason: "x", target_count: 0 }, "k"), TypeError);
await assert.rejects(api.activateRevision(kTaskId, 0, { expected_state_version: 1, reason: "x" }, "k"), TypeError);
await assert.rejects(api.discardRevision(kTaskId, 1, { expected_state_version: 0, reason: "x" }, "k"), TypeError);
await assert.rejects(api.discardRevision(kTaskId, 1, { expected_state_version: 1, reason: "" }, "k"), TypeError);
await assert.rejects(api.exportClosure(kTaskId, "bad"), TypeError);
check(calls.length === 7, "非法修订调用在本地被拒，不发请求");

console.log("能力闸门：revisions_enabled 独立");
for (const [jsBody, bExpect] of [
  [{ enabled: false, revisions_enabled: true }, true],
  [{ revisions_enabled: true }, true],
  [{ revisions_enabled: "true" }, false],
  [{ revisions_enabled: false }, false],
]) {
  globalThis.fetch = async () => ({ ok: true, status: 200, json: async () => jsBody });
  check(await probeCapability(client) === bExpect, `能力响应 ${JSON.stringify(jsBody)} → ${bExpect}`);
}

console.log("页面集成：修订区懒加载与活动/历史视图分离");
const strPage = readFileSync(new URL("./src/pages/CollectionTask.tsx", import.meta.url), "utf8");
const strSection = readFileSync(new URL("./src/collection/RevisionSection.tsx", import.meta.url), "utf8");
check(/lazy\(\(\)\s*=>\s*import\("\.\.\/collection\/RevisionSection"\)\)/.test(strPage),
  "修订区通过 React.lazy 独立加载");
check(/revisions_enabled\s*===\s*true/.test(strPage), "页面按 revisions_enabled === true 闸门");
check(/optDetail\s*!==\s*null\s*&&\s*nViewRevision\s*===\s*null/.test(strPage),
  "只有活动视图显示原正常详情，历史/草稿不混入写操作");
check(/revision_status/.test(strSection) && /jsViewCounts/.test(strSection) &&
      /arrViewClosures/.test(strSection),
  "历史视图读取精确修订状态、核算与结项证据");

console.log(nFailed === 0 ? "\n全部通过" : `\n存在失败：${nFailed} 项`);
process.exit(nFailed === 0 ? 0 : 1);
