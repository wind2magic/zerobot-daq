// 审核曲线 hook 的真实渲染回归（Playwright + 真实 React 18，不新增依赖）。
//
// 起因：`useReviewCurves` 把每次渲染新建的 blocked 状态对象放进 effect 依赖，effect 里又
// setState —— `schema=2` 但缺 `qc_ref` / 固定版本时自激重渲染，页面卡死。静态断言与
// "useEffect 不 setState"的源码检查都抓不住这类问题（React 的真实调度才是判据），
// 因此这里用真实 React 挂载真实 hook，并在真实 Chromium 里观察渲染次数。
//
// 判据：
//   1) 拦截态（缺 qc_ref / 缺固定版本）在固定时间窗内渲染次数有界（不死循环）；
//   2) 拦截态给出的状态是 `failed` 且带中文原因，且页面无未捕获错误；
//   3) loaded → 拦截 与 拦截 → loaded 的来回切换都能收敛，不残留旧曲线；
//   4) 页面无 React "Maximum update depth" 之类的报错。
//
// 运行：node web/test_curves_hook_render.mjs
//
// 浏览器不可用（没装 chromium-headless-shell、或离线环境）时**跳过并显式报出**，
// 与 test_code_splitting 对 dist 的口径一致：不伪造通过，也不让 `npm test` 因为
// 缺一个可选运行时依赖而整体变红。

import assert from 'node:assert/strict';
import { chromium } from 'playwright-core';
import { createServer } from 'vite';

/** 浏览器二进制缺失时返回 null 并说明原因（不是断言失败）。 */
async function launchOrSkip() {
  try {
    return await chromium.launch({ channel: 'chromium-headless-shell', args: ['--no-sandbox'] });
  } catch (err) {
    const strWhy = String(err && err.message ? err.message : err).split('\n')[0];
    console.log(`  skip 真实渲染用例：无法启动 chromium-headless-shell（${strWhy}）`);
    console.log('       本用例需要 Playwright 浏览器；缺失时按"未验证"记录，不伪造通过。');
    return null;
  }
}

const vPageErrors = [];
let nFailed = 0;
async function runCheck(strWhat, fnCheck) {
  try {
    await fnCheck();
    console.log(`  ok  ${strWhat}`);
  } catch (err) {
    nFailed += 1;
    console.error(`FAIL ${strWhat}\n      ${err && err.message ? err.message : err}`);
  }
}

