// 万集队列与万条清单的浏览器取证。真实组件 + HTTP 契约桩；不测服务端延迟。
// cd web && node smoke_large_lists.mjs [--record-only]
// 计时从相应数据请求进入桩开始，包含 JSON 解析、组件更新和其余索引读取；
// 不包含 Vite 首次编译。结果输出 JSON；阈值失败默认非零，record-only 仍拒绝无效场景。
import assert from 'node:assert/strict';
import { chromium } from 'playwright-core';
import { createServer } from 'vite';

const kRecordOnly = process.argv.includes('--record-only');
const kCount = 10_000;
const kProject = '1'.repeat(32);
const kUser = '2'.repeat(32);
const kSource = '3'.repeat(32);
const kIndexBlob = 'a'.repeat(32);
const kDigest = 'b'.repeat(64);
const vUnexpected = [];
const vErrors = [];
const vPageRequests = [];
const jsTimings = { review: 0, manifest: 0 };
const vEntries = Array.from({ length: kCount }, (_, nIndex) => ({
  path: `data/${String(nIndex).padStart(5, '0')}.mcap`, role: 'raw',
  size: 1024, blob_id: 'c'.repeat(32), sha256: kDigest,
}));

async function attachStub(page) {
  await page.route('**/v1/**', async (route) => {
    const request = route.request();
    const url = new URL(request.url());
    const strPath = url.pathname;
    const json = (jsBody, nStatus = 200) => route.fulfill({
      status: nStatus, contentType: 'application/json', body: JSON.stringify(jsBody),
    });
    if (strPath.startsWith('/v1/auth/')) return json({
      user: { id: kUser, username: 'lists', display_name: '列表取证' },
      projects: [{ project_id: kProject, name: '取证项目', can_write: true }],
      current_project_id: kProject, csrf_token: 'csrf-lists',
      expires_at: new Date(Date.now() + 900_000).toISOString(),
    });
    if (request.method() === 'GET' && strPath === '/v1/packages') {
      return json({ items: [], next_cursor: null });
    }
    if (strPath === `/v1/packages/${kSource}/annotation/episodes`) {
      const nLimit = Number(url.searchParams.get('limit'));
      const nOffset = Number(url.searchParams.get('cursor') ?? 0);
      assert.equal(nLimit, 200, '队列必须有界请求一页');
      assert.ok(Number.isInteger(nOffset) && nOffset >= 0 && nOffset < kCount);
      vPageRequests.push(nOffset);
      if (!jsTimings.review) jsTimings.review = performance.now();
      return json({ items: Array.from({ length: Math.min(nLimit, kCount - nOffset) }, (_, nIndex) => ({
        episode_index: nOffset + nIndex, episode_published_version: 0, review_seq: 0,
        has_draft: false, lease: {},
      })), next_cursor: nOffset + nLimit < kCount ? String(nOffset + nLimit) : null });
    }
    if (strPath === `/v1/packages/${kSource}/versions/1/annotation`) return json({
      enabled: true, package_id: kSource, version: 1, source_version: 1, latest_version: 1,
      can_edit: true, preparation: { state: 'READY', index_blob_id: kIndexBlob },
    });
    if (strPath === `/v1/blobs/${kIndexBlob}`) return json({
      schema_version: 1, cameras: [],
      episodes: Array.from({ length: kCount }, (_, nIndex) => ({ episode_index: nIndex })),
    });
    if (strPath === `/v1/packages/${kSource}/versions`) return json({
      items: [{ package_id: kSource, version: 1, latest_version: 1, state: 'PUBLISHED',
        published_at: '2026-10-21T00:00:00Z', entry_count: kCount }], next_cursor: null,
    });
    if (strPath === `/v1/packages/${kSource}/versions/1`) {
      jsTimings.manifest = performance.now();
      return json({ package_id: kSource, version: 1, latest_version: 1, state: 'PUBLISHED',
        manifest: { entries: vEntries }, metadata: {} });
    }
    if (strPath === '/v1/quality/capability') return json({ enabled: false, command_version: 7 });
    vUnexpected.push(`${request.method()} ${strPath}`);
    return json({ error: { code: 'unexpected_route', message: strPath } }, 404);
  });
}

