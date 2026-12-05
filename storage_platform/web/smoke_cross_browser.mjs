// 跨浏览器 / 移动端冒烟：Chromium（桌面 + 移动触摸）必须实跑；Firefox/WebKit 缺失时
// 打印明确的 SKIP 并以 0 退出，`--require` 时改为 exit 2。
//
// 为什么不是"三浏览器都必须跑"：本机（以及多数只装了 chromium-headless-shell 的开发机/CI）
// 没有 Firefox/WebKit 的可执行文件。缺浏览器是**环境**事实，不是被测行为；把它伪装成失败
// 只会让这条冒烟在每台机器上红一片。需要硬门槛的流水线用 --require，让缺失变成 exit 2。
//
// 每个可用浏览器都跑：登录页（label/键盘 Tab/错误 role=alert）+ 包列表（表格渲染、无横向
// 溢出、键盘可达、焦点可见）。Chromium 另外跑移动触摸（hasTouch + isMobile, 390×844）：
// (pointer: coarse) 生效、抽屉可打开、表格与操作列可用。
// 不依赖 File System Access：非 Chromium 只在"目录选择不可用"的降级路径下验证页面仍可用，
// 绝不点击"选择下载目录"。
//
// 运行：cd web && node smoke_cross_browser.mjs [--require[=firefox,webkit]] [--json=<path>]
// 退出码：0 全部可用浏览器通过（含 SKIP）；1 有浏览器实跑失败或 Chromium 不可用；
//         2 --require 指定的浏览器缺失。

import { existsSync, writeFileSync } from 'node:fs';
import { resolve } from 'node:path';
import { fileURLToPath } from 'node:url';
import { chromium, firefox, webkit } from 'playwright-core';
import { createServer } from 'vite';

const kWebRoot = fileURLToPath(new URL('.', import.meta.url));
const kProject = '1'.repeat(32);
const kUser = '2'.repeat(32);
const kPkg = '3'.repeat(32);

const strRequireArg = process.argv.find((s) => s === '--require' || s.startsWith('--require='));
const kArgJson = process.argv.find((s) => s.startsWith('--json='))?.slice('--json='.length);
const vRequire = strRequireArg === undefined
  ? []
  : (strRequireArg.includes('=') && strRequireArg.split('=')[1] !== ''
      ? strRequireArg.split('=')[1].split(',')
      // 裸 --require：三浏览器全部必须有
      : ['chromium', 'firefox', 'webkit']);
const vSkip = [];
const vResults = [];

const vPackages = [
  { package_id: kPkg, name: '跨浏览器包', kind: 'raw', version: 2, latest_version: 2,
    entry_count: 42, device: 'ur5e-01', task: 'pick-and-place',
    captured_at: '2026-09-21T08:15:00Z', published_at: '2026-09-21T09:00:00Z',
    state: 'PUBLISHED', tags: { scene: 'warehouse' } },
];

// ---------------------------------------------------------------------------
// 契约桩：登录态与未登录态各一套。
// ---------------------------------------------------------------------------
async function attachStub(page, strMode) {
  await page.route('**/v1/**', async (route) => {
    const request = route.request();
    const url = new URL(request.url());
    const strPath = url.pathname;
    const strMethod = request.method();
    const json = (jsBody, nStatus = 200) => route.fulfill({
      status: nStatus, contentType: 'application/json', body: JSON.stringify(jsBody),
    });
    if (strPath === '/v1/auth/session' && strMethod === 'GET') {
      if (strMode === 'anonymous') {
        return json({ error: { code: 'unauthorized', message: '未登录' } }, 401);
      }
      return json({
        user: { id: kUser, username: 'tester', display_name: '测试员', admin: false },
        projects: [{
          project_id: kProject, name: '测试项目', can_write: true,
          permissions: ['data.read', 'data.manage', 'data.convert', 'annotation.edit',
            'quality.review'],
        }],
        current_project_id: kProject, csrf_token: 'csrf-xb',
        expires_at: new Date(Date.now() + 900_000).toISOString(),
      });
    }
    if (strPath === '/v1/auth/login' && strMethod === 'POST') {
      return json({ error: { code: 'invalid_credentials', message: '账号或密码不正确' } }, 401);
    }
    if (strPath.startsWith('/v1/auth/')) {
      return json({ current_project_id: kProject, projects: [], csrf_token: 'csrf-xb' });
    }
    if (strPath === '/v1/packages' && strMethod === 'GET') {
      return json({ items: vPackages, next_cursor: null });
    }
    if (/^\/v1\/packages\/[^/]+\/versions\/\d+$/.test(strPath)) {
      return json({ package_id: kPkg, version: 2, latest_version: 2, state: 'PUBLISHED',
        published_at: '2026-09-21T09:00:00Z', manifest: { metadata: {}, entries: [] } });
    }
    if (strPath === '/v1/quality/capability') return json({ enabled: false, command_version: 7 });
    if (strPath === '/v1/summary') return json({ packages: 1, versions: 1, bytes: 1024 });
    return json({ error: { code: 'unexpected_route', message: `${strMethod} ${strPath}` } }, 404);
  });
}

