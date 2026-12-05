// 真实无头 Chromium 冒烟：AI 标注工作台与 AI 分段 QC 工作台。
//
// 做法与 smoke_annotation_guard.mjs 同源：vite dev server（127.0.0.1:0）→
// chromium-headless-shell → page.route('**/v1/**') 返回合成 HTTP → 断言 → 退出码。
//
// 夹具 test_fixtures/ai_workbench_harness.tsx 只挂生产组件与生产 hook：
//   AiAnnotationPanel + useAiAnnotationRun + PlaybackTimeline
//   AiSegmentQcPanel + useAiQcRun + PlaybackTimeline
// HTTP 全部在浏览器侧打桩，只走回环地址；不启动后端、不调用真实模型、不需要密钥。
//
// 自动验收：cd web && node smoke_ai_workbenches.mjs
// 正式 QC wire 的合成验收：cd web && node smoke_ai_workbenches.mjs --production-qc
// 三路同步整集 QC：cd web && node smoke_ai_workbenches.mjs --sync-qc
// 手动试用：cd web && node smoke_ai_workbenches.mjs --interactive
import { strict as assert } from "node:assert";
import { mkdir } from "node:fs/promises";
import { createServer as createNetServer } from "node:net";
import path from "node:path";
import { fileURLToPath } from "node:url";
import { chromium } from "playwright-core";
import { createServer } from "vite";
import react from "@vitejs/plugin-react";

const root = path.dirname(fileURLToPath(import.meta.url));
const kProject = "1".repeat(32);
const kPackage = "3".repeat(32);
const kManifestDigest = "9".repeat(64);
const kAnnotationSuggestion = "c".repeat(32);
const kQcEventA = "a".repeat(32);
const kQcEventB = "b".repeat(32);
const bSyncQc = process.argv.includes("--sync-qc");
const bProductionQc = bSyncQc || process.argv.includes("--production-qc");
const kQcPolicyDigest = "7".repeat(64);
const kSyncCameras = ["base_0_rgb", "left_wrist_0_rgb", "right_wrist_0_rgb"];
const kExtraSegments = bSyncQc ? Array.from({ length: 11 }, (_, idx) => ({
  event_id: (idx + 1).toString(16).padStart(32, "0"),
  label_name: `动作 ${idx + 3}`,
  start_us: 3_000_000 + idx * 180_000,
  end_us: 3_000_000 + (idx + 1) * 180_000,
  kind: "interval",
  label_id: "2".repeat(32),
})) : [];

const cap = {
  enabled: true,
  profile_enabled: true,
  annotation_enabled: true,
  qc_enabled: true,
  command_version: bSyncQc ? 37 : bProductionQc ? 35 : 27,
  protocols: ["openai_response"],
  output_modes: ["json_schema"],
  limits: {},
  config_revision: 7,
  base_url: "https://ai.mock.invalid/v1",
  model: "fake-vl-1",
  modalities: bProductionQc ? ["image"] : ["action", "image"],
  max_window_us: 5_000_000,
  max_items: 10,
  ...(bProductionQc ? {
    qc_activation_policy_digest: kQcPolicyDigest,
    qc_activation_generation: "1",
    qc_max_window_us: 5_000_000,
    ...(bSyncQc ? { qc_scope: "episode_sync", qc_camera_keys: kSyncCameras, qc_max_items: 200 }
      : { qc_camera_key: "cam0", qc_max_items: 3 }),
  } : {}),
};

const tasks = []; // { id, windowId, kind, body }
const requests = []; // { method, path, status }
const pageErrors = [];
let nSeq = 0;
let vite;
let browser;
let page;

