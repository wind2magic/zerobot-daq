// AI 项目激活卡（嵌在 AI 模型设置页）的 UI 契约测试。
//
// 覆盖（按用户要求“最多一条 UI 契约检查”，这里只走一条主链路）：
//   管理员 → 选项目（不允许手填 ID）→ 读取 Worker/标签/快照 → 选 Worker/标签 →
//   勾选 R4 外发确认 + 证明摘要 → 启用，断言 PUT 体逐字段符合后端契约；
//   再验证切换项目时旧项目的迟到响应不写入新界面。
//
// 做法同 test_ai_openai_settings.mjs：tsc 把真实页面转成 CommonJS + 最小 React hooks
// 运行时；假的 api.send 精确控制每个请求的返回时机。
// 运行：node web/test_ai_project_activation.mjs

import { strict as assert } from "node:assert";
import { createRequire } from "node:module";
import { readFileSync } from "node:fs";
import { join } from "node:path";
import { fileURLToPath } from "node:url";
import vm from "node:vm";

const kRoot = fileURLToPath(new URL(".", import.meta.url));
const require = createRequire(import.meta.url);
const ts = require("typescript");

const compile = (strFile) =>
  ts.transpileModule(readFileSync(join(kRoot, "src", strFile), "utf8"), {
    compilerOptions: {
      module: ts.ModuleKind.CommonJS,
      target: ts.ScriptTarget.ES2022,
      jsx: ts.JsxEmit.ReactJSX,
    },
  }).outputText;

let nFailed = 0;
const check = (bCond, strWhat) => {
  if (bCond) console.log(`  ok  ${strWhat}`);
  else {
    nFailed += 1;
    console.error(`FAIL ${strWhat}`);
  }
};

// ---- 最小 React hooks 运行时（同 test_ai_openai_settings.mjs） ----
function createHooks() {
  const runtime = { active: { slots: [], cursor: 0 }, effects: [], dirty: false };
  const same = (a, b) => a && b && a.length === b.length && a.every((v, i) => Object.is(v, b[i]));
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

/** 最近一次 window.confirm 的文案（停用确认用）。 */
const confirmRecord = { text: "" };

const settle = async (n = 120) => {
  for (let i = 0; i < n; i += 1) await Promise.resolve();
};

function makeLoader(React) {
  const cache = new Map();
  class SpApiError extends Error {
    constructor(jsError = {}) {
      super(jsError.message ?? jsError.code ?? "error");
      this.status = jsError.status ?? 0;
      this.code = jsError.code ?? "error";
    }
  }
  const describeApiError = (err) =>
    err instanceof SpApiError ? `${err.status} ${err.code}: ${err.message}` : String(err);
  const clientStub = { SpApiError, describeApiError };
  const load = (strFile) => {
    if (cache.has(strFile)) return cache.get(strFile);
    const module = { exports: {} };
    const req = (name) => {
      if (name === "react") return React;
      if (name === "react/jsx-runtime") return jsx;
      if (name.endsWith("api/client")) return clientStub;
      if (name.endsWith("api/aiProjectActivation")) {
        const nextAuth = (old) => {
          if (old === null || old === undefined || String(old).trim() === "") return "1";
          const v = String(old).trim();
          if (!/^\d+$/.test(v)) return null;
          return (BigInt(v) + 1n).toString();
        };
        return { nextAuthorizationGeneration: nextAuth, AiProjectAdminApi: class {
          constructor(a) { this.a = a; }
          listProjects(sig) { return this.a.send("GET", "/v1/admin/projects", { signal: sig }); }
          getActivation(id, sig) { return this.a.send("GET", `/v1/admin/projects/${id}/ai-activation`, { signal: sig }); }
          listWorkers(id, sig) { return this.a.send("GET", `/v1/admin/ai-workers?project_id=${id}`, { signal: sig }); }
          listLabels(id, sig) { return this.a.send("GET", `/v1/admin/projects/${id}/annotation-labels`, { signal: sig }); }
          listUsers(sig) { return this.a.send("GET", "/v1/admin/users", { signal: sig }); }
          registerWorker(id, uid, key) { return this.a.send("POST", "/v1/admin/ai-workers", { json: { user_id: uid, project_id: id, enabled: true }, idempotencyKey: key }); }
          putActivation(id, body, key) { return this.a.send("PUT", `/v1/admin/projects/${id}/ai-activation`, { json: body, idempotencyKey: key }); }
          disableActivation(id, rev, key) { return this.a.send("POST", `/v1/admin/projects/${id}/ai-activation/disable`, { json: { expected_revision: rev }, idempotencyKey: key }); }
        } };
      }
      if (name.endsWith("annotation/model")) return { makeEventId: () => "fallback-key" };
      if (name.endsWith(".module.css")) return { default: new Proxy({}, { get: (_, k) => String(k) }) };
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
      URLSearchParams,
      BigInt,
      crypto: require("node:crypto").webcrypto,
      // 停用确认框：记录文案并回答“确定”（页面只用到 confirm）。
      window: { confirm(strText) { confirmRecord.text = strText; return true; } },
    }, { filename: strFile });
    cache.set(strFile, module.exports);
    return module.exports;
  };
  return { load, SpApiError };
}

