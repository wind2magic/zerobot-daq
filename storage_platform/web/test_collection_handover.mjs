// 采集任务离线交接与回流的纯逻辑 / 客户端契约。
//
// 覆盖：
//   1) transfer_id 形状、默认生成与稳定复用；
//   2) 交接响应读取与下载信封：manifest/files 原样透传，不重写 manifest.json/checksums；
//   3) 返回包固定引用解析（含 {artifact:{...}} 外壳）；
//   4) 回执逐项状态与执行方报告事实的缺失安全读取；
//   5) ApiClient 路径、编码、幂等键、CSRF 与「回流不带状态版本」。
//
// 运行：node web/test_collection_handover.mjs
import { strict as assert } from "node:assert";
import { execFileSync } from "node:child_process";
import { mkdtempSync, readdirSync, readFileSync, statSync, writeFileSync } from "node:fs";
import { tmpdir } from "node:os";
import { join } from "node:path";
import { fileURLToPath, pathToFileURL } from "node:url";

const kRoot = new URL(".", import.meta.url).pathname;
const dir = mkdtempSync(join(tmpdir(), "sp-collection-handover-"));
execFileSync(
  process.execPath,
  [
    fileURLToPath(new URL("./node_modules/typescript/bin/tsc", import.meta.url)),
    new URL("./src/api/client.ts", import.meta.url).pathname,
    new URL("./src/collection/model.ts", import.meta.url).pathname,
    new URL("./src/collection/transferId.ts", import.meta.url).pathname,
    new URL("./src/collection/handover.ts", import.meta.url).pathname,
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
const strHandoverPath = findModule(strCollectionDir, "handover.js");
const strTaskApiPath = findModule(strCollectionDir, "taskApi.js");
const strTransferPath = findModule(strCollectionDir, "transferId.js");
assert.ok(strClientPath !== null && strHandoverPath !== null && strTaskApiPath !== null && strTransferPath !== null,
  "未找到编译产物");
const { ApiClient } = await import(pathToFileURL(strClientPath).href);
const H = await import(pathToFileURL(strHandoverPath).href);
const T = await import(pathToFileURL(strTransferPath).href);
const { CollectionTaskApi, probeCapability, isCollectionTaskId } = await import(pathToFileURL(strTaskApiPath).href);

let nFailed = 0;
const check = (bCond, strWhat) => {
  if (bCond) console.log(`  ok  ${strWhat}`);
  else { nFailed += 1; console.error(`  FAIL ${strWhat}`); }
};

const kTaskId = "a1b2c3d4e5f60718293a4b5c6d7e8f90";
const kOrderId = "f0e1d2c3b4a5968778695a4b3c2d1e0f";
const kTransfer = "handover-20261126_01";

// ---- 1) transfer_id ----

console.log("transfer_id：形状、生成与复用");
check(T.isTransferId(kTransfer) && H.isTransferId(kTransfer), "合法 ID 在 transferId 与 handover 两个入口一致");
check(T.isTransferId("a") && T.isTransferId("A1_b-c"), "单字符与字母/数字/下划线/短横线通过");
check(T.isTransferId("a".repeat(64)), "64 位上限通过");
check(!T.isTransferId("".padEnd(1, "")) && !T.isTransferId("-abc") && !T.isTransferId("_abc"),
  "空串、短横线/下划线开头被拒");
check(!T.isTransferId("a b") && !T.isTransferId("a/b") && !T.isTransferId("a".repeat(65)),
  "空格、斜杠、超过 64 位被拒");
check(T.reuseOrNewTransferId(kTransfer, () => "should-not-be-used") === kTransfer,
  "已有合法 ID 时重试沿用（不生成新值）");
const strNew = T.reuseOrNewTransferId("bad/id", () => "01234567-89ab-cdef-0123-456789abcdef");
check(strNew === "0123456789abcdef0123456789abcdef", "非法旧 ID 时生成 32 位小写十六进制");
check(T.isTransferId(strNew), "新生成的 ID 仍是合法形状");
check(T.defaultTransferId(() => "01234567-89ab-cdef-0123-456789abcdef") === strNew,
  "默认生成器去掉连字符且不改变十六进制字符");

// ---- 2) 交接响应与下载信封 ----

console.log("交接：manifest/files 原样读取与下载");
const kManifest = {
  schema_version: 1,
  direction: "outbound",
  transfer_id: kTransfer,
  collection_task_ref: { collection_task_id: kTaskId, revision: 1, sha256: "1".repeat(64) },
  execution_order_ref: { execution_order_id: kOrderId, revision: 1, sha256: "2".repeat(64) },
  files: [
    { path: "tasks/task.json", size_bytes: 42, sha256: "3".repeat(64) },
    { path: "orders/order.json", size_bytes: 64, sha256: "4".repeat(64) },
  ],
  episodes: [],
};
const kFiles = {
  "manifest.json": '{"schema_version":1,"direction":"outbound"}\n',
  "checksums.sha256": "abc123  manifest.json\r\n",
  "tasks/task.json": '{"task":"抓住杯子 🫙"}\r\n',
  "orders/order.json": '{"order":"a"}\n',
};
const jsHandoverRaw = {
  transfer_id: kTransfer,
  status: "issued",
  execution_order_id: kOrderId,
  created_at: "2026-11-26T08:00:00Z",
  manifest_sha256: "d".repeat(64),
  manifest: kManifest,
  files: { ...kFiles, ignored_number: 42 },
};
const record = H.readHandover(jsHandoverRaw);
check(record !== null && record.transfer_id === kTransfer, "交接记录可读取");
check(record.files["manifest.json"] === kFiles["manifest.json"] &&
      record.files["checksums.sha256"] === kFiles["checksums.sha256"],
  "files 里的 manifest/checksums 精确文本原样保留（含 CRLF）");
check(record.files.ignored_number === undefined, "非字符串文件值被忽略");
check(record.manifest_sha256 === "d".repeat(64) && record.execution_order_id === kOrderId,
  "manifest SHA 与执行单编号可读取");
check(H.readHandover({ transfer_id: "bad/id", manifest: {}, files: {} }) === null,
  "非法 transfer_id 的响应不被当作交接记录");

const strEnvelopeText = H.handoverEnvelope(record);
check(strEnvelopeText.endsWith("\n"), "信封以换行结尾");
const jsEnvelope = JSON.parse(strEnvelopeText);
check(Object.keys(jsEnvelope).join(",") === "transfer_id,manifest,files",
  "信封只含 transfer_id/manifest/files 三个键");
check(JSON.stringify(jsEnvelope.manifest) === JSON.stringify(kManifest),
  "manifest 原样嵌入，未重排或补字段");
check(JSON.stringify(jsEnvelope.files) === JSON.stringify(kFiles),
  "files 原样嵌入，manifest.json/checksums.sha256 未被重新生成");
check(jsEnvelope.files["checksums.sha256"] === kFiles["checksums.sha256"],
  "checksums 文本逐字符保留");
check(H.handoverFileName(kTransfer) === `collection-handover-${kTransfer}.json`, "下载文件名使用 transfer_id");
check(H.handoverFileName("bad/id") === "collection-handover-unknown.json", "非法 ID 不进入文件名");
check(H.buildHandoverFiles === undefined && H.handoverFileEntries === undefined &&
      H.checksumText === undefined && H.kManifestSchemaVersion === undefined,
  "不再导出会重写 manifest/checksums 的旧辅助函数");

// ---- 3) 返回包固定引用 ----

console.log("返回包：五项固定引用");
const kArtifact = {
  package_id: "a".repeat(32),
  version: 2,
  manifest_digest: "b".repeat(64),
  path: "manifest.json",
  sha256: "c".repeat(64),
};
const jsParsedArtifact = H.parseReturnArtifact(JSON.stringify(kArtifact));
check(jsParsedArtifact.value !== undefined && JSON.stringify(jsParsedArtifact.value) === JSON.stringify(kArtifact),
  "顶层固定引用通过，且只保留五项");
const jsWrapped = H.parseReturnArtifact(JSON.stringify({ artifact: { ...kArtifact, extra: "ignored" } }));
check(jsWrapped.value !== undefined && jsWrapped.value.package_id === kArtifact.package_id &&
      jsWrapped.value.extra === undefined,
  "{artifact:{...}} 外壳可用，多余字段忽略");
check(H.parseReturnArtifact(JSON.stringify({ ...kArtifact, sha256: "C".repeat(64) })).value === undefined,
  "大写摘要被拒");
check(H.parseReturnArtifact(JSON.stringify({ ...kArtifact, version: 0 })).value === undefined,
  "version 0 被拒");
check(H.parseReturnArtifact("not json").error !== undefined, "非 JSON 给出错误");

// ---- 4) 回执 ----

console.log("回执：逐项状态与执行方报告事实");
const jsReceiptRaw = {
  transfer_id: "return-20261126-001",
  status: "partial",
  received_at: "2026-11-26T10:00:00Z",
  items: [
    { episode_id: "e1", status: "accepted", code: "", path: "episodes/episode-0001.json", sha256: "1".repeat(64) },
    { episode_id: "e2", status: "conflict", code: "duplicate_source", path: "episodes/episode-0002.json", sha256: "2".repeat(64) },
    { episode_id: "e3", status: "future_status", code: "x" },
  ],
  execution_events: [
    {
      record_id: "robot-one/recorder/received/1",
      producer: { component: "robot-one/recorder", version: "1" },
      event_type: "received",
      event_seq: 1,
      occurred_at: "2026-11-26T09:00:00Z",
      status: "accepted",
      code: "",
    },
    {
      event: {
        event_type: "reported_done",
        occurred_at: "2026-11-26T09:30:00Z",
        operator_id: "operator-one",
        robot_id: "robot-one",
      },
      status: "rejected",
      code: "reference_mismatch",
    },
  ],
};
const receipt = H.readReturnReceipt(jsReceiptRaw);
check(receipt !== null && receipt.transfer_id === "return-20261126-001", "回执可读取");
check(receipt.items.length === 3 && receipt.items[0].status === "accepted" &&
      receipt.items[0].path === "episodes/episode-0001.json",
  "逐项状态、路径与摘要原样读取");
check(receipt.items[2].status === "future_status", "未知逐项结论原样保留，不猜成已接收");
check(receipt.executionEvents.length === 2, "执行事件数组可读取");
check(receipt.executionEvents[0].kind === "received" &&
      receipt.executionEvents[0].recordId === "robot-one/recorder/received/1" &&
      receipt.executionEvents[0].producer === "robot-one/recorder@1" &&
      receipt.executionEvents[0].eventSeq === "1",
  "扁平执行事件记录/生产者/序号可读取");
check(receipt.executionEvents[1].kind === "reported_done" &&
      receipt.executionEvents[1].operatorId === "operator-one" &&
      receipt.executionEvents[1].robotId === "robot-one" &&
      receipt.executionEvents[1].status === "rejected",
  "嵌套 {event:{...}} 事实可读取，状态单独保留");
check(H.returnItemLabel("accepted") === "已接收" && H.returnItemTone("accepted") === "green",
  "逐项结论有中文文案与色调");
check(H.returnItemLabel("future_status") === "future_status" && H.returnItemTone("future_status") === "gray",
  "未知逐项结论原样显示");
check(H.returnItemLabel("") === "状态未知", "缺失逐项结论写状态未知");
check(H.returnBatchLabel("partial") === "部分接收" && H.returnBatchLabel("future") === "future",
  "批次状态已知中文、未知原样");
check(H.returnBatchTone("accepted") === "green" && H.returnBatchTone("partial") === "orange" &&
      H.returnBatchTone("future") === "gray",
  "批次状态色调不把未知/部分接收画成成功");
check(H.returnBatchLabel("") === "状态未知（以逐项结果为准）", "缺失批次状态不按逐项推断");
check(H.executionEventLabel("reported_done").includes("执行方报告") &&
      !H.executionEventLabel("cancel_received").includes("已停止"),
  "事件文案说明是执行方报告，不声称设备已停止");
const jsCounts = H.countReturnItems(receipt.items);
check(jsCounts.total === 3 && jsCounts.byStatus.accepted === 1 &&
      jsCounts.byStatus.conflict === 1 && jsCounts.byStatus.future_status === 1,
  "逐项计数按原始结论码");
const safeReceipt = H.readReturnReceipt({
  transfer_id: "return-safe", items: [null, 3, { episode_id: "e", status: "accepted" }], execution_events: "no",
});
check(safeReceipt !== null && safeReceipt.items.length === 3 && safeReceipt.executionEvents.length === 0,
  "缺失/畸形数组与条目不抛错");
check(H.readReturnReceipt({ transfer_id: "bad/id", items: [] }) === null, "非法 transfer_id 的回执不被接受");
const jsJoinedReceipt = H.readReturnReceipt({
  transfer_id: "return-joined",
  items: [{ episode_id: "e1", status: "rejected", code: "reference_mismatch" }],
  manifest: {
    episodes: [
      { episode_id: "e1", path: "episodes/0.json", sha256: "9".repeat(64) },
      { episode_id: "e2", path: "episodes/1.json", sha256: "8".repeat(64) },
    ],
  },
});
check(jsJoinedReceipt !== null && jsJoinedReceipt.items[0].sha256 === "9".repeat(64) &&
      jsJoinedReceipt.items[0].path === "episodes/0.json",
  "稳定逐项回执缺 path/SHA 时按 episode_id 从 manifest.episodes 补齐，不跨条匹配");
const jsExplicitReceipt = H.readReturnReceipt({
  transfer_id: "return-explicit",
  items: [{ episode_id: "e1", status: "accepted", sha256: "7".repeat(64), path: "explicit.json" }],
  manifest: { episodes: [{ episode_id: "e1", path: "episodes/0.json", sha256: "9".repeat(64) }] },
});
check(jsExplicitReceipt !== null && jsExplicitReceipt.items[0].sha256 === "7".repeat(64) &&
      jsExplicitReceipt.items[0].path === "explicit.json",
  "逐项自带 path/SHA 优先于 manifest 映射");

// ---- 5) 客户端路径与写请求 ----

console.log("客户端：交接/回流路径、幂等键与状态版本");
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
await api.issueHandover(kTaskId,
  { expected_state_version: 3, execution_order_id: kOrderId, transfer_id: kTransfer }, "idem-issue");
await api.getHandover(kTaskId, kTransfer);
await api.listTransfers(kTaskId, "handovers");
await api.listTransfers(kTaskId, "returns", "opaque-cursor");
await api.importReturn(kTaskId, { artifact: kArtifact }, "idem-return");
await api.getReturn(kTaskId, "return-20261126-001");

check(calls.every(([, req]) => req.headers["X-Project-ID"] === "p" && req.credentials === "include"),
  "所有请求绑定当前项目会话");
check(calls[0][0].endsWith(`/v1/collection-tasks/${kTaskId}/handovers`), "签发交接路径");
check(calls[0][1].headers["Idempotency-Key"] === "idem-issue" &&
      calls[0][1].headers["X-CSRF-Token"] === "csrf",
  "签发交接带幂等键与 CSRF");
const jsIssueBody = JSON.parse(calls[0][1].body);
check(jsIssueBody.expected_state_version === 3 &&
      jsIssueBody.execution_order_id === kOrderId && jsIssueBody.transfer_id === kTransfer,
  "签发正文含状态版本、执行单与 transfer_id");
check(calls[1][0].endsWith(`/v1/collection-tasks/${kTaskId}/handovers/${kTransfer}`), "交接回读路径");
check(calls[1][1].headers["Idempotency-Key"] === undefined, "GET 交接不带幂等键");
check(calls[2][0].endsWith(`/v1/collection-tasks/${kTaskId}/handovers`), "交接列表路径");
check(calls[3][0].endsWith(`/v1/collection-tasks/${kTaskId}/returns?cursor=opaque-cursor`), "回执列表路径保留游标");
check(calls[2][1].headers["Idempotency-Key"] === undefined &&
      calls[3][1].headers["Idempotency-Key"] === undefined, "GET 列表不带幂等键");
check(calls[4][0].endsWith(`/v1/collection-tasks/${kTaskId}/returns`), "回流登记路径");
check(calls[4][1].headers["Idempotency-Key"] === "idem-return", "回流登记带幂等键");
const jsReturnBody = JSON.parse(calls[4][1].body);
check(JSON.stringify(jsReturnBody) === JSON.stringify({ artifact: kArtifact }),
  "回流正文只含 artifact，且刻意不带 expected_state_version");
check(calls[5][0].endsWith(`/v1/collection-tasks/${kTaskId}/returns/return-20261126-001`), "回执回读路径");
check(calls.length === 6, "仅发出交接、两个列表与回流读写共 6 个请求");

await assert.rejects(api.issueHandover(kTaskId,
  { expected_state_version: 0, execution_order_id: kOrderId, transfer_id: kTransfer }, "k"), TypeError);
await assert.rejects(api.issueHandover(kTaskId,
  { expected_state_version: 1, execution_order_id: "", transfer_id: kTransfer }, "k"), TypeError);
await assert.rejects(api.issueHandover(kTaskId,
  { expected_state_version: 1, execution_order_id: kOrderId, transfer_id: "bad/id" }, "k"), TypeError);
await assert.rejects(api.getHandover(kTaskId, "bad/id"), TypeError);
await assert.rejects(api.getReturn("bad-task", "return-1"), TypeError);
await assert.rejects(api.importReturn("bad-task", { artifact: kArtifact }, "k"), TypeError);
check(calls.length === 6, "非法交接/回流调用在本地被拒，不发请求");
check(isCollectionTaskId(kTaskId), "任务身份仍按 32 位小写十六进制校验");

console.log("能力闸门：交接独立于主能力");
for (const [jsBody, bExpect] of [
  [{ enabled: true }, true],
  [{ enabled: false, handover_enabled: true }, true],
  [{ handover_enabled: true }, true],
  [{ enabled: false }, false],
  [{ handover_enabled: "true" }, false],
  [{}, false],
]) {
  globalThis.fetch = async () => ({ ok: true, status: 200, json: async () => jsBody });
  check(await probeCapability(client) === bExpect, `能力响应 ${JSON.stringify(jsBody)} → ${bExpect}`);
}
globalThis.fetch = async () => ({ ok: false, status: 404, json: async () => ({ error: { code: "not_found" } }) });
check(await probeCapability(client) === false, "能力不可用时返回 false，不抛错");

console.log(nFailed === 0 ? "\n全部通过" : `\n存在失败：${nFailed} 项`);
process.exit(nFailed === 0 ? 0 : 1);