async function newPage(browser, strOrigin, strMode, jsViewport) {
  const context = await browser.newContext({ viewport: jsViewport });
  const page = await context.newPage();
  await page.context().addCookies([{
    name: 'sp_web_session', value: 'xb-session', url: strOrigin,
    httpOnly: true, sameSite: 'Strict',
  }]);
  await attachStub(page, strMode);
  return { page, context };
}

const kCheck = (strName, fnCheck) => ({ strName, fnCheck });

// 登录页：可访问名称、键盘 Tab 顺序、错误 role=alert、aria-invalid。
const kLoginChecks = [
  kCheck('登录页有主标题与两个带 label 的输入框', async (page) => {
    await page.getByRole('heading', { level: 1 }).first().waitFor({ timeout: 20_000 });
    const vLabels = await page.evaluate(() => [...document.querySelectorAll('input')]
      .map((el) => ({ type: el.type, labels: el.labels?.length ?? 0 })));
    if (vLabels.length < 2) throw new Error(`登录表单输入框只有 ${vLabels.length} 个`);
    if (vLabels.some((js) => js.labels === 0)) {
      throw new Error('存在没有 label 关联的登录输入框');
    }
  }),
  kCheck('键盘 Tab 可在登录表单内移动且焦点不丢到 body', async (page) => {
    await page.locator('input[autocomplete="username"]').focus();
    const vSeen = [];
    for (let nStep = 0; nStep < 4; nStep += 1) {
      await page.keyboard.press('Tab');
      vSeen.push(await page.evaluate(() => ({
        tag: document.activeElement?.tagName ?? '',
        type: document.activeElement?.getAttribute('type') ?? '',
      })));
    }
    // 走到页面最后一个可聚焦元素后，Tab 会离开文档（无头浏览器里 activeElement 变 body），
    // 这是正常的浏览器行为；只要在离开之前按顺序经过了密码框与按钮即可。
    const nBody = vSeen.findIndex((js) => js.tag === 'BODY');
    const vInside = nBody === -1 ? vSeen : vSeen.slice(0, nBody);
    if (!vInside.some((js) => js.type === 'password')) {
      throw new Error(`Tab 未经过密码框：${JSON.stringify(vSeen)}`);
    }
    if (!vInside.some((js) => js.tag === 'BUTTON')) {
      throw new Error(`Tab 未经过任何按钮：${JSON.stringify(vSeen)}`);
    }
  }),
  kCheck('登录失败显示 role=alert 并标记 aria-invalid', async (page) => {
    await page.locator('input[autocomplete="username"]').fill('tester');
    await page.locator('input[type="password"]').fill('wrong');
    await page.getByRole('button', { name: '登录', exact: true }).click();
    await page.waitForSelector('#login-error[role="alert"]', { timeout: 10_000 });
    const strInvalid = await page.locator('input[type="password"]').getAttribute('aria-invalid');
    if (strInvalid !== 'true') throw new Error(`密码框 aria-invalid=${strInvalid}`);
  }),
];

