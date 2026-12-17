// AI 模型设置页（OpenAI Responses 官方 / r4.codes 命名网关）契约测试。
//
// 覆盖：
//   1) 管理员闸门：非管理员不读取、不渲染表单；
//   2) 读取成功后的状态/表单值；保存后的幂等键复用（不明确失败）与成功刷新；
//   3) 409 revision 冲突：刷新成功后才告知、保留输入、下一次保存换新键；
//      刷新失败则冻结保存，只允许显式“仅刷新 revision”（保留输入）；
//      idempotency_conflict 与 revision 冲突分开处理，不误触发 revision 刷新；
//   4) 404（旧服务端/不可用）如实说明，不伪造默认表单；
//   5) 命名网关：官方等价写法归一；r4 只接受精确第三方地址；未知地址不原样提交；
//   6) 切换 api 实例：旧 snapshot/busy/note/intentKey 不跨 scope，旧迟到响应不写入；
//   7) 路由/侧栏/App 闸门的静态接线，以及模型查询只用一次性密钥、配置保存不带密钥。
//
// 做法同 test_collection_task_stale.mjs / test_batch5_review_route.mjs：用 tsc 把真实
// 页面与 seam 转成 CommonJS，配最小 React hooks 运行时；假的 api.send 精确控制每个
// GET/PUT 的返回时机。运行：node web/test_ai_openai_settings.mjs

import { strict as assert } from "node:assert";
import { createRequire } from "node:module";
import { readFileSync } from "node:fs";
import { join } from "node:path";
import { fileURLToPath } from "node:url";
import vm from "node:vm";

const kRoot = fileURLToPath(new URL(".", import.meta.url));
const require = createRequire(import.meta.url);
const ts = require("typescript");

const compile = (strFile) => {
  const strSource = readFileSync(join(kRoot, "src", strFile), "utf8");
  return ts.transpileModule(strSource, {
    compilerOptions: {
      module: ts.ModuleKind.CommonJS,
      target: ts.ScriptTarget.ES2022,
      jsx: ts.JsxEmit.ReactJSX,
    },
  }).outputText;
};

let nFailed = 0;
const check = (bCond, strWhat) => {
  if (bCond) console.log(`  ok  ${strWhat}`);
  else {
    nFailed += 1;
    console.error(`FAIL ${strWhat}`);
  }
};

// ---- 最小 React hooks 运行时 ----
function createHooks() {
  const runtime = { active: { slots: [], cursor: 0 }, effects: [], dirty: false };
  const same = (a, b) =>
    a && b && a.length === b.length && a.every((v, i) => Object.is(v, b[i]));
  const React = {
    useState(initial) {
      const f = runtime.active;
      const i = f.cursor++;
      if (!f.slots[i]) f.slots[i] = { value: typeof initial === "function" ? initial() : initial };
      return [f.slots[i].value, (next) => {
        f.slots[i].value = typeof next === "function" ? next(f.slots[i].value) : next;
        runtime.dirty = true;
      }];
    },
    useRef(initial) {
      const f = runtime.active;
      const i = f.cursor++;
      if (!f.slots[i]) f.slots[i] = { current: initial };
      return f.slots[i];
    },
    useEffect(fn, deps) {
      const f = runtime.active;
      const i = f.cursor++;
      if (!f.slots[i] || !same(f.slots[i].deps, deps)) {
        const old = f.slots[i];
        f.slots[i] = { deps, cleanup: old?.cleanup };
        runtime.effects.push(() => {
          old?.cleanup?.();
          f.slots[i].cleanup = fn();
        });
      }
    },
  };
  return { React, runtime };
}

const jsx = {
  jsx: (type, props) => ({ type, props }),
  jsxs: (type, props) => ({ type, props }),
  Fragment: "fragment",
};

const settle = async (n = 80) => {
  for (let i = 0; i < n; i += 1) await Promise.resolve();
};

// ---- 模块加载：真实页面 + 真实 seam，client 只提供错误类型与文案 ----
function makeLoader(React) {
  const cache = new Map();
  class SpApiError extends Error {
    constructor(jsError = {}) {
      super(jsError.message ?? jsError.code ?? "error");
      this.status = jsError.status ?? 0;
      this.code = jsError.code ?? "error";
      this.details = jsError.details;
    }
  }
  const describeApiError = (err) =>
    err instanceof SpApiError
      ? `${err.status} ${err.code}: ${err.message}`
      : String(err);
  const clientStub = { SpApiError, describeApiError };
  const load = (strFile) => {
    if (cache.has(strFile)) return cache.get(strFile);
    const module = { exports: {} };
    const req = (name) => {
      if (name === "react") return React;
      if (name === "react/jsx-runtime") return jsx;
      if (name.endsWith("api/client")) return clientStub;
      if (name.endsWith("api/aiOpenAi")) return load("api/aiOpenAi.ts");
      return new Proxy({}, { get: (_, key) => String(key) });
    };
    vm.runInNewContext(compile(strFile), {
      module,
      exports: module.exports,
      require: req,
      Date,
      console,
      AbortController,
      URL,
      crypto: require("node:crypto").webcrypto,
    }, { filename: strFile });
    cache.set(strFile, module.exports);
    return module.exports;
  };
  return { load, SpApiError, describeApiError };
}

function renderPage(Page, runtime, api) {
  runtime.active.cursor = 0;
  runtime.dirty = false;
  const tree = Page({ api });
  const queue = runtime.effects;
  runtime.effects = [];
  queue.forEach((fn) => fn());
  return tree;
}

function collectText(node, out = []) {
  if (node === null || node === undefined || typeof node === "boolean") return out;
  if (typeof node === "string" || typeof node === "number") {
    out.push(String(node));
    return out;
  }
  if (Array.isArray(node)) {
    node.forEach((x) => collectText(x, out));
    return out;
  }
  if (typeof node === "object") collectText(node.props?.children, out);
  return out;
}
const pageText = (tree) => collectText(tree).join("");

function nodeByName(node, strName, out = []) {
  if (node === null || node === undefined || typeof node !== "object") return out;
  if (Array.isArray(node)) {
    node.forEach((x) => nodeByName(x, strName, out));
    return out;
  }
  if (node.type === strName || (typeof node.type === "function" && node.type.name === strName)) {
    out.push(node);
  }
  nodeByName(node.props?.children, strName, out);
  return out;
}

const inputById = (tree, strId) =>
  nodeByName(tree, "input").find((n) => n.props.id === strId);
const selectById = (tree, strId) =>
  nodeByName(tree, "select").find((n) => n.props.id === strId);

