// prefers-reduced-motion 的**计算样式**冒烟（P1-9 ⑤；batch5 spec :485）。
//
// 静态扫描（test_batch5_styles.mjs）只能证明规则写进了文件；本冒烟在真实
// chromium-headless-shell 里用 page.emulateMedia({ reducedMotion: 'reduce' }) 打开标注
// 工作台，读关键动效元素的**计算样式**，断言 web/src/styles.css 顶注承诺的降级真的生效：
//   ① 全局：没有任何元素（含其 ::before/::after）还在跑 animation（animation-name: none），
//      也没有非 0 过渡时长——唯一放行的是 tokens.css 明确保留的「纯 opacity 淡入」白名单
//      （.card/.banner/.settings/.accordion/.entry/table.list tbody tr，且只允许 opacity）；
//   ② 事件轨道的事件块 .event：transition-duration 0s、animation-name none
//      （annotation.css 的 .event/.cam 降级）；
//   ③ 抽屉（.sidebar，≤900px）：不做位移（transform: none）、过渡 0s，靠 opacity 显隐
//      （shell.css「抽屉改用淡入淡出，不做位移」）；
//   ④ 按钮 :active：真实按下（pointer down）后 transform 保持 none、过渡时长 0s
//      （tokens.css「减弱动态下按钮不再缩放」）。
//
// 判别性（避免"没测到也算通过"）：同一批读取在**未**模拟 reduced-motion 的对照页上必须读到
// 相反结果（.nav-indicator 过渡 0.22s、窄屏抽屉 translateX(-100%)、按钮 scale(0.97)+0.1s）。
// 若 emulateMedia 被忽略、或有人把 !important 降级规则改坏，对照页/降级页至少一侧失败。
//
// 运行：cd web && node smoke_reduced_motion.mjs
// 退出码：0＝全部通过；1＝有断言失败。

import { strict as assert } from 'node:assert';
import { chromium } from 'playwright-core';
import { createServer } from 'vite';

const kProject = '1'.repeat(32);
const kUser = '2'.repeat(32);
const kSource = '3'.repeat(32);
const kBlobPreviewIndex = 'a'.repeat(32);

let nPass = 0;
let nFail = 0;
const vFailures = [];
const vErrors = [];
const vUnexpected = [];

// WSL 的无头 Chromium 偶发把 dev server 的模块请求报成网络级失败（虚拟网卡抖动），
// 表现是整页一个元素都没有。这是环境故障而非被测行为：只在浏览器真的报了这类失败时
// 重试一次页面加载；应用层断言仍原样失败，判别力不受影响。
let bNetFlake = false;
const reNetFlake =
  /ERR_NETWORK_CHANGED|ERR_CONNECTION_RESET|ERR_CONNECTION_CLOSED|ERR_NETWORK_ACCESS_DENIED/;

const jsPreviewIndex = {
  schema_version: 1, cameras: [],
  episodes: [{ episode_index: 0, frame_count: 3, duration_us: 3000000,
    frame_timestamps_us: [0, 1000000, 2000000], cameras: {}, camera_durations_us: {} }],
};
const jsAnnotationStatus = {
  enabled: true, package_id: kSource, version: 1, source_version: 1, latest_version: 1,
  can_edit: true,
  preparation: { state: 'READY', progress: 100, preview_package_id: null, preview_version: 0,
                 index_blob_id: kBlobPreviewIndex },
};

// tokens.css 在减弱动态下唯一保留的动效：纯 opacity 淡入白名单（只许 opacity）。
const kOpacityOnlyAllowList =
  '.card, .banner, .settings, .accordion, .entry, table.list tbody tr';

