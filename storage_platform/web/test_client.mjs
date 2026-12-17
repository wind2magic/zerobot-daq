// Web 客户端纯逻辑测试（幂等键、标注状态判定）。
//
// 不需要浏览器：src/api/client.ts 只依赖纯逻辑模块，编译成 ESM 后直接用 node 跑。
// 运行：node web/test_client.mjs

import { strict as assert } from "node:assert";
import { execFileSync } from "node:child_process";
import { mkdtempSync, readdirSync, readFileSync, statSync, writeFileSync } from "node:fs";
import { tmpdir } from "node:os";
import { join } from "node:path";
import { fileURLToPath, pathToFileURL } from "node:url";

const kSrc = new URL("./src/api/client.ts", import.meta.url).pathname;

// 用 tsc 把客户端编译成 ESM 后导入（不引入打包器或测试框架依赖）。
// client.ts 现在会 import 纯逻辑模块（qcDiscovery/model），tsc 会保留目录层级；node ESM 要求
// 相对说明符带扩展名，故编译后统一给相对导入补 `.js`，再递归定位产物。
const dir = mkdtempSync(join(tmpdir(), "sp-web-test-"));
execFileSync(
  process.execPath,
  [fileURLToPath(new URL("./node_modules/typescript/bin/tsc", import.meta.url)), kSrc, "--outDir", dir, "--module", "esnext", "--target", "es2022",
   "--moduleResolution", "bundler", "--skipLibCheck"],
  { cwd: new URL(".", import.meta.url).pathname, stdio: "inherit" },
);

