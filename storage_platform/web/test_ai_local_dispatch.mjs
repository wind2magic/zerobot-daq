// LOCAL TEST ONLY：Vite preview AI 派发桥的契约/集成测试。
//
// 覆盖：
//   - Vite `configurePreviewServer` 安装（不安装 dev server）；
//   - 精确 POST /v1/ai-tasks：浏览器同源 Host/Origin、浏览器 Cookie/X-Project-ID；
//   - 原始请求正文与安全上下文头逐字节转发到本地 fake upstream；
//   - 不可变包版本 pin（package_id + source_version + source_manifest_digest）精确匹配；
//   - 发布前 GET 权威任务校验（project_id/kind/package/version/episode/window/state）；
//   - 全新 production 201 才发布；replay/fixture/错误/别名/未批准一律无 ticket；
//   - spool 0700、文件 0600、五字段之外的完整 pin + window_id、原子 no-replace；
//   - spool 失败 503 后，后端 replay 也永不补发。
//
// 不联网、不启动真实 provider、不调用真实后端；只使用 127.0.0.1 临时端口和
// /tmp/opencode 下的私有临时目录。

import { strict as assert } from "node:assert";
import {
  chmodSync,
  existsSync,
  lstatSync,
  mkdirSync,
  mkdtempSync,
  readFileSync,
  readdirSync,
  rmSync,
  statSync,
  symlinkSync,
  writeFileSync,
} from "node:fs";
import * as http from "node:http";
import { join } from "node:path";
import {
  classifyAiTaskPath,
  createAiLocalDispatchPlugin,
  isAiLocalDispatchConfigured,
  parseUpstreamOrigin,
} from "./ai-local-dispatch.mjs";

const kBaseTmp = "/tmp/opencode";
if (!existsSync(kBaseTmp)) mkdirSync(kBaseTmp, { recursive: true, mode: 0o700 });

const kProject = "b".repeat(32);
const kOtherProject = "c".repeat(32);
const kPackage = "a".repeat(32);
const kOtherPackage = "f".repeat(32);
const kDigest = "d".repeat(64);
const kOtherDigest = "e".repeat(64);
const kTaskId = "1".repeat(32);
const kWindowId = "2".repeat(32);
const kSourceVersion = 7;
const kEpisodeIndex = 3;
const kStartUs = 0;
const kEndUs = 4_000_000;
const kNowMs = 1_700_000_123_456;
const kCookie = "sp_session=abc123; theme=dark";
const kCsrf = "csrf-token-7";
const kUser = "user-local-7";
const kIdem = "idem-local-7";
const kContext = "context-probe-exact-value";

let nPass = 0;

function check(bCond, strWhat) {
  assert.ok(bCond, strWhat);
  nPass += 1;
  console.log(`ok ${strWhat}`);
}

function section(strTitle) {
  console.log(`\n# ${strTitle}`);
}

const kPin = {
  package_id: kPackage,
  source_version: kSourceVersion,
  source_manifest_digest: kDigest,
};

function baseBody(jsOverrides = {}) {
  return {
    package_id: kPackage,
    source_version: kSourceVersion,
    source_manifest_digest: kDigest,
    episode_index: kEpisodeIndex,
    task_kind: "QC_ADVISORY",
    start_us: kStartUs,
    end_us: kEndUs,
    modalities: ["image"],
    config_revision: 5,
    outbound_consent: true,
    qc_scope: "episode_sync",
    ...jsOverrides,
  };
}

function createReceipt(jsOverrides = {}) {
  return {
    task_id: kTaskId,
    window_id: kWindowId,
    revision: 1,
    state: "QUEUED",
    replayed: false,
    execution_supported: true,
    admission: "production",
    ...jsOverrides,
  };
}

function authoritativeTask(jsOverrides = {}) {
  return {
    task_id: kTaskId,
    project_id: kProject,
    kind: "QC_ADVISORY",
    state: "QUEUED",
    revision: 1,
    source_package_id: kPackage,
    source_version: kSourceVersion,
    episode_id: String(kEpisodeIndex),
    start_us: kStartUs,
    end_us: kEndUs,
    window_id: kWindowId,
    window_state: "QUEUED",
    ...jsOverrides,
  };
}