async function attachStub(page) {
  await page.route('**/v1/**', async (route) => {
    const request = route.request();
    const url = new URL(request.url());
    const strPath = url.pathname;
    const strMethod = request.method();
    const json = (jsBody, nStatus = 200) =>
      route.fulfill({ status: nStatus, contentType: 'application/json', body: JSON.stringify(jsBody) });
    if (strPath.startsWith('/v1/auth/')) {
      return json({ user: { id: kUser, username: 'tester', display_name: '测试员' },
        projects: [{ project_id: kProject, name: '测试项目', can_write: true }],
        current_project_id: kProject, csrf_token: 'csrf-1',
        expires_at: new Date(Date.now() + 900000).toISOString() });
    }
    if (strPath === '/v1/packages' && strMethod === 'GET') return json({ items: [], next_cursor: null });
    if (/^\/v1\/packages\/[^/]+\/annotation\/episodes$/.test(strPath) && strMethod === 'GET') {
      return json({ items: [], next_cursor: null });
    }
    if (/^\/v1\/packages\/[^/]+\/versions\/(\d+)\/annotation$/.test(strPath) && strMethod === 'GET') {
      return json(jsAnnotationStatus);
    }
    if (/^\/v1\/packages\/[^/]+\/versions\/(\d+)\/annotation\/episodes\/\d+$/.test(strPath) &&
        strMethod === 'GET') {
      return json({ package_id: kSource, version: 1, episode_index: 0, published_version: 0,
                    lease: {}, episode: null, events: [] });
    }
    if (strPath === '/v1/annotation-labels' && strMethod === 'GET') {
      return json({ revision: 1, labels: [
        { label_id: 'L1', name: '抓起', color: '#0069d8', active: true },
      ] });
    }
    if (/^\/v1\/packages\/[^/]+\/annotation\/episodes\/(\d+)\/claim$/.test(strPath) &&
        strMethod === 'POST') {
      // 领取后草稿里有一个区间事件 → 时间轴上出现可读计算样式的事件块（.event）。
      return json({ lease_token: 'lease-1', expires_at: new Date(Date.now() + 900000).toISOString(),
        lease_remaining_ms: 900000, draft_revision: 0, episode_published_version: 0, episode: null,
        draft: [{ event_id: 'e1', kind: 'interval', label_id: 'L1', start_us: 0, end_us: 1000000 }] });
    }
    if (strPath.endsWith('/claim') && strMethod === 'DELETE') return route.fulfill({ status: 204, body: '' });
    if (strPath.endsWith('/claim/renew') && strMethod === 'POST') {
      return json({ expires_at: new Date(Date.now() + 900000).toISOString(), lease_remaining_ms: 900000 });
    }
    if (/\/draft$/.test(strPath) && strMethod === 'PUT') {
      return json({ draft_revision: 1, saved_at: new Date().toISOString() });
    }
    const mBlob = /^\/v1\/blobs\/([^/]+)$/.exec(strPath);
    if (mBlob !== null && strMethod === 'GET') {
      if (mBlob[1] === kBlobPreviewIndex) return json(jsPreviewIndex);
      return json({});
    }
    if (/^\/v1\/annotation-previews\//.test(strPath) && strMethod === 'GET') {
      return route.fulfill({ status: 200, contentType: 'video/mp4', body: '' });
    }
    if (strPath === `/v1/packages/${kSource}/versions/1/annotation/preview`) {
      return json({ ...jsPreviewIndex, package_id: kSource, version: 1, source_version: 1,
        episodes: jsPreviewIndex.episodes.map(({ frame_timestamps_us, ...rest }) => rest) });
    }
    const mPreviewEpisode = /^\/v1\/packages\/[^/]+\/versions\/\d+\/annotation\/episodes\/(\d+)\/preview$/.exec(strPath);
    if (mPreviewEpisode !== null) {
      const nEpisode = Number(mPreviewEpisode[1]);
      return json({ package_id: kSource, version: 1, source_version: 1,
        episode: jsPreviewIndex.episodes.find((jsItem) => jsItem.episode_index === nEpisode) ?? null });
    }
    if (strPath === '/v1/quality/capability') return json({ enabled: false, command_version: 7 });
    // 侧栏/顶栏挂载时会探测采集任务能力；本冒烟不测该功能，回 enabled:false 即可。
    if (strPath === '/v1/collection-tasks/capability' && strMethod === 'GET') {
      return json({ enabled: false });
    }
    // AI 设置页挂载时探测能力；本冒烟不测该功能，回 enabled:false 即可。
    if (strPath === '/v1/ai/capability' && strMethod === 'GET') {
      return json({ enabled: false });
    }
    if (/^\/v1\/packages\/[^/]+\/annotation\/episodes\/\d+\/reviews$/.test(strPath) &&
        strMethod === 'GET') {
      return json({ items: [], next_cursor: null });
    }
    vUnexpected.push(`${strMethod} ${strPath}`);
    return json({ error: { code: 'unexpected_route', message: strPath } }, 404);
  });
}

function ok(strName) {
  nPass += 1;
  console.log(`ok ${strName}`);
}

async function runCheck(strName, fnRun) {
  try {
    await fnRun();
    ok(strName);
  } catch (err) {
    nFail += 1;
    vFailures.push(strName);
    console.error(`FAIL ${strName}`);
    console.error(`  ${err && err.stack ? String(err.stack).split('\n').slice(0, 10).join('\n  ') : String(err)}`);
  }
}

