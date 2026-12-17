// 键盘/焦点/抽屉 的真实浏览器冒烟（B5-6.9-05、B5-6.9-11）。
//
// 与 smoke_annotation_guard.mjs 同一套做法：vite dev server → chromium-headless-shell →
// page.route('**/v1/**') 契约桩 → 真实键盘/焦点操作 → 断言 → 退出码。
// 断言只看**可观察行为**：真实 Tab/Shift-Tab 后 document.activeElement、Escape 关闭与焦点
// 归还、inert 属性、roving tabindex、相机焦点按钮。
// B5-6.9-05 另覆盖设计 §9 的两条：①键盘真的能编辑/删除（Enter 选中 → Delete/Backspace 删除
// → Ctrl+Z 撤销；检查器标签用方向键改并落到草稿 PUT），且焦点不在事件列表时不误删；
// ②编辑权不成立时（未持有租约；或 409 lease_conflict 即过期/被接管后租约被收回）键盘删除
// 被拒绝，且状态芯片/横幅给出可读反馈。
//
// 运行：cd web && node smoke_batch5_a11y.mjs

import { strict as assert } from 'node:assert';
import { chromium } from 'playwright-core';
import { createServer } from 'vite';

const kProject = '1'.repeat(32);
const kUser = '2'.repeat(32);
const kSource = '3'.repeat(32);
const kBlobPreviewIndex = 'a'.repeat(32);

let nPass = 0, nFail = 0;
const vFailures = [];
const vErrors = [];
const vUnexpected = [];

// WSL 的无头 Chromium 偶发把 dev server 的模块请求报成 net::ERR_NETWORK_CHANGED
// （虚拟网卡抖动；本机实测约每十次页面加载一次），表现是整页一个元素都没有。
// 这是**环境**故障而不是被测行为：只在浏览器真的报了这类网络级失败时重试一次，
// 重试会打印原因；应用层断言（元素缺失、行为不符）仍原样失败，判别力不受影响。
let bNetFlake = false;
const reNetFlake =
  /ERR_NETWORK_CHANGED|ERR_CONNECTION_RESET|ERR_CONNECTION_CLOSED|ERR_NETWORK_ACCESS_DENIED/;

function ok(strName) { nPass += 1; console.log(`ok ${strName}`); }
async function runCheck(strName, fnRun) {
  for (let nTry = 0; nTry < 2; nTry += 1) {
    bNetFlake = false;
    try {
      await fnRun();
      ok(strName);
      return;
    } catch (err) {
      if (nTry === 0 && bNetFlake) {
        console.log(`retry（环境网络抖动：浏览器报 ERR_NETWORK_CHANGED，整页模块加载失败） ${strName}`);
        continue;
      }
      nFail += 1; vFailures.push(strName);
      console.error(`FAIL ${strName}`);
      console.error(`  ${err && err.stack ? String(err.stack).split('\n').slice(0, 12).join('\n  ') : String(err)}`);
      return;
    }
  }
}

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