function sendJson(res, nStatus, jsBody) {
  const vBody = Buffer.from(JSON.stringify(jsBody));
  res.writeHead(nStatus, {
    "content-type": "application/json; charset=utf-8",
    "content-length": String(vBody.length),
  });
  res.end(vBody);
}

function listen(server) {
  return new Promise((resolve, reject) => {
    server.once("error", reject);
    server.listen(0, "127.0.0.1", () => resolve(server.address().port));
  });
}

function closeServer(server) {
  return new Promise((resolve) => {
    try {
      server.closeAllConnections?.();
    } catch {
      // ignore
    }
    server.close(() => resolve());
  });
}

const kSuccessRespond = (rec, res) => {
  if (rec.method === "POST" && rec.url === "/v1/ai-tasks") {
    sendJson(res, 201, createReceipt());
    return;
  }
  if (rec.method === "GET" && rec.url === `/v1/ai-tasks/${kTaskId}`) {
    sendJson(res, 200, authoritativeTask());
    return;
  }
  sendJson(res, 500, { error: { code: "unexpected" } });
};

async function makeHarness(jsOptions = {}) {
  const strCaseDir = mkdtempSync(join(kBaseTmp, "sp-ai-local-dispatch-"));
  chmodSync(strCaseDir, 0o700);
  const strSpoolDir = join(strCaseDir, "spool");
  mkdirSync(strSpoolDir, { mode: 0o700 });
  chmodSync(strSpoolDir, jsOptions.spoolMode ?? 0o700);
  const strPackagesPath = join(strCaseDir, "packages.json");
  const vPins = jsOptions.pins ?? [kPin];
  if (jsOptions.packages === "empty") {
    writeFileSync(strPackagesPath, "[]", { mode: 0o600 });
    chmodSync(strPackagesPath, 0o600);
  } else if (jsOptions.packages === "symlink") {
    const strTarget = join(strCaseDir, "packages-target.json");
    writeFileSync(strTarget, JSON.stringify(vPins), { mode: 0o600 });
    chmodSync(strTarget, 0o600);
    symlinkSync(strTarget, strPackagesPath);
  } else if (jsOptions.packages !== "missing") {
    writeFileSync(strPackagesPath, JSON.stringify(vPins), { mode: 0o600 });
    chmodSync(strPackagesPath, 0o600);
  }

  const jsUpstream = { requests: [] };
  const upstreamServer = http.createServer((req, res) => {
    const vChunks = [];
    req.on("data", (chunk) => vChunks.push(chunk));
    req.on("end", () => {
      const record = {
        method: req.method,
        url: req.url,
        headers: req.headers,
        body: Buffer.concat(vChunks),
      };
      jsUpstream.requests.push(record);
      try {
        (jsOptions.respond ?? kSuccessRespond)(record, res, jsUpstream);
      } catch {
        if (!res.headersSent) sendJson(res, 500, { error: { code: "fake-failure" } });
      }
    });
  });
  const nUpstreamPort = await listen(upstreamServer);

  const jsEnv = {
    SP_AI_DISPATCH_DIR: strSpoolDir,
    SP_AI_DISPATCH_PROJECT_ID: jsOptions.projectId ?? kProject,
    SP_API_ORIGIN: `http://127.0.0.1:${nUpstreamPort}`,
  };
  // packages === "unset"：完全不配置白名单环境变量（可选语义：不做包限制）。
  if (jsOptions.packages !== "unset") {
    jsEnv.SP_AI_SYNTHETIC_PACKAGES_FILE = strPackagesPath;
  }
  const plugin = createAiLocalDispatchPlugin({
    env: jsEnv,
    now: () => kNowMs,
  });
  check(typeof plugin.configurePreviewServer === "function",
    "插件提供 configurePreviewServer");
  check(!Object.prototype.hasOwnProperty.call(plugin, "configureServer"),
    "插件不安装 dev server 中间件");

  let fnMiddleware = null;
  const fakeViteServer = {
    config: { preview: { port: 0 } },
    httpServer: {},
    middlewares: {
      use(fn) {
        fnMiddleware = fn;
      },
    },
  };
  const jsHookResult = plugin.configurePreviewServer(fakeViteServer);
  if (jsHookResult && typeof jsHookResult.then === "function") await jsHookResult;
  check(typeof fnMiddleware === "function",
    "configurePreviewServer 注册了 create 中间件");

  const previewServer = http.createServer((req, res) => {
    fnMiddleware(req, res, () => {
      res.statusCode = 404;
      res.setHeader("content-type", "text/plain");
      res.end("not intercepted");
    });
  });
  const nPreviewPort = await listen(previewServer);

  return {
    strCaseDir,
    strSpoolDir,
    strPackagesPath,
    jsUpstream,
    nPreviewPort,
    jsEnv,
    async close() {
      await closeServer(previewServer);
      await closeServer(upstreamServer);
      rmSync(strCaseDir, { recursive: true, force: true });
    },
  };
}