const server = await createServer({ server: { host: '127.0.0.1', port: 0 }, logLevel: 'error' });
await server.listen();
const nPort = server.httpServer.address().port;
let browser = await launchOrSkip();
if (browser === null) {
  await server.close();
  process.exit(0);
}
try {
  const page = await browser.newPage({ viewport: { width: 900, height: 700 } });
  page.on('pageerror', (errPage) => vPageErrors.push(String(errPage)));
  page.on('console', (msg) => {
    if (msg.type() === 'error') vPageErrors.push(`console: ${msg.text()}`);
  });

  const strBase = `http://127.0.0.1:${nPort}/test_fixtures/curves_hook_harness.html`;
  const wait = (ms) => new Promise((r) => setTimeout(r, ms));

  /** 在某个场景下驻留 ms 毫秒，返回该场景的渲染次数与状态序列。 */
  async function observe(strScenario, ms = 400) {
    await page.goto(`${strBase}#${strScenario}`, { waitUntil: 'domcontentloaded' });
    await page.locator('[data-testid="curves-kind"]').waitFor({ timeout: 20000 });
    await wait(ms);
    return page.evaluate((strName) => ({
      nRenders: window.__probe.renders[strName] ?? 0,
      vKinds: window.__probe.kinds[strName] ?? [],
      strKind: document.querySelector('[data-testid="curves-kind"]')?.textContent ?? null,
    }), strScenario);
  }

  console.log('曲线 hook 真实渲染：拦截态不得自激重渲染');
  const jsMissingRef = await observe('blocked-missing-ref');
  await runCheck('缺 qc_ref：状态是 failed（不是无限循环后被 React 打断）', async () => {
    assert.equal(jsMissingRef.strKind, 'failed', `实际：${jsMissingRef.strKind}`);
  });
  await runCheck('缺 qc_ref：400ms 内渲染次数有界（旧实现会达到上限并报错）', async () => {
    assert.ok(jsMissingRef.nRenders < 50,
      `渲染 ${jsMissingRef.nRenders} 次（期望 < 50，旧实现会进入 setState 循环）`);
  });
  await runCheck('缺 qc_ref：状态没有反复在 failed/loading 间抖动', async () => {
    assert.deepEqual(jsMissingRef.vKinds, ['failed'], `实际序列：${JSON.stringify(jsMissingRef.vKinds)}`);
  });

  const jsNoVersion = await observe('blocked-missing-version');
  await runCheck('缺固定版本：状态是 failed 且渲染次数有界', async () => {
    assert.equal(jsNoVersion.strKind, 'failed', `实际：${jsNoVersion.strKind}`);
    assert.ok(jsNoVersion.nRenders < 50, `渲染 ${jsNoVersion.nRenders} 次`);
  });
  await runCheck('缺固定版本：状态序列只有 failed', async () => {
    assert.deepEqual(jsNoVersion.vKinds, ['failed'], `实际：${JSON.stringify(jsNoVersion.vKinds)}`);
  });

  console.log('曲线 hook 真实渲染：loaded → 拦截 不得残留旧曲线');
  await runCheck('loaded 后切成缺摘要：立刻是 failed，且不再出现 loaded', async () => {
    await page.goto(`${strBase}#loaded-then-blocked`, { waitUntil: 'domcontentloaded' });
    await page.locator('[data-testid="curves-kind"]').waitFor({ timeout: 20000 });
    // 先确认真的加载过一次（否则"没有残留"是空判据）。
    await page.waitForFunction(() => {
      const v = window.__probe.kinds['loaded-then-blocked'] ?? [];
      return v.includes('loaded');
    }, undefined, { timeout: 20000 });
    const nBefore = await page.evaluate(() => window.__probe.renders['loaded-then-blocked'] ?? 0);
    await page.evaluate(() => window.__setPhase('no-ref'));
    await wait(300);
    const jsAfter = await page.evaluate(() => ({
      strKind: document.querySelector('[data-testid="curves-kind"]')?.textContent ?? null,
      vKinds: window.__probe.kinds['loaded-then-blocked'] ?? [],
      nRenders: window.__probe.renders['loaded-then-blocked'] ?? 0,
    }));
    assert.equal(jsAfter.strKind, 'failed', `切换后实际：${jsAfter.strKind}`);
    // 关键：切换之后不得再出现 loaded（旧曲线不能重新画出来）。
    const nLoadedAt = jsAfter.vKinds.lastIndexOf('loaded');
    const nFailedAt = jsAfter.vKinds.lastIndexOf('failed');
    assert.ok(nLoadedAt < nFailedAt, `状态序列：${JSON.stringify(jsAfter.vKinds)}`);
    assert.ok(jsAfter.nRenders - nBefore < 50, `切换后渲染 ${jsAfter.nRenders - nBefore} 次`);
  });

  console.log('曲线 hook 真实渲染：拦截 → 解除拦截 能恢复且收敛');
  await runCheck('缺摘要 → 补全身份：状态从 failed 收敛到 loaded', async () => {
    await page.goto(`${strBase}#blocked-then-loaded`, { waitUntil: 'domcontentloaded' });
    await page.locator('[data-testid="curves-kind"]').waitFor({ timeout: 20000 });
    await wait(200);
    const jsBefore = await page.evaluate(() => ({
      strKind: document.querySelector('[data-testid="curves-kind"]')?.textContent ?? null,
      nRenders: window.__probe.renders['blocked-then-loaded'] ?? 0,
    }));
    assert.equal(jsBefore.strKind, 'failed', `解除前实际：${jsBefore.strKind}`);
    await page.evaluate(() => window.__setPhase('loaded'));
    await page.waitForFunction(
      () => document.querySelector('[data-testid="curves-kind"]')?.textContent === 'loaded',
      undefined, { timeout: 20000 });
    await wait(300);
    const jsAfter = await page.evaluate(() => ({
      strKind: document.querySelector('[data-testid="curves-kind"]')?.textContent ?? null,
      nRenders: window.__probe.renders['blocked-then-loaded'] ?? 0,
      vKinds: window.__probe.kinds['blocked-then-loaded'] ?? [],
    }));
    assert.equal(jsAfter.strKind, 'loaded', `解除后实际：${jsAfter.strKind}`);
    assert.ok(jsAfter.nRenders - jsBefore.nRenders < 50,
      `解除后渲染 ${jsAfter.nRenders - jsBefore.nRenders} 次`);
  });

  console.log('曲线 hook 真实渲染：无未捕获错误 / 无 React 深度更新告警');
  await runCheck('页面与运行时错误为空', async () => {
    const vProbeErrors = await page.evaluate(() => window.__probe.errors ?? []);
    const vAll = [...vPageErrors, ...vProbeErrors];
    const vBad = vAll.filter((strText) => /Maximum update depth|Too many re-renders/i.test(strText));
    assert.deepEqual(vBad, [], `出现无限更新错误：${vBad.join(' | ')}`);
    assert.deepEqual(vAll, [], `出现错误：${vAll.join(' | ')}`);
  });
} finally {
  await browser?.close();
  await server.close();
}

if (nFailed > 0) {
  console.error(`\n${nFailed} 项失败`);
  process.exit(1);
}
console.log('\nok 曲线 hook 真实渲染回归通过');