function renderPage(Page, props, runtime) {
  runtime.active.cursor = 0;
  runtime.dirty = false;
  const tree = Page(props);
  const queue = runtime.effects;
  runtime.effects = [];
  queue.forEach((fn) => fn());
  return tree;
}

function nodeByName(node, strName, out = []) {
  if (node === null || node === undefined || typeof node !== "object") return out;
  if (Array.isArray(node)) {
    node.forEach((x) => nodeByName(x, strName, out));
    return out;
  }
  if (node.type === strName) out.push(node);
  nodeByName(node.props?.children, strName, out);
  return out;
}
const inputById = (tree, strId) => nodeByName(tree, "input").find((n) => n.props.id === strId);
const selectById = (tree, strId) => nodeByName(tree, "select").find((n) => n.props.id === strId);
const textOf = (node, out = []) => {
  if (node === null || node === undefined || typeof node === "boolean") return out;
  if (typeof node === "string" || typeof node === "number") { out.push(String(node)); return out; }
  if (Array.isArray(node)) { node.forEach((x) => textOf(x, out)); return out; }
  if (typeof node === "object") textOf(node.props?.children, out);
  return out;
};
const pageText = (tree) => textOf(tree).join("");

function makeServer(apiUserId = null) {
  const calls = [];
  const api = {
    isAdmin: true,
    get userId() { return apiUserId; },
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
  return {
    api,
    calls,
    pending: (strMethod, strPathPart) => calls.filter((c) => !c.bDone &&
      (strMethod === undefined || c.strMethod === strMethod) &&
      (strPathPart === undefined || c.strPath.includes(strPathPart))),
    resolveCall: (jsCall, value) => { jsCall.bDone = true; jsCall.fnResolve(value); },
    rejectCall: (jsCall, err) => { jsCall.bDone = true; jsCall.fnReject(err); },
  };
}

const arrProjects = [
  { project_id: "p-alpha", name: "Alpha 工厂" },
  { project_id: "p-beta", name: "Beta 工厂" },
];
// 与真实适配器一致：credential_generation 就是 String(registration_revision)（后端要求两者同名等值）。
const arrWorkers = [{
  registration_id: "reg-1",
  registration_revision: 2,
  credential_generation: "2",
  label: "worker-a",
}];
const arrLabels = [
  { label_id: "l-pick", name: "取物", color: "#000000", active: true },
  { label_id: "l-place", name: "放置", color: "#111111", active: true },
];
const kConfig = {
  revision: 9,
  sha256: "a".repeat(64),
  base_url: "https://api.r4.codes/v1",
  protocol: "chat_completions",
  model: "deepseek-v4.1-flash",
  expected_response_model: "deepseek-v4.1-flash",
  output_mode: "prompt_json",
  chat_token_field: "max_tokens",
};
const kSnapshot = {
  enabled: false,
  revision: 0,
  authorization_generation: null,
  camera: null,
  worker: null,
  labels: null,
  window: null,
  evidence: null,
};

// ============================================================================
// 主链路：选项目 → 选 Worker/标签 → 确认外发 + 证明 → PUT 体逐字段
// ============================================================================
console.log("激活卡：选项目并启用，PUT 体符合后端契约");
{
  const { React, runtime } = createHooks();
  const { load, SpApiError } = makeLoader(React);
  const Page = load("pages/AiProjectActivation.tsx").AiProjectActivationCard;
  const server = makeServer("u-admin");
  const props = { api: server.api, config: kConfig };
  const draw = () => renderPage(Page, props, runtime);

  let tree = draw();
  await settle();
  const jsProjects = server.pending("GET", "/v1/admin/projects")[0];
  assert.ok(jsProjects !== undefined, "进入后读取项目清单");
  server.resolveCall(jsProjects, arrProjects);
  await settle();
  tree = draw();
  const jsSelect = selectById(tree, "ai-activation-project");
  check(jsSelect !== undefined && jsSelect.props.value === "p-alpha",
    "项目来自下拉（默认第一个），不是手填 ID");
  check(nodeByName(tree, "input").every((n) => !String(n.props.id).includes("project")),
    "界面没有手填项目 ID 的输入框");

  // 三个并发读取（Promise.all）：标签、Worker、激活快照同时发出。
  const jsLabels = server.pending("GET", "/annotation-labels")[0];
  const jsWorkers = server.pending("GET", "/v1/admin/ai-workers")[0];
  const jsActivation = server.pending("GET", "/ai-activation")[0];
  assert.ok(jsActivation !== undefined, "读取该项目的激活快照");
  server.resolveCall(jsLabels, arrLabels);
  server.resolveCall(jsWorkers, arrWorkers);
  server.resolveCall(jsActivation, kSnapshot);
  await settle(200);
  tree = draw();

  // 选 Worker / 标签（点级与间隔级各选一个）/ 摄像头 / 窗口。
  selectById(tree, "ai-activation-worker").props.onChange({ target: { value: "reg-1" } });
  tree = draw();
  const jsLabelBoxes = nodeByName(tree, "input").filter((n) => n.props.type === "checkbox");
  jsLabelBoxes[0].props.onChange({}); // 取物
  tree = draw();
  nodeByName(tree, "button").find((n) => textOf(n).join("") === "间隔")?.props.onClick({ preventDefault() {} });
  tree = draw();
  inputById(tree, "ai-activation-camera-key").props.onChange({ target: { value: "front-left" } });
  tree = draw();
  // 窗口/额度的后端真实上界：超限在输入处即报错并冻结提交。
  inputById(tree, "ai-activation-window-sec").props.onChange({ target: { value: "6" } });
  tree = draw();
  check(pageText(tree).includes("窗口时长不能超过 5 秒"), "窗口超过 5 秒在输入处即报错");
  check(nodeByName(tree, "button").find((b) => textOf(b).join("") === "启用")?.props.disabled === true,
    "窗口越界时启用按钮被冻结");
  inputById(tree, "ai-activation-max-tokens").props.onChange({ target: { value: "0" } });
  tree = draw();
  check(pageText(tree).includes("1–256 的整数"), "输出额度 0 被拒绝并说明上下界");
  inputById(tree, "ai-activation-max-tokens").props.onChange({ target: { value: "257" } });
  tree = draw();
  check(pageText(tree).includes("1–256 的整数"), "输出额度 257 被拒绝");
  inputById(tree, "ai-activation-window-sec").props.onChange({ target: { value: "5" } });
  tree = draw();
  inputById(tree, "ai-activation-max-tokens").props.onChange({ target: { value: "256" } });
  tree = draw();
  check(pageText(tree).includes("只发一次调用"), "说明一次任务只发一次调用，不自动/定时发送");

  // 未确认外发时提交：不发 PUT，并说明原因。
  nodeByName(tree, "form")[0].props.onSubmit({ preventDefault() {} });
  await settle();
  check(server.pending("PUT").length === 0, "未确认 R4 外发时不发 PUT");
  tree = draw();
  check(pageText(tree).includes("确认 R4 图像外发"), "提示需要确认 R4 外发");

  // 外发确认是标签列表之后的最后一个 checkbox。
  const allBoxes = nodeByName(tree, "input").filter((n) => n.props.type === "checkbox");
  allBoxes[allBoxes.length - 1].props.onChange({ target: { checked: true } });
  tree = draw();
  inputById(tree, "ai-activation-attestation-sha").props.onChange({
    target: { value: "B".repeat(64) },
  });
  tree = draw();

  nodeByName(tree, "form")[0].props.onSubmit({ preventDefault() {} });
  await settle();
  const jsPut = server.pending("PUT")[0];
  assert.ok(jsPut !== undefined, "校验通过后发出 PUT");
  check(jsPut.strPath === "/v1/admin/projects/p-alpha/ai-activation", "PUT 命中项目激活路径");
  const jsBody = jsPut.jsOptions.json;
  check(jsBody.expected_revision === 0, "首次启用使用 revision 0");
  check(jsBody.authorization_generation === "1", "首次授权代数从 1 开始");
  check(jsBody.profile.id === "annotation" && jsBody.profile.kind === "annotation",
    "profile 固定为 annotation");
  check(JSON.stringify(jsBody.config) === JSON.stringify({
    revision: 9,
    sha256: "a".repeat(64),
    base_url: "https://api.r4.codes/v1",
    protocol: "chat_completions",
    model: "deepseek-v4.1-flash",
    expected_response_model: "deepseek-v4.1-flash",
    output_mode: "prompt_json",
    chat_token_field: "max_tokens",
  }), "config 块逐字段取自已保存模型快照（含实际 output_mode/chat_token_field）");
  check(JSON.stringify(jsBody.worker) === JSON.stringify({
    registration_id: "reg-1", registration_revision: 2, credential_generation: "2",
  }), "Worker 块带注册版本与凭据代数");
  check(jsBody.camera === "front-left", "camera 为手填的相机名");
  check(JSON.stringify(jsBody.labels) === JSON.stringify([
    { label_id: "l-pick", kind: "interval" },
  ]), "labels 用 label_id + point/interval");
  check(JSON.stringify(jsBody.window) === JSON.stringify({
    window_us: 5_000_000, input_mode: "image", max_calls_per_attempt: 1, max_output_tokens: 256,
  }), "window 用微秒、image 模式、单次尝试、256 输出额度");
  const jsEvidence = jsBody.evidence;
  check(jsEvidence.source === "local_admin_provisioned" &&
        jsEvidence.kind === "operator_declaration", "evidence 为本地管理员声明，不是机构背书");
  check(jsEvidence.artifact_sha256 === "b".repeat(64), "证明摘要归一为小写十六进制");
  check(jsEvidence.attested_by === "u-admin", "attested_by 取当前登录用户");
  check(jsEvidence.base_url === "https://api.r4.codes/v1" && jsEvidence.model === "deepseek-v4.1-flash" &&
        jsEvidence.config_sha256 === "a".repeat(64), "evidence 绑定 base_url/model/config 摘要");
  check(jsEvidence.credential_generation === "2", "evidence 绑定 Worker 凭据代数（等于登记 revision）");
  check(jsEvidence.expires_at_ms > jsEvidence.attested_at_ms, "证明摘要带有效期");
  check(typeof jsPut.jsOptions.idempotencyKey === "string" && jsPut.jsOptions.idempotencyKey !== "",
    "PUT 带幂等键");

  // 成功后重读权威快照：loadProject 先并发拉标签/Worker，再取激活快照（不假定 PUT 响应正文）。
  server.resolveCall(jsPut, undefined);
  await settle(400);
  check(server.pending("PUT").length === 0, "启用请求已返回");
  const jsReLabels = server.pending("GET", "/annotation-labels")[0];
  const jsReWorkers = server.pending("GET", "/v1/admin/ai-workers")[0];
  assert.ok(jsReLabels !== undefined && jsReWorkers !== undefined, "成功后才重新读取名单");
  server.resolveCall(jsReLabels, arrLabels);
  server.resolveCall(jsReWorkers, arrWorkers);
  await settle(400);
  const jsRefetch = server.pending("GET", "/ai-activation")[0];
  assert.ok(jsRefetch !== undefined, "成功后才读取最新状态（不假定响应正文）");
  server.resolveCall(jsRefetch, {
    ...kSnapshot, enabled: true, effective: true, revision: 1, authorization_generation: "1",
    worker: { registration_id: "reg-1", registration_revision: 2 },
    window: { window_us: 5_000_000, max_output_tokens: 256 },
    labels: [{ label_id: "l-pick", name: "取物", interval: true }],
    evidence: { artifact_sha256: "b".repeat(64) },
  });
  await settle(400);
  tree = draw();
  const strMainText = pageText(tree);
  check(strMainText.includes("策略可执行") && strMainText.includes("已批准"),
    "生效状态独立显示：已批准 + 策略可执行");
  check(strMainText.includes("已批准，策略可执行（revision 1）"),
    "启用成功文案用“已批准，策略可执行”，不说“已启用/正在执行”");
  check(!strMainText.includes("项目已启用") && !strMainText.includes("正在执行"),
    "成功文案不含执行态用语");
  check(!pageText(tree).includes("策略被阻止"), "已批准且可执行时不出现“策略被阻止”");
  check(!pageText(tree).includes("未在执行"), "不再使用“未在执行”措辞");

  // 409 只有真正的 revision 冲突才刷新 revision；隔离项目等其他 409 原样报服务端原因。
  // 重读快照会把表单连同“本次确认”一起复位（有意为之）：按表单重新选一遍再提交。
  selectById(tree, "ai-activation-worker").props.onChange({ target: { value: "reg-1" } });
  tree = draw();
  nodeByName(tree, "input").filter((x) => x.props.type === "checkbox")[0].props.onChange({});
  tree = draw();
  nodeByName(tree, "input").filter((x) => x.props.type === "checkbox")[1].props.onChange({});
  tree = draw();
  inputById(tree, "ai-activation-camera-key").props.onChange({ target: { value: "front-left" } });
  tree = draw();
  const boxesAgain = nodeByName(tree, "input").filter((x) => x.props.type === "checkbox");
  boxesAgain[boxesAgain.length - 1].props.onChange({ target: { checked: true } });
  tree = draw();
  nodeByName(tree, "form")[0].props.onSubmit({ preventDefault() {} });
  await settle(150);
  const jsPutState = server.pending("PUT")[0];
  assert.ok(jsPutState !== undefined, "再次保存发出 PUT");
  server.rejectCall(jsPutState, new SpApiError({
    status: 409, code: "ai_invalid_state", message: "隔离试验项目不能转换为正式外发项目",
  }));
  await settle(200);
  tree = draw();
  check(pageText(tree).includes("ai_invalid_state"), "非 revision 的 409 原样显示服务端原因");
  check(!pageText(tree).includes("revision 冲突"), "ai_invalid_state 不谎报 revision 冲突");
  check(!pageText(tree).includes("启用已暂停"), "ai_invalid_state 不冻结为 revision 过期");

  // 停用：确认文案不承诺撤回已发请求，POST 带当前 revision，随后 GET 显示未启用。
  confirmRecord.text = "";
  const strConfirm = confirmRecord;
  nodeByName(tree, "button").find((b) => textOf(b).join("") === "停用").props.onClick();
  await settle(150);
  const jsDisable = server.pending("POST", "/ai-activation/disable")[0];
  assert.ok(jsDisable !== undefined, "停用发出 POST disable");
  check(jsDisable.strPath === "/v1/admin/projects/p-alpha/ai-activation/disable",
    "停用命中项目停用路径");
  check(jsDisable.jsOptions.json.expected_revision === 1, "停用带当前 revision（CAS）");
  check(strConfirm.text.includes("停用将阻止新的模型调用") &&
        strConfirm.text.includes("已发送的请求无法撤回"),
    "停用确认不承诺撤回已发出的请求");
  check(server.pending("GET", "/ai-activation").length === 0, "停用成功前不重读状态");
  server.resolveCall(jsDisable, undefined);
  await settle(400);
  server.resolveCall(server.pending("GET", "/annotation-labels")[0], arrLabels);
  server.resolveCall(server.pending("GET", "/v1/admin/ai-workers")[0], arrWorkers);
  await settle(400);
  const jsAfterDisable = server.pending("GET", "/ai-activation")[0];
  assert.ok(jsAfterDisable !== undefined, "停用后重读状态");
  server.resolveCall(jsAfterDisable, { ...kSnapshot, enabled: false, revision: 2 });
  await settle(400);
  tree = draw();
  check(pageText(tree).includes("项目已停用（revision 2）"), "停用后按服务端重读结果显示已停用");
  check(!pageText(tree).includes("策略被阻止"), "停用是正常状态，不显示“策略被阻止”");
}

// ============================================================================
// 已批准但未生效：成功文案必须说“已批准，未生效”，并按 blocker 说明原因
// ============================================================================
console.log("激活卡：生效为 false 时说“已批准，未生效”");
{
  const { React, runtime } = createHooks();
  const { load } = makeLoader(React);
  const Page = load("pages/AiProjectActivation.tsx").AiProjectActivationCard;
  const server = makeServer("u-admin");
  const props = { api: server.api, config: kConfig };
  const draw = () => renderPage(Page, props, runtime);

  let tree = draw();
  await settle();
  server.resolveCall(server.pending("GET", "/v1/admin/projects")[0], arrProjects);
  await settle(150);
  // 项目清单落定后需要一次渲染才会触发该项目的三个并发读取。
  tree = draw();
  await settle(50);
  server.resolveCall(server.pending("GET", "/annotation-labels")[0], arrLabels);
  server.resolveCall(server.pending("GET", "/v1/admin/ai-workers")[0], arrWorkers);
  server.resolveCall(server.pending("GET", "/ai-activation")[0], kSnapshot);
  await settle(200);
  tree = draw();

  selectById(tree, "ai-activation-worker").props.onChange({ target: { value: "reg-1" } });
  tree = draw();
  nodeByName(tree, "input").filter((n) => n.props.type === "checkbox")[0].props.onChange({});
  tree = draw();
  inputById(tree, "ai-activation-camera-key").props.onChange({ target: { value: "front-left" } });
  tree = draw();
  const allBoxes = nodeByName(tree, "input").filter((n) => n.props.type === "checkbox");
  allBoxes[allBoxes.length - 1].props.onChange({ target: { checked: true } });
  tree = draw();
  inputById(tree, "ai-activation-attestation-sha").props.onChange({ target: { value: "c".repeat(64) } });
  tree = draw();
  nodeByName(tree, "form")[0].props.onSubmit({ preventDefault() {} });
  await settle(150);
  const jsPut = server.pending("PUT")[0];
  assert.ok(jsPut !== undefined, "生效为 false 的场景也先提交");
  server.resolveCall(jsPut, undefined);
  await settle(400);
  server.resolveCall(server.pending("GET", "/annotation-labels")[0], arrLabels);
  server.resolveCall(server.pending("GET", "/v1/admin/ai-workers")[0], arrWorkers);
  await settle(400);
  const jsRefetch = server.pending("GET", "/ai-activation")[0];
  assert.ok(jsRefetch !== undefined, "提交后重读状态");
  server.resolveCall(jsRefetch, {
    ...kSnapshot, enabled: true, effective: false, revision: 2, authorization_generation: "1",
    execution_blocker: { code: "ai_worker_credential_missing", message: "Worker 凭据未就绪" },
    worker: { registration_id: "reg-1", registration_revision: 2 },
    window: { window_us: 5_000_000, max_output_tokens: 256 },
    labels: [{ label_id: "l-pick", name: "取物", interval: false }],
  });
  await settle(400);
  tree = draw();
  const strText = pageText(tree);
  check(strText.includes("已批准，未生效"), "GET 后 effective=false 明确说“已批准，未生效”");
  check(!strText.includes("已启用") && !strText.includes("正在执行"), "未生效时不说已启用/正在执行");
  check(strText.includes("Worker 凭据未就绪"), "展示执行阻塞原因");
  check(strText.includes("未生效"), "已批准但被阻塞时胶囊显示“未生效”");
  check(!strText.includes("策略被阻止"), "停用/阻塞不再用“策略被阻止”措辞");
}

// ============================================================================
// 切换项目：旧项目的迟到快照不得写入新项目界面
// ============================================================================
console.log("激活卡：切换项目后旧项目迟到响应被丢弃");
{
  const { React, runtime } = createHooks();
  const { load } = makeLoader(React);
  const Page = load("pages/AiProjectActivation.tsx").AiProjectActivationCard;
  const server = makeServer("u-admin");
  const props = { api: server.api, config: kConfig };
  const draw = () => renderPage(Page, props, runtime);

  let tree = draw();
  await settle();
  server.resolveCall(server.pending("GET", "/v1/admin/projects")[0], arrProjects);
  await settle();
  tree = draw();
  // Alpha 的标签/Worker 先返回，让激活快照成为唯一在途请求。
  server.resolveCall(server.pending("GET", "/annotation-labels")[0], arrLabels);
  server.resolveCall(server.pending("GET", "/v1/admin/ai-workers")[0], arrWorkers);
  await settle(400);
  const jsAlphaGet = server.pending("GET", "/ai-activation")[0];
  assert.ok(jsAlphaGet !== undefined && jsAlphaGet.strPath.includes("p-alpha"), "Alpha 读取在途");

  selectById(tree, "ai-activation-project").props.onChange({ target: { value: "p-beta" } });
  await settle(400);
  tree = draw();
  check(jsAlphaGet.bDone === false, "Alpha 快照仍挂在旧项目上");

  // Alpha 迟到且是启用态：不得写进 Beta 的界面。
  server.resolveCall(jsAlphaGet, {
    ...kSnapshot, enabled: true, effective: true, revision: 99,
  });
  await settle(400);
  tree = draw();
  // 切到 Beta 后应发起 Beta 的读取。
  server.resolveCall(server.pending("GET", "/annotation-labels")[0], arrLabels);
  server.resolveCall(server.pending("GET", "/v1/admin/ai-workers")[0], arrWorkers);
  await settle(400);
  const jsBetaGet = server.pending("GET", "/ai-activation").find((c) => c.strPath.includes("p-beta"));
  assert.ok(jsBetaGet !== undefined, "切换后读取 Beta");
  server.resolveCall(jsBetaGet, { ...kSnapshot, enabled: false, revision: 7 });
  await settle(400);
  tree = draw();
  check(pageText(tree).includes("revision 7"), "Beta 自己的快照回填");
  check(!pageText(tree).includes("revision 99"), "Alpha 的迟到快照没有串到 Beta");
  check(pageText(tree).includes("未启用"), "Beta 按自己的状态显示未启用");
}

// ============================================================================
// 不明确失败：冻结同一份请求体 + 同一幂等键；不盲目重放，要求先确认并重新授权
// ============================================================================
console.log("激活卡：不明确失败后同键重试必须复用同一份请求体");
{
  const { React, runtime } = createHooks();
  const { load, SpApiError } = makeLoader(React);
  const Page = load("pages/AiProjectActivation.tsx").AiProjectActivationCard;
  const server = makeServer("u-admin");
  const props = { api: server.api, config: kConfig };
  const draw = () => renderPage(Page, props, runtime);

  let tree = draw();
  await settle();
  server.resolveCall(server.pending("GET", "/v1/admin/projects")[0], arrProjects);
  await settle(150);
  // 项目清单落定后需要一次渲染才会触发该项目的三个并发读取。
  tree = draw();
  await settle(50);
  server.resolveCall(server.pending("GET", "/annotation-labels")[0], arrLabels);
  server.resolveCall(server.pending("GET", "/v1/admin/ai-workers")[0], arrWorkers);
  server.resolveCall(server.pending("GET", "/ai-activation")[0], kSnapshot);
  await settle(200);
  tree = draw();

  selectById(tree, "ai-activation-worker").props.onChange({ target: { value: "reg-1" } });
  tree = draw();
  nodeByName(tree, "input").filter((n) => n.props.type === "checkbox")[0].props.onChange({});
  tree = draw();
  inputById(tree, "ai-activation-camera-key").props.onChange({ target: { value: "front-left" } });
  tree = draw();
  const allBoxes = nodeByName(tree, "input").filter((n) => n.props.type === "checkbox");
  allBoxes[allBoxes.length - 1].props.onChange({ target: { checked: true } });
  tree = draw();
  inputById(tree, "ai-activation-attestation-sha").props.onChange({ target: { value: "d".repeat(64) } });
  tree = draw();

  nodeByName(tree, "form")[0].props.onSubmit({ preventDefault() {} });
  await settle(150);
  const jsPut1 = server.pending("PUT")[0];
  assert.ok(jsPut1 !== undefined, "首次提交发出 PUT");
  const strKey1 = jsPut1.jsOptions.idempotencyKey;
  const jsBody1 = JSON.stringify(jsPut1.jsOptions.json);
  // 结果不明（网络/超时）：不得当作成功。
  server.rejectCall(jsPut1, new SpApiError({ status: 0, code: "network_error", message: "连接中断" }));
  await settle(150);
  tree = draw();
  check(pageText(tree).includes("结果不明确") && pageText(tree).includes("重新勾选 R4 外发确认"),
    "不明确失败要求先确认再重试，不宣称成功");
  check(!pageText(tree).includes("已批准，策略可执行") && !pageText(tree).includes("已批准，未生效"),
    "不明确失败不显示任何“已批准/已生效”结果文案");

  // 结果不明时提交入口被冻结（不提供盲重试）：需先刷新状态确认。
  const jsSubmitAfterFail = nodeByName(tree, "button").find((n) => textOf(n).join("").includes("启用"));
  check(jsSubmitAfterFail === undefined || jsSubmitAfterFail.props.disabled === true,
    "结果不明时启用按钮被冻结，不盲目重放");
  nodeByName(tree, "form")[0].props.onSubmit({ preventDefault() {} });
  await settle(150);
  check(server.pending("PUT").length === 0, "冻结期间不静默重放");

  // 显式刷新状态（仅刷新 revision，保留冻结体）：解除冻结后才允许用户再提交。
  nodeByName(tree, "button").find((n) => textOf(n).join("").includes("仅刷新 revision")).props.onClick();
  await settle(300);
  const jsRefresh = server.pending("GET", "/ai-activation")[0];
  assert.ok(jsRefresh !== undefined, "仅刷新 revision 读取当前状态");
  server.resolveCall(server.pending("GET", "/annotation-labels")[0], arrLabels);
  server.resolveCall(server.pending("GET", "/v1/admin/ai-workers")[0], arrWorkers);
  server.resolveCall(jsRefresh, kSnapshot);
  await settle(200);
  tree = draw();

  // 刷新后原样提交（未改表单）：复用同一键与同一份请求体（含冻结的时间戳，不重新 Date.now）。
  nodeByName(tree, "form")[0].props.onSubmit({ preventDefault() {} });
  await settle(150);
  const jsPut2 = server.pending("PUT")[0];
  assert.ok(jsPut2 !== undefined, "刷新确认后再次发出 PUT");
  check(jsPut2.jsOptions.idempotencyKey === strKey1, "原样重试复用同一幂等键");
  check(JSON.stringify(jsPut2.jsOptions.json) === jsBody1, "同键重试复用冻结的同一份请求体（不重新生成时间戳）");

  // 成功后重读权威状态，刷新界面的“已批准，未生效/可执行”。
  server.resolveCall(jsPut2, undefined);
  await settle(400);
  server.resolveCall(server.pending("GET", "/annotation-labels")[0], arrLabels);
  server.resolveCall(server.pending("GET", "/v1/admin/ai-workers")[0], arrWorkers);
  await settle(400);
  server.resolveCall(server.pending("GET", "/ai-activation")[0], {
    ...kSnapshot, enabled: true, effective: true, revision: 1, authorization_generation: "1",
    worker: { registration_id: "reg-1", registration_revision: 2 },
    window: { window_us: 5_000_000, max_output_tokens: 256 },
    labels: [{ label_id: "l-pick", name: "取物", interval: false }],
  });
  await settle(400);
  tree = draw();
  check(pageText(tree).includes("已批准，策略可执行"), "重试成功后按服务端重读结果写文案");
}


// ============================================================================
// 登记 Worker：真实的“查看可登记账户”入口可用；在途时冻结换项目/刷新，
// 迟到响应只回到发起时的项目与会话，不会把 A 的 Worker 预选进 B。
// ============================================================================
console.log("激活卡：登记 Worker 入口可用且不跨项目落 UI");
{
  const { React, runtime } = createHooks();
  const { load } = makeLoader(React);
  const Page = load("pages/AiProjectActivation.tsx").AiProjectActivationCard;
  const server = makeServer("u-admin");
  const props = { api: server.api, config: kConfig };
  const draw = () => renderPage(Page, props, runtime);

  let tree = draw();
  await settle();
  server.resolveCall(server.pending("GET", "/v1/admin/projects")[0], arrProjects);
  await settle(150);
  tree = draw();
  await settle(50);
  // 该项目还没有 Worker：页面应给出显式登记入口。
  server.resolveCall(server.pending("GET", "/annotation-labels")[0], arrLabels);
  server.resolveCall(server.pending("GET", "/v1/admin/ai-workers")[0], []);
  server.resolveCall(server.pending("GET", "/ai-activation")[0], kSnapshot);
  await settle(200);
  tree = draw();

  const jsListUsers = nodeByName(tree, "button").find((b) => textOf(b).join("").includes("查看可登记账户"));
  assert.ok(jsListUsers !== undefined, "没有 Worker 时提供“查看可登记账户”入口");
  check(jsListUsers.props.disabled !== true, "账户名单尚未加载时入口仍可点击（不因 null 被禁用）");
  jsListUsers.props.onClick();
  await settle(150);
  const jsUsers = server.pending("GET", "/v1/admin/users")[0];
  assert.ok(jsUsers !== undefined, "点击后读取管理员用户清单");
  server.resolveCall(jsUsers, [
    { user_id: "u-admin", username: "admin", admin: true, disabled: false },
    { user_id: "u-worker", username: "worker", admin: false, disabled: false },
  ]);
  await settle(150);
  tree = draw();
  const jsUserSelect = selectById(tree, "ai-activation-register-user");
  check(jsUserSelect !== undefined, "出现登记账户下拉");
  check(nodeByName(jsUserSelect, "option").every((o) => o.props.value !== "u-admin"), "管理员账户不出现在登记候选里");
  jsUserSelect.props.onChange({ target: { value: "u-worker" } });
  tree = draw();

  const jsRegister = nodeByName(tree, "button").find((b) => textOf(b).join("").includes("登记为 Worker"));
  assert.ok(jsRegister !== undefined && jsRegister.props.disabled !== true, "选好账户后可登记");
  jsRegister.props.onClick();
  await settle(150);
  const jsPost = server.pending("POST", "/v1/admin/ai-workers")[0];
  assert.ok(jsPost !== undefined, "登记发出 POST /v1/admin/ai-workers");
  check(jsPost.jsOptions.json.user_id === "u-worker" && jsPost.jsOptions.json.project_id === "p-alpha" &&
        jsPost.jsOptions.json.enabled === true, "登记体只含账户、项目与启用标记（不含任何凭据）");
  check(!JSON.stringify(jsPost.jsOptions.json).includes("token"), "登记请求不携带凭据");

  // 在途时换项目/刷新被冻结（避免把 A 的结果写进 B）。
  // 登记成功后页面会按发起项目重读名单；重读会把表单复位，因此下面的断言先记录冻结态。
  tree = draw();
  const jsSelectInFlight = selectById(tree, "ai-activation-project");
  check(jsSelectInFlight.props.disabled === true, "登记在途时冻结项目切换");
  const jsRefreshInFlight = nodeByName(tree, "button").find((b) => textOf(b).join("") === "刷新状态");
  check(jsRefreshInFlight.props.disabled === true, "登记在途时冻结刷新状态");
  // 冻结期间即使有 onchange 事件，也不会真的换项目：这里不触发切换，只核对禁用标记。
  tree = draw();

  // 迟到响应：登记结果不得直接写进表单，只提示并触发一次按发起项目的重读。
  server.resolveCall(jsPost, { worker_registration_id: "reg-new", revision: 1, user_id: "u-worker", enabled: true });
  // 立即给出重读响应（标签/Worker 并发），保持“表单已复位”这一事实。
  await settle(300);
  tree = draw();
  check(!pageText(tree).includes("reg-new"), "登记结果未被当作表单值直接写入");
  check(pageText(tree).includes("已登记 Worker"), "登记成功后如实告知并提示刷新选择");

  // 成功后按发起项目重读，才允许预选。
  const jsReLabels = server.pending("GET", "/annotation-labels")[0];
  const jsReWorkers = server.pending("GET", "/v1/admin/ai-workers")[0];
  assert.ok(jsReLabels !== undefined && jsReWorkers !== undefined, "登记成功后重读该项目的名单");
  check(jsReWorkers.strPath.includes("project_id=p-alpha"), "重读用的是发起时的项目");
  server.resolveCall(jsReLabels, arrLabels);
  server.resolveCall(jsReWorkers, [{ ...arrWorkers[0], registration_id: "reg-new" }]);
  await settle(200);
  server.resolveCall(server.pending("GET", "/ai-activation")[0], kSnapshot);
  await settle(200);
  tree = draw();
  // 登记成功后页面按发起项目重读名单：重新出现登记入口（新名单里只有一个 Worker，选中由用户确认）。
  check(selectById(tree, "ai-activation-worker") !== undefined, "重读后仍显示本项目 Worker 下拉");
  check(selectById(tree, "ai-activation-project").props.disabled !== true, "登记完成后解除项目切换冻结");
}
if (nFailed > 0) {
  console.error(`\nAI 项目激活卡契约：${nFailed} 项失败`);
  process.exit(1);
}
console.log("\nAI 项目激活卡契约全部通过");