// ---- 受控传输层：每次 send 都挂起，测试按方法精确放行 ----
function makeServer(bAdmin) {
  const calls = [];
  const api = {
    isAdmin: bAdmin,
    send(strMethod, strPath, jsOptions = {}) {
      const jsCall = { strMethod, strPath, jsOptions, bDone: false };
      jsCall.promise = new Promise((fnResolve, fnReject) => {
        jsCall.fnResolve = fnResolve;
        jsCall.fnReject = fnReject;
      });
      calls.push(jsCall);
      return jsCall.promise;
    },
  };
  const pending = (strMethod) =>
    calls.filter((c) => !c.bDone && (strMethod === undefined || c.strMethod === strMethod));
  const resolveCall = (jsCall, value) => {
    jsCall.bDone = true;
    jsCall.fnResolve(value);
    return jsCall;
  };
  const rejectCall = (jsCall, err) => {
    jsCall.bDone = true;
    jsCall.fnReject(err);
    return jsCall;
  };
  return { api, calls, pending, resolveCall, rejectCall };
}

const kSnapshot = (jsExtra = {}) => ({
  configured: true,
  revision: 3,
  base_url: "https://api.openai.com/v1",
  protocol: "openai_response",
  model: "gpt-5",
  expected_response_model: "gpt-5",
  ...jsExtra,
});

// ============================================================================
// 1. seam：路径、请求体、协议、幂等键与本地最低校验
// ============================================================================
console.log("seam：GET/PUT 约定与输入规范化");
{
  const { React } = createHooks();
  const { load } = makeLoader(React);
  const seam = load("api/aiOpenAi.ts");
  check(seam.kOpenAiConfigPath === "/v1/admin/ai/openai-config", "配置路径固定");
  check(seam.kOpenAiProtocol === "openai_response", "协议字面量固定");
  check(seam.kOfficialOpenAiBaseUrl === "https://api.openai.com/v1", "官方默认根固定");
  check(seam.kR4OpenAiBaseUrl === "https://api.r4.codes/v1", "r4 第三方规范地址固定");
  check(Array.isArray(seam.kOpenAiEndpointPresets) && seam.kOpenAiEndpointPresets.length === 2,
    "只暴露两个命名端点");
  check(seam.openAiEndpointPreset("official").base_url === seam.kOfficialOpenAiBaseUrl &&
        seam.openAiEndpointPreset("r4").base_url === seam.kR4OpenAiBaseUrl,
    "命名端点预置地址正确");
  check(seam.classifyOpenAiBaseUrl(seam.kOfficialOpenAiBaseUrl) === "official" &&
        seam.classifyOpenAiBaseUrl(null) === "official",
    "官方/未配置归类为 official");
  check(seam.classifyOpenAiBaseUrl(seam.kR4OpenAiBaseUrl) === "r4",
    "r4 精确地址归类为 r4");
  check(seam.classifyOpenAiBaseUrl("https://example.com/v1") === null,
    "任意主机不归类为命名端点");

  const vCalls = [];
  const sender = {
    send(strMethod, strPath, jsOptions) {
      vCalls.push({ strMethod, strPath, jsOptions });
      return Promise.resolve(strMethod === "GET" ? kSnapshot() : undefined);
    },
  };
  const client = new seam.OpenAiConfigApi(sender);
  const hAbort = new AbortController();
  await client.getConfig(hAbort.signal);
  check(vCalls[0].strMethod === "GET" && vCalls[0].strPath === seam.kOpenAiConfigPath,
    "GET 使用固定路径");
  check(vCalls[0].jsOptions.signal === hAbort.signal, "GET 转发取消信号");

  check(seam.normalizeOpenAiBaseUrl("https://API.OPENAI.COM:443/v1/") === seam.kOfficialOpenAiBaseUrl,
    "官方根等价写法归一成官方地址");
  check(seam.normalizeOpenAiBaseUrl("https://api.openai.com") === seam.kOfficialOpenAiBaseUrl &&
        seam.normalizeOpenAiBaseUrl("https://api.openai.com/") === seam.kOfficialOpenAiBaseUrl,
    "后端允许的官方空/斜杠根等价写法归一成官方根");

  await client.saveConfig({
    expected_revision: 7,
    base_url: "  https://API.OPENAI.COM:443/v1/  ",
    protocol: "openai_response",
    model: "  gpt-5  ",
    expected_response_model: "   ",
  }, "key-abc");
  const jsPut = vCalls[1];
  check(jsPut.strMethod === "PUT" && jsPut.strPath === seam.kOpenAiConfigPath,
    "PUT 使用固定路径");
  check(JSON.stringify(jsPut.jsOptions.json) === JSON.stringify({
    expected_revision: 7,
    base_url: "https://api.openai.com/v1",
    protocol: "openai_response",
    model: "gpt-5",
    expected_response_model: "gpt-5",
  }), "官方等价写法规范化为官方根，响应模型留空时显式同名");
  check(jsPut.jsOptions.idempotencyKey === "key-abc", "幂等键原样转发");

  await client.saveConfig({
    expected_revision: 7,
    base_url: seam.kR4OpenAiBaseUrl,
    protocol: "openai_response",
    model: "gpt-5",
    expected_response_model: "gpt-5",
  }, "key-r4");
  const jsPutR4 = vCalls[2];
  check(jsPutR4.jsOptions.json.base_url === seam.kR4OpenAiBaseUrl,
    "r4 精确地址原样保存为第三方命名端点");

  const hCatalogAbort = new AbortController();
  await client.listModels(seam.kR4OpenAiBaseUrl, "sk-temporary", hCatalogAbort.signal);
  const jsCatalog = vCalls[3];
  check(jsCatalog.strMethod === "POST" && jsCatalog.strPath === "/v1/admin/ai/openai-models",
    "模型目录查询使用管理员专用 POST 路径");
  check(jsCatalog.jsOptions.json.base_url === seam.kR4OpenAiBaseUrl &&
        jsCatalog.jsOptions.json.api_key === "sk-temporary",
    "模型目录请求体包含当前地址和一次性 API Key");
  check(jsCatalog.jsOptions.sensitive === true &&
        jsCatalog.jsOptions.signal === hCatalogAbort.signal,
    "模型目录请求标记敏感且转发取消信号");
  const nCatalogCalls = vCalls.length;
  await assert.rejects(client.listModels("https://example.com/v1", "sk-temporary"), /命名端点/);
  await assert.rejects(client.listModels(seam.kOfficialOpenAiBaseUrl, "bad key"), /可见 ASCII/);
  check(vCalls.length === nCatalogCalls, "拒绝非批准地址与非法密钥，不发送请求");

  await assert.rejects(client.saveConfig({
    expected_revision: -1,
    base_url: "https://api.openai.com/v1",
    protocol: "openai_response",
    model: "gpt-5",
    expected_response_model: "gpt-5",
  }, "k"), /expected_revision/);
  await assert.rejects(client.saveConfig({
    expected_revision: 1,
    base_url: "http://api.openai.com/v1",
    protocol: "openai_response",
    model: "gpt-5",
    expected_response_model: "gpt-5",
  }, "k"), /HTTPS/);
  await assert.rejects(client.saveConfig({
    expected_revision: 1,
    base_url: "https://example.com/v1",
    protocol: "openai_response",
    model: "gpt-5",
    expected_response_model: "gpt-5",
  }, "k"), /命名端点/);
  for (const strBadOfficialPath of [
    "https://api.openai.com/v2",
    "https://api.openai.com/v1/..",
    "https://api.openai.com/foo/..",
    "https://api.openai.com/../v1",
    "https://api.openai.com/v1/%2e%2e",
    "https://api.openai.com//v1",
  ]) {
    await assert.rejects(client.saveConfig({
      expected_revision: 1,
      base_url: strBadOfficialPath,
      protocol: "openai_response",
      model: "gpt-5",
      expected_response_model: "gpt-5",
    }, "k"), /路径/);
  }
  await assert.rejects(client.saveConfig({
    expected_revision: 1,
    base_url: "https://api.openai.com/v1?x=1",
    protocol: "openai_response",
    model: "gpt-5",
    expected_response_model: "gpt-5",
  }, "k"), /查询/);
  await assert.rejects(client.saveConfig({
    expected_revision: 1,
    base_url: "https://api.openai.com/v1?",
    protocol: "openai_response",
    model: "gpt-5",
    expected_response_model: "gpt-5",
  }, "k"), /查询/);
  await assert.rejects(client.saveConfig({
    expected_revision: 1,
    base_url: "https://api.openai.com:/v1",
    protocol: "openai_response",
    model: "gpt-5",
    expected_response_model: "gpt-5",
  }, "k"), /端口不能为空/);
  for (const strR4Variant of [
    "https://api.r4.codes/v1/",
    "https://API.R4.CODES/v1",
    "https://api.r4.codes:443/v1",
    "https://api.r4.codes/v2",
    "https://user@api.r4.codes/v1",
    "https://api.r4.codes/v1?x=1",
  ]) {
    await assert.rejects(client.saveConfig({
      expected_revision: 1,
      base_url: strR4Variant,
      protocol: "openai_response",
      model: "gpt-5",
      expected_response_model: "gpt-5",
    }, "k"), /r4\.codes|精确/);
  }
  check(seam.classifyOpenAiBaseUrl("https://api.r4.codes/v1/") === null,
    "r4 变体不归类为命名端点");
  await assert.rejects(client.saveConfig({
    expected_revision: 1,
    base_url: "https://api.openai.com/v1",
    protocol: "chat_completions",
    model: "gpt-5",
    expected_response_model: "gpt-5",
  }, "k"), /protocol/);
  await assert.rejects(client.saveConfig({
    expected_revision: 1,
    base_url: "https://api.openai.com/v1",
    protocol: "openai_response",
    model: "   ",
    expected_response_model: "gpt-5",
  }, "k"), /model/);
  await assert.rejects(client.saveConfig({
    expected_revision: 1,
    base_url: "https://api.openai.com/v1",
    protocol: "openai_response",
    model: "gpt-5",
    expected_response_model: "gpt-5",
  }, "   "), /Idempotency-Key/);
}

