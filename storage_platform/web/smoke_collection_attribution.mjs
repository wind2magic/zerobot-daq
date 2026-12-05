#!/usr/bin/env node
/**
 * Targeted real-browser acceptance for cv21 attribution resolve/revoke.
 *
 * This smoke only runs when the public capability says
 * `attribution_resolve_enabled === true`. It never bypasses the gate.
 *
 * Flow:
 *   real storage-server + seeded r1 episode -> activate r2 target-only
 *   -> browser login -> open collection task -> open attribution form
 *   -> choose r1 original episode (revision GET; no free-text refs)
 *   -> resolve to current r2; confirm; assert r2 counted exactly once
 *   -> current detail row shows attribution overlay
 *   -> no_credit with latest resolved record; confirm; assert r2 count revoked
 *   -> raw r1 order fields and closure export bytes unchanged.
 *
 * Also covers the receipt-only mismatch case from
 * test_receipt_item_resolve_uses_actual_order_not_reported:
 *   outer return reported order A, nested evidence actually B, item rejected and
 *   absent from registered rows; browser shows A as reported, selects A first and
 *   gets the server's support_pin_missing refusal without any count/event, then
 *   selects B from the authorised revision-order list, resolves, and asserts B
 *   credits exactly once while A remains only as immutable reported metadata.
 *
 * Exit codes: 0 pass, 1 assertion/flow failure, 2 environment/setup failure.
 */
import { spawn } from "node:child_process";
import { existsSync } from "node:fs";
import { mkdir, readFile, rm, stat, writeFile } from "node:fs/promises";
import net from "node:net";
import os from "node:os";
import path from "node:path";
import { fileURLToPath } from "node:url";

const kRepoRoot = path.resolve(path.dirname(fileURLToPath(import.meta.url)), "..");
const kWebDir = path.join(kRepoRoot, "web");
const kSeedScript = path.join(kWebDir, "seed_collection_attribution.py");
const kPython = process.env.SP_PYTHON || "python3";
const kKeep = (process.env.SP_E2E_KEEP_WORK || "") === "1";
const kTimeoutMs = Number(process.env.SP_E2E_TIMEOUT_MS || 240_000);
const kEvidenceDir = process.env.SP_E2E_EVIDENCE_DIR ||
  path.join("/tmp/opencode", "cv21-browser-evidence");
const vEvidence = [];
const vCorrectionPosts = [];

const vFailures = [];
let nPass = 0;
let hSeed = null;
let hVite = null;
let hBrowser = null;
let jsInfo = null;
let strWorkDir = "";
let strBaseUrl = "";
let jsPage = null;

const sleep = (ms) => new Promise((resolve) => setTimeout(resolve, ms));

function log(strText) {
  console.log(strText);
}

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
  log(`\n== ${strName} ==`);
  try {
    await fn();
  } catch (err) {
    vFailures.push(`${strName}: ${String(err && err.stack ? err.stack : err).split("\n").slice(0, 6).join(" | ")}`);
    throw err;
  }
}

function sameFixedRef(jsLeft, jsRight) {
  if (jsLeft === null || jsRight === null ||
      typeof jsLeft !== "object" || typeof jsRight !== "object") return false;
  return (jsLeft.collection_task_id || "") === (jsRight.collection_task_id || "") &&
    (jsLeft.execution_order_id || "") === (jsRight.execution_order_id || "") &&
    jsLeft.revision === jsRight.revision &&
    jsLeft.sha256 === jsRight.sha256;
}