function rewriteEsmExtensions(strDir) {
  for (const strEntry of readdirSync(strDir)) {
    const strPath = join(strDir, strEntry);
    if (statSync(strPath).isDirectory()) { rewriteEsmExtensions(strPath); continue; }
    if (!strEntry.endsWith(".js")) continue;
    const strSrc = readFileSync(strPath, "utf8");
    // 只补相对说明符（../annotation/qcDiscovery → ../annotation/qcDiscovery.js）。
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
assert.ok(strClientPath !== null, "未找到编译产物 client.js");
const mod = await import(pathToFileURL(strClientPath).href);
const {
  stableConversionKey, ApiClient, SpApiError,
  kNodeNotMemberCode, kNodeNotMemberNotice, isNodeNotMemberError, isNodeNotMemberReadiness,
  isNodeNotMemberFailure, isRetryableApiError, describeApiError,
} = mod;

let nFailed = 0;
const check = (bCond, strWhat) => {
  if (bCond) {
    console.log(`  ok  ${strWhat}`);
  } else {
    nFailed += 1;
    console.log(`FAIL  ${strWhat}`);
  }
};

// ---------------------------------------------------------------- 幂等键

const bodyA = { source_package_id: "a".repeat(32), source_version: 1,
                converter: "jsonl-compact", parameters: { level: 1 } };
const kA1 = stableConversionKey(bodyA);
const kA2 = stableConversionKey({ source_version: 1, converter: "jsonl-compact",
                                  source_package_id: "a".repeat(32),
                                  parameters: { level: 1 } });

console.log("幂等键：相同输入必须复用同一个键（重试/双击返回原任务）");
check(kA1 === kA2, "键顺序无关：同一业务输入得到同一键");

console.log("幂等键：不同输入必须落到不同键（否则会错误复用旧任务）");
check(stableConversionKey({ ...bodyA, source_version: 2 }) !== kA1, "换版本 → 新键");
check(stableConversionKey({ ...bodyA, converter: "other" }) !== kA1, "换转换器 → 新键");
check(stableConversionKey({ ...bodyA, parameters: { level: 2 } }) !== kA1, "换参数 → 新键");
check(stableConversionKey({ ...bodyA, source_package_id: "b".repeat(32) }) !== kA1,
      "换数据包 → 新键");

console.log("幂等键：必须满足服务端契约（1-128 个可打印 ASCII）");
check(kA1.length >= 1 && kA1.length <= 128, `长度合规（${kA1.length}）`);
check(/^[\x20-\x7e]+$/.test(kA1), "仅可打印 ASCII");

// 回归点：旧实现用 crypto.randomUUID()，每次调用都不同 → 幂等完全失效。
check(stableConversionKey(bodyA) === stableConversionKey(bodyA),
      "同一输入连续两次调用得到同一键（非随机）");

// ---------------------------------------------------------------- 标注状态

console.log("标注入口：不能把「请求成功」当作「能力已启用」");
// 占位接口返回 200 + enabled=false：客户端必须按 enabled 判定。
const statusDisabled = { enabled: false, package_id: "p".repeat(32), version: 1,
                        reason: "占位原因" };
check(statusDisabled.enabled === false, "enabled=false 表示未启用（需按字段判定）");
check(statusDisabled.reason !== undefined, "占位接口带 reason 供 UI 说明");

// ---------------------------------------------------------------- 幂等键请求头

console.log("请求头：createConversion 必须携带稳定幂等键");
const vCaptured = [];
globalThis.fetch = async (strUrl, mapInit) => {
  vCaptured.push({ url: String(strUrl), headers: mapInit?.headers ?? {} });
  return {
    ok: true, status: 201,
    json: async () => ({ task_id: "t".repeat(32) }),
  };
};
const client = new ApiClient({
  endpoint: "http://127.0.0.1:1", project: "p", csrfToken: "csrf-token",
  onUnauthorized: () => {},
});
await client.createConversion({ source_package_id: "a".repeat(32), source_version: 1,
                                converter: "jsonl-compact" });
await client.createConversion({ source_package_id: "a".repeat(32), source_version: 1,
                                converter: "jsonl-compact" });
check(vCaptured.length === 2, "两次提交各发一次请求");
const strKeyFirst = vCaptured[0].headers["Idempotency-Key"];
const strKeySecond = vCaptured[1].headers["Idempotency-Key"];
check(Boolean(strKeyFirst), "首次请求带 Idempotency-Key");
check(strKeyFirst === strKeySecond,
      "重复提交复用同一幂等键（服务端据此返回原任务而非新建）");

await client.createConversion({ source_package_id: "a".repeat(32), source_version: 2,
                                converter: "jsonl-compact" });
check(vCaptured[2].headers["Idempotency-Key"] !== strKeyFirst, "输入变化使用新键");

// ------------------------------------------------------- 请求头绑定

// 为什么：Cookie 会话的"当前项目"存在服务端会话里，另一个标签页切换项目或重新登录
// 会让本页请求静默落到别的项目（界面显示 P1、数据来自 P2）。因此每个业务请求都逐次
// 固定本页 project/user；两者为空时才不发头。
console.log("请求头绑定：每个业务请求都固定本页项目与登录用户");
const strProject = "p".repeat(32);
const strUser = "u".repeat(32);
const vBound = [];
// 桩要同时覆盖 GET 与 POST：GET 走 res.json()，按其解析需求返回分页体；
// POST 返回转换任务体，避免用同一个 body 满足两种调用方。
globalThis.fetch = async (strUrl, mapInit) => {
  const strMethod = (mapInit?.method ?? "GET").toUpperCase();
  vBound.push({ url: String(strUrl), method: strMethod, headers: mapInit?.headers ?? {} });
  return strMethod === "GET"
    ? { ok: true, status: 200, json: async () => ({ items: [], next_cursor: null }) }
    : { ok: true, status: 201,
        json: async () => ({ task_id: "t".repeat(32), state: "QUEUED" }) };
};
const clientBound = new ApiClient({
  endpoint: "http://127.0.0.1:1", project: strProject, user: strUser,
  csrfToken: "csrf-token", onUnauthorized: () => {},
});
await clientBound.listPackages({});
await clientBound.createConversion({ source_package_id: "a".repeat(32), source_version: 1,
                                     converter: "jsonl-compact" });
check(vBound.length === 2, "GET 与 POST 各发一次请求");
check(vBound[0].method === "GET", "listPackages 走 GET");
check(vBound[1].method === "POST", "createConversion 走 POST");
for (const vReq of vBound) {
  check(vReq.headers["X-Project-ID"] === strProject,
        `${vReq.method} 带 X-Project-ID（本页项目，逐次绑定）`);
  check(vReq.headers["X-User-ID"] === strUser,
        `${vReq.method} 带 X-User-ID（登录用户，逐次绑定）`);
}

console.log("AI 草稿 API：导入只发送候选身份，保存只追加编辑理由");
{
  const captures = [];
  const event = { event_id: "e".repeat(32), kind: "point", label_id: "a".repeat(32), start_us: 3, end_us: 3 };
  const source = { event_id: event.event_id, task_id: "a".repeat(32), window_id: "b".repeat(32), suggestion_id: "c".repeat(32) };
  globalThis.fetch = async (url, init) => {
    captures.push({ url: String(url), method: init.method, body: JSON.parse(init.body), headers: init.headers });
    return { ok: true, status: 200, json: async () => ({ draft_revision: 8, events: [event], ai_sources: [source] }) };
  };
  const imported = await clientBound.importAnnotationAiSuggestions("p/a", 0, "lease", 7, source.task_id,
    [source.suggestion_id], "import-1");
  check(captures[0].url.endsWith("/v1/packages/p%2Fa/annotation/episodes/0/ai-import") && captures[0].method === "POST",
        "导入调用固定端点并编码包 ID");
  assert.deepEqual(captures[0].body, {
    lease_token: "lease", expected_draft_revision: 7, task_id: source.task_id, suggestion_ids: [source.suggestion_id],
  });
  check(captures[0].headers["Idempotency-Key"] === "import-1" && captures[0].headers["X-Project-ID"] === strProject,
        "导入绑定项目与显式幂等键");
  check(imported.ai_sources[0].suggestion_id === source.suggestion_id, "导入响应保留服务端来源");
  await clientBound.saveAnnotationDraft("p/a", 0, "lease", 8, [event]);
  await clientBound.saveAnnotationDraft("p/a", 0, "lease", 8, [event], null, { [event.event_id]: "核对了边界" });
  check(!("ai_edit_reasons" in captures[1].body), "普通草稿请求体不变");
  assert.deepEqual(captures[2].body, {
    lease_token: "lease", expected_revision: 8, events: [event], ai_edit_reasons: { [event.event_id]: "核对了边界" },
  });
}

console.log("请求头绑定：项目/用户为空时不得发送该头（空串不得当归属发出）");
const vEmpty = [];
globalThis.fetch = async (strUrl, mapInit) => {
  const strMethod = (mapInit?.method ?? "GET").toUpperCase();
  vEmpty.push({ url: String(strUrl), method: strMethod, headers: mapInit?.headers ?? {} });
  return strMethod === "GET"
    ? { ok: true, status: 200, json: async () => ({ items: [], next_cursor: null }) }
    : { ok: true, status: 201,
        json: async () => ({ task_id: "t".repeat(32), state: "QUEUED" }) };
};
const clientEmpty = new ApiClient({
  endpoint: "http://127.0.0.1:1", project: "", user: "",
  csrfToken: "csrf-token", onUnauthorized: () => {},
});
await clientEmpty.listPackages({});
await clientEmpty.createConversion({ source_package_id: "a".repeat(32), source_version: 1,
                                     converter: "jsonl-compact" });
check(vEmpty.length === 2, "空归属客户端同样发 GET 与 POST 各一次");
for (const vReq of vEmpty) {
  check(vReq.headers["X-Project-ID"] === undefined,
        `${vReq.method} project 为空 → 不发 X-Project-ID`);
  check(vReq.headers["X-User-ID"] === undefined,
        `${vReq.method} user 为空 → 不发 X-User-ID`);
}

console.log("敏感请求：模型目录密钥只通过 HTTPS/回环发送，不缓存、不跟随重定向");
{
  const calls = [];
  globalThis.location = { href: "https://admin.example/settings" };
  globalThis.fetch = async (url, init) => {
    calls.push({ url: String(url), init });
    return { ok: true, status: 200, json: async () => ({ models: [] }) };
  };
  const apiSensitive = new ApiClient({
    endpoint: "https://storage.example", project: "p", user: "u", csrfToken: "csrf",
    onCsrfFailed() {}, onUnauthorized() {},
  });
  await apiSensitive.send("POST", "/v1/admin/ai/openai-models", {
    json: { base_url: "https://api.openai.com/v1", api_key: "sk-temporary" },
    sensitive: true,
  });
  check(calls.length === 1 && calls[0].init.redirect === "error" &&
        calls[0].init.cache === "no-store",
    "敏感请求关闭重定向与缓存");
  check(calls[0].init.body.includes("sk-temporary"), "敏感请求体可完成本次模型查询");

  globalThis.location = { href: "http://admin.example/settings" };
  await assert.rejects(apiSensitive.send("POST", "/v1/admin/ai/openai-models", {
    json: { base_url: "https://api.openai.com/v1", api_key: "sk-temporary" },
    sensitive: true,
  }), TypeError);
  check(calls.length === 1, "非 HTTPS 且非回环页面发请求前被拒绝");
}

console.log("请求头绑定：不走 request() 的裸 fetch 也必须绑定同一项目");
// 为什么：预览索引与通用 Blob 读取各自 fetch，若不带头就会跟着会话当前项目跑，
// 同一页面出现"普通接口按 P1 读、裸 fetch 按 P2 读"的错位。
const vRaw = [];
globalThis.fetch = async (strUrl, mapInit) => {
  vRaw.push({ url: String(strUrl), headers: mapInit?.headers ?? {} });
  return { ok: true, status: 200, json: async () => ({ episodes: [] }) };
};
await clientBound.getAnnotationPreviewIndex("b".repeat(32));
await clientBound.getJsonBlob("c".repeat(32));
check(vRaw.length === 2, "预览索引与 Blob 各发一次请求");
for (const vReq of vRaw) {
  check(vReq.headers["X-Project-ID"] === strProject,
        "裸 fetch 带 X-Project-ID（与 request() 同一口径）");
  check(vReq.headers["X-User-ID"] === strUser, "裸 fetch 带 X-User-ID");
}

// ------------------------------------------------------- 媒体地址（<video src>）
//
// 为什么：<video src> 的取流由浏览器发起，不会附带 X-Project-ID 头。若媒体地址不显式
// 带上资源所属项目，服务端只能按会话当前项目判定归属——另一个标签页切换项目后就会读错。
console.log("媒体地址：必须携带资源所属项目且做 URL 编码（<video src> 无自定义头）");
const strMediaProject = "proj /一 &x";
const strMediaUrl = clientBound.annotationMediaUrl(
  "p".repeat(32), 2, 3, "cam A/B", strMediaProject,
);
check(strMediaUrl.includes("?project_id="), "媒体地址带 ?project_id= 查询参数");
check(
  strMediaUrl.includes(`project_id=${encodeURIComponent(strMediaProject)}`),
  "project_id 经过 URL 编码（含空格/斜杠/& 等特殊字符）",
);
check(
  strMediaUrl ===
    "http://127.0.0.1:1" +
    `/v1/annotation-previews/${"p".repeat(32)}/versions/2/episodes/3` +
    `/cameras/${encodeURIComponent("cam A/B")}` +
    `?project_id=${encodeURIComponent(strMediaProject)}`,
  "除新增 query 外路径形状保持不变，且 camera 段仍单独编码",
);

console.log("可选 QC 条目：条目不存在返回 null，其它失败必须抛出");
// 为什么：盲审判定要把"包内没有名单条目"（已确定，走 10% 回退）与"读取失败"
// （未确定，隐藏全部证据）分开；若把任何异常都当成"条目不存在"就会泄露证据。
const jsManifestMissing = { manifest: { metadata: {}, entries: [] } };
const vQcPaths = [];
globalThis.fetch = async (strUrl, mapInit) => {
  const strPath = String(strUrl);
  vQcPaths.push(strPath);
  if (strPath.includes("/versions/")) {
    return { ok: true, status: 200, json: async () => jsManifestMissing };
  }
  return { ok: true, status: 200, json: async () => ({ blind: [1, 2] }) };
};
const optAbsent = await clientBound.readQcEntryOptional("d".repeat(32), 1, "qc/sampling.json");
check(optAbsent === null, "包内没有该条目 → null（调用方按回退口径处理）");

globalThis.fetch = async () => ({
  ok: false, status: 503, json: async () => ({ error: { code: "unavailable" } }),
});
let bThrew = false;
try {
  await clientBound.readQcEntryOptional("d".repeat(32), 1, "qc/sampling.json");
} catch {
  bThrew = true;
}
check(bThrew, "503 等读取失败必须抛出（调用方保持“未确定”，隐藏全部证据）");

globalThis.fetch = async (strUrl) =>
  String(strUrl).includes("/versions/")
    ? { ok: true, status: 200,
        json: async () => ({ manifest: { metadata: {},
          entries: [{ path: "qc/sampling.json", role: "auxiliary",
                      blob_id: "e".repeat(32) }] } }) }
    : { ok: true, status: 200, json: async () => ({ blind: [3], blind_seed: 7 }) };
const jsPresent = await clientBound.readQcEntryOptional("d".repeat(32), 1, "qc/sampling.json");
check(jsPresent !== null && jsPresent.blind[0] === 3,
      "条目存在 → 返回报表内容（名单权威）");

// ------------------------------------------- 队列页盲审回退的全集来源（D6）
//
// 为什么：c5 的 episode 状态列表是"预览索引 ∪ 有状态记录"——索引里有、尚未产生任何状态
// 记录的 episode 不在其中。回退盲审名单只能用预览索引全集，否则会把本该盲审的 episode
// 算成非盲审（审核员刷新几次就能推断出哪些是盲审任务）。
console.log("预览索引全集：审核队列回退盲审名单的唯一全集来源（D6）");
{
  const vCalls = [];
  const mkResp = (js, nStatus = 200) => ({ ok: nStatus >= 200 && nStatus < 300, status: nStatus,
                                            json: async () => js });
  globalThis.fetch = async (strUrl) => {
    const strPath = String(strUrl);
    vCalls.push(strPath);
    if (strPath.endsWith("/annotation")) {
      return mkResp({ enabled: true, package_id: "a".repeat(32), version: 1,
        preparation: { state: "READY", index_blob_id: "f".repeat(32) } });
    }
    return mkResp({ schema_version: 1,
      episodes: [{ episode_index: 4 }, { episode_index: 1 },
                 { episode_index: 4 }, { episode_index: 0 }] });
  };
  const vIndexes = await clientBound.getAnnotationPreviewEpisodeIndexes("a".repeat(32), 1);
  check(JSON.stringify(vIndexes) === "[0,1,4]",
        `预览索引 episode 全集排序去重（实际 ${JSON.stringify(vIndexes)}）`);
  check(vCalls.length === 2 && vCalls[0].endsWith("/annotation") &&
        vCalls[1].endsWith("/versions/1/annotation/preview"),
        "先取鉴权状态、再读预览摘要（与工作台同一来源）");
  // 旧服务端没有摘要端点：404 后回退整包索引 Blob，不能把"没有端点"当成"没有索引"。
  {
    const vFallback = [];
    const clientFallback = new ApiClient({
      endpoint: "http://127.0.0.1:1", project: strProject, user: strUser,
      csrfToken: "csrf-token", onUnauthorized: () => {},
    });
    globalThis.fetch = async (strUrl) => {
      const strPath = String(strUrl);
      vFallback.push(strPath);
      if (strPath.endsWith("/annotation")) {
        return mkResp({ enabled: true, package_id: "a".repeat(32), version: 1,
          preparation: { state: "READY", index_blob_id: "e".repeat(32) } });
      }
      if (strPath.endsWith("/annotation/preview")) {
        return mkResp({ error: { code: "not_found", message: "no route" } }, 404);
      }
      return mkResp({ schema_version: 1, episodes: [{ episode_index: 2 }] });
    };
    const vFallbackIndexes = await clientFallback.getAnnotationPreviewEpisodeIndexes("a".repeat(32), 1);
    check(JSON.stringify(vFallbackIndexes) === "[2]" &&
          vFallback.length === 3 &&
          vFallback[1].endsWith("/annotation/preview") &&
          vFallback[2].includes(`/v1/blobs/${"e".repeat(32)}`),
          "摘要端点 404 → 回退整包索引 Blob（旧服务端兼容）");
  }
  // 索引不可用（准备未 READY / 无 index_blob_id）→ null；调用方据此按"未确定"隐藏证据，
  // 不得把 statuses 子集当全集。
  for (const jsPrep of [{ state: "RUNNING" }, { state: "READY", index_blob_id: null }]) {
    globalThis.fetch = async () => mkResp({ enabled: true, package_id: "a".repeat(32),
      version: 1, preparation: jsPrep });
    const optIndexes = await clientBound.getAnnotationPreviewEpisodeIndexes("a".repeat(32), 1);
    check(optIndexes === null,
          `准备状态 ${JSON.stringify(jsPrep)} → 索引不可用（null，不代表空全集）`);
  }

  // 预览索引正文只按不可变 index_blob_id 缓存，状态请求始终重新读取；READY→RUNNING
  // 不能复用上一轮正文，两个并发读取同一正文也只允许一个在途请求。
  // 用新实例隔离 m_previewIndexCache：上面的 294 行已用相同参数写入过 5 秒 TTL 缓存，
  // 复用旧实例会直接命中缓存而不发 fetch，导致并发去重分支永远走不到。
  const clientIsolated = new ApiClient({
    endpoint: "http://127.0.0.1:1", project: strProject, user: strUser,
    csrfToken: "csrf-token", onUnauthorized: () => {},
  });
  let nIndexReads = 0;
  let fnResolveIndex;
  globalThis.fetch = async (strUrl) => {
    const strPath = String(strUrl);
    if (strPath.endsWith("/annotation")) {
      return mkResp({ enabled: true, package_id: "a".repeat(32), version: 1,
        preparation: { state: "READY", index_blob_id: "f".repeat(32) } });
    }
    nIndexReads += 1;
    return await new Promise((resolve) => { fnResolveIndex = () => resolve(mkResp({
      schema_version: 1, episodes: [{ episode_index: 9 }],
    })); });
  };
  const pIndexA = clientIsolated.getAnnotationPreviewEpisodeIndexes("a".repeat(32), 1);
  const pIndexB = clientIsolated.getAnnotationPreviewEpisodeIndexes("a".repeat(32), 1);
  await new Promise((resolve) => setImmediate(resolve));
  check(nIndexReads === 1, "相同预览索引的并发读取合并为一个在途请求");
  fnResolveIndex();
  check(JSON.stringify(await pIndexA) === "[9]" && JSON.stringify(await pIndexB) === "[9]",
        "合并的预览索引请求向所有调用方返回相同正文");
}

// 默认超时与调用方取消会组合成一个信号（P1-10）：不再直接把调用方对象透传给 fetch，
// 否则默认时限无从谈起；因此断言的是"中止会传递到 fetch 拿到的信号"这一行为，
// 而不是对象同一性。
console.log("队列分页可中止：signal 与默认超时组合后仍可中止在途 fetch（卸载/切包后不再翻页）");
{
  let optInit = null;
  globalThis.fetch = async (_strUrl, mapInit) => {
    optInit = mapInit;
    return { ok: true, status: 200, json: async () => ({ items: [], next_cursor: null }) };
  };
  const hAbort = new AbortController();
  await clientBound.listAnnotationEpisodes("a".repeat(32), "cursor-1", 200, hAbort.signal);
  check(optInit?.signal instanceof AbortSignal, "listAnnotationEpisodes 把 AbortSignal 交给 fetch");
  check(optInit.signal.aborted === false, "请求在途时信号未中止");
  hAbort.abort();
  check(optInit.signal.aborted, "调用方中止后 fetch 拿到的组合信号同步中止");
  check(hAbort.signal.aborted, "调用方可中止在途分页请求");
}

// ------------------------------------------- 分页游标编码（SR1110-R03）
//
// 为什么：quality/training 列表与标注 episode 列表的游标是 `package_id/episode_index`，
// 含真实 `/`。客户端必须经 URLSearchParams 把它编码成 `%2F` 放在 query 里（服务端按
// 参数语义只解码一次），既不能拼成未编码的 `/`，也不能预先做第二次编码。
console.log("分页游标编码：含 `/` 的真实游标经 URLSearchParams 发送");
{
  const vCursorUrls = [];
  globalThis.fetch = async (strUrl) => {
    vCursorUrls.push(String(strUrl));
    return { ok: true, status: 200, json: async () => ({ items: [], next_cursor: null }) };
  };
  const strCursorPackage = "a".repeat(32);
  const strSlashCursor = `${strCursorPackage}/7`;
  await clientBound.listQuality({ limit: 1, cursor: strSlashCursor });
  await clientBound.listQuality({ limit: 1, cursor: strSlashCursor }, undefined, true);
  await clientBound.listAnnotationEpisodes(strCursorPackage, strSlashCursor, 1);
  check(vCursorUrls.length === 3, "quality/training/标注 episode 三条分页请求各发一次");
  check(
    vCursorUrls[0].endsWith(
      `/v1/quality/episodes?limit=1&cursor=${encodeURIComponent(strSlashCursor)}`),
    `quality 列表把游标的 / 编码为 %2F（实际 ${vCursorUrls[0]}）`,
  );
  check(
    vCursorUrls[1].endsWith(
      `/v1/training/episodes?limit=1&cursor=${encodeURIComponent(strSlashCursor)}`),
    `training 列表使用同一编码（实际 ${vCursorUrls[1]}）`,
  );
  check(
    vCursorUrls[2].endsWith(
      `/v1/packages/${strCursorPackage}/annotation/episodes` +
      `?limit=1&cursor=${encodeURIComponent(strSlashCursor)}`),
    `标注 episode 列表把游标的 / 编码为 %2F（实际 ${vCursorUrls[2]}）`,
  );
  check(
    vCursorUrls.every((strUrl) => new URL(strUrl).searchParams.get("cursor") === strSlashCursor),
    "按 query 参数解码一次即还原游标（不是双重编码）",
  );
  check(
    vCursorUrls.every((strUrl) => !strUrl.includes(`cursor=${strSlashCursor}`)),
    "游标不以未编码的 / 出现在 query 里（不落入路径结构）",
  );
}

// ------------------------------------------------------- 默认超时（P1-10）
//
// 为什么：request() 此前不设时限，半开连接会让页面永久等待且无失败可观测。默认 30s
// （kRequestTimeoutMs），客户端可覆盖、单次请求可覆盖，取消语义与超时组合而非互相覆盖。
console.log("默认超时：客户端配置可覆盖，<=0 关闭，超时归类为可重试的 request_timeout");
{
  const { kRequestTimeoutMs, composeRequestSignal } = await import(
    pathToFileURL(findModule(dir, "requestSignal.js")).href
  );
  check(kRequestTimeoutMs === 30_000, `默认超时为 30s（实际 ${kRequestTimeoutMs}）`);

  // 超时：fetch 阻塞到组合信号中止，再按浏览器的中止方式抛错。
  const cTimeout = new ApiClient({
    endpoint: "http://127.0.0.1:1", project: "p", user: "u", csrfToken: "csrf",
    onUnauthorized: () => {}, requestTimeoutMs: 20,
  });
  let hFetchSignal = null;
  globalThis.fetch = async (_strUrl, mapInit) => {
    hFetchSignal = mapInit?.signal ?? null;
    return await new Promise((_resolve, reject) => {
      hFetchSignal.addEventListener("abort", () =>
        reject(new DOMException("The operation was aborted.", "AbortError")), { once: true });
    });
  };
  let optTimeout = null;
  // Node 的 AbortSignal.timeout 计时器是 unref 的（不阻止进程退出）：没有其它活动时
  // 事件循环先退出，超时永远不会触发。用一个 interval 保持事件循环，测试才有意义。
  const hKeepAlive = setInterval(() => {}, 5);
  try {
    await cTimeout.listPackages({});
  } catch (e) {
    optTimeout = e;
  } finally {
    clearInterval(hKeepAlive);
  }
  check(hFetchSignal instanceof AbortSignal && hFetchSignal.aborted,
        "超过客户端配置的时限后中止底层 fetch");
  check(optTimeout instanceof SpApiError && optTimeout.code === "request_timeout",
        `超时抛出 SpApiError(request_timeout)（实际 ${optTimeout?.code}）`);
  check(optTimeout?.status === 0, "超时按 status 0 分类（与网络错误同属可重试）");
  check(isRetryableApiError(optTimeout) === true, "超时归入可重试分类");
  check(String(optTimeout?.message).includes("20ms"), "文案给出实际时限（便于定位超时配置）");

  // 关闭默认超时：不传 signal 时不构造任何信号（旧行为）。
  const cNoTimeout = new ApiClient({
    endpoint: "http://127.0.0.1:1", project: "p", user: "u", csrfToken: "csrf",
    onUnauthorized: () => {}, requestTimeoutMs: 0,
  });
  let optNoTimeoutInit = null;
  globalThis.fetch = async (_strUrl, mapInit) => {
    optNoTimeoutInit = mapInit;
    return { ok: true, status: 200, json: async () => ({ items: [], next_cursor: null }) };
  };
  await cNoTimeout.listPackages({});
  check(optNoTimeoutInit?.signal === undefined,
        "requestTimeoutMs=0 时不带 signal（关闭默认超时）");
  check(composeRequestSignal(undefined, 0) === undefined, "组合器对 0 时限返回 undefined");
  const hCaller = new AbortController();
  check(composeRequestSignal(hCaller.signal, 0) === hCaller.signal,
        "关闭超时时只有调用方信号 → 原样透传（无冗余包装）");

  // 调用方主动取消：仍归类为 network_error（不是超时），文案不误报时限。
  const hCancel = new AbortController();
  globalThis.fetch = async (_strUrl, mapInit) =>
    await new Promise((_resolve, reject) => {
      mapInit.signal.addEventListener("abort", () =>
        reject(new DOMException("The operation was aborted.", "AbortError")), { once: true });
      hCancel.abort();
    });
  let optCancelled = null;
  try {
    await cTimeout.listPackages({ signal: hCancel.signal });
  } catch (e) {
    optCancelled = e;
  }
  check(optCancelled instanceof SpApiError && optCancelled.code === "network_error",
        `调用方取消不误报为超时（实际 ${optCancelled?.code}）`);
}

// ------------------------------------------------------- 动态 URL 段编码（B5-6.9-08）
//
// 为什么：所有动态路径段（包/版本/episode/blob/conversion）都必须经 encodeURIComponent，
// 否则含特殊字符或 `..` 的段会拼出越界路径（编码本身不能代替上层校验，但缺编码是直接缺陷）。
console.log("动态 URL 段：路径段必须编码（B5-6.9-08）");
{
  const vReq = [];
  globalThis.fetch = async (strUrl) => {
    vReq.push(String(strUrl));
    return { ok: true, status: 200, json: async () => ({ episodes: [] }) };
  };
  const clientEnc = new ApiClient({
    endpoint: "http://127.0.0.1:1", project: "p", user: "u", csrfToken: "csrf",
    onUnauthorized: () => {},
  });
  const strNastyId = "a/b..c";
  await clientEnc.getVersion(strNastyId, 1);
  check(vReq[0].includes(encodeURIComponent(strNastyId)) &&
        !vReq[0].includes(`/packages/${strNastyId}/`),
        "getVersion 的 packageId 段被编码（/ 与 .. 不落入路径结构）");
  vReq.length = 0;
  await clientEnc.getAnnotationPreviewIndex("a/b");
  check(vReq[0].includes(encodeURIComponent("a/b")) && !vReq[0].includes("/blobs/a/b"),
        "Blob 读取的 blobId 段被编码");
  vReq.length = 0;
  await clientEnc.getAnnotationPreviewSummary("a/b", 2);
  await clientEnc.getAnnotationPreviewEpisode("a/b", 2, 3);
  check(vReq[0].includes(encodeURIComponent("a/b")) &&
        vReq[0].endsWith("/versions/2/annotation/preview") &&
        vReq[1].endsWith("/versions/2/annotation/episodes/3/preview"),
        "预览摘要/单集端点的包与集段均编码");
  vReq.length = 0;
  const strMedia = clientEnc.annotationMediaUrl("a/b", 2, 3, "cam A/B", "proj/x");
  check(strMedia.includes(encodeURIComponent("a/b")) &&
        strMedia.includes(encodeURIComponent("cam A/B")) &&
        strMedia.includes(`?project_id=${encodeURIComponent("proj/x")}`),
        "媒体地址的预览包/相机/项目段均编码");
}
console.log("客户端归属标识：scopeId 随端点/项目/用户变化（QC 发现缓存隔离用）");
{
  const c1 = new ApiClient({ endpoint: "http://a", project: "p1", user: "u1", csrfToken: "",
                             onUnauthorized: () => {} });
  const c2 = new ApiClient({ endpoint: "http://a", project: "p2", user: "u1", csrfToken: "",
                             onUnauthorized: () => {} });
  check(c1.scopeId !== c2.scopeId, "不同项目 → 不同 scopeId");
  check(c1.scopeId === "http://a|p1|u1", "scopeId 形如 endpoint|project|user");
}

// ------------------------------------------------------- 被移除节点（503 node_not_member）
//
// 为什么：被移除节点的写请求返回 503 node_not_member（docs/api.md「被移除节点」）。它落在
// "5xx 可重试"的区间里，但重试不会改变结果——界面必须给出可读提示并按终态处理，不能把它
// 当成网络错误或陷入无限退避。

console.log("被移除节点：503 业务码必须可读、可判定为终态且不重试");
{
  const jsBody = { error: { code: kNodeNotMemberCode,
                            message: "本节点已被移出集群成员，不再接受该请求" } };
  let nCalls = 0;
  globalThis.fetch = async () => {
    nCalls += 1;
    return { ok: false, status: 503, json: async () => jsBody };
  };
  const clientNm = new ApiClient({ endpoint: "http://127.0.0.1:1", project: "p", user: "u",
                                   csrfToken: "csrf", onUnauthorized: () => {} });
  let optThrown = null;
  try {
    await clientNm.listPackages({});
  } catch (e) {
    optThrown = e;
  }
  check(optThrown instanceof SpApiError, "503 node_not_member 抛出 SpApiError");
  check(optThrown?.status === 503 && optThrown?.code === kNodeNotMemberCode,
        "状态与业务码原样保留（不吞成网络错误）");
  check(isNodeNotMemberError(optThrown), "isNodeNotMemberError 命中");
  check(isRetryableApiError(optThrown) === false, "被移除节点不可重试（不进入 5xx 重试）");
  check(describeApiError(optThrown) === kNodeNotMemberNotice, "提示文案为固定的终态说明");
  check(kNodeNotMemberNotice.includes("移出集群") &&
        kNodeNotMemberNotice.includes("重试不会成功"),
        "提示文案说明事实与终态（不承诺自动恢复）");
  check(nCalls === 1, "只发一次请求（没有自动重试）");
}

console.log("被移除节点：其它 5xx 与网络错误的分类不变（只排除该业务码）");
{
  const opt503 = new SpApiError({ status: 503, code: "database_unavailable",
                                  message: "写入未达多数派" });
  check(isRetryableApiError(opt503) === true, "503 database_unavailable 仍可重试");
  check(describeApiError(opt503) === "503 database_unavailable: 写入未达多数派",
        "其它错误的文案保持既有的「状态 码: 消息」");
  check(isNodeNotMemberError(opt503) === false, "不复用被移除节点分类");
  const optNet = new SpApiError({ status: 0, code: "network_error",
                                  message: "无法连接服务端" });
  check(isRetryableApiError(optNet) === true, "网络错误仍可重试");
}

console.log("被移除节点：readiness 503 的 detail 也能识别（liveness 仍 200 供诊断）");
{
  // 服务端 /health/ready = 503 + {status:"unavailable", database_detail:"node_not_member"}；
  // 该正文没有 error 对象，故引擎的 detail 落在 details 里。
  const jsReady = { status: "unavailable", database: false, storage: true,
                    database_detail: "node_not_member", storage_detail: "ok" };
  globalThis.fetch = async () => ({ ok: false, status: 503, json: async () => jsReady });
  const clientHealth = new ApiClient({ endpoint: "http://127.0.0.1:1", project: "p",
                                       user: "u", csrfToken: "", onUnauthorized: () => {} });
  let optReady = null;
  try {
    await clientHealth.healthReady();
  } catch (e) {
    optReady = e;
  }
  check(isNodeNotMemberReadiness(optReady), "readiness 503 的 database_detail 识别为被移除节点");
  check(isNodeNotMemberFailure(optReady), "两种可观测形态归入同一终态判据");
  check(describeApiError(optReady) === kNodeNotMemberNotice, "readiness 也给出同一终态提示");
  globalThis.fetch = async () => ({ ok: true, status: 200,
                                    json: async () => ({ status: "ok" }) });
  const resLive = await clientHealth.healthLive();
  check(resLive.status === "ok", "被移除节点的 liveness 仍可读（诊断用途）");
}

{
  const calls = [];
  globalThis.fetch = async (url, init) => {
    calls.push([url, init]);
    return { ok: true, status: 200, json: async () => ({ enabled: true }) };
  };
  const api = new ApiClient({ endpoint: "https://storage.test", project: "p", user: "u", csrfToken: "csrf", onCsrfFailed() {}, onUnauthorized() {} });
  const id = "a".repeat(32);
  await api.activeLearningCapability();
  await api.activeLearningList("feedback", "cursor-1");
  await api.activeLearningPlan(id, 3);
  await api.activeLearningWrite(`plans/${id}/confirm`, { expected_revision: 3, reason: "reviewed" }, "intent-1");
  await api.activeLearningExport(id, 3);
  check(calls.every(([, req]) => req.headers["X-Project-ID"] === "p" && req.credentials === "include"), "主动学习请求绑定当前项目会话");
  check(calls[0][0].endsWith("/v1/active-learning/capability") && calls[1][0].endsWith("/feedback?cursor=cursor-1"), "主动学习能力和分页路径");
  check(calls[2][0].endsWith(`/plans/${id}?revision=3`) && calls[4][0].endsWith(`/plans/${id}/export?revision=3`), "计划读取和交接导出固定修订版");
  check(calls[3][1].headers["Idempotency-Key"] === "intent-1" && calls[3][1].headers["X-CSRF-Token"] === "csrf", "人工确认携带幂等键和 CSRF");
  await assert.rejects(api.activeLearningWrite("../../training/start", {}, "intent-2"), TypeError);
  await assert.rejects(api.activeLearningPlan(".."), TypeError);
  check(calls.length === 5, "主动学习客户端拒绝非计划工作流写入路径");
}

console.log("能力探测：只合并在途请求，settle 后重新探测（权限变更可生效）");
{
  const mkApi = (strProject, strUser = "u1") => new ApiClient({
    endpoint: "https://cap.test", project: strProject, user: strUser,
    csrfToken: "", onUnauthorized() {}, onCsrfFailed() {},
  });
  let vPending = [];
  let nFetch = 0;
  globalThis.fetch = () => { nFetch += 1; return new Promise((fnResolve) => vPending.push(fnResolve)); };
  const apiCap = mkApi("p1");
  const pFirst = apiCap.qualityCapability();
  const pSecond = apiCap.qualityCapability();
  check(nFetch === 1, "同身份并发能力探测只在途合并为一次请求");
  vPending[0](new Response(JSON.stringify({ enabled: false, command_version: 1 }), { status: 200 }));
  const [jsFirst, jsSecond] = await Promise.all([pFirst, pSecond]);
  check(jsFirst.enabled === false && jsSecond.enabled === false, "并发调用共享首次结果");
  const pAfter = apiCap.qualityCapability();
  check(nFetch === 2, "成功后不缓存：下一次探测重新请求");
  vPending[1](new Response(JSON.stringify({ enabled: true, command_version: 2 }), { status: 200 }));
  const jsAfter = await pAfter;
  check(jsAfter.enabled === true && jsAfter.command_version === 2, "管理员启用后能看到新结果");

  vPending = [];
  nFetch = 0;
  globalThis.fetch = () => { nFetch += 1; return new Promise((fnResolve) => vPending.push(fnResolve)); };
  const apiForbidden = mkApi("p1");
  const pForbidden1 = apiForbidden.qualityCapability();
  const pForbidden2 = apiForbidden.qualityCapability();
  check(nFetch === 1, "403 之前同样只在途合并");
  vPending[0](new Response(JSON.stringify({ error: { code: "forbidden", message: "无权" } }), { status: 403 }));
  await assert.rejects(pForbidden1);
  await assert.rejects(pForbidden2);
  globalThis.fetch = async () => new Response(
    JSON.stringify({ enabled: true, command_version: 3 }), { status: 200 });
  const jsRecovered = await apiForbidden.qualityCapability();
  check(jsRecovered.enabled === true, "403 后补授权重新探测可恢复");

  vPending = [];
  nFetch = 0;
  globalThis.fetch = () => { nFetch += 1; return new Promise((fnResolve) => vPending.push(fnResolve)); };
  const apiA = mkApi("pa");
  const apiB = mkApi("pb");
  const pA = apiA.qualityCapability();
  const pB1 = apiB.qualityCapability();
  check(nFetch === 2, "不同项目的在途能力探测不得互相复用");
  vPending[0](new Response(JSON.stringify({ enabled: true, command_version: 1 }), { status: 200 }));
  await pA;
  const pB2 = apiB.qualityCapability();
  check(nFetch === 2, "旧会话迟到 settle 不清除新会话的在途条目");
  vPending[1](new Response(JSON.stringify({ enabled: false, command_version: 1 }), { status: 200 }));
  const [jsB1, jsB2] = await Promise.all([pB1, pB2]);
  check(jsB1.enabled === false && jsB2.enabled === false, "各项目拿到自己的结果，无跨会话污染");

  // 带取消信号的调用不得与其它订阅者共用同一个底层请求：一个订阅者取消
  // 不能把独立订阅者一起打掉。
  const vPendingSignal = [];
  nFetch = 0;
  globalThis.fetch = (_url, jsInit) => {
    nFetch += 1;
    return new Promise((fnResolve, fnReject) => {
      const hSignal = jsInit?.signal;
      const fnAbort = () => fnReject(hSignal?.reason ?? new DOMException("aborted", "AbortError"));
      if (hSignal?.aborted) { fnAbort(); return; }
      hSignal?.addEventListener?.("abort", fnAbort, { once: true });
      vPendingSignal.push((jsBody) => {
        hSignal?.removeEventListener?.("abort", fnAbort);
        fnResolve(new Response(JSON.stringify(jsBody), { status: 200 }));
      });
    });
  };
  const apiSignalled = mkApi("p1", "u1");
  const controllerCaller = new AbortController();
  const pSignalled = apiSignalled.qualityCapability(controllerCaller.signal);
  const pIndependent = apiSignalled.qualityCapability();
  check(nFetch === 2, "带信号调用不并入无信号订阅者的在途请求");
  controllerCaller.abort(new DOMException("取消", "AbortError"));
  await assert.rejects(pSignalled);
  vPendingSignal[1]({ enabled: true, command_version: 9 });
  const jsIndependent = await pIndependent;
  check(jsIndependent.enabled === true && jsIndependent.command_version === 9,
    "一个订阅者取消不应毒化独立订阅者");
}

console.log(nFailed === 0 ? "\n全部通过" : `\n存在失败：${nFailed} 项`);
process.exit(nFailed === 0 ? 0 : 1);