// ============================================================================
// 2. 非管理员：不读取、不渲染表单
// ============================================================================
console.log("页面：非管理员不读取也不渲染表单");
{
  const { React, runtime } = createHooks();
  const { load } = makeLoader(React);
  const Page = load("pages/AiOpenAiSettings.tsx").AiOpenAiSettingsPage;
  const server = makeServer(false);
  let tree = renderPage(Page, runtime, server.api);
  await settle();
  tree = renderPage(Page, runtime, server.api);
  check(server.calls.length === 0, "非管理员没有发出任何请求");
  check(pageText(tree).includes("没有管理员权限"), "显示无管理员权限提示");
  check(nodeByName(tree, "form").length === 0, "不渲染配置表单");
}

// ============================================================================
// 3. 管理员读取、保存、不明确失败复用幂等键、成功后重新读取
// ============================================================================
console.log("页面：读取 → 保存 → 网络失败复用幂等键 → 成功刷新");
{
  const { React, runtime } = createHooks();
  const { load, SpApiError } = makeLoader(React);
  const Page = load("pages/AiOpenAiSettings.tsx").AiOpenAiSettingsPage;
  const server = makeServer(true);
  const draw = () => renderPage(Page, runtime, server.api);

  let tree = draw();
  await settle();
  const jsGet = server.pending("GET")[0];
  assert.ok(jsGet !== undefined, "管理员进入后发出 GET");
  check(jsGet.strPath === "/v1/admin/ai/openai-config", "GET 路径正确");
  server.resolveCall(jsGet, kSnapshot());
  await settle();
  tree = draw();
  check(pageText(tree).includes("已保存") && pageText(tree).includes("revision 3"),
    "显示已保存与 revision");
  check(inputById(tree, "ai-openai-base-url").props.value === "https://api.openai.com/v1",
    "base_url 从服务端快照回填");
  check(inputById(tree, "ai-openai-model").props.value === "gpt-5", "model 从快照回填");
  const jsProtocol = selectById(tree, "ai-openai-protocol") ?? inputById(tree, "ai-openai-protocol");
  check(jsProtocol !== undefined && jsProtocol.props.value === "openai_response",
    "协议默认展示 openai_response（Responses）");
  check(pageText(tree).includes("辅助标注须单独启用项目权限"),
    "明确区分已保存配置及项目启用");

  // 改 model、清空响应模型：保存时应回落到同一个 model。
  inputById(tree, "ai-openai-model").props.onChange({ target: { value: "gpt-5-mini" } });
  inputById(tree, "ai-openai-expected-model").props.onChange({ target: { value: "" } });
  tree = draw();
  nodeByName(tree, "form")[0].props.onSubmit({ preventDefault() {} });
  await settle();
  const jsPut1 = server.pending("PUT")[0];
  assert.ok(jsPut1 !== undefined, "提交后发出 PUT");
  check(JSON.stringify(jsPut1.jsOptions.json) === JSON.stringify({
    expected_revision: 3,
    base_url: "https://api.openai.com/v1",
    protocol: "openai_response",
    model: "gpt-5-mini",
    expected_response_model: "gpt-5-mini",
  }), "PUT 请求体使用当前 revision，响应模型留空时同名");
  const strKey1 = jsPut1.jsOptions.idempotencyKey;
  check(typeof strKey1 === "string" && strKey1.length > 0, "PUT 带幂等键");
  server.rejectCall(jsPut1, new SpApiError({ status: 0, code: "network_error", message: "连接中断" }));
  await settle();
  tree = draw();
  check(pageText(tree).includes("复用同一幂等键"), "不明确失败提示可原样重试并复用键");

  // 不改表单，原样重试：必须复用同一键。
  nodeByName(tree, "form")[0].props.onSubmit({ preventDefault() {} });
  await settle();
  const jsPut2 = server.pending("PUT")[0];
  check(jsPut2 !== undefined && jsPut2 !== jsPut1, "第二次提交是新请求");
  check(jsPut2.jsOptions.idempotencyKey === strKey1, "不明确失败后的重试复用同一幂等键");
  server.resolveCall(jsPut2, undefined);
  await settle();
  tree = draw();
  const jsRefresh = server.pending("GET")[0];
  assert.ok(jsRefresh !== undefined, "保存成功后重新 GET 读取权威 revision");
  server.resolveCall(jsRefresh, kSnapshot({ revision: 4 }));
  await settle();
  tree = draw();
  check(pageText(tree).includes("配置已保存（revision 4）"), "保存成功后显示新 revision");
  check(pageText(tree).includes("保存不会启动 AI 任务"), "成功文案不暗示已启用任务");
}

