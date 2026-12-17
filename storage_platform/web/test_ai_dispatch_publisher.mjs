// AI 派发预览发布器契约测试。
//
// 覆盖：环境门控、合成白名单 fail-closed、响应分类、字段映射、spool 原子
// 写入（不覆盖 / 不创建目录 / 0600 普通文件）、代理观察不干扰转发、日志不泄密。
//
// 不联网、不启动 Vite preview：用 EventEmitter 伪造 http-proxy 的
// proxyReq / proxyRes 事件，直接驱动真实模块。
//
// 运行：node web/test_ai_dispatch_publisher.mjs

import { strict as assert } from "node:assert";
import { EventEmitter } from "node:events";
import {
  chmodSync,
  existsSync,
  mkdirSync,
  mkdtempSync,
  readFileSync,
  readdirSync,
  rmSync,
  statSync,
  writeFileSync,
} from "node:fs";
import { tmpdir } from "node:os";
import { join } from "node:path";
import {
  createAiDispatchPublisher,
  kDispatchEnv,
  resolveDispatchConfig,
} from "./aiDispatchPublisher.mjs";

const kProject = "b".repeat(32);
const kPackage = "a".repeat(32);
const kDigest = "c".repeat(64);
const kOtherPackage = "d".repeat(32);
const kOtherDigest = "e".repeat(64);
const kFixedNow = 1_700_000_123_456;

const kTaskId = (n) => n.toString(16).padStart(32, "0");
const kOkTask = kTaskId(0x1001);

const kBaseTmp = existsSync("/tmp/opencode") ? "/tmp/opencode" : tmpdir();
const kRoot = mkdtempSync(join(kBaseTmp, "sp-ai-dispatch-"));

let nFailed = 0;
let nCase = 0;

function check(bCond, strWhat) {
  if (bCond) console.log(`  ok  ${strWhat}`);
  else {
    nFailed += 1;
    console.error(`FAIL ${strWhat}`);
  }
}

function section(strTitle) {
  console.log(`\n${strTitle}`);
}

function run(strName, fnBody) {
  try {
    fnBody();
  } catch (error) {
    nFailed += 1;
    console.error(`FAIL ${strName} 抛出异常：${error && error.stack ? error.stack : error}`);
  }
}

function freshDir(strTag) {
  nCase += 1;
  const strDir = join(kRoot, `${strTag}-${nCase}`);
  mkdirSync(strDir, { recursive: true });
  return strDir;
}

function makeSpool(strDir, nMode = 0o700) {
  const strSpool = join(strDir, "spool");
  mkdirSync(strSpool);
  chmodSync(strSpool, nMode);
  return strSpool;
}

function makeAllowlist(strDir, { items, raw, mode = 0o600 } = {}) {
  const strPath = join(strDir, "allow.json");
  writeFileSync(
    strPath,
    raw !== undefined ? raw : JSON.stringify(items !== undefined ? items : [allowItem()]),
    "utf8",
  );
  chmodSync(strPath, mode);
  return strPath;
}

function allowItem(jsOverrides = {}) {
  return {
    package_id: kPackage,
    source_version: 3,
    source_manifest_digest: kDigest,
    ...jsOverrides,
  };
}

function requestBody(jsOverrides = {}) {
  return {
    package_id: kPackage,
    source_version: 3,
    source_manifest_digest: kDigest,
    episode_index: 0,
    task_kind: "ANNOTATION_CANDIDATE",
    start_us: 0,
    end_us: 1,
    modalities: ["video"],
    config_revision: 1,
    outbound_consent: true,
    ...jsOverrides,
  };
}

function responseBody(strTaskId = kOkTask, jsOverrides = {}) {
  return {
    task_id: strTaskId,
    window_id: "window-1",
    revision: 1,
    state: "queued",
    replayed: false,
    execution_supported: true,
    admission: "production",
    ...jsOverrides,
  };
}

function envFor(
  strSpool,
  strAllowlist,
  strProjectId = kProject,
  { omitAllowlist = false } = {},
) {
  const jsEnv = {
    [kDispatchEnv.dir]: strSpool,
    [kDispatchEnv.projectId]: strProjectId,
  };
  if (!omitAllowlist) jsEnv[kDispatchEnv.allowlist] = strAllowlist;
  return jsEnv;
}