function resultFor(jsTask) {
  if (jsTask.kind === "ANNOTATION_CANDIDATE") {
    return {
      task_id: jsTask.id,
      project_id: kProject,
      window_id: jsTask.windowId,
      kind: "ANNOTATION_CANDIDATE",
      task_state: "SUCCEEDED",
      result_ref: { task_id: jsTask.id, window_id: jsTask.windowId, result_key: "ann-result-1" },
      result_digest: "d".repeat(64),
      result: { task_kind: "ANNOTATION_CANDIDATE", episode_id: "0" },
      items: [{
        ordinal: 0,
        suggestion_id: kAnnotationSuggestion,
        status: "ACCEPT",
        kind: "interval",
        label_id: "1".repeat(32),
        label_name: "抓取",
        start_us: 500_000,
        end_us: 1_200_000,
        source: { suggestion_id: kAnnotationSuggestion },
      }],
      applicable: true,
      stale: false,
    };
  }
  return {
    task_id: jsTask.id,
    project_id: kProject,
    window_id: jsTask.windowId,
    kind: "QC_SEGMENT_REVIEW",
    task_state: "SUCCEEDED",
    result_ref: { task_id: jsTask.id, window_id: jsTask.windowId, result_key: "qc-result-1" },
    result_digest: "e".repeat(64),
    result: { task_kind: "QC_SEGMENT_REVIEW", episode_id: "0" },
    items: [
      {
        ordinal: 0,
        event_id: kQcEventA,
        status: "PROBLEM",
        conclusion: "抓取结束时间与松手帧相差 420ms。",
        recommendation: "把区间终点对齐到松手帧。",
        evidence_refs: [{
          evidence_id: "ev-1",
          sha256: "1".repeat(64),
          time_us: 700_000,
          locator: { camera_key: "cam0", frame_index: 14 },
        }],
      },
      {
        ordinal: 1,
        event_id: kQcEventB,
        status: "SUPPORTED",
        conclusion: "放置区间与该段动作一致。",
        evidence_refs: [{
          evidence_id: "ev-2",
          sha256: "2".repeat(64),
          time_us: 2_500_000,
          locator: { camera_key: "cam1", frame_index: 50 },
        }],
      },
      ...kExtraSegments.map((segment, idx) => ({
        ordinal: idx + 2,
        event_id: segment.event_id,
        status: "SUPPORTED",
        conclusion: `${segment.label_name}时间与画面一致。`,
        evidence_refs: [{
          evidence_id: `sync-ev-${idx}`,
          sha256: "3".repeat(64),
          time_us: segment.start_us,
          locator: { camera_key: kSyncCameras[idx % kSyncCameras.length], frame_index: idx + 60 },
        }],
      })),
    ],
    applicable: true,
    stale: false,
  };
}

function handleFixtureRequest(method, strPath, body, respond) {
    const record = { method, path: strPath, status: null };
    requests.push(record);
    if (requests.length > 1000) requests.shift();
    const json = (body, status = 200) => {
      record.status = status;
      return respond(body, status);
    };

    if (method === "GET" && strPath === "/v1/ai/capability") return json(cap);
    if (method === "GET" && strPath === `/v1/packages/${kPackage}/versions/1`) {
      return json({
        package_id: kPackage,
        version: 1,
        state: "PUBLISHED",
        expected_parent_version: 0,
        latest_version: 1,
        manifest_digest: kManifestDigest,
        manifest: null,
      });
    }
    if (bProductionQc && method === "GET" &&
        strPath === `/v1/packages/${kPackage}/versions/1/annotation/episodes/0`) {
      return json({
        events: [
          {event_id: kQcEventA, kind: "interval", label_id: "1".repeat(32), label_name: "抓取",
           start_us: 500_000, end_us: 1_500_000},
          {event_id: kQcEventB, kind: "interval", label_id: "2".repeat(32), label_name: "放置",
           start_us: 2_000_000, end_us: 3_000_000},
          ...kExtraSegments,
        ],
      });
    }
    if (method === "POST" && strPath === "/v1/ai-tasks") {
      if (!body || !["ANNOTATION_CANDIDATE", "QC_ADVISORY"].includes(body.task_kind) ||
          body.package_id !== kPackage || body.outbound_consent !== true) {
        return json({ error: { code: "invalid_fixture_request", message: "仅支持已确认的合成夹具任务" } }, 400);
      }
      nSeq += 1;
      const jsTask = {
        id: nSeq.toString(16).padStart(32, "0"),
        windowId: nSeq.toString(16).padStart(32, "f"),
        kind: body.task_kind,
        body,
      };
      tasks.push(jsTask);
      if (tasks.length > 100) tasks.shift();
      return json({
        task_id: jsTask.id,
        window_id: jsTask.windowId,
        revision: 1,
        state: "QUEUED",
        replayed: false,
        execution_supported: true,
      });
    }
    const mResult = /^\/v1\/ai-tasks\/([^/]+)\/result$/.exec(strPath);
    if (method === "GET" && mResult !== null) {
      const jsTask = tasks.find((item) => item.id === mResult[1]);
      if (jsTask === undefined) return json({ error: { code: "not_found", message: "task" } }, 404);
      return json(resultFor(jsTask));
    }
    record.status = 404;
    return json({ error: { code: "unexpected_route", message: strPath } }, 404);
}