// ============================================================================
// 4. 409 revision 冲突：刷新成功后才告知，保留输入并换新键
// ============================================================================
console.log("页面：409 revision 冲突在刷新成功后才告知，并保留意图");
{
  const { React, runtime } = createHooks();
  const { load, SpApiError } = makeLoader(React);
  const Page = load("pages/AiOpenAiSettings.tsx").AiOpenAiSettingsPage;
  const server = makeServer(true);
  const draw = () => renderPage(Page, runtime, server.api);

  let tree = draw();
  await settle();
  server.resolveCall(server.pending("GET")[0], kSnapshot());
  await settle();
  tree = draw();

  inputById(tree, "ai-openai-model").props.onChange({ target: { value: "user-model" } });
  inputById(tree, "ai-openai-expected-model").props.onChange({ target: { value: "user-model" } });
  tree = draw();
  nodeByName(tree, "form")[0].props.onSubmit({ preventDefault() {} });
  await settle();
  const jsPut3 = server.pending("PUT")[0];
  const strKey3 = jsPut3.jsOptions.idempotencyKey;
  server.rejectCall(jsPut3, new SpApiError({
    status: 409, code: "ai_revision_conflict", message: "revision 已过期",
  }));
  await settle();
  tree = draw();
  const jsRefresh = server.pending("GET")[0];
  assert.ok(jsRefresh !== undefined, "409 后重新读取当前配置");
  check(!pageText(tree).includes("已重新读取"), "刷新完成前不宣称已重新读取");
  check(pageText(tree).includes("保存已暂停"), "冲突后先冻结保存");
  server.resolveCall(jsRefresh, kSnapshot({
    revision: 5,
    model: "server-model",
    expected_response_model: "server-model",
  }));
  await settle();
  tree = draw();
  check(pageText(tree).includes("revision 冲突") && pageText(tree).includes("已重新读取 revision 5"),
    "刷新成功后才告知已重新读取 revision");
  check(!pageText(tree).includes("保存已暂停"), "刷新成功后解除保存冻结");
  check(inputById(tree, "ai-openai-model").props.value === "user-model",
    "409 后保留用户填写的 model，不被服务端值覆盖");
  check(pageText(tree).includes("revision 5"), "界面显示刷新后的 revision");
  check(server.pending("PUT").length === 0, "409 后不自动重放保存");
  const jsSaveBtn = nodeByName(tree, "button").find((n) => pageText(n) === "保存配置");
  check(jsSaveBtn !== undefined && !jsSaveBtn.props.disabled, "刷新成功后恢复保存");

  nodeByName(tree, "form")[0].props.onSubmit({ preventDefault() {} });
  await settle();
  const jsPut4 = server.pending("PUT")[0];
  check(jsPut4.jsOptions.json.expected_revision === 5, "下一次保存使用刷新后的 revision");
  check(jsPut4.jsOptions.idempotencyKey !== strKey3, "409 后换新幂等键");
}

// ============================================================================
// 4b. 409 刷新失败：冻结保存，仅刷新 revision 且保留输入
// ============================================================================
console.log("页面：409 刷新失败冻结保存，仅刷新 revision 保留输入");
{
  const { React, runtime } = createHooks();
  const { load, SpApiError } = makeLoader(React);
  const Page = load("pages/AiOpenAiSettings.tsx").AiOpenAiSettingsPage;
  const server = makeServer(true);
  const draw = () => renderPage(Page, runtime, server.api);

  let tree = draw();
  await settle();
  server.resolveCall(server.pending("GET")[0], kSnapshot());
  await settle();
  tree = draw();

  inputById(tree, "ai-openai-model").props.onChange({ target: { value: "user-model" } });
  tree = draw();
  nodeByName(tree, "form")[0].props.onSubmit({ preventDefault() {} });
  await settle();
  server.rejectCall(server.pending("PUT")[0], new SpApiError({
    status: 409, code: "ai_revision_conflict", message: "revision 已过期",
  }));
  await settle();
  tree = draw();
  const jsRefresh = server.pending("GET")[0];
  assert.ok(jsRefresh !== undefined, "409 后尝试读取当前配置");
  server.rejectCall(jsRefresh, new SpApiError({
    status: 0, code: "network_error", message: "连接中断",
  }));
  await settle();
  tree = draw();

  check(pageText(tree).includes("重新读取当前 revision 失败"),
    "刷新失败如实告知，不谎称已重新读取");
  check(pageText(tree).includes("保存已暂停"), "刷新失败后保持保存冻结");
  check(inputById(tree, "ai-openai-model").props.value === "user-model",
    "刷新失败后保留用户输入");
  const jsFrozenSave = nodeByName(tree, "button").find((n) => pageText(n) === "保存配置");
  check(jsFrozenSave !== undefined && jsFrozenSave.props.disabled === true,
    "冻结期间保存按钮禁用");
  const jsRefreshBtn = nodeByName(tree, "button").find((n) => pageText(n).includes("仅刷新 revision"));
  check(jsRefreshBtn !== undefined, "提供“仅刷新 revision”入口");

  // 直接触发提交也不得拿旧 revision 发 PUT。
  nodeByName(tree, "form")[0].props.onSubmit({ preventDefault() {} });
  await settle();
  check(server.pending("PUT").length === 0, "冻结期间不拿旧 revision 提交");

  jsRefreshBtn.props.onClick();
  await settle();
  const jsRefresh2 = server.pending("GET")[0];
  assert.ok(jsRefresh2 !== undefined, "显式刷新 revision 发出 GET");
  server.resolveCall(jsRefresh2, kSnapshot({
    revision: 6,
    model: "server-model",
    expected_response_model: "server-model",
  }));
  await settle();
  tree = draw();
  check(pageText(tree).includes("已读取最新 revision 6"), "显式刷新成功告知 revision");
  check(inputById(tree, "ai-openai-model").props.value === "user-model",
    "仅刷新 revision 不覆盖输入");
  const jsResumedSave = nodeByName(tree, "button").find((n) => pageText(n) === "保存配置");
  check(jsResumedSave !== undefined && !jsResumedSave.props.disabled, "刷新成功后恢复保存");

  nodeByName(tree, "form")[0].props.onSubmit({ preventDefault() {} });
  await settle();
  const jsPut5 = server.pending("PUT")[0];
  check(jsPut5.jsOptions.json.expected_revision === 6, "恢复后使用新 revision 保存");
}

