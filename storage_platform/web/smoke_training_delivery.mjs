// Invoked by test_training_delivery_e2e.py with a live server and real Worker outputs.
import assert from 'node:assert/strict';
import { readFile, writeFile } from 'node:fs/promises';
import path from 'node:path';
import { fileURLToPath } from 'node:url';
import { chromium } from 'playwright-core';
import { createServer } from 'vite';

const root = path.dirname(fileURLToPath(import.meta.url));
const inputPath = process.argv[2];
assert(inputPath, 'delivery fixture path required');
const input = JSON.parse(await readFile(inputPath, 'utf8'));
const password = (await readFile(input.password_file, 'utf8')).trim();
process.env.SP_API_ORIGIN = input.endpoint;
const vite = await createServer({
  root, configFile: path.join(root, 'vite.config.ts'), logLevel: 'error',
  server: { host: '127.0.0.1', port: input.ui_port, strictPort: true, proxy: {
    '/v1': { target: input.endpoint, changeOrigin: false },
    '/health': { target: input.endpoint, changeOrigin: false },
  } },
});
let browser;
let page;
const errors = [];
const history = [];
const report = { complete: false, errors, requests: history };
try {
  await vite.listen();
  browser = await chromium.launch({ channel: 'chromium-headless-shell', headless: true,
    args: ['--no-sandbox', '--disable-dev-shm-usage'] });
  page = await browser.newPage({ viewport: { width: 1440, height: 1000 }, acceptDownloads: true });
  page.setDefaultTimeout(30_000);
  page.on('pageerror', (error) => errors.push(String(error)));
  page.on('response', (response) => {
    const url = new URL(response.url());
    if (url.pathname.startsWith('/v1/')) history.push({ method: response.request().method(),
      path: url.pathname, status: response.status() });
  });
  const base = `http://127.0.0.1:${input.ui_port}`;
  await page.goto(`${base}/#/training`);
  await page.getByLabel('用户名').fill('flow-admin');
  await page.getByLabel('密码').fill(password);
  await page.getByRole('button', { name: '登录', exact: true }).click();
  await page.getByRole('heading', { name: '选择项目' }).waitFor();
  await page.getByRole('button', { name: /quality-main/ }).click();
  await page.locator('nav.side-nav').waitFor();
  await page.goto(`${base}/#/training`);
  for (const member of input.members) {
    await page.getByRole('checkbox', { name: `选择 ${member.package_id}/${member.episode_index}`, exact: true }).check();
  }
  await page.getByLabel('名称', { exact: true }).fill('real Worker browser delivery');
  await page.getByRole('button', { name: '保存选数草稿', exact: true }).click();
  await page.getByRole('heading', { name: '当前草稿' }).waitFor();
  await page.getByRole('button', { name: '冻结交付清单', exact: true }).click();
  const dialog = page.getByRole('alertdialog', { name: '冻结这份训练交付清单？' });
  await dialog.getByRole('button', { name: '冻结清单', exact: true }).click();
  await page.getByRole('heading', { name: '固定清单' }).waitFor();
  const downloadPromise = page.waitForEvent('download');
  await page.getByRole('button', { name: '下载证据包', exact: true }).click();
  const download = await downloadPromise;
  const match = /^training-([0-9a-f]{32})[.]zip$/.exec(download.suggestedFilename());
  assert(match, `unexpected delivery filename: ${download.suggestedFilename()}`);
  await download.saveAs(input.zip_path);
  assert.equal(await download.failure(), null);
  await page.reload();
  // Session restore after refresh must still expose the frozen record in the server list.
  await page.getByRole('tab', { name: '已冻结清单', exact: true }).click();
  await page.getByText('real Worker browser delivery', { exact: true }).waitFor();
  await page.screenshot({ path: input.screenshot_path, fullPage: true });
  assert.deepEqual(errors, []);
  const failures = history.filter((entry) => entry.status >= 400
    && !(entry.path === '/v1/auth/session' && entry.status === 401));
  assert.deepEqual(failures, []);
  report.complete = true;
  report.snapshot_id = match[1];
  report.zip_path = input.zip_path;
  console.log(JSON.stringify({ complete: true, snapshot_id: match[1], requests: history.length }));
} catch (error) {
  report.error = String(error?.stack ?? error);
  if (page) await page.screenshot({ path: input.screenshot_path, fullPage: true }).catch(() => {});
  throw error;
} finally {
  await writeFile(input.report_path, JSON.stringify(report, null, 2) + '\n');
  await browser?.close();
  await vite.close();
}