// `allowlist` 控制是否设置 SP_AI_SYNTHETIC_PACKAGES_FILE：
//   true      → 写入 0600 JSON 白名单文件并设置变量（默认，覆盖既有断言）
//   false     → 完全不设置该变量（无包选择门控）
//   "empty"   → 设置为空字符串（同样视为无包选择门控）
function setup({
  items,
  allowRaw,
  allowMode = 0o600,
  allowlist = true,
  spoolMode = 0o700,
  spoolMissing = false,
  projectId = kProject,
  now = kFixedNow,
  tag = "case",
} = {}) {
  const strDir = freshDir(tag);
  const strSpool = spoolMissing ? join(strDir, "absent-spool") : makeSpool(strDir, spoolMode);
  let strAllowlist = null;
  if (allowlist === true) {
    strAllowlist = makeAllowlist(strDir, {
      items: items !== undefined ? items : [allowItem()],
      raw: allowRaw,
      mode: allowMode,
    });
  } else if (allowlist === "empty") {
    strAllowlist = "";
  }
  const jsEnv = allowlist === false
    ? envFor(strSpool, null, projectId, { omitAllowlist: true })
    : envFor(strSpool, strAllowlist, projectId);
  const vLogs = [];
  const jsPublisher = createAiDispatchPublisher(
    jsEnv,
    { logger: (strLine) => vLogs.push(strLine), now: () => now },
  );
  const jsProxy = jsPublisher === null ? null : new EventEmitter();
  if (jsPublisher !== null) jsPublisher.configure(jsProxy);
  return { dir: strDir, spool: strSpool, allowlist: strAllowlist, publisher: jsPublisher, logs: vLogs, proxy: jsProxy };
}

function bodyWithoutIdentity(jsOverrides = {}) {
  const jsBody = requestBody(jsOverrides);
  delete jsBody.package_id;
  delete jsBody.source_version;
  delete jsBody.source_manifest_digest;
  return jsBody;
}

function toBuf(chunk, encoding) {
  if (Buffer.isBuffer(chunk)) return chunk;
  if (typeof chunk === "string") {
    return Buffer.from(chunk, typeof encoding === "string" ? encoding : "utf8");
  }
  if (chunk instanceof Uint8Array) return Buffer.from(chunk);
  return Buffer.from(String(chunk));
}

function makeProxyReq() {
  const vForwarded = [];
  return {
    vForwarded,
    write(chunk, encoding, callback) {
      if (chunk !== undefined && chunk !== null && typeof chunk !== "function") {
        vForwarded.push(toBuf(chunk, encoding));
      }
      if (typeof encoding === "function") encoding();
      else if (typeof callback === "function") callback();
      return true;
    },
    end(chunk, encoding, callback) {
      if (chunk !== undefined && chunk !== null && typeof chunk !== "function") {
        vForwarded.push(toBuf(chunk, encoding));
      }
      const fnCb = typeof chunk === "function"
        ? chunk
        : (typeof encoding === "function" ? encoding : callback);
      if (typeof fnCb === "function") fnCb();
      return this;
    },
  };
}

function exchange(jsProxy, {
  method = "POST",
  url = "/v1/ai-tasks",
  requestBody: jsRequestBody,
  requestRaw,
  status = 201,
  responseBody: jsResponseBody,
  responseRaw,
} = {}) {
  assert.ok(jsProxy !== null, "发布器已启用");
  const jsReq = { method, url };
  const jsRes = {};
  const vResKeysBefore = Object.keys(jsRes).sort();
  const strReqBefore = JSON.stringify(jsReq);

  const jsProxyReq = makeProxyReq();
  jsProxy.emit("proxyReq", jsProxyReq, jsReq, jsRes);

  const bufReq = requestRaw !== undefined
    ? toBuf(requestRaw)
    : (jsRequestBody !== undefined
      ? Buffer.from(JSON.stringify(jsRequestBody), "utf8")
      : Buffer.alloc(0));
  if (bufReq.length > 0) jsProxyReq.write(bufReq);
  jsProxyReq.end();

  const jsProxyRes = new EventEmitter();
  jsProxyRes.statusCode = status;
  const bufRes = responseRaw !== undefined
    ? toBuf(responseRaw)
    : (jsResponseBody !== undefined
      ? Buffer.from(JSON.stringify(jsResponseBody), "utf8")
      : Buffer.alloc(0));

  let bufObserved = Buffer.alloc(0);
  jsProxy.emit("proxyRes", jsProxyRes, jsReq, jsRes);
  jsProxyRes.on("data", (chunk) => {
    bufObserved = Buffer.concat([bufObserved, toBuf(chunk)]);
  });
  if (bufRes.length === 1) {
    jsProxyRes.emit("data", bufRes);
  } else if (bufRes.length > 1) {
    const nCut = Math.max(1, Math.floor(bufRes.length / 2));
    jsProxyRes.emit("data", bufRes.subarray(0, nCut));
    jsProxyRes.emit("data", bufRes.subarray(nCut));
  }
  jsProxyRes.emit("end");

  return {
    req: jsReq,
    res: jsRes,
    proxyReq: jsProxyReq,
    proxyRes: jsProxyRes,
    bufReq,
    bufRes,
    bufObserved,
    bufForwarded: Buffer.concat(jsProxyReq.vForwarded),
    bReqUnchanged: JSON.stringify(jsReq) === strReqBefore,
    bResUnchanged: JSON.stringify(Object.keys(jsRes).sort()) === JSON.stringify(vResKeysBefore),
  };
}