// ============================================================================
// 4c. idempotency_conflict：不误刷新 revision，换新键重试
// ============================================================================
console.log("页面：idempotency_conflict 不误触发 revision 刷新");
{
  const { React, runtime } = createHooks();
  const { load, SpApiError } = makeLoader(React);
  const Page = load("pages/AiOpenAiSettings.tsx").AiOpenAiSettingsPage;
  const server = makeServer(true);
  const draw = () => renderPage(Page, runtime, server.api);

  let tree = draw();
  await settle();
  server.resolveCall(server.pending("GET")[0], kSnapshot());
  await settle();
  tree = draw();

  inputById(tree, "ai-openai-model").props.onChange({ target: { value: "user-model" } });
  tree = draw();
  nodeByName(tree, "form")[0].props.onSubmit({ preventDefault() {} });
  await settle();
  const jsPut = server.pending("PUT")[0];
  const strKey = jsPut.jsOptions.idempotencyKey;
  server.rejectCall(jsPut, new SpApiError({
    status: 409, code: "idempotency_conflict", message: "同键异内容",
  }));
  await settle();
  tree = draw();

  check(pageText(tree).includes("idempotency_conflict"), "明确区分 idempotency_conflict");
  check(pageText(tree).includes("表单内容已保留"), "冲突后保留输入");
  check(server.pending("GET").length === 0, "idempotency_conflict 不误触发 revision 刷新");
  check(server.pending("PUT").length === 0, "idempotency_conflict 不自动重放");
  check(inputById(tree, "ai-openai-model").props.value === "user-model",
    "idempotency_conflict 后保留 model");
  const jsSaveBtn = nodeByName(tree, "button").find((n) => pageText(n) === "保存配置");
  check(jsSaveBtn !== undefined && !jsSaveBtn.props.disabled, "可直接用新键重试");

  nodeByName(tree, "form")[0].props.onSubmit({ preventDefault() {} });
  await settle();
  const jsPut2 = server.pending("PUT")[0];
  check(jsPut2.jsOptions.idempotencyKey !== strKey, "重试生成新幂等键");
  check(jsPut2.jsOptions.json.expected_revision === 3, "同 revision 重试，不误用新 revision");
}

// ============================================================================
// 5. 404：旧服务端/不可用如实说明，不伪造默认表单
// ============================================================================
console.log("页面：404 如实说明接口不可用，不伪造表单");
{
  const { React, runtime } = createHooks();
  const { load, SpApiError } = makeLoader(React);
  const Page = load("pages/AiOpenAiSettings.tsx").AiOpenAiSettingsPage;
  const server = makeServer(true);
  const draw = () => renderPage(Page, runtime, server.api);

  draw();
  await settle();
  server.rejectCall(server.pending("GET")[0], new SpApiError({
    status: 404, code: "not_found", message: "not found",
  }));
  await settle();
  const tree = draw();
  check(pageText(tree).includes("404"), "404 明确出现");
  check(pageText(tree).includes("未提供") && pageText(tree).includes("旧版本"),
    "说明可能是未包含该接口的旧版本");
  check(pageText(tree).includes("不会显示默认值或猜测已有配置"),
    "不伪造默认配置");
  check(nodeByName(tree, "form").length === 0, "404 时不渲染可保存表单");
  check(server.pending("PUT").length === 0, "404 时没有写请求");
}

// ============================================================================
// 5b. 命名网关：两个规范端点、r4 第三方说明、未知地址不原样提交
// ============================================================================
console.log("页面：命名网关与 r4 第三方说明");
{
  const { React, runtime } = createHooks();
  const { load } = makeLoader(React);
  const Page = load("pages/AiOpenAiSettings.tsx").AiOpenAiSettingsPage;
  const server = makeServer(true);
  const draw = () => renderPage(Page, runtime, server.api);

  let tree = draw();
  await settle();
  server.resolveCall(server.pending("GET")[0], kSnapshot());
  await settle();
  tree = draw();

  const jsEndpoint = selectById(tree, "ai-openai-endpoint");
  check(jsEndpoint !== undefined && jsEndpoint.props.value === "official",
    "官方快照映射到命名端点 official");
  const jsBaseUrl = inputById(tree, "ai-openai-base-url");
  check(jsBaseUrl !== undefined && jsBaseUrl.props.readOnly !== true &&
        jsBaseUrl.props.value === "https://api.openai.com/v1",
    "base_url 可编辑（回填已保存/规范地址）");
  check(pageText(tree).includes("保存配置不会授权运行时") &&
        pageText(tree).includes("不会启用 AI") &&
        pageText(tree).includes("本页输入的 API Key 仅用于模型目录查询"),
    "明确说明保存配置不启用 AI，目录查询密钥与运行时隔离");

  jsEndpoint.props.onChange({ target: { value: "r4" } });
  tree = draw();
  check(inputById(tree, "ai-openai-base-url").props.value === "https://api.r4.codes/v1",
    "选择 r4 后 base_url 显示精确第三方地址");
  check(pageText(tree).includes("r4.codes 是第三方网关") &&
        pageText(tree).includes("不会授权运行时"),
    "r4 有独立第三方说明");
  nodeByName(tree, "form")[0].props.onSubmit({ preventDefault() {} });
  await settle();
  const jsPut = server.pending("PUT")[0];
  check(jsPut !== undefined && jsPut.jsOptions.json.base_url === "https://api.r4.codes/v1",
    "保存 r4 时提交精确第三方地址");
}