function browserHeaders(nPreviewPort, jsOverrides = {}) {
  return {
    "content-type": "application/json",
    cookie: kCookie,
    "x-csrf-token": kCsrf,
    "x-user-id": kUser,
    "x-project-id": kProject,
    "idempotency-key": kIdem,
    origin: `http://127.0.0.1:${nPreviewPort}`,
    "x-context-probe": kContext,
    accept: "application/json",
    ...jsOverrides,
  };
}

function sendRequest(nPort, jsOptions = {}) {
  const strMethod = jsOptions.method ?? "POST";
  const strPath = jsOptions.path ?? "/v1/ai-tasks";
  const vBody = jsOptions.body == null
    ? null
    : (Buffer.isBuffer(jsOptions.body)
      ? jsOptions.body
      : Buffer.from(jsOptions.body, "utf8"));
  const jsHeaders = { ...(jsOptions.headers ?? {}) };
  if (vBody !== null && jsHeaders["content-length"] === undefined) {
    jsHeaders["content-length"] = String(vBody.length);
  }
  return new Promise((resolve, reject) => {
    const req = http.request({
      host: "127.0.0.1",
      port: nPort,
      method: strMethod,
      path: strPath,
      headers: jsHeaders,
      agent: false,
    }, (res) => {
      const vChunks = [];
      res.on("data", (chunk) => vChunks.push(chunk));
      res.on("end", () => resolve({
        status: res.statusCode,
        headers: res.headers,
        body: Buffer.concat(vChunks),
      }));
    });
    req.on("error", reject);
    if (vBody === null) req.end();
    else req.end(vBody);
  });
}

function ticketFile(strSpoolDir, strKind, strTaskId) {
  return join(strSpoolDir, `${strKind}-${strTaskId}.json`);
}

function readJsonResponse(jsResponse) {
  try {
    return JSON.parse(jsResponse.body.toString("utf8"));
  } catch {
    return null;
  }
}

function expectedTicket(jsBody, jsOverrides = {}) {
  return JSON.stringify({
    project_id: jsOverrides.project_id ?? kProject,
    task_id: jsOverrides.task_id ?? kTaskId,
    kind: jsOverrides.kind ?? "qc",
    claim_schema_version: jsOverrides.claim_schema_version ?? 3,
    created_at_ms: jsOverrides.created_at_ms ?? kNowMs,
    package_id: jsOverrides.package_id ?? jsBody.package_id,
    source_version: jsOverrides.source_version ?? jsBody.source_version,
    source_manifest_digest:
      jsOverrides.source_manifest_digest ?? jsBody.source_manifest_digest,
    episode_index: jsOverrides.episode_index ?? jsBody.episode_index,
    start_us: jsOverrides.start_us ?? jsBody.start_us,
    end_us: jsOverrides.end_us ?? jsBody.end_us,
    window_id: jsOverrides.window_id ?? kWindowId,
  });
}

// ---- 默认关闭 / 配置解析 ----

section("opt-in 与本地固定上游");
check(isAiLocalDispatchConfigured({}) === false,
  "未设置 SP_AI_DISPATCH_* 时不启用");
check(isAiLocalDispatchConfigured({
  SP_AI_DISPATCH_DIR: "/tmp/x",
  SP_AI_DISPATCH_PROJECT_ID: kProject,
}) === true,
  "两个 dispatch 变量同时设置才启用");
check(parseUpstreamOrigin("http://127.0.0.1:8080") !== null,
  "接受 http://127.0.0.1:8080");
check(parseUpstreamOrigin("http://127.0.0.1:8080/") !== null,
  "接受根路径 /");
check(parseUpstreamOrigin("http://localhost:8080") === null,
  "拒绝 localhost（可能解析到 IPv6）");