async function attachStub(pPage) {
  await pPage.route("**/v1/**", (route) => {
    const request = route.request();
    return handleFixtureRequest(
      request.method(), new URL(request.url()).pathname, request.postDataJSON(),
      (body, status) => route.fulfill({ status, contentType: "application/json", body: JSON.stringify(body) }),
    );
  });
}

async function startInteractive() {
  const host = "127.0.0.1";
  const port = 15173;
  const origin = `http://${host}:${port}`;
  const fixture = "/test_fixtures/ai_workbench_harness.html";
  const mockApi = {
    name: "ai-synthetic-fixture-api",
    configureServer(server) {
      server.middlewares.use((req, res, next) => {
        const pathname = new URL(req.url ?? "/", origin).pathname;
        if (pathname === "/") {
          res.writeHead(302, { Location: fixture });
          res.end();
          return;
        }
        if (!pathname.startsWith("/v1/")) return next();
        const reply = (body, status) => {
          res.writeHead(status, { "Content-Type": "application/json", "Cache-Control": "no-store" });
          res.end(JSON.stringify(body));
        };
        if (req.method !== "POST") {
          return handleFixtureRequest(req.method, pathname, null, reply);
        }
        if (req.headers.origin !== origin) {
          return reply({ error: { code: "invalid_origin", message: "仅接受同源模拟任务" } }, 403);
        }
        let size = 0;
        const chunks = [];
        req.on("data", (chunk) => {
          size += chunk.length;
          if (size <= 16 * 1024) chunks.push(chunk);
        });
        req.on("end", () => {
          if (size > 16 * 1024) return reply({ error: { code: "fixture_input_limit" } }, 413);
          let body;
          try { body = JSON.parse(Buffer.concat(chunks).toString("utf8")); }
          catch { return reply({ error: { code: "invalid_fixture_request" } }, 400); }
          handleFixtureRequest(req.method, pathname, body, reply);
        });
      });
    },
  };
  // 不加载仓库的 Vite 代理：此端口的 /v1 永不转发到真实后端。
  vite = await createServer({
    root, configFile: false, plugins: [react(), mockApi], logLevel: "error",
    server: { host, port, strictPort: true, fs: { allow: [root] } },
  });
  try {
    await vite.listen();
    console.log(`AI 合成试用（不接后端或模型）：${origin}${fixture}`);
    await new Promise((resolve) => {
      process.once("SIGINT", resolve);
      process.once("SIGTERM", resolve);
    });
  } finally {
    await vite.close();
  }
}

async function shot(name) {
  const dir = "/tmp/opencode";
  await mkdir(dir, { recursive: true });
  const target = path.join(dir, name);
  await page.screenshot({ path: target, fullPage: true });
  console.log(`screenshot ${target}`);
}

async function freePort() {
  for (;;) {
    const nPort = await new Promise((resolve, reject) => {
      const srv = createNetServer();
      srv.once("error", reject);
      srv.listen(0, "127.0.0.1", () => {
        const nFound = srv.address().port;
        srv.close(() => resolve(nFound));
      });
    });
    if (nPort !== 5173 && nPort !== 18080) return nPort;
  }
}