// 包列表：表格渲染、无横向溢出、键盘可达、焦点可见、不依赖 File System Access。
const kListChecks = [
  kCheck('包列表渲染表格行', async (page) => {
    await page.waitForSelector('table.package-table tbody tr', { timeout: 20_000 });
    const nRows = await page.locator('table.package-table tbody tr').count();
    if (nRows < 1) throw new Error(`表格没有数据行（${nRows}）`);
  }),
  kCheck('页面没有横向溢出视口', async (page) => {
    const js = await page.evaluate(() => ({
      scrollWidth: document.scrollingElement.scrollWidth,
      innerWidth: window.innerWidth,
    }));
    if (js.scrollWidth > js.innerWidth + 1) {
      throw new Error(`横向溢出：scrollWidth=${js.scrollWidth} > ${js.innerWidth}`);
    }
  }),
  kCheck('操作列可见且宽度可用', async (page) => {
    const js = await page.evaluate(() => {
      const elTable = document.querySelector('table.package-table');
      const elScroll = elTable?.closest('.table-scroll') ?? elTable?.parentElement;
      const elCell = elTable?.querySelector('tbody tr td.col-actions') ?? null;
      if (elCell === null || elScroll === null) return { ok: false, reason: 'missing' };
      elScroll.scrollLeft = elScroll.scrollWidth;
      const rect = elCell.getBoundingClientRect();
      const box = elScroll.getBoundingClientRect();
      const ok = rect.width >= 24 && rect.right > box.left + 1 && rect.left < box.right - 1;
      elScroll.scrollLeft = 0;
      return { ok, width: Math.round(rect.width) };
    });
    if (!js.ok) throw new Error(`操作列不可用：${JSON.stringify(js)}`);
  }),
  kCheck('键盘可聚焦查询按钮且焦点指示可见', async (page) => {
    const js = await page.evaluate(() => {
      const elButton = [...document.querySelectorAll('button')]
        .find((el) => (el.textContent ?? '').trim() === '查询');
      if (elButton === undefined) return { found: false };
      elButton.setAttribute('data-xb-focus', '1');
      elButton.focus();
      const jsStyle = getComputedStyle(elButton);
      return {
        found: true,
        tag: document.activeElement?.tagName ?? '',
        outlineStyle: jsStyle.outlineStyle,
        outlineWidth: Number.parseFloat(jsStyle.outlineWidth),
        shadow: jsStyle.boxShadow,
      };
    });
    if (!js.found) throw new Error('找不到「查询」按钮');
    if (js.tag !== 'BUTTON') throw new Error(`聚焦后 activeElement=${js.tag}`);
    const bOutline = js.outlineStyle !== 'none' && js.outlineWidth > 0;
    const bShadow = js.shadow !== 'none' && js.shadow !== '';
    if (!bOutline && !bShadow) throw new Error('查询按钮聚焦后没有可见焦点指示');
  }),
  kCheck('非 Chromium 不依赖目录写入能力（页面仍可用）', async (page) => {
    const js = await page.evaluate(() => ({
      directoryPicker: typeof window.showDirectoryPicker,
      savePicker: typeof window.showSaveFilePicker,
      hasChooseDirButton: [...document.querySelectorAll('button')]
        .some((el) => (el.textContent ?? '').trim() === '选择下载目录'),
    }));
    // 本检查只在缺少 File System Access 时生效：页面不得据此渲染失败或隐藏列表。
    if (js.directoryPicker !== 'undefined') return;
    if (js.hasChooseDirButton) throw new Error('缺少目录写入能力却渲染了「选择下载目录」');
    const nRows = await page.locator('table.package-table tbody tr').count();
    if (nRows < 1) throw new Error('缺少目录写入能力时列表为空（不应依赖该能力）');
  }),
];

// 移动触摸（仅 Chromium）：coarse pointer、表格可用、抽屉可开合。
const kMobileChecks = [
  kCheck('移动仿真下 (pointer: coarse) 生效', async (page) => {
    const bCoarse = await page.evaluate(() => matchMedia('(pointer: coarse)').matches);
    if (!bCoarse) throw new Error('hasTouch/isMobile 未让 pointer: coarse 生效');
  }),
  kCheck('移动端表格与操作列仍可用', async (page) => {
    await page.waitForSelector('table.package-table tbody tr', { timeout: 20_000 });
    const js = await page.evaluate(() => {
      const elTable = document.querySelector('table.package-table');
      const elCell = elTable?.querySelector('tbody tr td.col-actions') ?? null;
      if (elCell === null) return { ok: false };
      const rect = elCell.getBoundingClientRect();
      return { ok: rect.width >= 24, width: Math.round(rect.width) };
    });
    if (!js.ok) throw new Error(`移动端操作列不可用：${JSON.stringify(js)}`);
    const jsOverflow = await page.evaluate(() => ({
      scrollWidth: document.scrollingElement.scrollWidth,
      innerWidth: window.innerWidth,
    }));
    if (jsOverflow.scrollWidth > jsOverflow.innerWidth + 1) {
      throw new Error(`移动端横向溢出：${JSON.stringify(jsOverflow)}`);
    }
  }),
  kCheck('移动端汉堡按钮可打开抽屉并 aria-expanded 同步', async (page) => {
    const locBurger = page.getByRole('button', { name: '打开导航' });
    await locBurger.waitFor({ timeout: 10_000 });
    await locBurger.click();
    await page.waitForFunction(() => document.querySelector('nav[aria-label="主导航"]') !== null
      && document.querySelector('.sidebar')?.hasAttribute('inert') === false);
    const strExpanded = await locBurger.getAttribute('aria-expanded');
    if (strExpanded !== 'true') throw new Error(`抽屉打开后 aria-expanded=${strExpanded}`);
    await page.keyboard.press('Escape');
    await page.waitForFunction(() => document.querySelector('.sidebar')?.hasAttribute('inert') === true);
  }),
];