console.log("页面：r4 快照回填命名端点");
{
  const { React, runtime } = createHooks();
  const { load } = makeLoader(React);
  const Page = load("pages/AiOpenAiSettings.tsx").AiOpenAiSettingsPage;
  const server = makeServer(true);
  const draw = () => renderPage(Page, runtime, server.api);
  draw();
  await settle();
  server.resolveCall(server.pending("GET")[0], kSnapshot({
    base_url: "https://api.r4.codes/v1",
  }));
  await settle();
  const tree = draw();
  check(selectById(tree, "ai-openai-endpoint").props.value === "r4",
    "r4 快照回填为 r4 命名端点");
  check(inputById(tree, "ai-openai-base-url").props.value === "https://api.r4.codes/v1",
    "r4 快照显示精确地址");
}

console.log("页面：未知已保存端点不原样提交");
{
  const { React, runtime } = createHooks();
  const { load } = makeLoader(React);
  const Page = load("pages/AiOpenAiSettings.tsx").AiOpenAiSettingsPage;
  const server = makeServer(true);
  const draw = () => renderPage(Page, runtime, server.api);

  let tree = draw();
  await settle();
  server.resolveCall(server.pending("GET")[0], kSnapshot({
    base_url: "https://example.com/v1",
  }));
  await settle();
  tree = draw();

  check(selectById(tree, "ai-openai-endpoint").props.value === "",
    "未知地址不映射到任一命名端点");
  check(pageText(tree).includes("不属于本页支持的两个命名端点"),
    "未知已保存端点有明确提示");
  const jsSave = nodeByName(tree, "button").find((n) => pageText(n) === "保存配置");
  check(jsSave !== undefined && jsSave.props.disabled === true,
    "未知端点未选择命名端点前保存禁用");
  check(server.pending("PUT").length === 0, "未知端点不会自动发出 PUT");

  selectById(tree, "ai-openai-endpoint").props.onChange({ target: { value: "official" } });
  tree = draw();
  check(inputById(tree, "ai-openai-base-url").props.value === "https://api.openai.com/v1",
    "选择命名端点后显示其规范地址");
  nodeByName(tree, "form")[0].props.onSubmit({ preventDefault() {} });
  await settle();
  const jsPut = server.pending("PUT")[0];
  check(jsPut !== undefined && jsPut.jsOptions.json.base_url === "https://api.openai.com/v1",
    "保存时只提交所选命名端点，不原样提交未知地址");
}

// ============================================================================
// 6. 切换 api：旧实例迟到读取不得写入新界面
// ============================================================================
console.log("页面：切换 api 后旧读取不得写入新界面");
{
  const { React, runtime } = createHooks();
  const { load } = makeLoader(React);
  const Page = load("pages/AiOpenAiSettings.tsx").AiOpenAiSettingsPage;
  const serverOld = makeServer(true);
  const serverNew = makeServer(true);
  const apiOld = serverOld.api;
  const apiNew = serverNew.api;

  let tree = renderPage(Page, runtime, apiOld);
  await settle();
  const jsOldGet = serverOld.pending("GET")[0];
  assert.ok(jsOldGet !== undefined, "旧 api 发出读取");
  tree = renderPage(Page, runtime, apiNew);
  await settle();
  const jsNewGet = serverNew.pending("GET")[0];
  assert.ok(jsNewGet !== undefined && jsNewGet !== jsOldGet, "新 api 重新读取");

  serverOld.resolveCall(jsOldGet, kSnapshot({ model: "old-model", expected_response_model: "old-model" }));
  await settle();
  tree = renderPage(Page, runtime, apiNew);
  check(!pageText(tree).includes("old-model"), "旧实例迟到响应未写入新界面");

  serverNew.resolveCall(jsNewGet, kSnapshot({ model: "new-model", expected_response_model: "new-model" }));
  await settle();
  tree = renderPage(Page, runtime, apiNew);
  check(inputById(tree, "ai-openai-model").props.value === "new-model",
    "新实例响应正常回填");
}

// ============================================================================
// 6b. 换 ApiClient 实例：旧 snapshot/busy/note/key 不跨 scope
// ============================================================================
console.log("页面：换 ApiClient 实例重置旧 scope 的表单/busy/note/key");
{
  const { React, runtime } = createHooks();
  const { load } = makeLoader(React);
  const Page = load("pages/AiOpenAiSettings.tsx").AiOpenAiSettingsPage;
  const serverOld = makeServer(true);
  const serverNew = makeServer(true);
  const apiOld = serverOld.api;
  const apiNew = serverNew.api;
  const draw = (api) => renderPage(Page, runtime, api);

  let tree = draw(apiOld);
  await settle();
  serverOld.resolveCall(serverOld.pending("GET")[0], kSnapshot({ revision: 3 }));
  await settle();
  tree = draw(apiOld);
  check(inputById(tree, "ai-openai-model").props.value === "gpt-5", "旧实例先加载表单");

  // 旧实例先成功保存一次，制造 note。
  inputById(tree, "ai-openai-model").props.onChange({ target: { value: "old-saved" } });
  tree = draw(apiOld);
  nodeByName(tree, "form")[0].props.onSubmit({ preventDefault() {} });
  await settle();
  const jsPutSaved = serverOld.pending("PUT")[0];
  const strOldKey = jsPutSaved.jsOptions.idempotencyKey;
  serverOld.resolveCall(jsPutSaved, undefined);
  await settle();
  serverOld.resolveCall(serverOld.pending("GET")[0], kSnapshot({
    revision: 4,
    model: "old-saved",
    expected_response_model: "old-saved",
  }));
  await settle();
  tree = draw(apiOld);
  check(pageText(tree).includes("配置已保存（revision 4）"), "旧实例先有成功 note");

  // 再发起一次保存并保持在途。
  inputById(tree, "ai-openai-model").props.onChange({ target: { value: "old-pending" } });
  tree = draw(apiOld);
  nodeByName(tree, "form")[0].props.onSubmit({ preventDefault() {} });
  await settle();
  const jsPutPending = serverOld.pending("PUT")[0];
  assert.ok(jsPutPending !== undefined, "旧实例有在途保存");
  tree = draw(apiOld);
  check(nodeByName(tree, "button").some((n) => pageText(n) === "保存中…"), "旧实例显示保存中");

  // 换实例：旧表单必须立即隐藏；旧 note/busy 不得带到新 scope。
  tree = draw(apiNew);
  check(nodeByName(tree, "form").length === 0, "换实例后旧表单立即隐藏");
  await settle();
  tree = draw(apiNew);
  check(!pageText(tree).includes("配置已保存（revision 4）"), "旧 note 不带到新实例");
  check(!pageText(tree).includes("old-pending"), "旧表单值不带到新实例");
  check(!nodeByName(tree, "button").some((n) => pageText(n) === "保存中…"), "旧 busy 不带到新实例");
  const jsNewGet = serverNew.pending("GET")[0];
  assert.ok(jsNewGet !== undefined, "新实例重新读取");

  // 旧的在途保存迟到：不得写 note 或重新读取旧配置。
  serverOld.resolveCall(jsPutPending, undefined);
  await settle();
  tree = draw(apiNew);
  check(!pageText(tree).includes("old-pending") && !pageText(tree).includes("配置已保存"),
    "旧保存迟到响应被丢弃");
  check(serverNew.pending("PUT").length === 0, "旧保存未触发新实例写请求");

  serverNew.resolveCall(jsNewGet, kSnapshot({
    revision: 9,
    model: "new-model",
    expected_response_model: "new-model",
  }));
  await settle();
  tree = draw(apiNew);
  check(inputById(tree, "ai-openai-model").props.value === "new-model", "新实例表单加载");
  const jsSaveBtn = nodeByName(tree, "button").find((n) => pageText(n) === "保存配置");
  check(jsSaveBtn !== undefined && !jsSaveBtn.props.disabled, "换实例后 busy 已复位");

  // 新保存必须用新幂等键，证明旧 intentKey 已清。
  inputById(tree, "ai-openai-model").props.onChange({ target: { value: "new-save" } });
  tree = draw(apiNew);
  nodeByName(tree, "form")[0].props.onSubmit({ preventDefault() {} });
  await settle();
  const jsNewPut = serverNew.pending("PUT")[0];
  check(jsNewPut.jsOptions.idempotencyKey !== strOldKey, "换实例后重新生成幂等键");
  check(jsNewPut.jsOptions.json.expected_revision === 9, "新实例保存使用新 revision");
}