function dirFiles(strDir) {
  if (!existsSync(strDir)) return [];
  return readdirSync(strDir).sort();
}

function ticketFiles(strSpool) {
  return dirFiles(strSpool).filter((strName) =>
    /^(qc|annotation)-[0-9a-f]{32}\.json$/.test(strName));
}

function readTicket(strSpool, strKind, strTaskId) {
  const strPath = join(strSpool, `${strKind}-${strTaskId}.json`);
  const jsStat = statSync(strPath);
  return {
    path: strPath,
    text: readFileSync(strPath, "utf8"),
    mode: jsStat.mode & 0o777,
    isFile: jsStat.isFile(),
  };
}

function expectPublished(strLabel, c, strTaskId, strKind, nSchema, jsRequestBody = requestBody()) {
  const vTickets = ticketFiles(c.spool);
  check(vTickets.length === 1 && vTickets[0] === `${strKind}-${strTaskId}.json`,
    `${strLabel}：写出唯一票据 ${strKind}-${strTaskId}.json（实际 ${JSON.stringify(vTickets)}）`);
  if (vTickets.length !== 1) return null;
  const jsTicket = readTicket(c.spool, strKind, strTaskId);
  const jsExpected = {
    claim_schema_version: nSchema,
    created_at_ms: kFixedNow,
    kind: strKind,
    project_id: kProject,
    task_id: strTaskId,
  };
  check(jsTicket.text === JSON.stringify(jsExpected),
    `${strLabel}：票据恰好五个键、键序排序、紧凑序列化`);
  check(jsTicket.mode === 0o600 && jsTicket.isFile,
    `${strLabel}：票据是 0600 普通文件（mode=${jsTicket.mode.toString(8)}, isFile=${jsTicket.isFile}）`);
  const jsParsed = JSON.parse(jsTicket.text);
  check(Number.isInteger(jsParsed.created_at_ms) && typeof jsParsed.created_at_ms === "number",
    `${strLabel}：created_at_ms 是非布尔整数`);
  check(Object.keys(jsParsed).sort().join(",") ===
    "claim_schema_version,created_at_ms,kind,project_id,task_id",
  `${strLabel}：键集合恰好为合同五键`);
  check(jsParsed.project_id === kProject && jsParsed.task_id === strTaskId,
    `${strLabel}：project_id / task_id 绑定正确`);
  check(jsParsed.kind === strKind && jsParsed.claim_schema_version === nSchema,
    `${strLabel}：kind / claim_schema_version 映射正确`);
  return jsTicket;
}

function expectSkipped(strLabel, c, strReasonCode) {
  check(ticketFiles(c.spool).length === 0, `${strLabel}：不写票据`);
  check(c.logs.some((strLine) => strLine.includes(`reason=${strReasonCode}`)),
    `${strLabel}：日志含 reason=${strReasonCode}（实际 ${JSON.stringify(c.logs)}）`);
}

