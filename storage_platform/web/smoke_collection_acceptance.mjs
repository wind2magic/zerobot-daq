#!/usr/bin/env node
/**
 * P1 collection acceptance smoke — stubbed backend, real browser.
 *
 * Mock scope (documented, no real storage-server required):
 *   Every `/v1/**` HTTP call is fulfilled by Playwright route interception in this
 *   process. The mock keeps one in-memory task, advances `state_version` on the
 *   three lifecycle writes, and returns a fixed-schema observation document.
 *   It does NOT prove engine transaction, auth, persistence or Raft behavior.
 *   The final tester must separately verify actual HTTP/engine semantics.
 *
 * Browser assertions:
 *   - in_progress -> pending-acceptance -> resume -> cancel, each with the real
 *     confirmation dialog and explicit confirm;
 *   - each write carries expected_state_version and a distinct Idempotency-Key;
 *   - task ref / counts / orders / episodes are preserved across status changes;
 *   - observation export downloads server JSON unchanged (schema 1, kind
 *     observation, counts/episodes/digest), and a stale state version shows the
 *     stale hint without downloading anything;
 *   - cancelled state keeps history and never says collection stopped.
 *
 * Run: node web/smoke_collection_acceptance.mjs
 * Exit codes: 0 pass, 1 assertion/flow failure, 2 environment failure.
 */
import { spawn } from "node:child_process";
import { mkdir, readFile, rm, stat, writeFile } from "node:fs/promises";
import net from "node:net";
import os from "node:os";
import path from "node:path";
import { fileURLToPath } from "node:url";

const kRepoRoot = path.resolve(path.dirname(fileURLToPath(import.meta.url)), "..");
const kWebDir = path.join(kRepoRoot, "web");
const kKeep = (process.env.SP_E2E_KEEP_WORK || "") === "1";
const kTimeoutMs = Number(process.env.SP_E2E_TIMEOUT_MS || 180_000);
const kEvidenceDir = process.env.SP_E2E_EVIDENCE_DIR ||
  path.join("/tmp/opencode", "cv23-browser-evidence-stub");

const kTaskId = "a1b2c3d4e5f60718293a4b5c6d7e8f90";
const kOrderId = "f0e1d2c3b4a5968778695a4b3c2d1e0f";
const kSha = "a".repeat(64);
const kDigest = "d".repeat(64);
const kProject = "p1";

const vFailures = [];
let nPass = 0;
let hVite = null;
let hBrowser = null;
let strWorkDir = "";
let jsPage = null;
const vEvidence = [];

const sleep = (ms) => new Promise((resolve) => setTimeout(resolve, ms));

function check(bCond, strWhat) {
  if (bCond) {
    nPass += 1;
    console.log(`  ok  ${strWhat}`);
  } else {
    vFailures.push(strWhat);
    console.error(`  FAIL ${strWhat}`);
  }
}

async function stage(strName, fn) {
  console.log(`\n== ${strName} ==`);
  try {
    await fn();
  } catch (err) {
    vFailures.push(`${strName}: ${String(err && err.stack ? err.stack : err).split("\n").slice(0, 6).join(" | ")}`);
    throw err;
  }
}

async function freePort() {
  return await new Promise((resolve, reject) => {
    const hServer = net.createServer();
    hServer.once("error", reject);
    hServer.listen(0, "127.0.0.1", () => {
      const nPort = hServer.address().port;
      hServer.close(() => resolve(nPort));
    });
  });
}