// 读整页的计算样式违规：没有任何元素还在跑动画；除白名单外没有非 0 过渡时长。
// 伪元素一并检查（全局规则的 `*::before`/`*::after` 就是为此而写）。
async function sweepComputed(page) {
  return page.evaluate((strAllowList) => {
    const vAnim = [];
    const vTransition = [];
    const bZero = (strDur) => strDur === '0s' || strDur === '0ms';
    const vDur = (strDurations) => strDurations.split(',').map((s) => s.trim());
    const strTag = (el) => {
      const strCls = typeof el.className === 'string' ? el.className.trim() : '';
      return `<${el.tagName.toLowerCase()}${strCls ? '.' + strCls.split(/\s+/).join('.') : ''}>`;
    };
    for (const el of document.querySelectorAll('*')) {
      const cs = getComputedStyle(el);
      if (cs.animationName !== 'none') vAnim.push(`${strTag(el)} animation-name=${cs.animationName}`);
      const bAllowed = el.matches(strAllowList)
        && cs.transitionProperty.split(',').every((s) => s.trim() === 'opacity');
      if (!vDur(cs.transitionDuration).every(bZero) && !bAllowed) {
        vTransition.push(`${strTag(el)} transition-duration=${cs.transitionDuration}`);
      }
      for (const strPseudo of ['::before', '::after']) {
        const csP = getComputedStyle(el, strPseudo);
        if (csP.content === 'none' || csP.content === 'normal') continue; // 伪元素未生成
        if (csP.animationName !== 'none') {
          vAnim.push(`${strTag(el)}${strPseudo} animation-name=${csP.animationName}`);
        }
        if (!vDur(csP.transitionDuration).every(bZero)) {
          vTransition.push(`${strTag(el)}${strPseudo} transition-duration=${csP.transitionDuration}`);
        }
      }
    }
    return { vAnim: vAnim.slice(0, 6), nAnim: vAnim.length,
             vTransition: vTransition.slice(0, 6), nTransition: vTransition.length };
  }, kOpacityOnlyAllowList);
}

// 读单个元素的动效相关计算样式（探针统一在这里，便于对照页复用同一口径）。
async function readStyles(locator) {
  return locator.evaluate((el) => {
    const cs = getComputedStyle(el);
    return {
      strTransform: cs.transform,
      strAnimationName: cs.animationName,
      strTransitionDuration: cs.transitionDuration,
      strTransitionProperty: cs.transitionProperty,
      strOpacity: cs.opacity,
      strClass: typeof el.className === 'string' ? el.className.trim() : '',
    };
  });
}

// 等页面上的 CSS 过渡/动画跑完：视口切换会触发抽屉的 transform 过渡（260ms），
// 立即 getComputedStyle 读到的是插值起始帧（translateX(0)），会误判"没有位移"。
// document.getAnimations() 明确列出运行中的过渡，比睡固定毫秒更稳。
async function settleMotion(page) {
  await page.waitForFunction(
    () => document.getAnimations().every((a) => a.playState !== 'running'),
    null, { timeout: 5000 });
}

// transform 的位移量：'none' → [0, 0]；matrix(a,b,c,d,e,f) → [e, f]。
// 抽屉展开态命中 `.sidebar.open { transform: translateX(0) }`（选择器更具体），计算值
// 是零位移的 matrix 而不是 none；两者视觉等价，所以判据按"位移为 0"而不是字符串比较。
function translateOf(strTransform) {
  if (strTransform === 'none') return [0, 0];
  const mMatrix = /^matrix\(([^)]+)\)$/.exec(strTransform);
  assert.ok(mMatrix !== null, `无法解析 transform：${strTransform}`);
  const v = mMatrix[1].split(',').map((s) => Number.parseFloat(s.trim()));
  return [v[4], v[5]];
}

