// 真实 Chromium + API 契约桩：创建任务、跨页轮询、成功文件与失败详情。
// 不执行 Worker，不作为现场 HDF5 转换验收。
import { strict as assert } from "node:assert";
import { chromium } from "playwright-core";
import { createServer } from "vite";
import { fileURLToPath } from "node:url";

const kProject = "1".repeat(32);
const kSource = "2".repeat(32);
const kResult = "3".repeat(32);
const kTask = "f".repeat(32);
const kError = "HDF5 observations/timestamps missing: " + "camera alignment failed; ".repeat(30);
const kVersion = { package_id: kResult, version: 1, latest_version: 1, state: "PUBLISHED",
  expected_parent_version: 0, source: { package_id: kSource, version: 1 } };
const kHeadTasks = Array.from({ length: 200 }, (_, nIndex) => ({
  task_id: nIndex.toString(16).padStart(32, "0"), state: "SUCCEEDED", progress: 100,
  created_at: "2026-10-22T00:00:00Z",
}));
const kServer = await createServer({ root: fileURLToPath(new URL(".", import.meta.url)),
  server: { host: "127.0.0.1", port: 0 }, logLevel: "error" });
let hBrowser;
let hPage;
const vPageErrors = [];
const vUnexpected = [];
try {
  await kServer.listen();
  hBrowser = await chromium.launch({ channel: "chromium-headless-shell", args: ["--no-sandbox"] });
  const page = await hBrowser.newPage();
  hPage = page;
  let jsTask = null;
  let nDetailCalls = 0;
  page.on("pageerror", (err) => vPageErrors.push(String(err)));
  await page.route("**/v1/**", async (route) => {
    const request = route.request();
    const url = new URL(request.url());
    const strPath = url.pathname;
    const json = (jsBody, nStatus = 200) => route.fulfill({ status: nStatus,
      contentType: "application/json", body: JSON.stringify(jsBody) });
    if (strPath === "/v1/auth/session") return json({
      user: { id: "4".repeat(32), username: "tester", display_name: "测试员" },
      projects: [{ project_id: kProject, name: "转换回归", can_write: true }],
      current_project_id: kProject, csrf_token: "test-csrf",
      expires_at: new Date(Date.now() + 900000).toISOString(),
    });
    if (strPath === "/v1/packages") return json({ items: [{
      package_id: kSource, version: 1, latest_version: 1, name: "episode.hdf5", kind: "raw", tags: {},
    }], next_cursor: null });
    if (strPath === `/v1/packages/${kSource}/versions`) return json({ items: [{
      ...kVersion, package_id: kSource, source: null,
    }], next_cursor: null, latest_version: 1 });
    if (strPath === `/v1/packages/${kResult}/versions`) return json({
      items: [kVersion], next_cursor: null, latest_version: 1,
    });
    if (strPath === `/v1/packages/${kResult}/versions/1`) return json({ ...kVersion, manifest: {
      metadata: { tags: { converted_by: "hdf5-to-lerobot-v3@1.0.0" } },
      entries: [{ path: "data/chunk-000/file-000.parquet", role: "data", blob_id: "5".repeat(32), size: 1024 }],
    } });
    if (strPath === "/v1/conversions" && request.method() === "POST") {
      const body = request.postDataJSON();
      assert.equal(body.converter, "hdf5-to-lerobot-v3");
      jsTask ??= { task_id: kTask, state: "QUEUED", progress: 0,
        source_package_id: kSource, source_version: 1, created_at: "2026-10-23T10:00:00Z" };
      // 真实后端的幂等重放保留初次创建响应；详情才是最新状态。
      return json({ ...jsTask, state: "QUEUED", progress: 0, error: null,
        result_package_id: null, result_version: null }, 201);
    }
    if (strPath === "/v1/conversions" && request.method() === "GET") {
      // 新任务永远不在首页；必须由创建响应显示，再通过单任务接口追踪。
      const nLimit = Number(url.searchParams.get("limit") ?? 50);
      return json({ items: url.searchParams.has("cursor") ? [] : kHeadTasks.slice(0, nLimit),
        next_cursor: url.searchParams.has("cursor") ? null : "opaque-next" });
    }
    if (strPath === `/v1/conversions/${kTask}`) { nDetailCalls += 1; return json(jsTask); }
    vUnexpected.push(`${request.method()} ${strPath}`);
    return json({ error: { code: "unexpected_route", message: strPath } }, 404);
  });
  const strOrigin = `http://127.0.0.1:${kServer.httpServer.address().port}`;
  await page.context().addCookies([{ name: "sp_web_session", value: "browser-test",
    url: strOrigin, httpOnly: true, sameSite: "Strict" }]);
  await page.goto(`${strOrigin}/#/conversions`);
  await page.getByRole("combobox").nth(2).selectOption("hdf5-to-lerobot-v3");
  await page.getByRole("button", { name: "创建任务", exact: true }).click();
  const row = page.locator("tbody tr").filter({ hasText: "ffffffff" });
  await row.locator(".state").filter({ hasText: "排队中" }).waitFor();
  assert.match(await row.innerText(), /等待 Worker 领取/);
  console.log("ok 创建后立即显示首页之外的新任务及排队状态");

  jsTask = { ...jsTask, state: "RUNNING", progress: 50 };
  await row.getByText("运行中", { exact: true }).waitFor({ timeout: 10000 });
  assert.match(await row.innerText(), /转换中/);
  assert.match(await page.locator(".banner").innerText(), /运行中/);
  console.log("ok 自动轮询更新运行状态与转换阶段");
  jsTask = { ...jsTask, state: "SUCCEEDED", progress: 100, result_package_id: kResult, result_version: 1 };
  const output = row.getByRole("link", { name: "查看转换结果 v1" });
  await output.waitFor({ timeout: 10000 });
  assert.match(await page.locator(".banner").innerText(), /转换成功/);
  await output.click();
  await page.getByText("data/chunk-000/file-000.parquet", { exact: true }).waitFor();
  console.log("ok 成功结果可点击进入派生包并显示转换文件");

  jsTask = { ...jsTask, state: "FAILED", error: kError, result_package_id: null, result_version: null };
  await page.goto(`${strOrigin}/#/conversions`);
  await page.getByRole("combobox").nth(2).selectOption("hdf5-to-lerobot-v3");
  await page.getByRole("button", { name: "创建任务", exact: true }).click();
  // 重放模拟既有失败任务，失败详情必须可读；不代表自动重试转换。
  jsTask = { ...jsTask, state: "FAILED", error: kError };
  await row.getByText("转换失败", { exact: true }).waitFor({ timeout: 10000 });
  assert.match(await page.locator(".banner").innerText(), /转换失败/);
  await row.locator("summary").click();
  assert.equal(await row.locator("details p").textContent(), kError);
  assert.equal(await row.locator("details").getAttribute("open"), "");
  assert.equal(await row.getByRole("link", { name: /查看转换结果/ }).count(), 0);
  assert.ok(nDetailCalls >= 2);
  assert.deepEqual(vPageErrors, []);
  assert.deepEqual(vUnexpected, []);
  console.log("ok 失败任务显示完整可展开原因，无成功结果入口；浏览器无异常");
} catch (err) {
  console.error({ pageErrors: vPageErrors, unexpected: vUnexpected,
    body: (await hPage?.locator("body").innerText())?.slice(0, 2500) });
  throw err;
} finally {
  await hBrowser?.close();
  await kServer.close();
}