// ---------------------------------------------------------------------------
section("1. 环境门控");
run("env gating", () => {
  const c0 = setup({ tag: "gate" });
  const jsEnv = envFor(c0.spool, c0.allowlist);

  check(resolveDispatchConfig(jsEnv).config !== null, "三个变量齐全：解析出配置");
  check(resolveDispatchConfig({}).config === null &&
    resolveDispatchConfig({}).reason === null, "三个变量全缺：静默不启用");

  // 仅两个必需变量即启用；白名单变量缺省/空串都合法，config.allowlistFile 为 null。
  {
    const jsRequiredOnly = envFor(c0.spool, null, kProject, { omitAllowlist: true });
    const jsResolved = resolveDispatchConfig(jsRequiredOnly);
    check(jsResolved.config !== null && jsResolved.reason === null,
      "仅 SP_AI_DISPATCH_DIR + SP_AI_DISPATCH_PROJECT_ID：启用");
    check(jsResolved.config.allowlistFile === null, "白名单变量缺省：allowlistFile 为 null");
    const vLogs = [];
    const jsPub = createAiDispatchPublisher(jsRequiredOnly, { logger: (strLine) => vLogs.push(strLine) });
    check(jsPub !== null && jsPub.enabled === true, "白名单变量缺省：发布器启用");
    check(typeof jsPub.configure === "function", "白名单变量缺省：暴露 configure(proxy)");
    check(vLogs.length === 0, "白名单变量缺省：attach 前不打印日志");

    const jsEmptyAllow = { ...jsRequiredOnly, [kDispatchEnv.allowlist]: "" };
    const jsResolvedEmpty = resolveDispatchConfig(jsEmptyAllow);
    check(jsResolvedEmpty.config !== null && jsResolvedEmpty.config.allowlistFile === null,
      "白名单变量为空串：启用且 allowlistFile 为 null");
    check(createAiDispatchPublisher(jsEmptyAllow) !== null, "白名单变量为空串：发布器启用");
  }

  for (const [strLabel, strKey] of [
    ["SP_AI_DISPATCH_DIR", kDispatchEnv.dir],
    ["SP_AI_DISPATCH_PROJECT_ID", kDispatchEnv.projectId],
  ]) {
    const jsPartial = { ...jsEnv };
    delete jsPartial[strKey];
    const vLogs = [];
    const jsPub = createAiDispatchPublisher(jsPartial, { logger: (strLine) => vLogs.push(strLine) });
    check(jsPub === null, `缺少 ${strLabel}：不启用`);
    check(vLogs.length === 0, `缺少 ${strLabel}：不打印日志（保持既有行为）`);

    const jsEmpty = { ...jsEnv, [strKey]: "" };
    check(createAiDispatchPublisher(jsEmpty) === null, `${strLabel} 为空字符串：不启用`);
  }

  for (const [strLabel, strProjectId] of [
    ["大写十六进制", "A".repeat(32)],
    ["31 位", "b".repeat(31)],
    ["非十六进制", "z".repeat(32)],
  ]) {
    for (const [strModeLabel, jsAllowOpts] of [
      ["有白名单", { allowlist: true }],
      ["无白名单", { allowlist: false }],
    ]) {
      const c = setup({ tag: "gate-bad-project", projectId: strProjectId, ...jsAllowOpts });
      check(c.publisher === null, `项目 ID ${strLabel}（${strModeLabel}）：fail-closed 不启用`);
      check(c.logs.length === 1 && c.logs[0].includes("reason=project-id-invalid"),
        `项目 ID ${strLabel}（${strModeLabel}）：输出一行 project-id-invalid（实际 ${JSON.stringify(c.logs)}）`);
    }
  }

  check(c0.publisher !== null && c0.publisher.enabled === true, "三变量齐全：启用");
  check(typeof c0.publisher.configure === "function", "启用对象暴露 configure(proxy)");

  // attach 日志说明是否启用包门控。
  check(c0.logs.some((strLine) => strLine.includes("ai-dispatch: enabled packages=allowlist")),
    `有白名单：attach 日志 packages=allowlist（实际 ${JSON.stringify(c0.logs)}）`);
  {
    const cAny = setup({ allowlist: false, tag: "gate-any-log" });
    check(cAny.logs.some((strLine) => strLine.includes("ai-dispatch: enabled packages=any")),
      `无白名单：attach 日志 packages=any（实际 ${JSON.stringify(cAny.logs)}）`);
  }
});