check(parseUpstreamOrigin("http://127.0.0.1:8080/v1") === null,
  "拒绝带路径的上游");
check(parseUpstreamOrigin("http://127.0.0.1:8080?x=1") === null,
  "拒绝带 query 的上游");
check(parseUpstreamOrigin("http://u:p@127.0.0.1:8080") === null,
  "拒绝带 userinfo 的上游");
check(classifyAiTaskPath("/v1/ai-tasks").kind === "exact",
  "精确 create 路径");
for (const strAlias of [
  "/v1/ai-tasks?x=1",
  "/v1/ai-tasks/",
  "/v1/ai-task%73",
  "/v1/%61i-tasks",
  "/v1/ai-tasks%2F",
  "/v1/x/../ai-tasks",
  "/v1//ai-tasks",
]) {
  check(classifyAiTaskPath(strAlias).kind === "alias",
    `别名路径绝不匹配 create：${strAlias}`);
}
check(classifyAiTaskPath(`/v1/ai-tasks/${kTaskId}/claim`).kind === "other",
  "worker 子路由不当作 create");

// ---- 成功：完整转发 + 权威 GET + 单次派发 ----

section("approved real-contract single dispatch");
{
  const h = await makeHarness({ respond: kSuccessRespond });
  try {
    const jsBody = baseBody();
    // 故意使用非规范排版，证明转发的是原始字节而不是重新序列化。
    const strRawBody = JSON.stringify(jsBody, null, 2);
    const jsResponse = await sendRequest(h.nPreviewPort, {
      body: strRawBody,
      headers: browserHeaders(h.nPreviewPort),
    });
    check(jsResponse.status === 201, "上游 201 原样回给浏览器");
    check(jsResponse.body.toString("utf8") === JSON.stringify(createReceipt()),
      "上游回执正文逐字节保留");

    check(h.jsUpstream.requests.length === 2,
      "一次 create + 一次权威 GET，无额外调用");
    const jsPost = h.jsUpstream.requests[0];
    const jsGet = h.jsUpstream.requests[1];
    check(jsPost.method === "POST" && jsPost.url === "/v1/ai-tasks",
      "POST 精确转发到 /v1/ai-tasks");
    check(jsPost.body.equals(Buffer.from(strRawBody, "utf8")),
      "请求正文逐字节转发");
    for (const [strHeader, strValue] of Object.entries({
      cookie: kCookie,
      "x-csrf-token": kCsrf,
      "x-user-id": kUser,
      "x-project-id": kProject,
      "idempotency-key": kIdem,
      "x-context-probe": kContext,
      "content-type": "application/json",
      origin: `http://127.0.0.1:${h.nPreviewPort}`,
    })) {
      check(jsPost.headers[strHeader] === strValue,
        `POST 上下文头逐字节保留：${strHeader}`);
    }
    check(jsGet.method === "GET" &&
      jsGet.url === `/v1/ai-tasks/${kTaskId}`,
      "权威读取使用精确任务路径");
    check(jsGet.headers.cookie === kCookie &&
      jsGet.headers["x-user-id"] === kUser &&
      jsGet.headers["x-project-id"] === kProject,
      "权威 GET 复用同一 Cookie/X-User-ID/X-Project-ID");
    check(jsGet.headers["content-length"] === undefined &&
      jsGet.body.length === 0,
      "权威 GET 去掉 body/Content-Length");
    check(jsGet.headers["content-type"] === undefined,
      "权威 GET 不带 Content-Type");

    check(h.jsUpstream.requests.filter((rec) => rec.method === "POST").length === 1,
      "只向外发送一次创建请求");
    const vFiles = readdirSync(h.strSpoolDir);
    check(vFiles.length === 1 && vFiles[0] === `qc-${kTaskId}.json`,
      "spool 恰好一个 qc ticket");
    const strTicketPath = ticketFile(h.strSpoolDir, "qc", kTaskId);
    check(readFileSync(strTicketPath, "utf8") === expectedTicket(jsBody),
      "ticket 含五字段并追加完整 pin + window_id，顺序/内容精确");
    check((statSync(strTicketPath).mode & 0o777) === 0o600,
      "ticket 文件模式 0600");
    check(lstatSync(strTicketPath).isFile() &&
      !lstatSync(strTicketPath).isSymbolicLink(),
      "ticket 是普通文件非符号链接");
    check(!vFiles.some((strName) => strName.startsWith(".tmp-")),
      "不残留临时文件");
  } finally {
    await h.close();
  }
}