// ============================================================================
// 7. 静态接线：路由、侧栏、管理员闸门、一次性密钥查询
// ============================================================================
console.log("接线：App 路由/侧栏管理员闸门，模型目录查询使用一次性密钥");
{
  const strApp = readFileSync(join(kRoot, "src", "App.tsx"), "utf8");
  check(/import\("\.\/pages\/AiOpenAiSettings"\)/.test(strApp),
    "App 懒加载 AI 设置页");
  check(/hash === "ai-openai-settings"\) return \{ page: "ai-openai-settings" \}/.test(strApp),
    "readHash 识别 ai-openai-settings");
  check(/page\.page === "ai-openai-settings"[\s\S]{0,240}api\.isAdmin/.test(strApp),
    "路由渲染前按 api.isAdmin 闸门");
  check(/strPage === "ai-openai-settings" \? api\.isAdmin/.test(strApp),
    "侧栏入口按 api.isAdmin 闸门");

  const strSidebar = readFileSync(join(kRoot, "src", "components", "Sidebar.tsx"), "utf8");
  check(/key: "ai-openai-settings"/.test(strSidebar), "侧栏登记 AI 设置项");
  check(/keys: \["status", "users", "ai-openai-settings"\]/.test(strSidebar),
    "AI 设置位于系统分组");

  const strPage = readFileSync(join(kRoot, "src", "pages", "AiOpenAiSettings.tsx"), "utf8");
  check(/type="password"/.test(strPage) && /ai-openai-api-key/.test(strPage),
    "页面提供遮蔽的 API Key 输入框");
  check(/listModels\(/.test(strPage) && /openai-models|获取模型/.test(strPage),
    "页面通过现有目录接口获取模型");
  check(/setApiKey\(""\)/.test(strPage) && /不会保存到配置、数据库或浏览器存储/.test(strPage),
    "目录请求后清空输入且不持久化密钥");
  check(/list=\"ai-openai-model-options\"/.test(strPage) && /手填/.test(strPage),
    "模型可从目录选择，也保留手工输入");
  check(!/测试连接|test connection/i.test(strPage), "页面没有额外的测试连接动作");
  check(/ai_configure_key/.test(strPage) && /--key-file/.test(strPage),
    "页面给出运维在部署机写入密钥的本地命令说明");
  const strSeam = readFileSync(join(kRoot, "src", "api", "aiOpenAi.ts"), "utf8");
  check(/openai-models/.test(strSeam) && /api_key/.test(strSeam) && /sensitive: true/.test(strSeam),
    "适配器只通过敏感请求选项发送目录查询密钥");
}

// App readHash 行为：只驱动路由解析，不渲染页面。
async function loadAppReadHash() {
  const cache = new Map();
  const load = (strFile) => {
    if (cache.has(strFile)) return cache.get(strFile);
    const module = { exports: {} };
    const req = (name) => {
      if (name === "react") {
        return {
          useEffect: () => {},
          useMemo: () => null,
          useRef: () => ({ current: null }),
          useState: () => [null, () => {}],
          useSyncExternalStore: () => null,
          lazy: () => () => null,
          Suspense: () => null,
        };
      }
      if (name === "react/jsx-runtime") return jsx;
      if (name.includes("transfers/filesystem")) {
        return { supportsDirectoryDownload: () => false, supportsFileDownload: () => false };
      }
      if (name.includes("annotation/model")) return load("annotation/model.ts");
      if (name.includes("qcDiscovery")) return load("annotation/qcDiscovery.ts");
      return new Proxy({}, { get: (_, key) => String(key) });
    };
    vm.runInNewContext(compile(strFile), {
      module,
      exports: module.exports,
      require: req,
      Date,
      console,
      AbortController,
      URL,
      crypto: require("node:crypto").webcrypto,
      TextEncoder,
      window: { location: { hash: "" } },
      document: { addEventListener() {}, removeEventListener() {} },
      localStorage: { getItem: () => null, setItem() {} },
      setInterval: () => 1,
      clearInterval() {},
    }, { filename: strFile });
    cache.set(strFile, module.exports);
    return module.exports;
  };
  return load("App.tsx");
}

console.log("路由：readHash 解析 AI 设置");
{
  const app = await loadAppReadHash();
  check(app.readHash("#/ai-openai-settings").page === "ai-openai-settings",
    "#/ai-openai-settings 解析为 AI 设置页");
}