function findCorrectionPost(strRecordId) {
  return vCorrectionPosts.find((jsBody) =>
    jsBody !== null && jsBody.record_id === strRecordId) ?? null;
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

async function waitForInfo(pathInfo, hProc) {
  const nDeadline = Date.now() + 180_000;
  while (Date.now() < nDeadline) {
    if (existsSync(pathInfo)) return JSON.parse(await readFile(pathInfo, "utf8"));
    if (hProc.exitCode !== null) {
      throw new Error(`seed exited early with code ${hProc.exitCode}`);
    }
    await sleep(200);
  }
  throw new Error("seed did not produce info file");
}

async function startVite(strEndpoint, nPort) {
  const strVite = path.join(kWebDir, "node_modules", "vite", "bin", "vite.js");
  const hProc = spawn(process.execPath, [strVite, "--host", "127.0.0.1",
    "--port", String(nPort), "--strictPort"], {
    cwd: kWebDir,
    env: { ...process.env, SP_API_ORIGIN: strEndpoint },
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

async function apiText(strPath, strProject = jsInfo.project) {
  const js = await jsPage.evaluate(async ({ strUrl, strProjectId }) => {
    const res = await fetch(strUrl, {
      headers: { "X-Project-ID": strProjectId },
      credentials: "same-origin",
    });
    return { status: res.status, text: await res.text() };
  }, { strUrl: `${strBaseUrl}${strPath}`, strProjectId: strProject });
  if (js.status < 200 || js.status >= 300) {
    throw new Error(`GET ${strPath}: ${js.status} ${js.text}`);
  }
  return js.text;
}

async function apiJson(strPath, strProject = jsInfo.project) {
  return JSON.parse(await apiText(strPath, strProject));
}

async function apiBytes(strPath, strProject = jsInfo.project) {
  return Buffer.from(await apiText(strPath, strProject), "utf8");
}

async function saveViewport(strName) {
  const strPath = path.join(kEvidenceDir, strName);
  await jsPage.screenshot({ path: strPath });
  vEvidence.push(strPath);
  log(`  evidence: ${strPath}`);
}

async function saveSection(strName) {
  const strPath = path.join(kEvidenceDir, strName);
  await jsPage.getByTestId("attribution-section").screenshot({ path: strPath });
  vEvidence.push(strPath);
  log(`  evidence: ${strPath}`);
}

async function main() {
  if (!existsSync(kSeedScript)) throw new Error(`missing seed script: ${kSeedScript}`);
  strWorkDir = await mkdirTemp();
  const nUiPort = await freePort();
  const strUiOrigin = `http://127.0.0.1:${nUiPort}`;
  const pathInfo = path.join(strWorkDir, "info.json");
  const pathStop = path.join(strWorkDir, "stop");
  const strStorage = path.join(strWorkDir, "storage");
  await mkdir(strStorage, { recursive: true });
  await mkdir(kEvidenceDir, { recursive: true });

  hSeed = spawn(kPython, [kSeedScript], {
    cwd: kRepoRoot,
    env: {
      ...process.env,
      SP_E2E_WORK_DIR: strStorage,
      SP_E2E_INFO: pathInfo,
      SP_E2E_STOP: pathStop,
      SP_E2E_UI_ORIGIN: strUiOrigin,
    },
    stdio: ["ignore", "pipe", "pipe"],
  });
  let strSeedLog = "";
  hSeed.stdout.on("data", (buf) => { strSeedLog += buf.toString(); });
  hSeed.stderr.on("data", (buf) => { strSeedLog += buf.toString(); });

  try {
    jsInfo = await waitForInfo(pathInfo, hSeed);
    log(`  seed ready: task=${jsInfo.task_id} episode=${jsInfo.episode_id}`);
    const jsVite = await startVite(jsInfo.endpoint, nUiPort);
    hVite = jsVite.proc;
    strBaseUrl = jsVite.url;
    hBrowser = await launchBrowser();
    const hContext = await hBrowser.newContext({ viewport: { width: 1440, height: 1100 } });
    jsPage = await hContext.newPage();
    jsPage.setDefaultTimeout(25_000);
    jsPage.on("pageerror", (err) => console.error("PAGEERROR", err));
    jsPage.on("request", (request) => {
      if (request.method() !== "POST" ||
          !request.url().includes("/attribution-corrections")) return;
      try {
        vCorrectionPosts.push(request.postDataJSON());
      } catch {
        vCorrectionPosts.push(null);
      }
    });
    jsPage.on("console", (msg) => {
      // 登录前的采集任务能力探测按设计可能得到 401；业务鉴权仍由后续真实请求覆盖。
      if (msg.type() === "error" && !/401 \(Unauthorized\)/.test(msg.text())) {
        console.error("CONSOLE", msg.text());
      }
    });

    await stage("login and open the real collection task", async () => {
      await jsPage.goto(`${strBaseUrl}/`, { waitUntil: "domcontentloaded" });
      await jsPage.getByLabel("用户名").fill(jsInfo.user);
      await jsPage.getByLabel("密码").fill(jsInfo.password);
      await jsPage.getByRole("button", { name: "登录", exact: true }).click();
      await jsPage.getByRole("heading", { name: "选择项目" }).waitFor();
      await jsPage.locator(".project-list").getByRole("button", {
        name: /attribution-browser/,
      }).click();
      await jsPage.getByRole("button", { name: /^项目：attribution-browser/ }).waitFor();
      const jsCap = await apiJson("/v1/collection-tasks/capability");
      check(jsCap.attribution_enabled === true && jsCap.attribution_resolve_enabled === true,
        "public capability reports attribution_resolve_enabled=true");
      await jsPage.getByRole("button", { name: "采集任务", exact: true }).click();
      await jsPage.getByRole("heading", { name: "采集任务", exact: true }).waitFor();
      await jsPage.getByRole("button", { name: new RegExp(jsInfo.task_id) }).first().click();
      await jsPage.getByRole("heading", { name: "归属差异审计" }).waitFor();
      await jsPage.getByTestId("attribution-open").waitFor();
      log("  public attribution_resolve_enabled gate exposed the resolve button");
    });

    const strClosurePath = `/v1/collection-tasks/${jsInfo.task_id}/closures/${jsInfo.closure_id}/export`;
    const strR1Path = `/v1/collection-tasks/${jsInfo.task_id}?revision=1`;
    const arrClosureBefore = await apiBytes(strClosurePath);
    const jsR1Before = await apiJson(strR1Path);
    check(jsR1Before.counts.qualified_count === 1, "seeded r1 qualified_count is 1");
    const strR1OrderJson = JSON.stringify(jsR1Before.orders?.[0] ?? null);

    await stage("select original r1 episode and show read-only refs", async () => {
      await jsPage.getByTestId("attribution-open").click();
      await jsPage.getByTestId("attribution-original-revision").selectOption("1");
      await jsPage.getByTestId("attribution-episode").selectOption(jsInfo.episode_id);
      await jsPage.getByTestId("attribution-decision").selectOption("resolve");
      await jsPage.getByTestId("attribution-route").getByText(/attribution-corrections/).waitFor();
      await jsPage.getByTestId("attribution-original-task-ref").filter({ hasText: "@r1" }).waitFor();
      await jsPage.getByTestId("attribution-original-order-ref").filter({ hasText: jsInfo.order_id }).waitFor();
      await jsPage.getByTestId("attribution-current-credit-ref").filter({ hasText: "@r2" }).waitFor();
      const strTaskRef = await jsPage.getByTestId("attribution-original-task-ref").innerText();
      const strOrderRef = await jsPage.getByTestId("attribution-original-order-ref").innerText();
      const strCreditRef = await jsPage.getByTestId("attribution-current-credit-ref").innerText();
      check(strTaskRef.includes(`@r1`), `original task ref shown as r1: ${strTaskRef}`);
      check(strOrderRef.includes(jsInfo.order_id), `original order ref shown: ${strOrderRef}`);
      check(strCreditRef.includes(`@r2`), `current credit ref shown as r2: ${strCreditRef}`);
      check((await jsPage.locator('input[data-testid="attribution-original-task-ref"]').count()) === 0,
        "original refs are not free-text inputs");
      await saveSection("01-resolve-refs-section.png");
      await saveViewport("01-resolve-refs-viewport.png");
    });

    await stage("confirm resolve; r2 counts exactly once; detail row shows overlay", async () => {
      await jsPage.getByTestId("attribution-record-id").fill("attribution-browser-resolve");
      await jsPage.getByTestId("attribution-reason").fill("浏览器验收：r1 原始执行归属到 r2 等效目标");
      check(await jsPage.getByTestId("attribution-submit").isEnabled(), "resolve submit is enabled");
      await jsPage.getByTestId("attribution-submit").click();
      await jsPage.getByRole("alertdialog").getByRole("button", { name: "记录纠正" }).click();
      await jsPage.locator('[role="status"]').filter({ hasText: /人工归属纠正已(保存|重放)/ }).waitFor();

      const jsR2 = await apiJson(`/v1/collection-tasks/${jsInfo.task_id}`);
      check(jsR2.counts.qualified_count === 1, `r2 qualified_count after resolve is 1, got ${jsR2.counts?.qualified_count}`);
      const jsEvents = await apiJson(`/v1/collection-tasks/${jsInfo.task_id}/assignment-differences?limit=200`);
      const nResolve = (jsEvents.items || []).filter((item) =>
        item.episode_id === jsInfo.episode_id && item.review?.decision === "resolve").length;
      check(nResolve === 1, `resolve event stored exactly once, got ${nResolve}`);
      const jsEpisode = (jsR2.episodes || []).find((ep) => ep.episode_id === jsInfo.episode_id);
      check(jsEpisode !== undefined, "current r2 detail includes the resolved episode row");
      check(jsEpisode?.attribution_current?.status === "resolved" &&
        jsEpisode?.attribution_current?.record_id === "attribution-browser-resolve",
        "current r2 detail attribution_current exposes the resolve record");
      check((jsEpisode?.attribution_effective?.reason_codes || []).includes("attribution_correction"),
        "current r2 detail attribution_effective carries attribution_correction");
      await jsPage.getByTestId("episode-attribution-overlay").waitFor();
      await jsPage.getByText(/合格 1 \/ 目标 2/).first().waitFor();
      await saveSection("02-resolved-section.png");
      await saveViewport("02-resolved-viewport.png");
    });

    await stage("no_credit supersedes the resolve event and revokes r2 counts", async () => {
      await jsPage.getByTestId("attribution-open").click();
      await jsPage.getByTestId("attribution-original-revision").selectOption("1");
      await jsPage.getByTestId("attribution-episode").selectOption(jsInfo.episode_id);
      await jsPage.getByTestId("attribution-decision").selectOption("no_credit");
      await jsPage.getByTestId("attribution-route").getByText(/attribution-corrections/).waitFor();
      await jsPage.getByTestId("attribution-overlay").getByText(/attribution-browser-resolve/).waitFor();
      await jsPage.getByTestId("attribution-record-id").fill("attribution-browser-no-credit");
      await jsPage.getByTestId("attribution-reason").fill("浏览器验收：撤销当前 r2 归属信用");
      check(await jsPage.getByTestId("attribution-submit").isEnabled(), "no_credit submit is enabled");
      await jsPage.getByTestId("attribution-submit").click();
      await jsPage.getByRole("alertdialog").getByRole("button", { name: "撤销投影" }).click();
      await jsPage.locator('[role="status"]').filter({ hasText: /归属纠正已(保存|重放)/ }).waitFor();

      const jsR2 = await apiJson(`/v1/collection-tasks/${jsInfo.task_id}`);
      const jsR1 = await apiJson(strR1Path);
      check(jsR2.counts.qualified_count === 0, `r2 qualified_count after revoke is 0, got ${jsR2.counts?.qualified_count}`);
      check(jsR1.counts.qualified_count === 1, "r1 qualified_count remains 1 after revoke");
      await jsPage.locator('[data-testid="episode-attribution-overlay"]').waitFor({ state: "detached" }).catch(() => {});
      check((await jsPage.getByTestId("episode-attribution-overlay").count()) === 0,
        "current r2 detail no longer exposes the resolved overlay badge");
      await jsPage.getByText(/合格 0 \/ 目标 2/).first().waitFor();
      await saveSection("03-revoked-section.png");
      await saveViewport("03-revoked-viewport.png");
    });

    await stage("raw r1 order fields and closure export bytes are unchanged", async () => {
      const jsR1After = await apiJson(strR1Path);
      check(JSON.stringify(jsR1After.orders?.[0] ?? null) === strR1OrderJson,
        "r1 raw order fields unchanged after resolve/revoke");
      const arrClosureAfter = await apiBytes(strClosurePath);
      check(Buffer.compare(Buffer.from(arrClosureBefore), Buffer.from(arrClosureAfter)) === 0,
        "closure export bytes unchanged after resolve/revoke");
    });

    await stage("receipt-only wrong-order item: A reported, choose B, B credits once", async () => {
      const strReceiptProject = jsInfo.receipt_project;
      const strReceiptTask = jsInfo.receipt_task_id;

      // Switch project first: the cookie session pins the current project, so a
      // cross-project capability/GET before the switch is correctly 404.
      await jsPage.getByRole("button", { name: /^项目：/ }).click();
      await jsPage.getByRole("dialog", { name: "切换项目" })
        .locator(".project-list")
        .getByRole("button", { name: /attribution-mismatch/ }).click();
      await jsPage.getByRole("button", { name: /^项目：attribution-mismatch/ }).waitFor();

      const jsCap = await apiJson("/v1/collection-tasks/capability", strReceiptProject);
      check(jsCap.attribution_receipt_resolve_enabled === true,
        "public capability reports attribution_receipt_resolve_enabled=true");

      const strReturnPath =
        `/v1/collection-tasks/${strReceiptTask}/returns/${jsInfo.receipt_transfer_id}`;
      const strReturnBefore = await apiText(strReturnPath, strReceiptProject);
      const jsReturnBefore = JSON.parse(strReturnBefore);
      const jsR1Before = await apiJson(
        `/v1/collection-tasks/${strReceiptTask}?revision=1`, strReceiptProject);
      const jsR2Before = await apiJson(
        `/v1/collection-tasks/${strReceiptTask}`, strReceiptProject);
      check(jsReturnBefore.execution_order_ref?.execution_order_id === jsInfo.receipt_order_a_id,
        "return keeps outer reported order A");
      check(jsReturnBefore.items?.length === 1 &&
        jsReturnBefore.items[0].status === jsInfo.receipt_item_status &&
        jsReturnBefore.items[0].code === jsInfo.receipt_item_code,
        "return item keeps the seeded reference_mismatch verdict");
      check((jsR1Before.episodes || []).every((ep) => ep.episode_id !== jsInfo.receipt_episode_id) &&
        (jsR2Before.episodes || []).every((ep) => ep.episode_id !== jsInfo.receipt_episode_id),
        "rejected receipt item has no registered episode row in r1/r2");
      const jsOrderA = (jsR1Before.orders || []).find(
        (order) => order.execution_order_id === jsInfo.receipt_order_a_id);
      const jsOrderB = (jsR1Before.orders || []).find(
        (order) => order.execution_order_id === jsInfo.receipt_order_b_id);
      check(jsOrderA?.ref !== undefined && jsOrderB?.ref !== undefined,
        "authorized r1 revision GET exposes signed refs for issued orders A and B");

      await jsPage.getByRole("button", { name: "采集任务", exact: true }).click();
      await jsPage.getByRole("heading", { name: "采集任务", exact: true }).waitFor();
      await jsPage.getByRole("button", { name: new RegExp(strReceiptTask) }).first().click();
      await jsPage.getByTestId("attribution-open").waitFor();
      await jsPage.getByTestId("attribution-open").click();
      await jsPage.getByRole("button", { name: "返回回执条目" }).click();
      await jsPage.getByLabel("返回包 transfer_id").fill(jsInfo.receipt_transfer_id);
      await jsPage.getByRole("button", { name: "读取返回回执" }).click();

      const locItem = jsPage.getByTestId("attribution-receipt-item");
      await locItem.waitFor();
      const strItemValue = await locItem.evaluate((el, strEpisodeId) => {
        const optItem = [...el.options].find(
          (option) => (option.textContent || "").includes(strEpisodeId));
        return optItem === undefined ? "" : optItem.value;
      }, jsInfo.receipt_episode_id);
      check(strItemValue !== "",
        "browser lists the stored receipt item (manifest SHA joined to stable item)");
      await locItem.selectOption(strItemValue);
      await jsPage.getByTestId("attribution-receipt-revision").selectOption("1");
      await jsPage.waitForFunction((strOrderA) => {
        const el = document.querySelector('[data-testid="attribution-receipt-order"]');
        return el instanceof HTMLSelectElement && !el.disabled &&
          [...el.options].some((option) => option.value === strOrderA);
      }, jsInfo.receipt_order_a_id);
      await jsPage.getByTestId("attribution-receipt-reported")
        .getByText(new RegExp(jsInfo.receipt_order_a_id)).waitFor();
      check((await jsPage.getByTestId("attribution-receipt-order").inputValue()) === "",
        "no registered episode row means no candidate order is preselected");

      await jsPage.getByTestId("attribution-receipt-order")
        .selectOption(jsInfo.receipt_order_a_id);
      await jsPage.getByTestId("attribution-decision").selectOption("resolve");
      await jsPage.getByTestId("attribution-route").getByText(/attribution-corrections/).waitFor();
      await jsPage.getByTestId("attribution-original-task-ref").filter({ hasText: "@r1" }).waitFor();
      await jsPage.getByTestId("attribution-original-order-ref")
        .filter({ hasText: jsInfo.receipt_order_a_id }).waitFor();
      await jsPage.getByTestId("attribution-current-credit-ref").filter({ hasText: "@r2" }).waitFor();

      await jsPage.getByText(/候选原始执行任务.*待服务端复核/).first().waitFor();
      await jsPage.getByText(/候选原始执行单.*待服务端复核/).first().waitFor();
      await jsPage.getByText(/选择只是候选提交，不等于服务端确认/).first().waitFor();
      await jsPage.getByText(/服务端会返回 support_pin_missing/).first().waitFor();
      check(await jsPage.locator('input[data-testid="attribution-original-task-ref"]').count() === 0 &&
        await jsPage.locator('input[data-testid="attribution-original-order-ref"]').count() === 0 &&
        await jsPage.locator('input[data-testid="attribution-current-credit-ref"]').count() === 0,
        "candidate and credit refs stay read-only, not free-text inputs");
      const strOrderTag = await jsPage.getByTestId("attribution-receipt-order")
        .evaluate((el) => el.tagName);
      const arrOrderValues = await jsPage.getByTestId("attribution-receipt-order")
        .evaluate((el) => [...el.options].map((option) => option.value).filter((v) => v !== ""));
      check(strOrderTag === "SELECT" &&
        arrOrderValues.includes(jsInfo.receipt_order_a_id) &&
        arrOrderValues.includes(jsInfo.receipt_order_b_id),
        "candidate order is chosen only from server-issued revision orders");

      // Nobody has accepted anything yet: the UI must stay candidate-only.
      check((await jsPage.getByTestId("episode-attribution-overlay").count()) === 0,
        "before acceptance the current detail exposes no normalized/overlay badge");
      check((await apiJson(`/v1/collection-tasks/${strReceiptTask}`, strReceiptProject))
        .counts.qualified_count === 0,
        "before acceptance the server still counts zero");

      // Hypothetical wrong choice A: a real issued ref, but not the evidence pin.
      await jsPage.getByTestId("attribution-record-id").fill("attribution-browser-receipt-a");
      await jsPage.getByTestId("attribution-reason")
        .fill("浏览器验收：错误上报的 A 单不应被当作实际执行单");
      check(await jsPage.getByTestId("attribution-submit").isEnabled(),
        "receipt resolve submit is enabled for the refused A candidate");
      await jsPage.getByTestId("attribution-submit").click();
      await jsPage.getByRole("alertdialog").getByRole("button", { name: "记录纠正" }).click();
      await jsPage.getByText(/409 support_pin_missing：/).first().waitFor();
      await saveSection("04-receipt-a-refused-section.png");
      await saveViewport("04-receipt-a-refused-viewport.png");

      const jsR2AfterA = await apiJson(
        `/v1/collection-tasks/${strReceiptTask}`, strReceiptProject);
      check(jsR2AfterA.counts.qualified_count === 0,
        "refused A attempt does not change the qualified count");
      const jsEventsAfterA = await apiJson(
        `/v1/collection-tasks/${strReceiptTask}/assignment-differences?limit=200`,
        strReceiptProject);
      check((jsEventsAfterA.items || []).every((item) =>
        item.record_id !== "attribution-browser-receipt-a"),
        "refused A attempt stores no attribution event");
      check(await apiText(strReturnPath, strReceiptProject) === strReturnBefore,
        "refused A attempt leaves the immutable reported receipt bytes untouched");

      const jsPostAFound = findCorrectionPost("attribution-browser-receipt-a");
      check(jsPostAFound !== null, "A attempt reached attribution-corrections");
      const jsPostA = jsPostAFound ?? {};
      check(sameFixedRef(jsPostA.review?.resolved_task_ref, jsR1Before.ref) &&
        sameFixedRef(jsPostA.review?.resolved_order_ref, jsOrderA?.ref) &&
        sameFixedRef(jsPostA.review?.credit_task_ref, jsR2Before.ref),
        "A attempt submits only server-issued r1/A refs and current r2 credit");
      check(!("actual" in jsPostA) && !("actual" in (jsPostA.review ?? {})) &&
        !("support_pins" in jsPostA),
        "A attempt does not self-supply actual facts or support pins");
      check(jsPostA.subject?.kind === "receipt_item" &&
        jsPostA.subject?.transfer_id === jsInfo.receipt_transfer_id &&
        jsPostA.subject?.episode_id === jsInfo.receipt_episode_id &&
        jsPostA.subject?.item_sha256 === jsInfo.receipt_item_sha256,
        "A attempt subject is the stored receipt item identity");

      // Explicit candidate B comes from the same authorized revision GET.
      await jsPage.getByTestId("attribution-receipt-order")
        .selectOption(jsInfo.receipt_order_b_id);
      await jsPage.getByTestId("attribution-original-order-ref")
        .filter({ hasText: jsInfo.receipt_order_b_id }).waitFor();
      check(!(await jsPage.getByTestId("attribution-original-order-ref").innerText())
        .includes(jsInfo.receipt_order_a_id),
        "selecting B replaces the candidate order ref; A remains only in the reported copy");
      const strReportedCandidate =
        await jsPage.getByTestId("attribution-receipt-reported").innerText();
      check(strReportedCandidate.includes(jsInfo.receipt_order_a_id) &&
        !strReportedCandidate.includes(jsInfo.receipt_order_b_id),
        "candidate B selection never rewrites the outer reported order A copy");
      check((await jsPage.getByTestId("episode-attribution-overlay").count()) === 0 &&
        (await jsPage.getByText(/合格 0 \/ 目标 2/).count()) > 0,
        "candidate B still reads as not normalized until the server accepts");
      await saveSection("05-receipt-candidate-b-section.png");
      await saveViewport("05-receipt-candidate-b-viewport.png");

      await jsPage.getByTestId("attribution-record-id").fill("attribution-browser-receipt-resolve");
      await jsPage.getByTestId("attribution-reason")
        .fill("浏览器验收：按回执证据 pin 纠正为实际执行单 B");
      check(await jsPage.getByTestId("attribution-submit").isEnabled(),
        "receipt resolve submit is enabled after choosing B");
      await jsPage.getByTestId("attribution-submit").click();
      await jsPage.getByRole("alertdialog").getByRole("button", { name: "记录纠正" }).click();
      await jsPage.locator('[role="status"]')
        .filter({ hasText: /人工归属纠正已(保存|重放)/ }).waitFor();

      const jsPostBFound = findCorrectionPost("attribution-browser-receipt-resolve");
      check(jsPostBFound !== null, "B attempt reached attribution-corrections");
      const jsPostB = jsPostBFound ?? {};
      const arrReceiptPosts = vCorrectionPosts.filter((jsBody) =>
        jsBody !== null &&
        String(jsBody.record_id || "").startsWith("attribution-browser-receipt"));
      check(arrReceiptPosts.length === 2,
        `exactly two receipt correction attempts (A refused, B accepted), got ${arrReceiptPosts.length}`);
      check(sameFixedRef(jsPostB.review?.resolved_task_ref, jsR1Before.ref) &&
        sameFixedRef(jsPostB.review?.resolved_order_ref, jsOrderB?.ref) &&
        sameFixedRef(jsPostB.review?.credit_task_ref, jsR2Before.ref),
        "accepted B attempt submits server r1 task ref, issued B ref, current r2 credit");
      check(!sameFixedRef(jsPostB.review?.resolved_order_ref, jsOrderA?.ref),
        "accepted B attempt does not submit the reported order A");
      check(!("actual" in jsPostB) && !("actual" in (jsPostB.review ?? {})) &&
        !("support_pins" in jsPostB),
        "accepted B attempt does not self-supply actual facts or support pins");

      const jsR2After = await apiJson(
        `/v1/collection-tasks/${strReceiptTask}`, strReceiptProject);
      check(jsR2After.counts.qualified_count === 1,
        `r2 qualified_count after receipt resolve is 1, got ${jsR2After.counts?.qualified_count}`);
      const arrEpisodeRows = (jsR2After.episodes || [])
        .filter((ep) => ep.episode_id === jsInfo.receipt_episode_id);
      check(arrEpisodeRows.length === 1,
        `B credited as one current row, got ${arrEpisodeRows.length}`);
      check(arrEpisodeRows[0]?.attribution_current?.status === "resolved" &&
        arrEpisodeRows[0]?.attribution_current?.record_id === "attribution-browser-receipt-resolve",
        "server current projection exposes the accepted B resolve record");
      const jsEvents = await apiJson(
        `/v1/collection-tasks/${strReceiptTask}/assignment-differences?limit=200`,
        strReceiptProject);
      const arrResolve = (jsEvents.items || []).filter((item) =>
        item.episode_id === jsInfo.receipt_episode_id && item.review?.decision === "resolve");
      check(arrResolve.length === 1,
        `receipt resolve event stored exactly once, got ${arrResolve.length}`);
      const jsResolve = arrResolve[0] || {};
      check(sameFixedRef(jsResolve.review?.resolved_order_ref, jsOrderB?.ref),
        "resolved_order_ref is the evidence order B");
      check(sameFixedRef(jsResolve.review?.resolved_task_ref, jsR1Before.ref) &&
        sameFixedRef(jsResolve.review?.credit_task_ref, jsR2Before.ref),
        "stored resolve keeps original r1 task ref and current r2 credit");
      check(jsResolve.original_reported?.execution_order_ref?.execution_order_id ===
        jsInfo.receipt_order_a_id, "event keeps reported order A as immutable audit");
      const strReturnAfter = await apiText(strReturnPath, strReceiptProject);
      check(strReturnAfter === strReturnBefore,
        "return receipt bytes unchanged after the accepted B resolve");
      const jsR1After = await apiJson(
        `/v1/collection-tasks/${strReceiptTask}?revision=1`, strReceiptProject);
      check(jsR1After.counts.qualified_count === jsInfo.receipt_r1_qualified,
        "r1 count unchanged; A is not credited");

      await jsPage.getByTestId("episode-attribution-overlay").waitFor();
      await jsPage.getByText(/合格 1 \/ 目标 2/).first().waitFor();
      await saveSection("06-receipt-resolved-section.png");
      await saveViewport("06-receipt-resolved-viewport.png");
    });

    await stage("keep readable browser evidence", async () => {
      const strSummary = path.join(kEvidenceDir, "summary.json");
      await writeFile(strSummary, JSON.stringify({
        task_id: jsInfo.task_id,
        episode_id: jsInfo.episode_id,
        order_id: jsInfo.order_id,
        closure_id: jsInfo.closure_id,
        resolve_record_id: "attribution-browser-resolve",
        no_credit_record_id: "attribution-browser-no-credit",
        receipt_task_id: jsInfo.receipt_task_id,
        receipt_episode_id: jsInfo.receipt_episode_id,
        receipt_reported_order_id: jsInfo.receipt_order_a_id,
        receipt_actual_order_id: jsInfo.receipt_order_b_id,
        receipt_refused_record_id: "attribution-browser-receipt-a",
        receipt_resolve_record_id: "attribution-browser-receipt-resolve",
        screenshots: vEvidence,
      }, null, 2) + "\n", "utf8");
      vEvidence.push(strSummary);
      for (const strPath of vEvidence) {
        const jsStat = await stat(strPath);
        const nMinBytes = strPath.endsWith(".png") ? 1024 : 100;
        check(jsStat.size > nMinBytes, `evidence readable: ${strPath} (${jsStat.size} B)`);
      }
      log(`  evidence dir: ${kEvidenceDir}`);
    });
  } finally {
    if (hBrowser) await hBrowser.close().catch(() => {});
    if (hVite) hVite.kill("SIGTERM");
    await writeFile(pathStop, "").catch(() => {});
    if (hSeed) {
      await Promise.race([
        new Promise((resolve) => hSeed.once("exit", resolve)),
        sleep(15_000),
      ]);
      if (hSeed.exitCode === null) hSeed.kill("SIGTERM");
    }
    if (!kKeep) await rm(strWorkDir, { recursive: true, force: true }).catch(() => {});
    else log(`  kept work dir: ${strWorkDir}`);
  }

  log(`\n${nPass} checks passed, ${vFailures.length} failed`);
  if (vFailures.length > 0) {
    for (const strFailure of vFailures) console.error(` - ${strFailure}`);
    process.exitCode = 1;
  }
}

async function mkdirTemp() {
  const strDir = path.join(os.tmpdir(), `sp-attribution-browser-${process.pid}-${Date.now()}`);
  await mkdir(strDir, { recursive: true });
  return strDir;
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