// ---- annotation 映射：schema 2、文件名 annotation ----

section("annotation ticket maps to kind=annotation schema=2");
{
  const strAnnotationTask = "3".repeat(32);
  const strAnnotationWindow = "4".repeat(32);
  const h = await makeHarness({
    respond(rec, res) {
      if (rec.method === "POST") {
        sendJson(res, 201, createReceipt({
          task_id: strAnnotationTask,
          window_id: strAnnotationWindow,
        }));
        return;
      }
      sendJson(res, 200, authoritativeTask({
        task_id: strAnnotationTask,
        window_id: strAnnotationWindow,
        kind: "ANNOTATION_CANDIDATE",
      }));
    },
  });
  try {
    const jsBody = baseBody({ task_kind: "ANNOTATION_CANDIDATE" });
    delete jsBody.qc_scope;
    const jsResponse = await sendRequest(h.nPreviewPort, {
      body: JSON.stringify(jsBody),
      headers: browserHeaders(h.nPreviewPort, {
        host: `localhost:${h.nPreviewPort}`,
        origin: `http://localhost:${h.nPreviewPort}`,
      }),
    });
    check(jsResponse.status === 201, "annotation create 成功（允许 localhost Host）");
    const vFiles = readdirSync(h.strSpoolDir);
    check(vFiles.length === 1 &&
      vFiles[0] === `annotation-${strAnnotationTask}.json`,
      "annotation ticket 文件名为 annotation-<task_id>.json");
    check(readFileSync(
      ticketFile(h.strSpoolDir, "annotation", strAnnotationTask), "utf8") ===
      expectedTicket(jsBody, {
        task_id: strAnnotationTask,
        window_id: strAnnotationWindow,
        kind: "annotation",
        claim_schema_version: 2,
      }),
      "annotation ticket kind/schema 正确");
  } finally {
    await h.close();
  }
}

// ---- 权威读取拒绝 wrong project ----

section("authoritative GET rejects wrong-project interleaving");
{
  const h = await makeHarness({
    respond(rec, res) {
      if (rec.method === "POST") {
        sendJson(res, 201, createReceipt());
        return;
      }
      sendJson(res, 200, authoritativeTask({ project_id: kOtherProject }));
    },
  });
  try {
    const jsResponse = await sendRequest(h.nPreviewPort, {
      body: JSON.stringify(baseBody()),
      headers: browserHeaders(h.nPreviewPort),
    });
    check(jsResponse.status === 503,
      "权威 project 不匹配返回 503");
    check(readJsonResponse(jsResponse)?.error?.code ===
      "ai_dispatch_verification_failed",
      "返回 verification_failed，不声称已派发");
    check(readdirSync(h.strSpoolDir).length === 0,
      "wrong-project 任务不写 ticket");
    check(h.jsUpstream.requests.length === 2,
      "POST 后确实执行了权威 GET");
  } finally {
    await h.close();
  }
}

// ---- replay / fixture 不派发 ----

section("replay and fixture never publish");
for (const [strName, jsReceipt] of [
  ["replay", createReceipt({ replayed: true })],
  ["provisional fixture", createReceipt({
    admission: "provisional_fixture",
    execution_supported: false,
  })],
]) {
  const h = await makeHarness({
    respond(rec, res) {
      sendJson(res, 201, jsReceipt);
    },
  });
  try {
    const jsResponse = await sendRequest(h.nPreviewPort, {
      body: JSON.stringify(baseBody()),
      headers: browserHeaders(h.nPreviewPort),
    });
    check(jsResponse.status === 201, `${strName}：上游 201 原样转发`);
    check(readdirSync(h.strSpoolDir).length === 0,
      `${strName}：不发布 ticket`);
    check(h.jsUpstream.requests.length === 1,
      `${strName}：不执行权威 GET（无需发布）`);
  } finally {
    await h.close();
  }
}

// ---- 未配置 allowlist：不做包限制 ----