async function runChecks(page, strOrigin, strHash, vChecks) {
  await page.goto(`${strOrigin}/#${strHash}`);
  await page.waitForFunction(() => {
    const elRoot = document.getElementById('root');
    return elRoot !== null && elRoot.childElementCount > 0
      && !document.body.textContent.includes('正在恢复会话');
  }, null, { timeout: 25_000 });
  const vFailed = [];
  for (const jsCheck of vChecks) {
    try {
      await jsCheck.fnCheck(page);
    } catch (err) {
      vFailed.push(`${jsCheck.strName}：${err && err.message ? err.message : err}`);
    }
  }
  return vFailed;
}

// ---------------------------------------------------------------------------
// 浏览器可用性检测：先看可执行文件是否存在，再真正启动一次。
// ---------------------------------------------------------------------------
async function detectBrowser(jsSpec) {
  // 先真正启动：chromium-headless-shell 与 chromium 是两套安装，不能用
  // executablePath() 是否存在来判断（headless shell 装了、完整 chromium 没装很常见）。
  try {
    const browser = await jsSpec.launch();
    return { ok: true, browser };
  } catch (err) {
    const strPath = jsSpec.executable();
    const strMessage = String(err && err.message ? err.message : err).split('\n')[0];
    const strReason = strPath !== '' && !existsSync(strPath)
      ? `未安装（${strPath} 不存在）`
      : `启动失败（${strMessage}）`;
    return { ok: false, reason: strReason };
  }
}

// Chromium 优先用 headless shell（本仓库既有冒烟一致），缺失时退回完整 chromium。
async function launchChromium() {
  try {
    return await chromium.launch({ channel: 'chromium-headless-shell', args: ['--no-sandbox'] });
  } catch {
    return chromium.launch({ args: ['--no-sandbox'] });
  }
}

const kBrowserSpecs = [
  {
    name: 'chromium',
    // 本仓库既有冒烟统一用 chromium-headless-shell（体积小、启动快）。
    executable: () => chromium.executablePath(),
    launch: launchChromium,
  },
  {
    name: 'firefox',
    executable: () => firefox.executablePath(),
    launch: () => firefox.launch({ args: ['--no-sandbox'] }),
  },
  {
    name: 'webkit',
    executable: () => webkit.executablePath(),
    launch: () => webkit.launch(),
  },
];