async function runSmoke() {
try {
  const nPort = await freePort();
  vite = await createServer({
    root,
    configFile: path.join(root, "vite.config.ts"),
    logLevel: "error",
    server: { host: "127.0.0.1", port: nPort, strictPort: true },
  });
  await vite.listen();
  const base = `http://127.0.0.1:${nPort}`;

  browser = await chromium.launch({
    channel: "chromium-headless-shell",
    args: ["--no-sandbox", "--disable-dev-shm-usage"],
  });
  page = await browser.newPage({ viewport: { width: 1440, height: 1400 } });
  page.setDefaultTimeout(20_000);
  page.on("pageerror", (error) => pageErrors.push(String(error?.stack ?? error)));
  await attachStub(page);

  await page.goto(`${base}/test_fixtures/ai_workbench_harness.html`, {
    waitUntil: "domcontentloaded",
  });

  const annotation = page.locator('[data-testid="ai-annotation-harness"]');
  const qc = page.locator('[data-testid="ai-qc-harness"]');
  await annotation.locator("h1").waitFor();

  // ---- AI 标注：显式确认 → 合成 HTTP 结果 → 原生时间轴可编辑盒子 → 删除 ----
  const startAnnotation = annotation.getByRole("button", { name: /开始 AI 标注/ });
  await startAnnotation.waitFor({ state: "visible" });
  assert.equal(tasks.length, 0, "确认前不得创建任何 AI 任务");
  await startAnnotation.click();

  const dialog = page.getByRole("alertdialog");
  await dialog.waitFor({ state: "visible" });
  const dialogText = await dialog.innerText();
  assert.match(dialogText, /向模型发送授权输入并开始 AI 标注/);
  assert.match(dialogText, /ai\.mock\.invalid/);
  assert.match(dialogText, /fake-vl-1/);
  assert.match(dialogText, /0\.000 s.*5\.000 s/);
  assert.equal(tasks.length, 0, "打开确认框不得提前发送外发请求");
  console.log("ok 标注：显式外发确认展示 host/model/range，确认前 0 次 POST");
  await dialog.getByRole("button", { name: "确认并开始", exact: true }).click();

  await annotation.getByText(/已加入草稿 1 条/).waitFor({ state: "visible" });
  assert.equal(tasks.length, 1, "确认后应恰好创建 1 个标注任务");
  const jsAnnoTask = tasks[0];
  assert.equal(jsAnnoTask.kind, "ANNOTATION_CANDIDATE");
  assert.equal(jsAnnoTask.body.outbound_consent, true);
  assert.equal(jsAnnoTask.body.start_us, 0);
  assert.equal(jsAnnoTask.body.end_us, 5_000_000);
  assert.equal(jsAnnoTask.body.source_manifest_digest, kManifestDigest);

  const option = annotation.locator('[data-testid="ai-timeline"] [role="option"]');
  await option.first().waitFor({ state: "attached" });
  assert.equal(await option.count(), 1, "AI 结果应恰好合入 1 个可编辑盒子");
  const aria = await option.first().getAttribute("aria-label");
  assert.match(aria, /抓取/);
  assert.match(aria, /00:00\.500.*00:01\.200/);
  const trackClass = await annotation.locator('[data-testid="ai-timeline"] .timeline-track')
    .getAttribute("class");
  assert.match(trackClass, /editable/, "时间轴必须处于可编辑态");
  assert.equal(await annotation.locator("button").filter({ hasText: /正式提交|提交审核/ }).count(), 0,
    "AI 结果不得出现正式提交按钮");
  await shot("ai_workbench_annotation.png");
  console.log("ok 标注：1 次 POST → 合成结果 → 时间轴可编辑盒子（抓取 0.500–1.200 s），无正式提交");

  await option.first().focus();
  await option.first().press("Enter");
  assert.equal(await option.first().getAttribute("aria-selected"), "true", "Enter 应选中盒子");
  await option.first().press("Delete");
  await page.waitForFunction(() => document.querySelectorAll(
    '[data-testid="ai-timeline"] [role="option"]').length === 0);
  assert.equal(await annotation.locator('[data-testid="ai-event-count"]').innerText(), "0");
  console.log("ok 标注：事件列表焦点下 Delete 删除选中盒子，时间轴回到 0 条");

  // ---- AI 分段 QC：显式确认 → 每段精确结果 → 证据定位 → 无 APPROVED ----
  const startQc = qc.getByRole("button", { name: /启动 AI 分段检查/ });
  await startQc.waitFor({ state: "visible" });
  assert.equal(tasks.filter((item) => item.kind === "QC_ADVISORY").length, 0,
    "QC 确认前不得创建任务");
  await startQc.click();

  const qcDialog = page.getByRole("alertdialog");
  await qcDialog.waitFor({ state: "visible" });
  const qcDialogText = await qcDialog.innerText();
  assert.match(qcDialogText, /向模型发送授权输入并启动 AI 分段检查/);
  assert.match(qcDialogText, new RegExp("e".repeat(32)));
  if (bSyncQc) {
    for (const key of kSyncCameras) assert.ok(qcDialogText.includes(key), `确认框应显示相机 ${key}`);
    assert.match(qcDialogText, /共 13 段/);
    assert.match(qcDialogText, /0\.000 s–5\.000 s/);
    assert.match(qcDialogText, /同步采样帧/);
    assert.doesNotMatch(qcDialogText, /lease-smoke/);
  } else if (bProductionQc) {
    assert.match(qcDialogText, /cam0/);
    assert.doesNotMatch(qcDialogText, /lease-smoke/);
  }
  assert.equal(tasks.filter((item) => item.kind === "QC_ADVISORY").length, 0,
    "QC 确认框打开时不得提前发送请求");
  await qcDialog.getByRole("button", { name: "确认并启动", exact: true }).click();

  const rows = qc.locator("table.list tbody tr");
  await rows.first().waitFor({ state: "visible" });
  await page.waitForFunction((count) => document.querySelectorAll(
    '[data-testid="ai-qc-harness"] table.list tbody tr').length === count, 2 + kExtraSegments.length);
  const vQcTasks = tasks.filter((item) => item.kind === "QC_ADVISORY");
  assert.equal(vQcTasks.length, 1, "确认后应恰好创建 1 个 QC 任务");
  assert.equal(vQcTasks[0].body.outbound_consent, true);
  assert.equal(vQcTasks[0].body.task_kind, "QC_ADVISORY");
  assert.equal(vQcTasks[0].body.qc_scope, bSyncQc ? "episode_sync" : undefined);
  assert.equal(vQcTasks[0].body.start_us, bProductionQc && !bSyncQc ? 500_000 : 0);
  assert.equal(vQcTasks[0].body.end_us, bProductionQc && !bSyncQc ? 3_000_000 : 5_000_000);
  assert.deepEqual(vQcTasks[0].body.modalities, bProductionQc ? ["image"] : ["action", "image"]);
  if (bProductionQc) {
    assert.equal(vQcTasks[0].body.lease_token, "lease-smoke");
    assert.equal(vQcTasks[0].body.activation_policy_digest, kQcPolicyDigest);
    assert.equal(vQcTasks[0].body.activation_generation, "1");
    assert.deepEqual(vQcTasks[0].body.qc_target, {
      submission_id: "e".repeat(32), round: 1, annotation_digest: "d".repeat(64),
      qc_ref_sha256: "f".repeat(64),
    });
  }

  const rowA = await rows.nth(0).innerText();
  const rowB = await rows.nth(1).innerText();
  assert.match(rowA, /aaaaaaaaaaaa/, "第 1 行应是精确的 event A");
  assert.match(rowA, /发现问题/);
  assert.match(rowB, /bbbbbbbbbbbb/, "第 2 行应是精确的 event B");
  assert.match(rowB, /支持/);
  assert.doesNotMatch(rowA + rowB, /APPROVED|审核通过|已批准/,
    "逐段结果不得出现 APPROVED/审核通过");
  const qcText = await qc.innerText();
  assert.doesNotMatch(qcText, /APPROVED|已批准|质检合格/,
    "AI QC 面板不得出现 APPROVED/已批准/质检合格");
  assert.match(qcText, /支持不等于审核通过/, "面板应明确支持不等于审核通过");
  assert.equal(await qc.locator("button").filter({ hasText: /批准|APPROVED|质检合格/ }).count(), 0,
    "AI QC 面板不得出现审批动作");
  await shot("ai_workbench_qc.png");
  console.log(`ok QC：${2 + kExtraSegments.length} 个精确 event_id 各自的结论，且无审批按钮`);

  const evidence = qc.getByRole("button", { name: /定位证据/ }).first();
  await evidence.click();
  await page.waitForFunction(() => document.querySelector(
    '[data-testid="qc-seek-us"]').textContent === "700000");
  assert.equal(await qc.locator('[data-testid="qc-seek-us"]').innerText(), "700000");
  console.log("ok QC：证据定位按钮把播放头/读数跳到精确 time_us=700000");

  assert.deepEqual(pageErrors, [], `页面未捕获异常：\n${pageErrors.join("\n")}`);
  const unexpected = requests.filter((item) => item.status === 404);
  assert.deepEqual(unexpected, [], `出现未打桩的 /v1 路由：${JSON.stringify(unexpected)}`);
  if (bProductionQc) {
    assert.ok(requests.some(({ method, path, status }) => method === "GET" && status === 200 &&
      path === `/v1/packages/${kPackage}/versions/1/annotation/episodes/0`), "正式 QC 必须读取固定的已发布标注");
  }
  console.log(`请求总数 ${requests.length}；任务 ${tasks.length}（标注 1 / QC 1）`);
  console.log("PASS ai_workbenches");
} catch (error) {
  console.error("FAIL ai_workbenches");
  console.error(error?.stack ?? String(error));
  if (page !== undefined) {
    try {
      console.error(`URL ${page.url()}`);
      console.error(`页面文本 ${(await page.locator("body").innerText()).slice(0, 1500)}`);
      console.error(`请求 ${JSON.stringify(requests)}`);
    } catch (_) {}
  }
  process.exitCode = 1;
} finally {
  await browser?.close();
  await vite?.close();
}
}

if (process.argv[2] === "--interactive") await startInteractive();
else await runSmoke();