// ---------------------------------------------------------------------------
section("2. 合成白名单 fail-closed");
run("allowlist", () => {
  {
    const c = setup({ items: [], tag: "allow-empty" });
    exchange(c.proxy, { requestBody: requestBody(), responseBody: responseBody() });
    expectSkipped("空白名单", c, "allowlist-empty");
  }
  {
    const c = setup({ tag: "allow-match" });
    exchange(c.proxy, { requestBody: requestBody(), responseBody: responseBody() });
    expectPublished("精确三元组匹配", c, kOkTask, "annotation", 2);
  }
  let nMissId = 0x2000;
  for (const [strLabel, jsOverrides] of [
    ["package_id 不匹配", { package_id: kOtherPackage }],
    ["source_version 不匹配", { source_version: 4 }],
    ["source_manifest_digest 不匹配", { source_manifest_digest: kOtherDigest }],
  ]) {
    const c = setup({ tag: "allow-miss" });
    const strTaskId = kTaskId(nMissId);
    nMissId += 1;
    exchange(c.proxy, {
      requestBody: requestBody(jsOverrides),
      responseBody: responseBody(strTaskId),
    });
    expectSkipped(strLabel, c, "allowlist-miss");
  }
  {
    const c = setup({ allowRaw: "{not-a-json-array", tag: "allow-badjson" });
    exchange(c.proxy, { requestBody: requestBody(), responseBody: responseBody(kTaskId(0x2001)) });
    expectSkipped("白名单不是 JSON", c, "allowlist-invalid");
  }
  {
    const c = setup({
      allowRaw: JSON.stringify([{ package_id: kPackage, source_version: 3, source_manifest_digest: "zz" }]),
      tag: "allow-baditem",
    });
    exchange(c.proxy, { requestBody: requestBody(), responseBody: responseBody(kTaskId(0x2002)) });
    expectSkipped("白名单条目 digest 非法", c, "allowlist-invalid");
  }
  {
    const c = setup({
      allowRaw: JSON.stringify([{ package_id: kPackage, source_version: "3", source_manifest_digest: kDigest }]),
      tag: "allow-string-version",
    });
    exchange(c.proxy, { requestBody: requestBody(), responseBody: responseBody(kTaskId(0x2003)) });
    expectSkipped("白名单 source_version 是字符串", c, "allowlist-invalid");
  }
  {
    const c = setup({ allowMode: 0o644, tag: "allow-mode" });
    exchange(c.proxy, { requestBody: requestBody(), responseBody: responseBody(kTaskId(0x2004)) });
    expectSkipped("白名单 mode 0644", c, "allowlist-insecure");
  }
  {
    // 操作者可在运行期更新白名单：同一发布器先空白后有条目。
    const c = setup({ items: [], tag: "allow-reread" });
    const strTaskId = kTaskId(0x2005);
    exchange(c.proxy, { requestBody: requestBody(), responseBody: responseBody(strTaskId) });
    check(ticketFiles(c.spool).length === 0, "白名单为空时首次请求不发布");
    writeFileSync(c.allowlist, JSON.stringify([allowItem()]), "utf8");
    chmodSync(c.allowlist, 0o600);
    exchange(c.proxy, { requestBody: requestBody(), responseBody: responseBody(strTaskId) });
    check(ticketFiles(c.spool).length === 1, "更新白名单后无需重启即可发布");
  }
});

// ---------------------------------------------------------------------------
section("2b. 无白名单模式（可选包门控）");
run("optional allowlist", () => {
  for (const [strModeLabel, jsAllowOpts] of [
    ["变量缺省", { allowlist: false }],
    ["变量为空串", { allowlist: "empty" }],
  ]) {
    {
      const c = setup({ ...jsAllowOpts, tag: "noallow-any-identity" });
      const strTaskId = kTaskId(0x2501);
      exchange(c.proxy, {
        requestBody: requestBody({
          package_id: kOtherPackage,
          source_version: 99,
          source_manifest_digest: kOtherDigest,
        }),
        responseBody: responseBody(strTaskId),
      });
      expectPublished(`${strModeLabel}：任意三元组`, c, strTaskId, "annotation", 2);
    }
    {
      const c = setup({ ...jsAllowOpts, tag: "noallow-no-identity" });
      const strTaskId = kTaskId(0x2502);
      const jsBody = bodyWithoutIdentity();
      check(jsBody.package_id === undefined && jsBody.source_version === undefined &&
        jsBody.source_manifest_digest === undefined,
      `${strModeLabel}：请求体确实不含三元组字段`);
      exchange(c.proxy, { requestBody: jsBody, responseBody: responseBody(strTaskId) });
      expectPublished(`${strModeLabel}：请求体无三元组字段`, c, strTaskId, "annotation", 2);
    }
  }

  {
    const c = setup({ allowlist: false, tag: "noallow-replayed" });
    exchange(c.proxy, {
      requestBody: bodyWithoutIdentity(),
      responseBody: responseBody(kTaskId(0x2510), { replayed: true }),
    });
    expectSkipped("无白名单 replayed:true", c, "replayed");
  }
  for (const nStatus of [200, 202, 409, 500]) {
    const c = setup({ allowlist: false, tag: "noallow-status" });
    exchange(c.proxy, {
      requestBody: bodyWithoutIdentity(),
      responseBody: responseBody(kTaskId(0x2520 + nStatus)),
      status: nStatus,
    });
    expectSkipped(`无白名单 HTTP ${nStatus}`, c, "status");
  }
  {
    const c = setup({ allowlist: false, tag: "noallow-exec" });
    exchange(c.proxy, {
      requestBody: bodyWithoutIdentity(),
      responseBody: responseBody(kTaskId(0x2530), { execution_supported: false }),
    });
    expectSkipped("无白名单 execution_supported:false", c, "execution-unsupported");
  }
  for (const [strLabel, strTaskId] of [
    ["非十六进制", "z".repeat(32)],
    ["31 位", "1".repeat(31)],
  ]) {
    const c = setup({ allowlist: false, tag: "noallow-taskid" });
    exchange(c.proxy, {
      requestBody: bodyWithoutIdentity(),
      responseBody: responseBody(strTaskId),
    });
    expectSkipped(`无白名单 task_id ${strLabel}`, c, "task-id-invalid");
  }
  {
    const c = setup({ allowlist: false, tag: "noallow-bigreq" });
    exchange(c.proxy, {
      requestBody: bodyWithoutIdentity({ padding: "x".repeat(70000) }),
      responseBody: responseBody(kTaskId(0x2540)),
    });
    expectSkipped("无白名单请求正文超过 65536 字节", c, "body-oversize");
  }
  {
    const c = setup({ allowlist: false, tag: "noallow-bigres" });
    exchange(c.proxy, {
      requestBody: bodyWithoutIdentity(),
      responseBody: responseBody(kTaskId(0x2541), { padding: "x".repeat(70000) }),
    });
    expectSkipped("无白名单响应正文超过 65536 字节", c, "body-oversize");
  }
  {
    const c = setup({ allowlist: false, tag: "noallow-kind" });
    exchange(c.proxy, {
      requestBody: bodyWithoutIdentity({ task_kind: "OTHER" }),
      responseBody: responseBody(kTaskId(0x2550)),
    });
    expectSkipped("无白名单 task_kind 非法", c, "task-kind-invalid");
  }
  for (const [strLabel, jsOpts] of [
    ["子路径", { url: "/v1/ai-tasks/extra" }],
    ["GET", { method: "GET" }],
    ["其他路径", { url: "/v1/other" }],
    ["PUT 目标路径", { method: "PUT" }],
  ]) {
    const c = setup({ allowlist: false, tag: "noallow-ignore" });
    exchange(c.proxy, {
      ...jsOpts,
      requestBody: bodyWithoutIdentity(),
      responseBody: responseBody(kTaskId(0x2560)),
    });
    check(ticketFiles(c.spool).length === 0, `无白名单 ${strLabel}：不发布`);
    check(c.logs.filter((strLine) => /skipped|published/.test(strLine)).length === 0,
      `无白名单 ${strLabel}：不产生决策日志`);
  }
});