async function main() {
  const server = await createServer({
    root: kWebRoot, server: { host: '127.0.0.1', port: 0 }, logLevel: 'error',
  });
  await server.listen();
  const strOrigin = `http://127.0.0.1:${server.httpServer.address().port}`;
  let bChromiumOk = false;
  try {
    for (const jsSpec of kBrowserSpecs) {
      const jsDetect = await detectBrowser(jsSpec);
      if (!jsDetect.ok) {
        const strWhy = jsSpec.name === 'chromium'
          ? `chromium 不可用：${jsDetect.reason}`
          : `SKIP ${jsSpec.name}：${jsDetect.reason}；安装后可实跑：`
            + `npx playwright install ${jsSpec.name}`;
        console.log(strWhy);
        vSkip.push({ browser: jsSpec.name, reason: jsDetect.reason });
        continue;
      }
      const browser = jsDetect.browser;
      const jsRun = { browser: jsSpec.name, status: 'PASS', checks: 0, failed: [], skipped: [] };
      try {
        // 登录页（未登录会话）
        const { page: pageLogin, context: ctxLogin } = await newPage(
          browser, strOrigin, 'anonymous', { width: 1280, height: 800 });
        try {
          const vFailed = await runChecks(pageLogin, strOrigin, '', kLoginChecks);
          jsRun.checks += kLoginChecks.length;
          jsRun.failed.push(...vFailed);
        } finally {
          await ctxLogin.close();
        }
        // 包列表（已登录会话）
        const { page: pageList, context: ctxList } = await newPage(
          browser, strOrigin, 'session', { width: 1280, height: 800 });
        try {
          const vFailed = await runChecks(pageList, strOrigin, '/packages', kListChecks);
          jsRun.checks += kListChecks.length;
          jsRun.failed.push(...vFailed);
        } finally {
          await ctxList.close();
        }
        if (jsRun.failed.length > 0) jsRun.status = 'FAIL';
      } finally {
        await browser.close();
      }
      if (jsSpec.name === 'chromium') {
        bChromiumOk = jsRun.status === 'PASS';
        // 移动触摸：仅在 Chromium 上实跑（isMobile 只有 Chromium 支持）。
        const { browser: browserMobile, ok, reason } = await (async () => {
          try {
            return { browser: await launchChromium(), ok: true };
          } catch (err) {
            return { ok: false, reason: String(err && err.message ? err.message : err).split('\n')[0] };
          }
        })();
        const jsMobile = { browser: 'chromium-mobile', status: 'PASS', checks: 0, failed: [], skipped: [] };
        if (!ok) {
          jsMobile.status = 'SKIP';
          jsMobile.skipped.push(`移动触摸上下文启动失败：${reason}`);
          vSkip.push({ browser: 'chromium-mobile', reason });
        } else {
          try {
            const context = await browserMobile.newContext({
              viewport: { width: 390, height: 844 }, isMobile: true, hasTouch: true,
              deviceScaleFactor: 3,
            });
            const page = await context.newPage();
            await context.addCookies([{
              name: 'sp_web_session', value: 'xb-mobile', url: strOrigin,
              httpOnly: true, sameSite: 'Strict',
            }]);
            await attachStub(page, 'session');
            const vFailed = await runChecks(page, strOrigin, '/packages', kMobileChecks);
            jsMobile.checks += kMobileChecks.length;
            jsMobile.failed.push(...vFailed);
            if (jsMobile.failed.length > 0) jsMobile.status = 'FAIL';
            await context.close();
          } finally {
            await browserMobile.close();
          }
        }
        vResults.push(jsRun, jsMobile);
      } else {
        vResults.push(jsRun);
      }
    }
  } finally {
    await server.close();
  }

  for (const jsRun of vResults) {
    const strDetail = jsRun.failed.length === 0
      ? `${jsRun.checks}/${jsRun.checks} 项通过`
      : `${jsRun.checks - jsRun.failed.length}/${jsRun.checks} 项通过`;
    console.log(`${jsRun.status.padEnd(5)} ${jsRun.browser}：${strDetail}`);
    for (const strFail of jsRun.failed) console.error(`  FAIL ${strFail}`);
  }
  const vMissingRequired = vRequire.filter((strName) => !vResults.some(
    (js) => js.browser === strName || js.browser === `${strName}-mobile`));
  if (vMissingRequired.length > 0) {
    console.error(`--require 指定的浏览器不可用：${vMissingRequired.join(', ')}`);
  }
  if (kArgJson !== undefined) {
    writeFileSync(resolve(process.cwd(), kArgJson), JSON.stringify({
      generated_at: new Date().toISOString(), results: vResults, skipped: vSkip,
      required_missing: vMissingRequired,
    }, null, 2));
  }
  const jsSummary = {
    ran: vResults.map((js) => `${js.browser}:${js.status}`),
    skipped: vSkip.map((js) => `${js.browser}(${js.reason})`),
    required_missing: vMissingRequired,
  };
  console.log(JSON.stringify(jsSummary));
  if (!bChromiumOk) {
    console.error('Chromium（桌面）未通过或不可用：Chromium + 移动触摸是这条冒烟的最低要求');
    process.exitCode = 1;
    return;
  }
  if (vMissingRequired.length > 0) {
    process.exitCode = 2;
    return;
  }
  if (vResults.some((js) => js.status === 'FAIL')) {
    console.error('有浏览器实跑失败');
    process.exitCode = 1;
    return;
  }
  if (vSkip.length > 0) {
    console.log(`通过（含 ${vSkip.length} 项 SKIP：${vSkip.map((js) => js.browser).join(', ')}）；`
      + '这些浏览器未实跑，不作为通过证据');
  } else {
    console.log('通过：Chromium + 移动触摸 + Firefox + WebKit 全部实跑');
  }
}

await main();