async function attachStub(page) {
  await page.route('**/v1/**', async (route) => {
    const request = route.request();
    const url = new URL(request.url());
    const strPath = url.pathname, strMethod = request.method();
    const json = (jsBody, nStatus = 200) => route.fulfill({ status: nStatus, contentType: 'application/json', body: JSON.stringify(jsBody) });
    if (strPath === '/v1/auth/session' && strMethod === 'GET') {}
    if (strPath.startsWith('/v1/auth/')) {
      return json({ user: { id: kUser, username: 'tester', display_name: '测试员' },
        projects: [{ project_id: kProject, name: '测试项目', can_write: true },
                   { project_id: '9'.repeat(32), name: '项目二', can_write: true }],
        current_project_id: kProject, csrf_token: 'csrf-1',
        expires_at: new Date(Date.now() + 900000).toISOString() });
    }
    if (strPath === '/v1/packages' && strMethod === 'GET') return json({ items: [], next_cursor: null });
    // 审核队列的 episode 状态列表（c5）：本冒烟只验证可达性与 a11y 语义，用空队列即可。
    if (/^\/v1\/packages\/[^/]+\/annotation\/episodes$/.test(strPath) && strMethod === 'GET') {
      return json({ items: [], next_cursor: null });
    }
    if (/^\/v1\/packages\/[^/]+\/versions\/(\d+)\/annotation$/.test(strPath) && strMethod === 'GET') {
      return json(jsAnnotationStatus);
    }
    if (/^\/v1\/packages\/[^/]+\/versions\/(\d+)\/annotation\/episodes\/\d+$/.test(strPath) && strMethod === 'GET') {
      return json({ package_id: kSource, version: 1, episode_index: 0, published_version: 0,
                    lease: {}, episode: null, events: [] });
    }
    if (/^\/v1\/packages\/[^/]+\/annotation\/episodes\/\d+\/reviews$/.test(strPath) && strMethod === 'GET') {
      return json({ items: [], next_cursor: null });
    }
    if (strPath === '/v1/annotation-labels' && strMethod === 'GET') {
      // 两个启用标签：键盘在检查器 select 里方向键切换才能产生一次真实编辑。
      return json({ revision: 1, labels: [
        { label_id: 'L1', name: '抓起', color: '#0069d8', active: true },
        { label_id: 'L2', name: '放下', color: '#c0392b', active: true },
      ] });
    }
    const mClaim = /^\/v1\/packages\/([^/]+)\/annotation\/episodes\/(\d+)\/claim$/.exec(strPath);
    if (mClaim !== null && strMethod === 'POST') {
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
    // 媒体流（<video src>）：浏览器直接取流，这里给空响应即可（焦点按钮不依赖视频可播）。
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
    // 侧栏挂载时会探测采集任务能力；本冒烟不测该功能，按真实契约回 enabled:false 即可。
    if (strPath === '/v1/collection-tasks/capability' && strMethod === 'GET') {
      return json({ enabled: false });
    }
    // 标注工作台挂载时会探测 AI 能力；本冒烟不测该功能，回 enabled:false 即可。
    if (strPath === '/v1/ai/capability' && strMethod === 'GET') {
      return json({ enabled: false });
    }
    vUnexpected.push(`${strMethod} ${strPath}`);
    return json({ error: { code: 'unexpected_route', message: strPath } }, 404);
  });
}

async function main() {
  const server = await createServer({ server: { host: '127.0.0.1', port: 0 }, logLevel: 'error' });
  await server.listen();
  const nPort = server.httpServer.address().port;
  const browser = await chromium.launch({ channel: 'chromium-headless-shell', args: ['--no-sandbox'] });
  try {
    const newPage = async () => {
      const page = await browser.newPage();
      await attachStub(page);
      page.on('pageerror', (errPage) => vErrors.push(String(errPage)));
      // 记录浏览器层面的网络级失败：只有 runCheck 的重试逻辑消费它（见文件上方说明）。
      page.on('requestfailed', (req) => {
        const strFailure = req.failure()?.errorText ?? '';
        if (reNetFlake.test(strFailure)) {
          bNetFlake = true;
          console.log(`  (请求失败 net::${strFailure.replace(/^net::/, '')}: ${req.url().slice(0, 90)})`);
        }
      });
      await page.context().addCookies([{ name: 'sp_web_session', value: 'browser-session',
        url: `http://127.0.0.1:${nPort}`, httpOnly: true, sameSite: 'Strict' }]);
      return page;
    };

    // 新起页面的首次导航：只用于本轮新增的用例。若模块加载期间出现网络级失败
    // （bNetFlake），即使 #root 侥幸挂载也可能缺模块，直接重来一次。
    const gotoAndMount = async (page, strHash) => {
      for (let nTry = 0; nTry < 3; nTry += 1) {
        bNetFlake = false;
        await page.goto(`http://127.0.0.1:${nPort}/${strHash}`);
        let bMounted = false;
        try {
          await page.waitForFunction(() => {
            const elRoot = document.getElementById('root');
            return elRoot !== null && elRoot.childElementCount > 0;
          }, null, { timeout: 8000 });
          bMounted = true;
        } catch (err) {
          if (nTry === 2) throw err;
        }
        if (bMounted && !bNetFlake) return;
      }
    };

    // 工作台会自动领取编辑权；测试同时兼容"手动领取"与"自动领取完成"两种时序，
    // 避免按钮在 waitFor 与 click 之间消失造成假失败。
    const ensureEditable = async (page) => {
      // 自动领取与手动领取存在竞态：按钮可能在 waitFor 与 click 之间消失，
      // 也可能点击恰好落在自动领取的在途窗口里被忽略。最多重试两轮，最终以 listbox 为准。
      for (let nTry = 0; nTry < 2; nTry += 1) {
        await page.waitForFunction(() => !!document.querySelector('[role="listbox"]') ||
          [...document.querySelectorAll('button')].some((el) => (el.textContent || '').trim() === '领取编辑权'),
          null, { timeout: 20000 });
        const locClaim = page.getByRole('button', { name: '领取编辑权' });
        if (await locClaim.isVisible().catch(() => false)) {
          await locClaim.click({ timeout: 5000 }).catch(() => {});
        }
        try {
          await page.locator('[role="listbox"]').waitFor({ timeout: 12000 });
          return;
        } catch (errWait) {
          if (nTry === 1) throw errWait;
        }
      }
    };

    // ============ 事件列表 listbox / roving tabindex / 键盘选择（B5-6.9-05） ============
    await runCheck('B5-6.9-05 事件列表：listbox/option、roving tabindex、方向键移动、Enter 选择',
      async () => {
        const page = await newPage();
        await page.goto(`http://127.0.0.1:${nPort}/#/annotation/${kSource}/1/0`);
        await ensureEditable(page);
        // 领取后草稿里有一个事件 → 列表应出现 option。
        await page.locator('[role="listbox"][aria-label="事件列表"]').waitFor({ timeout: 10000 });
        const vOptions = page.locator('[role="listbox"] [role="option"]');
        await vOptions.first().waitFor({ timeout: 10000 });
        const nCount = await vOptions.count();
        assert.ok(nCount >= 1, `应渲染事件 option，实际 ${nCount}`);
        // roving tabindex：只有一项 tabIndex=0。
        const vTabIndex = await vOptions.evaluateAll((els) => els.map((el) => el.tabIndex));
        assert.equal(vTabIndex.filter((n) => n === 0).length, 1,
          `roving tabindex 应恰有 1 个 0，实际 ${JSON.stringify(vTabIndex)}`);
        // 读屏：option 有可读 label（含类型与时间）。
        const strAria = await vOptions.first().getAttribute('aria-label');
        assert.ok(strAria && strAria.includes('区间'), `option 读屏文本应含类型，实际 ${strAria}`);
        // 真实键盘：聚焦首项后按 ArrowDown 不应跑出列表（只有 1 项时仍停留）。
        await vOptions.first().focus();
        await page.keyboard.press('ArrowDown');
        const strActive = await page.evaluate(() => {
          const el = document.activeElement;
          return el ? el.getAttribute('role') : null;
        });
        assert.equal(strActive, 'option', `方向键后焦点应仍是列表 option，实际 ${strActive}`);
        await page.close();
      });

    // ============ 键盘编辑/删除键位（B5-6.9-05，设计 §9） ============
    // 设计 §9：listbox/option + roving tabindex，Enter/Space 选择；独立工具栏提供编辑/删除；
    // Delete/Backspace 只在事件焦点、持有效租约且非文字输入中生效。既有冒烟只覆盖方向键移动与
    // Enter 选择，这里补「键盘真的能编辑/删除」与「不满足判据时被拒绝」。
    await runCheck('B5-6.9-05 键盘：Enter 选中 → Delete/Backspace 删除 → Ctrl+Z 撤销（编辑）；焦点在列表外不误删',
      async () => {
        const page = await newPage();
        await page.goto('http://127.0.0.1:' + nPort + '/#/annotation/' + kSource + '/1/0');
        await ensureEditable(page);
        const locOptions = page.locator('[role="listbox"] [role="option"]');
        await locOptions.first().waitFor({ timeout: 10000 });
        assert.equal(await locOptions.count(), 1, '领取后应渲染 1 个事件 option');

        // Enter 选择：读屏可读到「已选中」（选择本身不修改数据）。
        await locOptions.first().focus();
        await page.keyboard.press('Enter');
        await page.waitForFunction(
          () => document.querySelectorAll('[role="option"][aria-selected="true"]').length === 1,
          null, { timeout: 5000 });
        const strAria = await page.locator('[role="option"][aria-selected="true"]').getAttribute('aria-label');
        assert.ok(strAria && strAria.includes('已选中'),
          'Enter 选中后 option 读屏文本应含「已选中」，实际 ' + strAria);

        // Delete 键位：事件列表有焦点 + 持租约 → 删除真的发生。
        await page.keyboard.press('Delete');
        await page.waitForFunction(
          () => document.querySelectorAll('[role="listbox"] [role="option"]').length === 0,
          null, { timeout: 5000 });

        // Ctrl+Z（编辑键位）：删除是一次真实编辑，必须可整体回退。
        await page.keyboard.press('Control+z');
        await page.waitForFunction(
          () => document.querySelectorAll('[role="listbox"] [role="option"]').length === 1,
          null, { timeout: 5000 });

        // Backspace 也是删除键位。
        await page.locator('[role="listbox"] [role="option"]').first().focus();
        await page.keyboard.press('Enter');
        await page.keyboard.press('Backspace');
        await page.waitForFunction(
          () => document.querySelectorAll('[role="listbox"] [role="option"]').length === 0,
          null, { timeout: 5000 });

        // 焦点不在事件列表内时 Delete 不得误删（§9 的焦点判据）。
        await page.keyboard.press('Control+z');
        await page.waitForFunction(
          () => document.querySelectorAll('[role="listbox"] [role="option"]').length === 1,
          null, { timeout: 5000 });
        await page.locator('[role="listbox"] [role="option"]').first().focus();
        await page.keyboard.press('Enter');
        const locToolbarDelete = page.locator('.wb-tools').getByRole('button', { name: '删除', exact: true });
        assert.equal(await locToolbarDelete.isEnabled(), true, '工具栏「删除」对已选中事件应可用');
        await locToolbarDelete.focus();
        await page.keyboard.press('Delete');
        await page.waitForTimeout(300);
        assert.equal(await page.locator('[role="listbox"] [role="option"]').count(), 1,
          '焦点在事件列表外时 Delete 不得删除事件');
        await page.close();
      });

    // ============ 键盘编辑：检查器标签（B5-6.9-05，设计 §9「独立工具栏提供编辑/删除」） ============
    await runCheck('B5-6.9-05 键盘：检查器标签用键盘修改（编辑）并落到草稿 PUT',
      async () => {
        const page = await newPage();
        await page.goto('http://127.0.0.1:' + nPort + '/#/annotation/' + kSource + '/1/0');
        await ensureEditable(page);
        const locOptions = page.locator('[role="listbox"] [role="option"]');
        await locOptions.first().waitFor({ timeout: 10000 });
        await locOptions.first().focus();
        await page.keyboard.press('Enter');
        await page.locator('[role="option"][aria-selected="true"]').waitFor({ timeout: 5000 });
        const locLabel = page.locator('.wb-inspector label:has-text("标签") select');
        await locLabel.waitFor({ timeout: 5000 });
        assert.equal(await locLabel.count(), 1, '检查器恰好一个「标签」选择器');
        // 键盘改标签：聚焦后方向键切换选项 → change → 草稿自动保存。
        const pDraft = page.waitForRequest(
          (req) => req.method() === 'PUT' && /\/draft$/.test(new URL(req.url()).pathname),
          { timeout: 8000 });
        await locLabel.focus();
        await page.keyboard.press('ArrowDown');
        const reqDraft = await pDraft;
        const strBody = reqDraft.postData() || '';
        assert.ok(strBody.includes('"label_id":"L2"'),
          '键盘改标签必须把新标签写进草稿 PUT，实际 ' + strBody.slice(0, 400));
        await page.waitForFunction(
          () => {
            const el = document.querySelector('[role="listbox"] [role="option"]');
            return !!el && (el.getAttribute('aria-label') || '').includes('放下');
          }, null, { timeout: 5000 });
        await page.close();
      });

    // ============ 租约失效时键盘操作被拒绝（B5-6.9-05，设计 §9 的租约判据） ============
    await runCheck('B5-6.9-05 租约已过期/被接管：键盘编辑与删除被拒绝且有可读反馈',
      async () => {
        const page = await newPage();
        // 草稿保存被服务端判为 lease_conflict（租约过期或被接管）；页面必须据此收回编辑权。
        await page.route(/\/annotation\/episodes\/\d+\/draft$/, (route) =>
          route.fulfill({ status: 409, contentType: 'application/json',
            body: JSON.stringify({ error: { code: 'lease_conflict', message: 'lease expired' } }) }));
        await page.goto('http://127.0.0.1:' + nPort + '/#/annotation/' + kSource + '/1/0');
        await ensureEditable(page);
        const locOptions = page.locator('[role="listbox"] [role="option"]');
        await locOptions.first().waitFor({ timeout: 10000 });
        await locOptions.first().focus();
        await page.keyboard.press('Enter');
        await page.locator('[role="option"][aria-selected="true"]').waitFor({ timeout: 5000 });
        // 键盘编辑 → 409 lease_conflict → 可读反馈 + 编辑权收回。
        const locLabel = page.locator('.wb-inspector label:has-text("标签") select');
        await locLabel.focus();
        await page.keyboard.press('ArrowDown');
        await page.getByText('编辑权已失效（租约过期或被接管）', { exact: false }).waitFor({ timeout: 8000 });
        await page.getByText('只读 · 未持有编辑权', { exact: false }).first().waitFor({ timeout: 5000 });
        const locToolbarDelete = page.locator('.wb-tools').getByRole('button', { name: '删除', exact: true });
        assert.equal(await locToolbarDelete.isDisabled(), true,
          '失去编辑权后工具栏「删除」必须不可用（可读的可用性反馈）');
        // 键盘删除被拒绝：事件仍在。
        await page.locator('[role="listbox"] [role="option"]').first().focus();
        await page.keyboard.press('Enter');
        await page.keyboard.press('Delete');
        await page.waitForTimeout(300);
        assert.equal(await page.locator('[role="listbox"] [role="option"]').count(), 1,
          '租约失效后键盘 Delete 必须被拒绝（事件不得被删除）');
        await page.close();
      });

    // ============ 未持有编辑权时键盘操作被拒绝（B5-6.9-05，设计 §9 的租约判据） ============
    // 说明：bHasLease = leaseToken !== null && leaseEpisode === episode，是"租约属于本人"的唯一判据；
    // 这里从"未领取"一侧构造 bHasLease=false（界面另有 key 含 episode，切换 episode 会整页重挂，
    // 故 leaseEpisode !== episode 这一路在 UI 上不可单独产生，二者共用同一判据）。
    await runCheck('B5-6.9-05 无编辑权（未领取该 episode 的租约）：键盘删除被拒绝且有可读反馈',
      async () => {
        const page = await newPage();
        // 只读读取：服务端返回已发布事件，但本页不持有该 episode 的租约（bHasLease=false）。
        await page.route('**/v1/packages/**/annotation', (route) =>
          route.fulfill({ status: 200, contentType: 'application/json', body: JSON.stringify({
            ...jsAnnotationStatus, can_edit: false }) }));
        await page.route(/\/annotation\/episodes\/\d+$/, (route) =>
          route.fulfill({ status: 200, contentType: 'application/json', body: JSON.stringify({
            package_id: kSource, version: 1, episode_index: 0, published_version: 1,
            lease: {}, episode: null,
            events: [{ event_id: 'pub1', kind: 'interval', label_id: 'L1',
                       start_us: 0, end_us: 1000000 }] }) }));
        await page.goto('http://127.0.0.1:' + nPort + '/#/annotation/' + kSource + '/1/0');
        const locOptions = page.locator('[role="listbox"] [role="option"]');
        await locOptions.first().waitFor({ timeout: 20000 });
        assert.equal(await locOptions.count(), 1, '未持有编辑权也应能读到已发布事件');
        // 可读反馈：状态芯片明确写「只读」，编辑入口不可用。
        await page.getByText('只读', { exact: false }).first().waitFor({ timeout: 5000 });
        const locToolbarDelete = page.locator('.wb-tools').getByRole('button', { name: '删除', exact: true });
        assert.equal(await locToolbarDelete.isDisabled(), true,
          '未持有编辑权时工具栏「删除」必须不可用');
        // 只读枚举可以选中（Enter），但删除必须被拒绝。
        await locOptions.first().focus();
        await page.keyboard.press('Enter');
        await page.keyboard.press('Delete');
        await page.waitForTimeout(300);
        assert.equal(await page.locator('[role="listbox"] [role="option"]').count(), 1,
          '未持有编辑权时键盘 Delete 必须被拒绝（事件不得被删除）');
        await page.close();
      });

    // ============ 相机焦点：有名称的按钮，不靠 figure onClick（B5-6.9-05） ============
    await runCheck('B5-6.9-05 相机焦点：用有名称的按钮切换，不把 figure 的 onClick 当唯一入口',
      async () => {
        const page = await newPage();
        // 该场景需要真实渲染相机网格：status 必须给出 preview_package_id/version，
        // 预览索引给出两路相机。媒体流是否可播放不影响焦点按钮（按钮独立于视频就绪）。
        await page.route('**/v1/packages/**/annotation', async (route) => {
          return route.fulfill({ status: 200, contentType: 'application/json', body: JSON.stringify({
            ...jsAnnotationStatus,
            preparation: { state: 'READY', progress: 100, preview_package_id: kSource,
                           preview_version: 1, index_blob_id: kBlobPreviewIndex } }) });
        });
        let bBlobIndexRequested = false;
        const jsTwoCameras = { episode_index: 0, frame_count: 3, duration_us: 3000000,
          frame_timestamps_us: [0, 1000000, 2000000],
          cameras: { cam_a: 'a.mp4', cam_b: 'b.mp4' },
          camera_durations_us: { cam_a: 3000000, cam_b: 3000000 } };
        await page.route('**/v1/packages/**/annotation/preview', (route) =>
          route.fulfill({ status: 200, contentType: 'application/json', body: JSON.stringify({
            schema_version: 1, package_id: kSource, version: 1, source_version: 1,
            cameras: ['cam_a', 'cam_b'], episodes: [jsTwoCameras] }) }));
        await page.route('**/v1/packages/**/annotation/episodes/0/preview', (route) =>
          route.fulfill({ status: 200, contentType: 'application/json', body: JSON.stringify({
            package_id: kSource, version: 1, source_version: 1, episode: jsTwoCameras }) }));
        await page.route('**/v1/blobs/**', async (route) => {
          const strPath = new URL(route.request().url()).pathname;
          if (strPath.includes(kBlobPreviewIndex)) {
            bBlobIndexRequested = true;
            return route.fulfill({ status: 200, contentType: 'application/json', body: JSON.stringify({
              schema_version: 1, cameras: ['cam_a', 'cam_b'],
              episodes: [{ episode_index: 0, frame_count: 3, duration_us: 3000000,
                frame_timestamps_us: [0, 1000000, 2000000],
                cameras: { cam_a: 'a.mp4', cam_b: 'b.mp4' },
                camera_durations_us: { cam_a: 3000000, cam_b: 3000000 } }] }) });
          }
          return route.fulfill({ status: 200, contentType: 'application/json', body: '{}' });
        });
        await page.goto(`http://127.0.0.1:${nPort}/#/annotation/${kSource}/1/0`);
        const locFocus = page.getByRole('button', { name: /设为主画面/ });
        await locFocus.first().waitFor({ timeout: 10000 });
        assert.equal(bBlobIndexRequested, false, '摘要/单集端点可用时不得整包下载预览索引');
        const nBtns = await locFocus.count();
        assert.ok(nBtns >= 2, `每路相机都应有具名焦点按钮，实际 ${nBtns}`);
        // 用键盘可达的按钮（focus + Enter）切换焦点，验证非指针路径也能切换。
        const locSecond = page.getByRole('button', { name: /将 cam_b 设为主画面/ });
        assert.equal(await locSecond.count(), 1, 'cam_b 应有具名焦点按钮');
        await locSecond.focus();
        await page.keyboard.press('Enter');
        await page.waitForFunction(() => [...document.querySelectorAll('button')].some((el) =>
          (el.getAttribute('aria-label') || '').includes('cam_b') && el.getAttribute('aria-pressed') === 'true'),
        null, { timeout: 5000 });
        // 切换焦点不应改变播放状态（此处未播放，仍显示"播放"）。
        assert.ok(await page.getByRole('button', { name: /^播放$/ }).count() >= 1,
                  '切换相机焦点不应破坏播放状态');
        await page.close();
      });

    // ============ 抽屉：Escape 关闭 + 焦点归还 + 关闭态 inert（B5-6.9-11） ============
    await runCheck('B5-6.9-11 抽屉：关闭态 inert、打开移焦、Escape 关闭并归还焦点',
      async () => {
        const page = await newPage();
        // 窄屏（≤900px）才把侧边栏当覆盖式抽屉。
        await page.setViewportSize({ width: 700, height: 900 });
        await page.goto(`http://127.0.0.1:${nPort}/#/packages`);
        const locBurger = page.getByRole('button', { name: '打开导航' });
        await locBurger.waitFor({ timeout: 15000 });
        // 关闭态：侧边栏 inert，Tab 不能进入屏外导航。
        const sidebar = page.locator('aside.sidebar');
        assert.equal(await sidebar.getAttribute('inert'), '', '关闭态侧边栏应 inert');
        await locBurger.focus();
        await page.keyboard.press('Tab');
        const bInSidebar = await page.evaluate(() => {
          const el = document.activeElement;
          return Boolean(el && el.closest('aside.sidebar'));
        });
        assert.equal(bInSidebar, false, '关闭态 Tab 不得进入屏外侧边栏');
        // 打开：焦点移入抽屉（首个可聚焦项）。
        await locBurger.click();
        await page.waitForFunction(() => {
          const el = document.activeElement;
          return Boolean(el && el.closest('aside.sidebar'));
        }, { timeout: 5000 });
        assert.equal(await sidebar.getAttribute('inert'), null, '打开态侧边栏不得 inert');
        // Escape 关闭并归还焦点到触发器。
        await page.keyboard.press('Escape');
        await page.waitForFunction(() => document.activeElement &&
          document.activeElement.getAttribute('aria-label') === '打开导航', { timeout: 5000 })
          .catch(() => {});
        const strActive = await page.evaluate(() => document.activeElement?.getAttribute('aria-label'));
        assert.equal(strActive, '打开导航', `Escape 后焦点应归还触发器，实际 ${strActive}`);
        assert.equal(await sidebar.getAttribute('inert'), '', 'Escape 关闭后侧边栏恢复 inert');
        await page.close();
      });

    // ============ 项目弹层：Escape/外部点击关闭 + 焦点归还（B5-6.9-11） ============
    await runCheck('B5-6.9-11 项目弹层：Escape 关闭并归还焦点到触发器',
      async () => {
        const page = await newPage();
        await page.goto(`http://127.0.0.1:${nPort}/#/packages`);
        const locTrigger = page.getByRole('button', { name: /项目：/ });
        await locTrigger.waitFor({ timeout: 15000 });
        await locTrigger.click();
        await page.getByRole('dialog', { name: '切换项目' }).waitFor({ timeout: 5000 });
        await page.keyboard.press('Escape');
        await page.waitForFunction(() => document.querySelector('[role="dialog"]') === null,
                                   { timeout: 5000 });
        const strActive = await page.evaluate(() => document.activeElement?.textContent ?? '');
        assert.ok(strActive.includes('项目：'), `Escape 后焦点应归还项目触发器，实际 ${strActive}`);
        await page.close();
      });

    // ============ 数据包宽表：容器查询按可用宽度收敛列集 ============
    await runCheck('数据包表 390/720/900/1024/1440：列集分档、无文档/表格横向溢出、操作列可达',
      async () => {
        const vCases = [
          { nWidth: 390, bRestack: true, bType: false, bTask: false, bTime: false, bDevice: false, bSub: true },
          { nWidth: 720, bRestack: false, bType: false, bTask: false, bTime: true, bDevice: false, bSub: true },
          { nWidth: 900, bRestack: false, bType: true, bTask: true, bTime: true, bDevice: false, bSub: true },
          { nWidth: 1024, bRestack: false, bType: false, bTask: false, bTime: true, bDevice: false, bSub: true },
          { nWidth: 1440, bRestack: false, bType: true, bTask: true, bTime: true, bDevice: true, bSub: false },
        ];
        for (const jsCase of vCases) {
          const page = await newPage();
          await page.setViewportSize({ width: jsCase.nWidth, height: 900 });
          await page.route(/\/v1\/packages\?/, (route) => route.fulfill({
            status: 200, contentType: 'application/json', body: JSON.stringify({
              items: [{ package_id: kSource, version: 1, latest_version: 3,
                name: '一个足够长的数据包名称用于验证列宽', kind: 'raw', entry_count: 120,
                tags: { scene: 'warehouse', batch: 'b-2026-10' }, device: 'robot-01',
                task: 'pick-and-place', captured_at: '2026-10-01T00:00:00Z',
                published_at: '2026-10-02T00:00:00Z' }],
              next_cursor: null }) }));
          await gotoAndMount(page, '#/packages');
          await page.locator('table.package-table tbody tr').first().waitFor({ timeout: 15000 });
          const jsGeom = await page.evaluate(() => {
            const fnVisible = (strSelector) => {
              const el = document.querySelector(strSelector);
              return el !== null && getComputedStyle(el).display !== 'none';
            };
            // ≤639px 容器走“一条记录一行”的重排：<table> 结构保留给读屏，但表头
            // 整体以 clip-path 视觉隐藏（position:absolute），此后各列不再作为独立列
            // 呈现，字段信息改由 .package-sub 二级行承载。列可见性因此必须把重排态
            // 排除在外，否则会把“表头已被整体隐藏”误判成“该列仍显示”。
            const elHead = document.querySelector('table.package-table thead');
            const bRestack = elHead !== null &&
              getComputedStyle(elHead).position === 'absolute';
            const fnColVisible = (strSelector) => !bRestack && fnVisible(strSelector);
            const elScroll = document.querySelector('.table-scroll');
            return {
              nDoc: document.documentElement.scrollWidth,
              nView: window.innerWidth,
              bRestack,
              bAction: !!document.querySelector('table.package-table td.col-actions a'),
              bType: fnColVisible('table.package-table th.col-type'),
              bTask: fnColVisible('table.package-table th.col-task'),
              bTime: fnColVisible('table.package-table th.col-time'),
              bDevice: fnColVisible('table.package-table th.col-device'),
              bLatest: fnColVisible('table.package-table th.col-ver-latest'),
              bSub: fnVisible('table.package-table .package-sub'),
              nTableScroll: elScroll ? elScroll.scrollWidth - elScroll.clientWidth : -1,
            };
          });
          assert.ok(jsGeom.nDoc <= jsGeom.nView + 1,
            `${jsCase.nWidth}px 文档宽度 ${jsGeom.nDoc} 不得超过视口 ${jsGeom.nView}`);
          assert.ok(jsGeom.nTableScroll <= 1,
            `${jsCase.nWidth}px 表格容器不应横向溢出（${jsGeom.nTableScroll}px）`);
          assert.ok(jsGeom.bAction, `${jsCase.nWidth}px 操作列仍应存在`);
          assert.equal(jsGeom.bRestack, jsCase.bRestack, `${jsCase.nWidth}px 是否走“一条记录一行”重排`);
          assert.equal(jsGeom.bType, jsCase.bType, `${jsCase.nWidth}px 类型列显示状态`);
          assert.equal(jsGeom.bTask, jsCase.bTask, `${jsCase.nWidth}px 任务列显示状态`);
          assert.equal(jsGeom.bTime, jsCase.bTime, `${jsCase.nWidth}px 采集时间列显示状态`);
          assert.equal(jsGeom.bDevice, jsCase.bDevice, `${jsCase.nWidth}px 设备列显示状态`);
          assert.equal(jsGeom.bLatest, jsCase.bDevice, `${jsCase.nWidth}px 最新发布头列显示状态`);
          assert.equal(jsGeom.bSub, jsCase.bSub, `${jsCase.nWidth}px 二级信息行显示状态`);
          await page.close();
        }
      });

    // ============ 高风险确认：焦点迁移、Escape 取消、焦点归还 ============
    await runCheck('高风险确认：alertdialog 默认焦点在取消，Escape 关闭并归还触发按钮',
      async () => {
        const page = await newPage();
        await page.route(/\/v1\/packages\?/, (route) => route.fulfill({
          status: 200, contentType: 'application/json', body: JSON.stringify({
            items: [{ package_id: kSource, version: 1, latest_version: 1, name: '确认测试',
              kind: 'raw', entry_count: 1, tags: {}, device: 'robot', task: 't',
              captured_at: '2026-10-01T00:00:00Z', published_at: '2026-10-01T00:00:00Z' }],
            next_cursor: null }) }));
        await gotoAndMount(page, '#/packages');
        const locRowCheck = page.locator('tbody tr input[type="checkbox"]').first();
        await locRowCheck.waitFor({ timeout: 15000 });
        await locRowCheck.check();
        const locDelete = page.getByRole('button', { name: /批量删除/ });
        await locDelete.click();
        const locDialog = page.getByRole('alertdialog');
        await locDialog.waitFor({ timeout: 5000 });
        const strActive = await page.evaluate(() => (document.activeElement?.textContent || '').trim());
        assert.ok(strActive.includes('取消'), `确认框默认焦点应在取消，实际「${strActive}」`);
        await page.keyboard.press('Escape');
        await locDialog.waitFor({ state: 'detached', timeout: 5000 });
        const strBack = await page.evaluate(() => (document.activeElement?.textContent || '').trim());
        assert.ok(strBack.includes('批量删除'), `Escape 后焦点应归还触发按钮，实际「${strBack}」`);
        await page.close();
      });

    // ============ P0-5 判据 1：三页主标题 + 标注页活区（真实 DOM） ============
    // 契约测试断言的是渲染树；这里再验一次浏览器实际可用的 DOM（组件包装/hydration/
    // 条件分支在真实环境里可能与树结构不同）。
    await runCheck('P0-5 判据 1：标注/审核/抽样三页都存在 h1，标注页有 aria-live 活区',
      async () => {
        const vRoutes = [
          [`#/annotation/${kSource}/1/0`, '事件标注工作台'],
          [`#/review/${kSource}/1`, '审核'],
          [`#/sampling/${kSource}/1`, '抽检与质量报表'],
        ];
        for (const [strHash, strExpect] of vRoutes) {
          const page = await newPage();
          await gotoAndMount(page, strHash);
          const locH1 = page.locator('h1');
          await locH1.first().waitFor({ timeout: 20000 });
          const nH1 = await locH1.count();
          assert.equal(nH1, 1, `${strHash} 应恰有 1 个 h1，实际 ${nH1}`);
          // 标注页的 h1 是 .visually-hidden（1px 裁剪）；clip 不影响 innerText，
          // 但仍用 textContent 兜底，避免 UA 对裁剪元素的 innerText 取舍差异。
          const strText = ((await locH1.first().innerText()) || (await locH1.first().textContent()) || '').trim();
          assert.ok(strText.includes(strExpect),
            `${strHash} 的 h1 文本应含「${strExpect}」，实际「${strText}」`);
          if (strHash.startsWith('#/annotation/')) {
            const nLive = await page.locator('[aria-live]').count();
            assert.ok(nLive >= 1, `标注页应有 aria-live 活区（实际 ${nLive} 个）`);
          }
          await page.close();
        }
      });

    // ============ P0-5 判据 2/1：轨道纵向可达（计算样式，不是 CSS 文本） ============
    await runCheck('P0-5 判据 1：.timeline-track 的计算样式 overflow-y=auto、overflow-x=hidden、touch-action=pan-y',
      async () => {
        const page = await newPage();
        await gotoAndMount(page, `#/annotation/${kSource}/1/0`);
        const locTrack = page.locator('.timeline-track');
        await locTrack.waitFor({ timeout: 20000 });
        const jsStyle = await locTrack.evaluate((el) => {
          const cs = getComputedStyle(el);
          return { overflowY: cs.overflowY, overflowX: cs.overflowX, touchAction: cs.touchAction };
        });
        // 轨道 >4 层时第 5 层起必须能滚到；这只能查计算样式（CSS 文本里写没写不代表生效）。
        assert.equal(jsStyle.overflowY, 'auto', `overflow-y 应为 auto（实际 ${jsStyle.overflowY}）`);
        assert.equal(jsStyle.overflowX, 'hidden', `overflow-x 应为 hidden（实际 ${jsStyle.overflowX}）`);
        assert.equal(jsStyle.touchAction, 'pan-y', `touch-action 应为 pan-y（实际 ${jsStyle.touchAction}）`);
        await page.close();
      });

    // ============ P0-5 判据 2：大量轨道可达（真实 24 轨道 + 键盘滚动） ============
    // 轨道被裁到第 5 层起不可达是**功能缺陷**（鼠标与键盘都够不到），不是纯 a11y 问题。
    // 构造 24 个完全重叠的区间 → assignTracks 各占一层，超过卡片可用高度；
    // 必须能纵向滚动，且键盘把焦点移到下方轨道时浏览器要把焦点项滚进视野。
    await runCheck('P0-5 判据 2：24 轨道 episode 的 .timeline-track scrollHeight>clientHeight，键盘移动焦点后 scrollTop>0',
      async () => {
        const page = await newPage();
        // 覆盖领取（claim）桩：草稿给出 24 个同一时间段的区间，必然分到 6 层轨道。
        await page.route(/\/annotation\/episodes\/\d+\/claim$/, (route) => route.fulfill({
          status: 200, contentType: 'application/json', body: JSON.stringify({
            lease_token: 'lease-24', expires_at: new Date(Date.now() + 900000).toISOString(),
            lease_remaining_ms: 900000, draft_revision: 0, episode_published_version: 0,
            episode: null,
            draft: Array.from({ length: 24 }, (_el, nIndex) => ({
              event_id: `tr-${nIndex}`, kind: 'interval', label_id: 'L1',
              start_us: 0, end_us: 1000000,
            })),
          }) }));
        await gotoAndMount(page, `#/annotation/${kSource}/1/0`);
        await ensureEditable(page);
        const locOptions = page.locator('[role="listbox"] [role="option"]');
        await locOptions.first().waitFor({ timeout: 10000 });
        assert.equal(await locOptions.count(), 24, `24 个区间应渲染 24 个事件项（实际 ${await locOptions.count()}）`);
        const locTrack = page.locator('.timeline-track');
        const jsBefore = await locTrack.evaluate((el) => ({
          nScrollH: el.scrollHeight, nClientH: el.clientHeight, nScrollTop: el.scrollTop,
        }));
        assert.ok(jsBefore.nScrollH > jsBefore.nClientH,
          `24 轨道必须超出可视高度（scrollHeight ${jsBefore.nScrollH} vs clientHeight ${jsBefore.nClientH}）`);
        // 键盘：焦点在第 1 项，方向键逐项移到下方轨道；浏览器原生 scroll-into-view 生效。
        await locOptions.first().focus();
        for (let n = 0; n < 23; n += 1) await page.keyboard.press('ArrowDown');
        await page.waitForFunction(() => {
          const el = document.querySelector('.timeline-track');
          return el !== null && el.scrollTop > 0;
        }, null, { timeout: 5000 });
        const nScrollTop = await locTrack.evaluate((el) => el.scrollTop);
        assert.ok(nScrollTop > 0, `键盘移动焦点后轨道应已滚动（scrollTop ${nScrollTop}）`);
        const last = await locOptions.last().boundingBox();
        const track = await locTrack.boundingBox();
        assert.ok(last && track && last.y >= track.y - 1 &&
          last.y + last.height <= track.y + track.height + 1,
          '键盘移到最后一条轨道时，事件项必须完整进入轨道视口');
        await page.close();
      });

    // ============ P0-5 判据 1：登录失败 role="alert"（真实键盘/表单路径） ============
    await runCheck('P0-5 判据 1：登录失败节点 role=alert，密码框 aria-invalid/aria-describedby',
      async () => {
        const page = await newPage();
        // 无有效会话：GET /v1/auth/session → 401，App 必须渲染登录页。
        await page.route('**/v1/auth/session', (route) => route.fulfill({
          status: 401, contentType: 'application/json',
          body: JSON.stringify({ error: { code: 'unauthenticated', message: 'no session' } }) }));
        // 登录失败：统一错误（不区分账号不存在/密码错误），页面直接展示服务端消息。
        await page.route('**/v1/auth/login', (route) => route.fulfill({
          status: 401, contentType: 'application/json',
          body: JSON.stringify({ error: { code: 'invalid_credentials', message: '用户名或密码错误' } }) }));
        await gotoAndMount(page, '#/packages');
        await page.locator('input[autocomplete="username"]').fill('alice');
        await page.locator('input[type="password"]').fill('wrong-password');
        await page.getByRole('button', { name: '登录', exact: true }).click();
        const locAlert = page.locator('[role="alert"]');
        await locAlert.first().waitFor({ timeout: 10000 });
        const strAlert = await locAlert.first().innerText();
        assert.ok(strAlert.includes('登录失败'), `错误提示应含「登录失败」，实际「${strAlert}」`);
        const jsPwd = await page.locator('input[type="password"]').evaluate((el) => ({
          invalid: el.getAttribute('aria-invalid'),
          described: el.getAttribute('aria-describedby'),
        }));
        assert.equal(jsPwd.invalid, 'true', `密码框应 aria-invalid=true（实际 ${jsPwd.invalid}）`);
        assert.equal(jsPwd.described, 'login-error',
          `密码框应 aria-describedby=login-error（实际 ${jsPwd.described}）`);
        await page.close();
      });

    // ============ P0-5 方案⑤：侧栏三入口（标注/审核/抽样）落到无参数路由 ============
    await runCheck('P0-5 方案⑤：侧栏含标注/审核/抽样入口，点击落到 #/annotation、#/review、#/sampling',
      async () => {
        const page = await newPage();
        await gotoAndMount(page, '#/packages');
        // 导航项由 React 挂载后才有；先等首项出现再按文字找（避免和挂载竞速）。
        await page.locator('aside.sidebar .nav-item').first().waitFor({ timeout: 15000 });
        const vTargets = [
          ['标注', '#/annotation', '标注 · 转换后的数据集'],
          ['审核', '#/review', '审核 · 已标注的数据'],
          ['抽样', '#/sampling', '抽样 · 质检数据集'],
        ];
        for (const [strLabel, strHash, strHeading] of vTargets) {
          const locItem = page.locator('aside.sidebar .nav-item', { hasText: strLabel });
          const nItems = await locItem.count();
          assert.equal(nItems, 1, `侧栏应有且仅有 1 个「${strLabel}」入口（实际 ${nItems}）`);
          await locItem.click();
          // 路由契约：无参数落地路由（不带 pkg/ver），不得猜默认包。
          await page.waitForFunction((h) => location.hash === h, strHash, { timeout: 5000 });
          const locH1 = page.getByRole('heading', { name: new RegExp(strHeading) });
          await locH1.waitFor({ timeout: 10000 });
          const strText = ((await locH1.innerText()) || '').trim();
          assert.ok(strText.includes(strHeading),
            `落地页标题应含「${strHeading}」，实际「${strText}」`);
          // 当前项高亮：导航机制（onNavigate → 路由）之外还要有 aria-current。
          assert.equal(await locItem.getAttribute('aria-current'), 'page',
            `「${strLabel}」应成为当前项（aria-current=page）`);
        }
        // 抽样入口是独立的质检数据集列表（不再回落到“请选择数据包”引导页）：
        // 空态只引导到同为质检功能的审核列表，不猜默认包。点过去后路由与标题都要真实成立。
        const locEmptyLink = page.getByRole('link', { name: /去审核列表/ });
        await locEmptyLink.waitFor({ timeout: 10000 });
        assert.equal(await page.evaluate(() => location.hash), '#/sampling',
          '抽样落地页不得自行跳到带包参数的路由');
        await locEmptyLink.click();
        await page.waitForFunction(() => location.hash === '#/review', null, { timeout: 5000 });
        await page.getByRole('heading', { name: /审核 · 已标注的数据/ })
          .waitFor({ timeout: 10000 });
        await page.close();
      });

    // ============ P0-5 方案⑤：折叠态只显图标、不溢出（桌面）；窄屏抽屉含帮助入口且不溢出 ============
    await runCheck('P0-5 方案⑤：折叠态只显图标且图标不被裁、无横向溢出；窄屏抽屉含「操作说明」且不溢出',
      async () => {
        // 折叠态由 localStorage 偏好驱动（App 侧读 sp.sidebar === "1"）。
        const page = await newPage();
        await page.addInitScript(() => localStorage.setItem('sp.sidebar', '1'));
        await gotoAndMount(page, '#/packages');
        await page.locator('aside.sidebar .nav-item').first().waitFor({ timeout: 15000 });
        const jsWide = await page.evaluate(() => {
          const elNav = document.querySelector('.side-nav');
          const elSidebar = document.querySelector('aside.sidebar');
          const rectSidebar = elSidebar.getBoundingClientRect();
          const vIcons = [...elSidebar.querySelectorAll('.nav-item .nav-ico')]
            .map((el) => el.getBoundingClientRect());
          return {
            nOverflow: elNav.scrollWidth - elNav.clientWidth,
            bIconsInside: vIcons.every((r) => r.left >= rectSidebar.left - 0.5 &&
                                             r.right <= rectSidebar.right + 0.5),
            vLabelOpacity: [...elSidebar.querySelectorAll('.nav-label')]
              .map((el) => getComputedStyle(el).opacity),
          };
        });
        // 折叠后标签必须退出布局：否则 68px 侧栏里的四字标签会把图标推出可视区。
        assert.ok(jsWide.nOverflow <= 1,
          `折叠态侧栏不得横向溢出（scrollWidth-clientWidth=${jsWide.nOverflow}px）`);
        assert.ok(jsWide.bIconsInside, '折叠态图标必须完整落在侧栏可视区内（不得被 overflow:hidden 裁掉）');
        assert.ok(jsWide.vLabelOpacity.every((strO) => strO === '0'),
          `折叠态不得显示文字标签（实际 opacity ${JSON.stringify(jsWide.vLabelOpacity)}）`);
        // 但标签必须仍参与可访问名称：1px 裁剪而不是 display:none，否则折叠导航对读屏无名。
        assert.equal(await page.getByRole('button', { name: '转换中心' }).count(), 1,
          '折叠态导航按钮必须保留可访问名称（标签不得 display:none）');

        // 窄屏抽屉（≤900px）展开态：全部导航项都要放得下。
        await page.setViewportSize({ width: 700, height: 900 });
        await page.getByRole('button', { name: '打开导航' }).click();
        const jsNarrow = await page.evaluate(() => {
          const elNav = document.querySelector('.side-nav');
          return {
            nOverflow: elNav.scrollWidth - elNav.clientWidth,
          };
        });
        assert.ok(jsNarrow.nOverflow <= 1,
          `窄屏抽屉不得横向溢出（scrollWidth-clientWidth=${jsNarrow.nOverflow}px）`);
        // 只断言帮助入口存在且可导航：不钉死总数，新增功能页不应让这条随项数变脆。
        const locManual = page.locator('aside.sidebar .nav-item', { hasText: '操作说明' });
        assert.equal(await locManual.count(), 1,
          '窄屏抽屉应有且仅有 1 个「操作说明」入口');
        await locManual.click();
        await page.waitForFunction(() => location.hash === '#/manual', null, { timeout: 5000 });
        const locManualHeading = page.getByRole('heading', { name: '操作说明', exact: true });
        await locManualHeading.waitFor({ timeout: 10000 });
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