// ---------------------------------------------------------------------------
section("3. 响应分类");
run("response classification", () => {
  {
    const c = setup({ tag: "class-ok" });
    exchange(c.proxy, { requestBody: requestBody(), responseBody: responseBody(kTaskId(0x3001)) });
    expectPublished("201 全新任务", c, kTaskId(0x3001), "annotation", 2);
  }
  for (const [strLabel, jsOverrides] of [
    ["replayed:true", { replayed: true }],
    ["execution_supported:false", { execution_supported: false }],
    ["task_id 非十六进制", { task_id: "z".repeat(32) }],
    ["task_id 31 位", { task_id: "1".repeat(31) }],
  ]) {
    const c = setup({ tag: "class-skip" });
    exchange(c.proxy, {
      requestBody: requestBody(),
      responseBody: responseBody(kTaskId(0x3100), jsOverrides),
    });
    check(ticketFiles(c.spool).length === 0, `${strLabel}：不发布`);
  }
  for (const nStatus of [200, 201, 202, 409, 403, 500]) {
    const c = setup({ tag: "class-status" });
    const strTaskId = kTaskId(0x3200 + nStatus);
    exchange(c.proxy, {
      requestBody: requestBody(),
      responseBody: responseBody(strTaskId),
      status: nStatus,
    });
    if (nStatus === 201) {
      check(ticketFiles(c.spool).length === 1, "HTTP 201：发布");
    } else {
      check(ticketFiles(c.spool).length === 0, `HTTP ${nStatus}：不发布`);
    }
  }
  {
    const c = setup({ tag: "class-bigresp" });
    const jsBig = responseBody(kTaskId(0x3301), { padding: "x".repeat(70000) });
    exchange(c.proxy, { requestBody: requestBody(), responseBody: jsBig });
    expectSkipped("响应正文超过 65536 字节", c, "body-oversize");
  }
  {
    const c = setup({ tag: "class-bigreq" });
    const jsBig = requestBody({ padding: "x".repeat(70000) });
    exchange(c.proxy, { requestBody: jsBig, responseBody: responseBody(kTaskId(0x3302)) });
    expectSkipped("请求正文超过 65536 字节", c, "body-oversize");
  }
  {
    const c = setup({ tag: "class-nonobject" });
    exchange(c.proxy, {
      requestBody: requestBody(),
      responseBody: responseBody(kTaskId(0x3303)),
      responseRaw: "[]",
    });
    expectSkipped("响应体不是 JSON 对象", c, "response-body-invalid");
  }
  {
    const c = setup({ tag: "class-notaskkind" });
    exchange(c.proxy, {
      requestBody: requestBody({ task_kind: "OTHER" }),
      responseBody: responseBody(kTaskId(0x3304)),
    });
    expectSkipped("请求 task_kind 非法", c, "task-kind-invalid");
  }
});