async function startVite(nPort) {
  const strVite = path.join(kWebDir, "node_modules", "vite", "bin", "vite.js");
  const hProc = spawn(process.execPath, [strVite, "--host", "127.0.0.1",
    "--port", String(nPort), "--strictPort"], {
    cwd: kWebDir,
    env: { ...process.env },
    stdio: ["ignore", "pipe", "pipe"],
  });
  let strLog = "";
  hProc.stdout.on("data", (buf) => { strLog += buf.toString(); });
  hProc.stderr.on("data", (buf) => { strLog += buf.toString(); });
  const strUrl = `http://127.0.0.1:${nPort}`;
  const nDeadline = Date.now() + 60_000;
  while (Date.now() < nDeadline) {
    if (hProc.exitCode !== null) throw new Error(`vite exited early: ${strLog}`);
    try {
      const res = await fetch(`${strUrl}/`, { signal: AbortSignal.timeout(1500) });
      if (res.ok) return { proc: hProc, url: strUrl };
    } catch {
      // still starting
    }
    await sleep(200);
  }
  throw new Error(`vite not ready: ${strLog}`);
}

async function launchBrowser() {
  const jsPlaywright = await import("playwright-core");
  return await jsPlaywright.chromium.launch({
    channel: "chromium-headless-shell",
    args: ["--no-sandbox", "--no-proxy-server", "--disable-background-networking"],
  });
}

function taskRef() {
  return { collection_task_id: kTaskId, revision: 1, sha256: kSha };
}

function orderRef() {
  return { execution_order_id: kOrderId, revision: 1, sha256: "e".repeat(64) };
}

function baseTask() {
  return {
    collection_task_id: kTaskId,
    revision: 1,
    ref: taskRef(),
    state_version: 5,
    status: "in_progress",
    task_id: "smoke_task",
    scene_id: "smoke_scene",
    instruction: "browser smoke instruction",
    owner_id: "smoke_owner",
    target_count: 2,
    reason: "stubbed browser smoke",
    counts: {
      target_count: 2,
      assigned_quota: 2,
      registered_attempt_count: 1,
      saved_count: 1,
      delivered_count: 1,
      qualified_count: 0,
      pending_count: 1,
      shortfall: 2,
    },
    target_met: false,
    observed_at: "2026-11-28T00:00:00Z",
    observation_complete: true,
    observation_status: "complete",
    orders: [{
      execution_order_id: kOrderId,
      ref: orderRef(),
      operator_id: "op",
      robot_id: "robot",
      allocated_count: 2,
      status: "open",
      created_at: "2026-11-27T00:00:00Z",
    }],
    episodes: [{
      episode_id: "ep-1",
      execution_order_id: kOrderId,
      delivered: true,
      qualification: "pending",
      reason_codes: ["review_pending"],
      artifact: {
        package_id: "b".repeat(32),
        version: 1,
        manifest_digest: "c".repeat(64),
        path: "raw/ep-1.hdf5",
        sha256: "f".repeat(64),
      },
      collection_task_ref: taskRef(),
      execution_order_ref: orderRef(),
      observation_status: "verified",
      observed_at: "2026-11-28T00:00:00Z",
    }],
    closures: [],
  };
}

function observationDoc(jsTask) {
  return {
    schema_version: 1,
    kind: "observation",
    collection_task_id: kTaskId,
    revision: jsTask.revision,
    state_version: jsTask.state_version,
    observed_at: jsTask.observed_at,
    observation_complete: jsTask.observation_complete,
    observation_status: jsTask.observation_status,
    counts: jsTask.counts,
    episodes: jsTask.episodes,
    digest: kDigest,
  };
}

async function fulfillJson(route, status, jsBody) {
  await route.fulfill({
    status,
    contentType: "application/json; charset=utf-8",
    body: JSON.stringify(jsBody),
  });
}