async function main() {
  const server = await createServer({ server: { host: '127.0.0.1', port: 0 }, logLevel: 'error' });
  await server.listen();
  const nPort = server.httpServer.address().port;
  const browser = await chromium.launch({ channel: 'chromium-headless-shell', args: ['--no-sandbox'] });
  try {
    const newPage = async (bReduced) => {
      const page = await browser.newPage();
      // 媒体模拟必须在导航前设置：CSS 媒体查询在整页加载期间就已参与样式解析。
      await page.emulateMedia({ reducedMotion: bReduced ? 'reduce' : 'no-preference' });
      await attachStub(page);
      page.on('pageerror', (errPage) => vErrors.push(String(errPage)));
      page.on('requestfailed', (req) => {
        const strFailure = req.failure()?.errorText ?? '';
        if (reNetFlake.test(strFailure)) bNetFlake = true;
      });
      await page.context().addCookies([{ name: 'sp_web_session', value: 'browser-session',
        url: `http://127.0.0.1:${nPort}`, httpOnly: true, sameSite: 'Strict' }]);
      return page;
    };

    const gotoAndMount = async (page, strHash) => {
      for (let nTry = 0; nTry < 3; nTry += 1) {
        bNetFlake = false;
        await page.goto(`http://127.0.0.1:${nPort}/${strHash}`);
        try {
          await page.waitForFunction(() => {
            const elRoot = document.getElementById('root');
            return elRoot !== null && elRoot.childElementCount > 0;
          }, null, { timeout: 8000 });
        } catch (err) {
          if (nTry === 2) throw err;
          console.log('  retry（页面未挂载，可能是环境网络抖动）');
          continue;
        }
        if (!bNetFlake) return;
        console.log('  retry（浏览器报网络级失败：网络抖动）');
      }
    };

    // 打开标注工作台并领取编辑权：领取后探针数据带来一个区间事件 → 时间轴出现 .event。
    const openWorkbench = async (bReduced) => {
      const page = await newPage(bReduced);
      await gotoAndMount(page, `#/annotation/${kSource}/1/0`);
      await page.waitForFunction(() => !!document.querySelector('.timeline-track .event') ||
        [...document.querySelectorAll('button')].some((el) => (el.textContent || '').trim() === '领取编辑权'),
        null, { timeout: 20000 });
      const locClaim = page.getByRole('button', { name: '领取编辑权' });
      if (await locClaim.isVisible().catch(() => false)) {
        await locClaim.click({ timeout: 5000 }).catch(() => {});
      }
      await page.locator('.timeline-track .event').first().waitFor({ timeout: 10000 }).catch(async (errWait) => {
        console.error('WORKBENCH BODY:', (await page.locator('body').innerText()).slice(0, 3000));
        throw errWait;
      });
      return page;
    };

    // 真实按下（pointer down）探针按钮：:active 只在指针按下期间成立。探针是页面里新插入
    // 的原生 <button>，命中 tokens.css 的 button/button:active 规则，不触发任何业务副作用。
    const pressProbeButton = async (page) => {
      await page.evaluate(() => {
        const el = document.createElement('button');
        el.id = 'rm-probe';
        el.textContent = 'rm-probe';
        el.style.cssText =
          'position:fixed;left:16px;bottom:16px;z-index:2147483647;width:120px;height:40px;';
        document.body.appendChild(el);
      });
      const jsBox = await page.locator('#rm-probe').boundingBox();
      await page.mouse.move(jsBox.x + jsBox.width / 2, jsBox.y + jsBox.height / 2);
      await page.mouse.down();
      const jsStyles = await readStyles(page.locator('#rm-probe'));
      await page.mouse.up();
      return jsStyles;
    };

    // ============ ① 全局降级 ============
    await runCheck('reduced-motion ① 全局：无 animation、无非 0 过渡（仅放行纯 opacity 淡入）',
      async () => {
        const page = await openWorkbench(true);
        const jsSweep = await sweepComputed(page);
        assert.equal(jsSweep.nAnim, 0, `仍有 ${jsSweep.nAnim} 个元素在跑动画：${jsSweep.vAnim.join(' | ')}`);
        assert.equal(jsSweep.nTransition, 0,
          `仍有 ${jsSweep.nTransition} 个元素带非 0 过渡：${jsSweep.vTransition.join(' | ')}`);
        await page.close();
      });

    // ============ ② 事件轨道 ============
    await runCheck('reduced-motion ② 事件轨道事件块 .event：transition-duration 0s / animation-name none',
      async () => {
        const page = await openWorkbench(true);
        const jsEvent = await readStyles(page.locator('.timeline-track .event').first());
        assert.equal(jsEvent.strTransitionDuration, '0s',
          `.event transition-duration 应为 0s，实际 ${jsEvent.strTransitionDuration}`);
        assert.equal(jsEvent.strAnimationName, 'none',
          `.event animation-name 应为 none，实际 ${jsEvent.strAnimationName}`);
        await page.close();
      });

    // ============ ③ 抽屉 ============
    await runCheck('reduced-motion ③ 抽屉（≤900px）：transform none、过渡 0s，靠 opacity 显隐',
      async () => {
        const page = await openWorkbench(true);
        await page.setViewportSize({ width: 700, height: 900 });
        const locSidebar = page.locator('aside.sidebar');
        await settleMotion(page);
        const jsClosed = await readStyles(locSidebar);
        assert.equal(jsClosed.strTransform, 'none',
          `减弱动态下窄屏抽屉不得位移（transform 应为 none，实际 ${jsClosed.strTransform}）`);
        assert.equal(jsClosed.strTransitionDuration, '0s',
          `抽屉过渡时长应为 0s，实际 ${jsClosed.strTransitionDuration}`);
        assert.equal(jsClosed.strOpacity, '0',
          `关闭态应 opacity 0，实际 ${jsClosed.strOpacity}（class="${jsClosed.strClass}"）`);
        await page.getByRole('button', { name: '打开导航' }).click();
        await page.waitForFunction(() => {
          const el = document.querySelector('aside.sidebar');
          return el !== null && getComputedStyle(el).opacity === '1';
        }, null, { timeout: 5000 });
        const jsOpen = await readStyles(locSidebar);
        assert.deepEqual(translateOf(jsOpen.strTransform), [0, 0],
          `展开态不得有位移（实际 transform=${jsOpen.strTransform}）`);
        await page.close();
      });

    // ============ ④ 按钮按压 ============
    await runCheck('reduced-motion ④ 按钮 :active：不缩放（transform none）、过渡 0s',
      async () => {
        const page = await openWorkbench(true);
        const jsPressed = await pressProbeButton(page);
        assert.equal(jsPressed.strTransform, 'none',
          `减弱动态下按钮按下不得缩放，实际 transform=${jsPressed.strTransform}`);
        assert.equal(jsPressed.strTransitionDuration, '0s',
          `按钮过渡时长应为 0s，实际 ${jsPressed.strTransitionDuration}`);
        await page.close();
      });

    // ============ ⑤ 对照：未模拟 reduced-motion 时同一批元素确实在动 ============
    // 这一条是判别性所在：若 emulateMedia 未生效、或降级规则被改坏，①–④ 与 ⑤ 至少一侧失败。
    await runCheck('对照（no-preference）⑤ 同一批元素仍有动效：证明 ①–④ 不是空转通过',
      async () => {
        const page = await openWorkbench(false);
        // 2026-12 平台原生重设计（SPEC_P5 改动 4）：.nav-indicator 已按 macOS 规格删除，
        // 选中态由 .nav-item.active 自身承载。对照页改读选中项：正常模式它仍有 0.15s 的
        // transform 过渡（--dur-fast），减弱动态下被全局 !important 压成 0s，两侧互为判别。
        const jsNavActive = await readStyles(page.locator('.nav-item.active').first());
        assert.notEqual(jsNavActive.strTransitionDuration, '0s',
          `.nav-item.active 正常模式仍有过渡（实际 ${jsNavActive.strTransitionDuration}）`);
        // 窄屏抽屉在正常模式下靠位移开合。
        await page.setViewportSize({ width: 700, height: 900 });
        await settleMotion(page);
        const jsDrawer = await readStyles(page.locator('aside.sidebar'));
        const [nTx, nTy] = translateOf(jsDrawer.strTransform);
        assert.ok(Math.abs(nTx) > 1 && Math.abs(nTy) <= 1,
          `正常模式窄屏抽屉应靠 transform 横向位移开合（实际 transform=${jsDrawer.strTransform}`
          + ` class="${jsDrawer.strClass}" opacity=${jsDrawer.strOpacity}）`);
        assert.equal(jsDrawer.strTransitionDuration, '0.22s',
          `正常模式抽屉过渡应为 0.22s，实际 ${jsDrawer.strTransitionDuration}`);
        const jsPressed = await pressProbeButton(page);
        assert.notEqual(jsPressed.strTransform, 'none',
          `正常模式按钮按下应缩放（实际 transform=${jsPressed.strTransform}）`);
        assert.equal(jsPressed.strTransitionDuration, '0.1s',
          `正常模式按钮按压过渡应为 0.1s，实际 ${jsPressed.strTransitionDuration}`);
        await page.close();
      });

    return;
  } finally {
    await browser.close();
    await server.close();
  }
}

await main();
if (vErrors.length > 0) {
  console.error(`页面未捕获异常 ${vErrors.length} 条：${vErrors.slice(0, 4).join(' | ')}`);
  nFail += 1;
}
if (vUnexpected.length > 0) {
  console.error(`桩未覆盖的请求：${vUnexpected.slice(0, 6).join(' | ')}`);
  nFail += 1;
}
console.log(`PASS ${nPass} / FAIL ${nFail}`);
if (vFailures.length > 0) console.error(vFailures.map((s) => ` - FAIL ${s}`).join('\n'));
process.exit(nFail === 0 ? 0 : 1);