async function main() {
  const server = await createServer({ server: { host: '127.0.0.1', port: 0 }, logLevel: 'error' });
  let browser;
  try {
    await server.listen();
    const strOrigin = `http://127.0.0.1:${server.httpServer.address().port}`;
    browser = await chromium.launch({ channel: 'chromium-headless-shell', args: ['--no-sandbox'] });
    const page = await browser.newPage({ viewport: { width: 1440, height: 900 } });
    page.on('pageerror', (errPage) => vErrors.push(String(errPage)));
    await attachStub(page);
    await page.context().addCookies([{ name: 'sp_web_session', value: 'lists-session',
      url: strOrigin, httpOnly: true, sameSite: 'Strict' }]);
    await page.goto(`${strOrigin}/#/review/${kSource}/1`);
    await page.waitForFunction(() => document.querySelectorAll('.review-row').length > 0 &&
      !document.querySelector('main')?.textContent.includes('读取队列…'));
    const nReviewMs = performance.now() - jsTimings.review;
    assert.ok(jsTimings.review > 0, '队列取证请求未生效');
    const nReviewNodes = await page.locator('*').count();
    assert.deepEqual([...new Set(vPageRequests)], [0], '首屏不得拉取其余49页');
    assert.ok(await page.locator('.review-row').count() <= 24, '窗口最多24行');
    await page.locator('.review-viewport').evaluate((el) => { el.scrollTop = el.scrollHeight; });
    await page.locator('.review-row').filter({ hasText: '#199' }).waitFor();
    await page.getByRole('button', { name: '下一页', exact: true }).click();
    await page.locator('.review-row').filter({ hasText: '#200' }).waitFor();
    assert.deepEqual([...new Set(vPageRequests)], [0, 200]);
    assert.equal(await page.locator('.review-viewport').evaluate((el) => el.scrollTop), 0,
      '翻页必须同时复位真实滚动容器');
    await page.getByRole('button', { name: '上一页', exact: true }).click();
    await page.locator('.review-row').filter({ hasText: '#0' }).waitFor();
    // 窄屏附加信息会换行，行高不再是桌面固定值；本页 200 集必须全部可达。
    await page.setViewportSize({ width: 390, height: 844 });
    await page.waitForFunction(() => document.querySelectorAll('.review-row').length === 200);
    assert.equal(await page.locator('.review-row').count(), 200,
      '窄屏按服务端分页呈现全部 200 行，不按错误的固定行高跳过 episode');
    const episodes = await page.locator('.review-row .col-episode').evaluateAll((cells) =>
      cells.map((cell) => Number((cell.textContent ?? '').match(/^#(\d+)/)?.[1])));
    assert.deepEqual(episodes.slice().sort((a, b) => a - b), Array.from({ length: 200 }, (_, i) => i),
      '窄屏本页 0–199 每集都应出现一次');
    await page.locator('.review-viewport').evaluate((el) => { el.scrollTop = el.scrollHeight; });
    await page.locator('.review-row').filter({ hasText: '#199' }).getByRole('button').waitFor({ state: 'visible' });
    const lastAction = await page.locator('.review-row').filter({ hasText: '#199' }).getByRole('button').boundingBox();
    const viewport = await page.locator('.review-viewport').boundingBox();
    assert.ok(lastAction && viewport && lastAction.y >= viewport.y - 1 &&
      lastAction.y + lastAction.height <= viewport.y + viewport.height + 1,
      '滚动到底部后最后一集的操作按钮完整进入队列视口');
    await page.setViewportSize({ width: 1280, height: 900 });
    await page.waitForFunction(() => document.querySelectorAll('.review-row').length <= 24);
    assert.deepEqual([...new Set(vPageRequests)], [0, 200]);

    await page.evaluate((strHash) => { window.location.hash = strHash; }, `/package/${kSource}`);
    const locRows = page.locator('.timeline table tbody tr');
    await locRows.filter({ hasText: 'data/00000.mcap' }).waitFor();
    const nManifestMs = performance.now() - jsTimings.manifest;
    assert.ok(jsTimings.manifest > 0, '清单取证请求未生效');
    assert.equal(await locRows.count(), 100, '万条清单一次仅挂载100行');
    await page.getByRole('button', { name: '下一页', exact: true }).click();
    await locRows.filter({ hasText: 'data/00100.mcap' }).waitFor();
    assert.equal(await locRows.count(), 100);
    await page.getByRole('button', { name: 'v1', exact: true }).click();
    assert.equal(await locRows.count(), 0, '折叠版本必须卸载清单DOM');
    assert.deepEqual(vUnexpected, []);
    assert.deepEqual(vErrors, []);
    const jsResult = { fixture_count: kCount, review_first_ms: nReviewMs,
      review_dom_nodes: nReviewNodes, manifest_open_ms: nManifestMs,
      limits: { first_ms_less_than: 1000, review_dom_less_than: 2000 } };
    console.log(JSON.stringify(jsResult));
    if (nReviewMs >= 1000 || nReviewNodes >= 2000 || nManifestMs >= 1000) {
      console.error('列表性能超阈值；保留原始JSON与浏览器/硬件信息');
      if (!kRecordOnly) process.exitCode = 1;
    }
  } finally {
    await browser?.close();
    await server.close();
  }
}

await main();