// ---------------------------------------------------------------------------
section("4. 字段映射与票据内容");
run("field mapping", () => {
  {
    const c = setup({ tag: "map-annotation", now: kFixedNow });
    const strTaskId = kTaskId(0x4001);
    exchange(c.proxy, {
      requestBody: requestBody({ task_kind: "ANNOTATION_CANDIDATE" }),
      responseBody: responseBody(strTaskId),
    });
    expectPublished("annotation", c, strTaskId, "annotation", 2);
  }
  {
    const c = setup({ tag: "map-qc-plain", now: kFixedNow });
    const strTaskId = kTaskId(0x4002);
    exchange(c.proxy, {
      requestBody: requestBody({ task_kind: "QC_ADVISORY" }),
      responseBody: responseBody(strTaskId),
    });
    expectPublished("qc 无 qc_scope", c, strTaskId, "qc", 2);
  }
  {
    const c = setup({ tag: "map-qc-sync", now: kFixedNow });
    const strTaskId = kTaskId(0x4003);
    exchange(c.proxy, {
      requestBody: requestBody({ task_kind: "QC_ADVISORY", qc_scope: "episode_sync" }),
      responseBody: responseBody(strTaskId),
    });
    expectPublished("qc episode_sync", c, strTaskId, "qc", 3);
  }
  {
    const c = setup({ tag: "map-qc-episode", now: kFixedNow });
    const strTaskId = kTaskId(0x4004);
    exchange(c.proxy, {
      requestBody: requestBody({ task_kind: "QC_ADVISORY", qc_scope: "episode" }),
      responseBody: responseBody(strTaskId),
    });
    expectPublished("qc 旧 episode 范围", c, strTaskId, "qc", 2);
  }
});

// ---------------------------------------------------------------------------
section("5. spool 原子写入");
run("spool writes", () => {
  {
    const c = setup({ tag: "spool-clobber" });
    const strTaskId = kTaskId(0x5001);
    const strTarget = join(c.spool, `annotation-${strTaskId}.json`);
    writeFileSync(strTarget, "SENTINEL-CONTENT", "utf8");
    chmodSync(strTarget, 0o600);
    exchange(c.proxy, { requestBody: requestBody(), responseBody: responseBody(strTaskId) });
    check(readFileSync(strTarget, "utf8") === "SENTINEL-CONTENT",
      "已存在的票据文件不被覆盖");
    check(c.logs.some((strLine) => strLine.includes("reason=ticket-exists")),
      "EEXIST 记录 ticket-exists");
    check(dirFiles(c.spool).filter((strName) => strName.startsWith(".publish-")).length === 0,
      "临时文件总会被清理");
  }
  {
    const c = setup({ spoolMissing: true, tag: "spool-missing" });
    exchange(c.proxy, { requestBody: requestBody(), responseBody: responseBody(kTaskId(0x5002)) });
    check(!existsSync(c.spool), "缺失的 spool 目录不会被创建");
    check(ticketFiles(c.spool).length === 0, "缺失 spool 时什么都不写");
    check(c.logs.some((strLine) => strLine.includes("reason=spool-invalid")),
      "缺失 spool 记录 spool-invalid");
  }
  {
    const c = setup({ spoolMode: 0o755, tag: "spool-insecure" });
    exchange(c.proxy, { requestBody: requestBody(), responseBody: responseBody(kTaskId(0x5003)) });
    check(ticketFiles(c.spool).length === 0, "0755 spool 时什么都不写");
    check(c.logs.some((strLine) => strLine.includes("reason=spool-invalid")),
      "0755 spool 记录 spool-invalid");
  }
  {
    const c = setup({ spoolMode: 0o770, tag: "spool-group" });
    exchange(c.proxy, { requestBody: requestBody(), responseBody: responseBody(kTaskId(0x5004)) });
    check(ticketFiles(c.spool).length === 0, "0770 spool（group 位）时什么都不写");
  }
});