section("未配置 allowlist 时不做包限制（可选语义）");
{
  const h = await makeHarness({ packages: "unset", respond: kSuccessRespond });
  try {
    // 关键变化：未配置白名单不再 fail closed（此前 readSyntheticPackages("") 直接拒绝）。
    const jsResponse = await sendRequest(h.nPreviewPort, {
      body: JSON.stringify(baseBody()),
      headers: browserHeaders(h.nPreviewPort),
    });
    check(jsResponse.status === 201, "未配置 allowlist：上游 201 原样回给浏览器");
    const vFiles = readdirSync(h.strSpoolDir);
    check(vFiles.length === 1, "未配置 allowlist：恰好一个 ticket");
  } finally {
    await h.close();
  }
}

// ---- allowlist fail closed ----

section("allowlist pin mismatch and file safety fail closed");
for (const [strName, jsCase] of [
  ["同 package 错 version", {
    body: baseBody({ source_version: kSourceVersion + 1 }),
    packages: undefined,
  }],
  ["同 package 错 digest", {
    body: baseBody({ source_manifest_digest: kOtherDigest }),
    packages: undefined,
  }],
  ["空 allowlist", { body: baseBody(), packages: "empty" }],
  ["缺失 allowlist", { body: baseBody(), packages: "missing" }],
  ["allowlist 符号链接", { body: baseBody(), packages: "symlink" }],
  ["旧 plain ID allowlist", {
    body: baseBody(),
    packages: undefined,
    pins: [kPackage],
  }],
]) {
  const h = await makeHarness({
    packages: jsCase.packages,
    pins: jsCase.pins,
    respond: kSuccessRespond,
  });
  try {
    const jsResponse = await sendRequest(h.nPreviewPort, {
      body: JSON.stringify(jsCase.body),
      headers: browserHeaders(h.nPreviewPort),
    });
    check(jsResponse.status === 403,
      `${strName}：拒绝且不创建任务`);
    const jsDenied = readJsonResponse(jsResponse);
    check(jsDenied?.error?.code === "ai_dispatch_denied" &&
      /未创建任务/.test(jsDenied?.error?.message ?? ""),
      `${strName}：安全中文错误 JSON`);
    check(!jsResponse.body.toString("utf8").includes(kPackage) &&
      !jsResponse.body.toString("utf8").includes(kDigest),
      `${strName}：拒绝正文不泄漏包/摘要`);
    check(readdirSync(h.strSpoolDir).length === 0,
      `${strName}：无 ticket`);
    check(h.jsUpstream.requests.length === 0,
      `${strName}：未批准请求绝不外部发送`);
  } finally {
    await h.close();
  }
}

// ---- 其他项目 / 别名 / 浏览器门 ----

section("project header, path aliases and browser-only gate");
{
  const h = await makeHarness({ respond: kSuccessRespond });
  try {
    const jsBody = JSON.stringify(baseBody());
    const jsOtherProject = await sendRequest(h.nPreviewPort, {
      body: jsBody,
      headers: browserHeaders(h.nPreviewPort, { "x-project-id": kOtherProject }),
    });
    check(jsOtherProject.status === 403, "X-Project-ID 不匹配拒绝");
    check(h.jsUpstream.requests.length === 0, "错项目不转发");

    for (const strAlias of [
      "/v1/ai-tasks?x=1",
      "/v1/ai-tasks/",
      "/v1/ai-task%73",
      "/v1/%61i-tasks",
      "/v1/x/../ai-tasks",
    ]) {
      const jsAlias = await sendRequest(h.nPreviewPort, {
        path: strAlias,
        body: jsBody,
        headers: browserHeaders(h.nPreviewPort),
      });
      check(jsAlias.status === 403, `别名拒绝：${strAlias}`);
    }
    check(h.jsUpstream.requests.length === 0, "别名从未转发/创建任务");

    const jsBadOrigin = await sendRequest(h.nPreviewPort, {
      body: jsBody,
      headers: browserHeaders(h.nPreviewPort, { origin: "http://evil.example" }),
    });
    check(jsBadOrigin.status === 403, "Origin 非精确同源拒绝");

    const jsBadHost = await sendRequest(h.nPreviewPort, {
      body: jsBody,
      headers: browserHeaders(h.nPreviewPort, { host: "127.0.0.1:1" }),
    });
    check(jsBadHost.status === 403, "Host 非当前 preview 端口拒绝");

    const jsAuth = await sendRequest(h.nPreviewPort, {
      body: jsBody,
      headers: browserHeaders(h.nPreviewPort, {
        authorization: "Bearer super-secret-token",
      }),
    });
    check(jsAuth.status === 403, "浏览器请求携带 Authorization 拒绝");
    check(!jsAuth.body.toString("utf8").includes("super-secret-token"),
      "拒绝正文不泄漏 Authorization");
    check(h.jsUpstream.requests.length === 0, "浏览器门拒绝均不外部发送");
  } finally {
    await h.close();
  }
}