async function main() {
  strWorkDir = await mkdirTemp();
  await mkdir(kEvidenceDir, { recursive: true });
  const nUiPort = await freePort();
  const strUiOrigin = `http://127.0.0.1:${nUiPort}`;

  let jsTask = baseTask();
  const vLifecyclePosts = [];
  const vExportVersions = [];
  let nRefreshPosts = 0;

  const session = {
    user: { id: "smoke-user", username: "smoke", display_name: "Smoke Owner", admin: false },
    projects: [{
      project_id: kProject,
      name: "smoke",
      can_write: true,
      permissions: ["data.read", "data.manage"],
    }],
    current_project_id: kProject,
    csrf_token: "smoke-csrf",
    expires_at: "2030-01-01T00:00:00Z",
  };
  const capability = {
    enabled: true,
    task_lifecycle_enabled: true,
    pending_returns_enabled: true,
    observation_export_enabled: true,
  };

  hVite = (await startVite(nUiPort)).proc;
  hBrowser = await launchBrowser();
  const hContext = await hBrowser.newContext({ viewport: { width: 1440, height: 1100 } });
  jsPage = await hContext.newPage();
  jsPage.setDefaultTimeout(25_000);
  jsPage.on("pageerror", (err) => console.error("PAGEERROR", err));
  jsPage.on("console", (msg) => {
    if (msg.type() === "error") console.error("CONSOLE", msg.text());
  });

  await jsPage.route("**/v1/**", async (route) => {
    const req = route.request();
    const url = new URL(req.url());
    const strPath = url.pathname;
    const strMethod = req.method();
    const bTaskItem = strPath === `/v1/collection-tasks/${kTaskId}`;

    if (strPath === "/v1/auth/session" && strMethod === "GET") {
      return fulfillJson(route, 200, session);
    }
    if (strPath === "/v1/auth/project" && strMethod === "POST") {
      return fulfillJson(route, 200, {
        current_project_id: kProject, projects: session.projects, csrf_token: "smoke-csrf",
      });
    }
    if (strPath === "/v1/summary") return fulfillJson(route, 200, {});
    if (strPath === "/health/ready" || strPath === "/health/live") {
      return fulfillJson(route, 200, { status: "ok" });
    }
    if (strPath === "/v1/collection-tasks/capability" && strMethod === "GET") {
      return fulfillJson(route, 200, capability);
    }
    if (strPath === "/v1/collection-tasks" && strMethod === "GET") {
      return fulfillJson(route, 200, {
        items: [{
          collection_task_id: jsTask.collection_task_id,
          task_id: jsTask.task_id,
          scene_id: jsTask.scene_id,
          revision: jsTask.revision,
          status: jsTask.status,
          target_count: jsTask.target_count,
          counts: jsTask.counts,
          target_met: jsTask.target_met,
        }],
        next_cursor: null,
      });
    }
    if (bTaskItem && strMethod === "GET") return fulfillJson(route, 200, jsTask);

    if (strMethod === "POST" &&
        strPath.startsWith(`/v1/collection-tasks/${kTaskId}/`) &&
        ["pending-acceptance", "resume", "cancel"].some((a) => strPath.endsWith(`/${a}`))) {
      const strAction = strPath.slice(strPath.lastIndexOf("/") + 1);
      let jsBody = {};
      try { jsBody = req.postDataJSON() ?? {}; } catch { /* leave empty */ }
      const headers = req.headers();
      vLifecyclePosts.push({
        action: strAction,
        expected: jsBody.expected_state_version,
        reason: jsBody.reason,
        key: headers["idempotency-key"] ?? "",
      });
      check(jsBody.expected_state_version === jsTask.state_version,
        `${strAction} pins the current state_version (${jsTask.state_version})`);
      check(typeof jsBody.reason === "string" && jsBody.reason.trim() !== "",
        `${strAction} carries a non-empty reason`);
      if (strAction === "pending-acceptance") {
        jsTask = { ...jsTask, status: "pending_acceptance", state_version: jsTask.state_version + 1 };
      } else if (strAction === "resume") {
        jsTask = { ...jsTask, status: "in_progress", state_version: jsTask.state_version + 1 };
      } else {
        jsTask = { ...jsTask, status: "cancelled", state_version: jsTask.state_version + 1 };
      }
      return fulfillJson(route, 200, jsTask);
    }

    if (strPath === `/v1/collection-tasks/${kTaskId}/observation/export` && strMethod === "GET") {
      const nExpected = Number(url.searchParams.get("expected_state_version"));
      vExportVersions.push(nExpected);
      if (nExpected !== jsTask.state_version) {
        return fulfillJson(route, 409, {
          error: {
            code: "state_version_conflict",
            message: `expected state_version ${nExpected}, current ${jsTask.state_version}`,
          },
        });
      }
      return fulfillJson(route, 200, observationDoc(jsTask));
    }

    // Test-only direct bump used to simulate a concurrent update between UI render
    // and export. This is not a real UI action.
    if (strPath === `/v1/collection-tasks/${kTaskId}/refresh` && strMethod === "POST") {
      let jsBody = {};
      try { jsBody = req.postDataJSON() ?? {}; } catch { /* leave empty */ }
      if (jsBody.expected_state_version !== jsTask.state_version) {
        return fulfillJson(route, 409, {
          error: { code: "state_version_conflict", message: "refresh stale" },
        });
      }
      nRefreshPosts += 1;
      jsTask = {
        ...jsTask,
        state_version: jsTask.state_version + 1,
        observed_at: "2026-11-28T00:05:00Z",
      };
      return fulfillJson(route, 200, jsTask);
    }

    return fulfillJson(route, 404, {
      error: { code: "not_found", message: `mock has no route ${strMethod} ${strPath}` },
    });
  });

  try {
    await stage("open the stubbed collection task", async () => {
      await jsPage.goto(`${strUiOrigin}/`, { waitUntil: "domcontentloaded" });
      await jsPage.getByRole("button", { name: "采集任务", exact: true }).waitFor();
      await jsPage.getByRole("button", { name: "采集任务", exact: true }).click();
      await jsPage.getByRole("heading", { name: "采集任务", exact: true }).waitFor();
      await jsPage.getByRole("button", { name: /smoke_task/ }).first().click();
      await jsPage.getByTestId("task-lifecycle-bar").waitFor();
      check(await jsPage.getByTestId("task-lifecycle-bar")
        .getByRole("button", { name: "现场工作已结束" }).isEnabled(),
        "in_progress task exposes enabled pending-acceptance action");
      check((await jsPage.getByText("进行中", { exact: true }).count()) > 0,
        "detail status is 进行中");
    });

    await stage("observation export downloads the server document", async () => {
      const strBefore = JSON.stringify(jsTask);
      const [download] = await Promise.all([
        jsPage.waitForEvent("download"),
        jsPage.getByTestId("export-observation").click(),
      ]);
      check(download.suggestedFilename() === `collection-observation-${kTaskId}-r1-sv5.json`,
        "observation filename names task/revision/state version");
      const strDownloadPath = await download.path();
      check(strDownloadPath !== null, "observation download produced a local file");
      const jsDoc = JSON.parse(await readFile(strDownloadPath, "utf8"));
      check(jsDoc.kind === "observation" && jsDoc.schema_version === 1,
        "download is schema 1 kind=observation");
      check(JSON.stringify(jsDoc.counts) === JSON.stringify(jsTask.counts),
        "download keeps authoritative counts byte-for-byte by value");
      check(JSON.stringify(jsDoc.episodes) === JSON.stringify(jsTask.episodes),
        "download keeps authoritative episodes and refs");
      check(jsDoc.digest === kDigest, "download keeps the server digest");
      check(!("closure_id" in jsDoc) && !("exported_at" in jsDoc),
        "observation is not a client closure snapshot");
      check(JSON.stringify(jsTask) === strBefore, "export does not mutate task state");
      await saveViewport("01-observation-exported.png");
    });

    await stage("mark pending with explicit confirmation and preserve refs", async () => {
      const jsBefore = JSON.parse(JSON.stringify(jsTask));
      await jsPage.getByTestId("task-lifecycle-bar")
        .getByRole("button", { name: "现场工作已结束" }).click();
      const locDialog = jsPage.getByRole("alertdialog");
      await locDialog.waitFor();
      check((await locDialog.innerText()).includes("不代表机器人已停采"),
        "pending dialog says it is not a stop claim");
      await locDialog.getByRole("button", { name: "登记为待验收" }).click();
      await jsPage.getByText("待验收", { exact: true }).first().waitFor();
      check(jsTask.status === "pending_acceptance" && jsTask.state_version === 6,
        "server mock moved to pending_acceptance with state_version +1");
      check(JSON.stringify(jsTask.ref) === JSON.stringify(jsBefore.ref) &&
        JSON.stringify(jsTask.counts) === JSON.stringify(jsBefore.counts) &&
        JSON.stringify(jsTask.orders) === JSON.stringify(jsBefore.orders) &&
        JSON.stringify(jsTask.episodes) === JSON.stringify(jsBefore.episodes),
        "pending update preserves task ref, counts, orders and episodes");
      check(await jsPage.getByTestId("task-lifecycle-bar")
        .getByRole("button", { name: "返回进行中" }).isEnabled(),
        "pending task exposes resume");
      check((await jsPage.getByTestId("task-lifecycle-bar")
        .getByRole("button", { name: "现场工作已结束" }).count()) === 0,
        "pending task does not repeat the pending-acceptance action");
      check((await jsPage.getByRole("button", { name: "分配执行单" }).count()) === 0,
        "pending task hides assign-order form");
      await saveViewport("02-pending-acceptance.png");
    });

    await stage("resume with explicit confirmation", async () => {
      const jsBefore = JSON.parse(JSON.stringify(jsTask));
      await jsPage.getByTestId("task-lifecycle-bar")
        .getByRole("button", { name: "返回进行中" }).click();
      const locDialog = jsPage.getByRole("alertdialog");
      await locDialog.waitFor();
      await locDialog.getByRole("button", { name: "返回到进行中" }).click();
      await jsPage.getByText("进行中", { exact: true }).first().waitFor();
      check(jsTask.status === "in_progress" && jsTask.state_version === 7,
        "resume returns to in_progress with state_version +1");
      check(JSON.stringify(jsTask.ref) === JSON.stringify(jsBefore.ref) &&
        JSON.stringify(jsTask.counts) === JSON.stringify(jsBefore.counts) &&
        JSON.stringify(jsTask.episodes) === JSON.stringify(jsBefore.episodes),
        "resume preserves refs, counts and episodes");
    });

    await stage("cancel with explicit confirmation and keep history", async () => {
      const jsBefore = JSON.parse(JSON.stringify(jsTask));
      await jsPage.getByLabel("取消原因").fill("浏览器 smoke：未达标结束，保留已交付数据");
      await jsPage.getByRole("button", { name: "取消任务", exact: true }).first().click();
      const locDialog = jsPage.getByRole("alertdialog");
      await locDialog.waitFor();
      const strDialog = await locDialog.innerText();
      check(strDialog.includes("不声称远端机器人已停止"), "cancel dialog avoids stop claim");
      check(strDialog.includes("未处理执行单"), "cancel dialog lists unhandled orders");
      await locDialog.getByRole("button", { name: "取消任务", exact: true }).click();
      await jsPage.getByText(/任务已取消/).first().waitFor();
      check(jsTask.status === "cancelled" && jsTask.state_version === 8,
        "cancel moves to cancelled with state_version +1");
      check(JSON.stringify(jsTask.counts) === JSON.stringify(jsBefore.counts) &&
        JSON.stringify(jsTask.episodes) === JSON.stringify(jsBefore.episodes) &&
        JSON.stringify(jsTask.closures) === JSON.stringify(jsBefore.closures),
        "cancel preserves counts, episodes and closures");
      check((await jsPage.getByText(/已停止采集|设备已停止采集/).count()) === 0,
        "cancelled UI never claims collection equipment stopped");
      await saveViewport("03-cancelled-dialog-confirmed.png");
    });

    await stage("stale observation version does not download", async () => {
      // Simulate a concurrent update after the page rendered v8.
      const nStatus = await jsPage.evaluate(async ({ taskId }) => {
        const res = await fetch(`/v1/collection-tasks/${taskId}/refresh`, {
          method: "POST",
          headers: { "Content-Type": "application/json", "X-Project-ID": "p1" },
          body: JSON.stringify({ expected_state_version: 8 }),
        });
        return res.status;
      }, { taskId: kTaskId });
      check(nStatus === 200 && nRefreshPosts === 1,
        "mock state advanced independently to v9");
      let bStaleDownloaded = false;
      const pDownload = jsPage.waitForEvent("download", { timeout: 2000 })
        .then(() => { bStaleDownloaded = true; })
        .catch(() => {});
      await jsPage.getByTestId("export-observation").click();
      await jsPage.getByText(/观察已过期/).first().waitFor();
      await pDownload;
      check(!bStaleDownloaded, "stale observation response never downloads");
      check(vExportVersions[vExportVersions.length - 1] === 8,
        "stale request still pinned the page's v8, not the new v9");
      await saveViewport("04-stale-observation-error.png");
    });

    await stage("write requests used stable pins and fresh idempotency keys", async () => {
      const arrActions = vLifecyclePosts.map((item) => item.action);
      check(JSON.stringify(arrActions) === JSON.stringify(["pending-acceptance", "resume", "cancel"]),
        "browser sent pending-acceptance, resume and cancel in order");
      check(vLifecyclePosts.map((item) => item.expected).join(",") === "5,6,7",
        "each lifecycle write pinned the then-current state_version");
      const arrKeys = vLifecyclePosts.map((item) => item.key);
      check(arrKeys.every((key) => typeof key === "string" && key.length > 0),
        "each lifecycle write carried an Idempotency-Key");
      check(new Set(arrKeys).size === arrKeys.length,
        "each explicit lifecycle action used a distinct key");
    });

    await stage("keep readable browser evidence", async () => {
      const strSummary = path.join(kEvidenceDir, "summary.json");
      await writeFile(strSummary, JSON.stringify({
        mock_scope: "Playwright route interception; no storage-server",
        task_id: kTaskId,
        state_versions: vLifecyclePosts.map((item) => item.expected),
        lifecycle_actions: vLifecyclePosts.map((item) => item.action),
        export_versions: vExportVersions,
        screenshots: vEvidence,
      }, null, 2) + "\n", "utf8");
      vEvidence.push(strSummary);
      for (const strPath of vEvidence) {
        const jsStat = await stat(strPath);
        check(jsStat.size > (strPath.endsWith(".png") ? 1024 : 100),
          `evidence readable: ${strPath} (${jsStat.size} B)`);
      }
      console.log(`  evidence dir: ${kEvidenceDir}`);
    });
  } finally {
    if (hBrowser) await hBrowser.close().catch(() => {});
    if (hVite) hVite.kill("SIGTERM");
    if (!kKeep) await rm(strWorkDir, { recursive: true, force: true }).catch(() => {});
  }

  console.log(`\n${nPass} checks passed, ${vFailures.length} failed`);
  if (vFailures.length > 0) {
    for (const strFailure of vFailures) console.error(` - ${strFailure}`);
    process.exitCode = 1;
  }
}

async function mkdirTemp() {
  const strDir = path.join(os.tmpdir(), `sp-acceptance-browser-${process.pid}-${Date.now()}`);
  await mkdir(strDir, { recursive: true });
  return strDir;
}

async function saveViewport(strName) {
  const strPath = path.join(kEvidenceDir, strName);
  await jsPage.screenshot({ path: strPath });
  vEvidence.push(strPath);
  console.log(`  evidence: ${strPath}`);
}

const hTimeout = setTimeout(() => {
  console.error(`TIMEOUT after ${kTimeoutMs}ms`);
  process.exit(3);
}, kTimeoutMs);

main().then(() => {
  clearTimeout(hTimeout);
}).catch((err) => {
  clearTimeout(hTimeout);
  console.error(`\n错误：${err && err.stack ? err.stack : err}`);
  process.exitCode = process.exitCode || 1;
});