// ---------------------------------------------------------------------------
section("6. 观察不干扰转发");
run("proxy non-interference", () => {
  {
    const c = setup({ tag: "proxy-query" });
    const strTaskId = kTaskId(0x6001);
    const jsResult = exchange(c.proxy, {
      url: "/v1/ai-tasks?idempotency=1",
      requestBody: requestBody(),
      responseBody: responseBody(strTaskId),
    });
    check(ticketFiles(c.spool).length === 1, "POST /v1/ai-tasks?query 仍被识别（剥离查询串）");
    check(jsResult.bReqUnchanged, "req 未被修改");
    check(jsResult.bResUnchanged, "res 未新增/修改属性");
    check(jsResult.bufForwarded.equals(jsResult.bufReq), "转发给后端的请求字节未被修改");
    check(jsResult.bufObserved.equals(jsResult.bufRes), "响应数据监听器收到完整字节（未消费/丢失）");
  }
  for (const [strLabel, jsOpts] of [
    ["子路径", { url: "/v1/ai-tasks/extra" }],
    ["GET", { method: "GET" }],
    ["其他路径", { url: "/v1/other" }],
  ]) {
    const c = setup({ tag: "proxy-ignore" });
    exchange(c.proxy, {
      ...jsOpts,
      requestBody: requestBody(),
      responseBody: responseBody(kTaskId(0x6100)),
    });
    check(ticketFiles(c.spool).length === 0, `${strLabel}：不发布`);
    check(c.logs.filter((strLine) => /skipped|published/.test(strLine)).length === 0,
      `${strLabel}：不产生决策日志`);
  }
  {
    // 非目标方法但路径匹配：不得挂接观察者。
    const c = setup({ tag: "proxy-method" });
    exchange(c.proxy, {
      method: "PUT",
      requestBody: requestBody(),
      responseBody: responseBody(kTaskId(0x6200)),
    });
    check(ticketFiles(c.spool).length === 0, "PUT /v1/ai-tasks：不发布");
  }
});

// ---------------------------------------------------------------------------
section("7. 日志不泄密");
run("log secrecy", () => {
  const jsSecretRequest = requestBody({
    task_kind: "QC_ADVISORY",
    qc_scope: "episode_sync",
    lease_token: "lease-SECRET-abc",
    qc_target: {
      submission_id: "s".repeat(32),
      round: 1,
      annotation_digest: kOtherDigest,
      qc_ref_sha256: kOtherDigest,
    },
  });

  // 跳过决策。
  const cSkip = setup({ items: [allowItem({ source_version: 4 })], tag: "secret-skip" });
  exchange(cSkip.proxy, {
    requestBody: jsSecretRequest,
    responseBody: responseBody(kTaskId(0x7001), { replayed: true }),
  });
  check(cSkip.logs.length > 0, "跳过决策有日志");

  // 发布决策（有白名单）。
  const cPublish = setup({ tag: "secret-publish" });
  exchange(cPublish.proxy, {
    requestBody: jsSecretRequest,
    responseBody: responseBody(kTaskId(0x7002)),
  });

  // 发布决策（无白名单，任意三元组）。
  const cNoAllow = setup({ allowlist: false, tag: "secret-publish-any" });
  exchange(cNoAllow.proxy, {
    requestBody: jsSecretRequest,
    responseBody: responseBody(kTaskId(0x7003)),
  });
  check(cNoAllow.logs.some((strLine) => strLine.includes("packages=any")),
    "无白名单 attach 日志 packages=any");
  check(cPublish.logs.some((strLine) => strLine.includes("packages=allowlist")),
    "有白名单 attach 日志 packages=allowlist");

  const vAllLogs = [...cSkip.logs, ...cPublish.logs, ...cNoAllow.logs];
  const strAllLogs = vAllLogs.join("\n");
  check(!strAllLogs.includes("lease_token"), "日志不含字段名 lease_token");
  check(!strAllLogs.includes("lease-SECRET-abc"), "日志不含租约值");
  check(!strAllLogs.toLowerCase().includes("bearer"), "日志不含 Bearer 凭据");
  check(!strAllLogs.includes(kDigest), "日志不含白名单 manifest digest");
  check(!strAllLogs.includes(kOtherDigest), "日志不含请求 qc_target digest");
  check(!/[0-9a-f]{64}/.test(strAllLogs), "日志不含任何 64 位十六进制 digest");
  check(!strAllLogs.includes("source_manifest_digest"), "日志不含 manifest 字段名");
  check(cPublish.logs.some((strLine) =>
    strLine.includes("published") && strLine.includes("kind=qc") &&
    strLine.includes(`task=${kTaskId(0x7002)}`)),
  "发布日志只含非敏感的 kind / task");
  check(cNoAllow.logs.some((strLine) =>
    strLine.includes("published") && strLine.includes("kind=qc") &&
    strLine.includes(`task=${kTaskId(0x7003)}`)),
  "无白名单发布日志只含非敏感的 kind / task");
});

// ---------------------------------------------------------------------------
console.log("");
if (nFailed === 0) console.log("AI 派发预览发布器契约全部通过");
else console.error(`存在失败：${nFailed} 项`);

try {
  rmSync(kRoot, { recursive: true, force: true });
} catch {
  // 清理失败不影响判定。
}

process.exit(nFailed === 0 ? 0 : 1);