// ---- 重复键 / 超大 ----

section("strict decode and bounded body");
{
  const h = await makeHarness({ respond: kSuccessRespond });
  try {
    const strNormal = JSON.stringify(baseBody());
    const strDuplicate = strNormal.replace(
      `"package_id":"${kPackage}"`,
      `"package_id":"${kOtherPackage}","package_id":"${kPackage}"`,
    );
    check(strDuplicate !== strNormal, "构造了重复 package_id 的正文");
    const jsDuplicate = await sendRequest(h.nPreviewPort, {
      body: strDuplicate,
      headers: browserHeaders(h.nPreviewPort),
    });
    check(jsDuplicate.status === 403, "重复 JSON 键拒绝，避免歧义资格");
    check(h.jsUpstream.requests.length === 0, "重复键不转发");

    const vOversize = Buffer.alloc(16 * 1024 + 1, 0x20);
    const jsOversize = await sendRequest(h.nPreviewPort, {
      body: vOversize,
      headers: browserHeaders(h.nPreviewPort),
    });
    check(jsOversize.status === 413, "超过 16 KiB 返回 413");
    check(h.jsUpstream.requests.length === 0, "超大正文不转发");
  } finally {
    await h.close();
  }
}

// ---- spool 失败后 replay 永不补发 ----

section("spool failure is explicit and replay never dispatches");
{
  let nPost = 0;
  const h = await makeHarness({
    spoolMode: 0o755,
    respond(rec, res) {
      if (rec.method === "POST") {
        nPost += 1;
        const jsReceipt = nPost === 1
          ? createReceipt()
          : createReceipt({ replayed: true });
        sendJson(res, 201, jsReceipt);
        return;
      }
      sendJson(res, 200, authoritativeTask());
    },
  });
  try {
    const jsBody = JSON.stringify(baseBody());
    const jsFirst = await sendRequest(h.nPreviewPort, {
      body: jsBody,
      headers: browserHeaders(h.nPreviewPort),
    });
    check(jsFirst.status === 503, "spool 不可写时返回 503");
    const jsError = readJsonResponse(jsFirst);
    check(jsError?.error?.code === "ai_dispatch_spool_failed",
      "明确告知已受理但未派发");
    check(!jsFirst.body.toString("utf8").includes(kTaskId) &&
      !jsFirst.body.toString("utf8").includes(kPackage) &&
      !jsFirst.body.toString("utf8").includes(kDigest),
      "503 正文不泄漏任务/包标识");
    check(readdirSync(h.strSpoolDir).length === 0, "失败不留下 ticket");

    chmodSync(h.strSpoolDir, 0o700);
    const jsReplay = await sendRequest(h.nPreviewPort, {
      body: jsBody,
      headers: browserHeaders(h.nPreviewPort),
    });
    check(jsReplay.status === 201, "后续同幂等键 replay 返回上游 201");
    check(readdirSync(h.strSpoolDir).length === 0,
      "replay 永不自动补发 ticket");
    check(nPost === 2 && h.jsUpstream.requests.length === 3,
      "仅两次 POST + 首次权威 GET，无自动重试");
  } finally {
    await h.close();
  }
}

// ---- Vite 配置默认不变 ----

section("vite config wires plugin only on opt-in");
{
  const strConfig = readFileSync(
    new URL("./vite.config.ts", import.meta.url), "utf8");
  check(strConfig.includes("isAiLocalDispatchConfigured(process.env)"),
    "vite.config.ts 以 opt-in 条件安装插件");
  check(strConfig.includes("plugins: vPlugins"),
    "未 opt-in 时 plugins 仍是原有的 React 插件数组");
  check(strConfig.includes('proxy,'),
    "preview 代理未 opt-in 时保持原对象");
}

console.log(`\n全部通过：${nPass} 项检查`);
process.exit(0);