// ============================================================================
// 目录选择/手填模型 + 推理等级/容量 → 查询使用临时 Key，保存体不含密钥
// ============================================================================
console.log("页面：获取并选择模型，保存配置不含目录查询密钥");
{
  const { React, runtime } = createHooks();
  const { load } = makeLoader(React);
  const Page = load("pages/AiOpenAiSettings.tsx").AiOpenAiSettingsPage;
  const server = makeServer(true);
  const draw = () => renderPage(Page, runtime, server.api);

  let tree = draw();
  await settle();
  server.resolveCall(server.pending("GET")[0], kSnapshot());
  await settle();
  tree = draw();
  check(server.calls.every((c) => c.strMethod === "GET"), "进入页面只读取配置，未自动发起目录请求");

  const keyInput = inputById(tree, "ai-openai-api-key");
  check(keyInput !== undefined && keyInput.props.type === "password",
    "API Key 输入框使用密码遮蔽");
  keyInput.props.onChange({ target: { value: "sk-catalog-temporary" } });
  tree = draw();
  const fetchButton = nodeByName(tree, "button").find((button) => pageText(button) === "获取模型");
  assert.ok(fetchButton !== undefined && !fetchButton.props.disabled, "输入密钥后可发起模型查询");
  fetchButton.props.onClick();
  await settle();
  const jsCatalogCall = server.pending("POST")[0];
  assert.ok(jsCatalogCall !== undefined, "获取模型发出目录 POST");
  check(jsCatalogCall.strPath === "/v1/admin/ai/openai-models" &&
        jsCatalogCall.jsOptions.sensitive === true,
    "目录请求使用固定管理路径并标记为敏感");
  check(jsCatalogCall.jsOptions.json.api_key === "sk-catalog-temporary" &&
        jsCatalogCall.jsOptions.json.base_url === "https://api.openai.com/v1",
    "目录请求只携带本次输入的 key 和当前 Base URL");
  tree = draw();
  check(inputById(tree, "ai-openai-api-key").props.value === "",
    "发起查询后清空页面中的 API Key 输入");
  server.resolveCall(jsCatalogCall, { models: [{ id: "gpt-5-catalog" }, { id: "gpt-5-mini" }] });
  await settle();
  tree = draw();
  check(nodeByName(tree, "datalist").some((list) => list.props.id === "ai-openai-model-options" &&
        nodeByName(list.props.children, "option").length === 2),
    "查询结果显示在模型候选列表");

  // 从模型候选结果选择；改变模型名会清空响应模型，要求管理员重新核对。
  inputById(tree, "ai-openai-expected-model").props.onChange({ target: { value: "gpt-5" } });
  tree = draw();
  inputById(tree, "ai-openai-model").props.onChange({ target: { value: "gpt-5-catalog" } });
  tree = draw();
  check(inputById(tree, "ai-openai-expected-model").props.value === "",
    "改动手填模型名后清空响应模型");
  check(nodeByName(tree, "input").some((x) => x.props.type === "password") &&
        nodeByName(tree, "button").some((b) => pageText(b) === "获取模型"),
    "页面提供密码输入与模型目录查询入口");

  inputById(tree, "ai-openai-context-tokens").props.onChange({ target: { value: "131072" } });
  tree = draw();
  inputById(tree, "ai-openai-max-output-tokens").props.onChange({ target: { value: "4096" } });
  tree = draw();
  selectById(tree, "ai-openai-reasoning").props.onChange({ target: { value: "high" } });
  tree = draw();
  nodeByName(tree, "form")[0].props.onSubmit({ preventDefault() {} });
  await settle();
  const jsPut = server.pending("PUT")[0];
  assert.ok(jsPut !== undefined, "保存发出 PUT");
  const jsBody = jsPut.jsOptions.json;
  check(jsBody.model === "gpt-5-catalog", "PUT 使用从目录选择的模型名");
  check(jsBody.context_window_tokens === 131072 && jsBody.max_output_window_tokens === 4096,
    "PUT 带上非空容量值");
  check(jsBody.reasoning_effort === "high", "PUT 带上推理等级");
  check(!("api_key" in jsBody) &&
        Object.keys(jsBody).every((key) => !/key|token_?secret|credential/i.test(key) || key.endsWith("tokens")),
    "PUT 只含非密钥参数（没有 api_key 等字段）");
  check(!("api_key" in jsBody) && !JSON.stringify(jsBody).includes("sk-catalog-temporary"),
    "目录查询密钥不会进入配置保存请求");
}

console.log("页面：切换 ApiClient 后取消旧会话目录查询并丢弃迟到结果");
{
  const { React, runtime } = createHooks();
  const { load } = makeLoader(React);
  const Page = load("pages/AiOpenAiSettings.tsx").AiOpenAiSettingsPage;
  const serverOld = makeServer(true);
  const serverNew = makeServer(true);
  const draw = (api) => renderPage(Page, runtime, api);

  draw(serverOld.api);
  await settle();
  serverOld.resolveCall(serverOld.pending("GET")[0], kSnapshot());
  await settle();
  let tree = draw(serverOld.api);
  inputById(tree, "ai-openai-api-key").props.onChange({ target: { value: "sk-old-session" } });
  tree = draw(serverOld.api);
  nodeByName(tree, "button").find((button) => pageText(button) === "获取模型").props.onClick();
  await settle();
  const jsOldCatalog = serverOld.pending("POST")[0];
  assert.ok(jsOldCatalog !== undefined, "旧会话目录请求已发出");

  tree = draw(serverNew.api);
  await settle();
  const jsNewGet = serverNew.pending("GET")[0];
  assert.ok(jsNewGet !== undefined, "新会话重新读取配置");
  check(jsOldCatalog.jsOptions.signal.aborted, "切换会话后中止旧目录请求");
  serverNew.resolveCall(jsNewGet, kSnapshot({ model: "fresh-session-model" }));
  await settle();
  serverOld.resolveCall(jsOldCatalog, { models: [{ id: "old-session-model" }] });
  await settle();
  tree = draw(serverNew.api);
  check(inputById(tree, "ai-openai-api-key").props.value === "",
    "切换会话后密钥输入为空");
  check(inputById(tree, "ai-openai-model").props.value === "fresh-session-model" &&
        nodeByName(tree, "option").every((option) => option.props.value !== "old-session-model"),
    "旧会话迟到的目录结果不会进入新界面");
}

if (nFailed > 0) {
  console.error(`\nAI 模型设置契约：${nFailed} 项失败`);
  process.exit(1);
}
console.log("\nAI 模型设置契约全部通过");
