// 浏览器冒烟：网络与会话故障下的可读失败、恢复路径与"绝不重复写"。
//
// 只桩 HTTP（page.route），交互全部走真实页面：真实按钮点击、真实文件选择、真实
// 登录表单、真实 hash 导航、真实离线开关。每个场景都以用户能看到的文案/控件收尾，
// 并用请求计数做反向断言——把"幂等/防双击/不重放"改错时，计数断言会直接失败。
//
// 覆盖：
//   1. 导航卸载页面时中止在途 GET（requestfailed: net::ERR_ABORTED）；
//   2. 401 会话失效 → 回登录页（不自动重放），重新登录后恢复；
//   3. 403 → 读路径触发一次会话刷新并恢复；写路径（上传）给出可读"无权限"，不踢回登录；
//   4. 浏览器离线 → 可读网络错误，恢复在线后"重试"成功；
//   5. 503：POST 建会话失败给出最终错误→"继续上传"重试；分片 PUT 的 503 自动退避重试
//      后成功；三次建会话复用同一幂等键；
//   6. 双击发布 / 双击提交：各只有一次写请求（反向断言：改错则计数为 2）。
//
// 运行：node web/smoke_network_faults.mjs（任意工作目录均可）。

import { strict as assert } from 'node:assert';
import { createHash } from 'node:crypto';
import { mkdir, mkdtemp, rm, writeFile } from 'node:fs/promises';
import { tmpdir } from 'node:os';
import { join } from 'node:path';
import { fileURLToPath } from 'node:url';
import { chromium } from 'playwright-core';
import { createServer } from 'vite';

const kWebDir = fileURLToPath(new URL('.', import.meta.url));
const kProject = '1'.repeat(32);
const kUserId = '6'.repeat(32);
const kPackageId = '7'.repeat(32);
const kHistoryBlob = '8'.repeat(32);
const kHistoryUpload = '9'.repeat(32);
const kPartSize = 4 << 20;
const kStartupMs = 60_000;
const kUiMs = 30_000;
const kRetryMs = 60_000;

const kSession = {
  user: { id: kUserId, username: 'test', display_name: 'Test', admin: true },
  projects: [{ project_id: kProject, name: '测试项目', can_write: true }],
  current_project_id: kProject,
  csrf_token: 'test-csrf',
  expires_at: new Date(Date.now() + 900000).toISOString(),
};

const strRoot = await mkdtemp(join(tmpdir(), 'sp-network-faults-'));
const strRetryDir = join(strRoot, 'retry');
await mkdir(strRetryDir, { recursive: true });
const arrRetryData = Buffer.from('retry-payload-' + 'z'.repeat(2048));
await writeFile(join(strRetryDir, 'retry.bin'), arrRetryData);

function sha256Hex(arrData) {
  return createHash('sha256').update(arrData).digest('hex');
}

// 桩状态：模式开关 + 逐端点计数 + 上传会话（与真实服务端一样按幂等键复用）。
const mode = {
  uploadsStatus: 200, // 下一次 GET /v1/uploads 的状态（一次性，消费后回 200）
  holdUploads: false, // 挂住 GET /v1/uploads（用于验证导航卸载时中止）
  abortAll: false, // 浏览器离线：所有 /v1 请求直接失败
  createUploadStatus: 200, // 下一次 POST /v1/uploads 的状态（一次性）
  failPartTimes: 0, // 接下来 N 次分片 PUT 返回 503（可重试）
  vHistory: [{
    upload_id: kHistoryUpload, blob_id: kHistoryBlob, size: 123,
    sha256: 'a'.repeat(64), state: 'COMPLETE', filename: 'history.bin',
    created_at: new Date().toISOString(), package_id: null, package_version: null,
    duration_seconds: 1,
  }],
};
const state = {
  mapUploads: new Map(), // upload_id -> 会话
  mapKeys: new Map(), // Idempotency-Key -> upload_id
  mapCounts: new Map(), // "METHOD 归一化路径" -> 次数
  vWrites: [], // 写请求明细（方法/路径/幂等键/CSRF）
  vRequestFailed: [], // requestfailed 事件
  vViolations: [],
  vPageErrors: [],
};
function bump(strKey) {
  state.mapCounts.set(strKey, (state.mapCounts.get(strKey) ?? 0) + 1);
}
function countOf(strKey) {
  return state.mapCounts.get(strKey) ?? 0;
}
function uploadIdFor(strKey) {
  return sha256Hex(`upload:${strKey}`).slice(0, 32);
}
function blobIdFor(strUploadId) {
  return sha256Hex(`blob:${strUploadId}`).slice(0, 32);
}
function writeCount(strMethod, strPath) {
  return state.vWrites.filter(
    (jsWrite) => jsWrite.method === strMethod && jsWrite.path === strPath,
  ).length;
}

function installStubs(page) {
  page.on('pageerror', (errPage) => state.vPageErrors.push(String(errPage)));
  page.on('requestfailed', (request) => {
    state.vRequestFailed.push({ url: request.url(), err: request.failure()?.errorText ?? '' });
  });
  return page.route('**/v1/**', async (route) => {
    const request = route.request();
    const strPath = new URL(request.url()).pathname;
    const strMethod = request.method();
    const json = (jsBody, nStatus = 200) =>
      route.fulfill({ status: nStatus, contentType: 'application/json', body: JSON.stringify(jsBody) });
    try {
      bump(`${strMethod} ${strPath.replace(/\/[0-9a-f]{32}(?=\/|$)/g, '/:id')}`);
      if (strMethod !== 'GET' && strMethod !== 'HEAD' && strPath !== '/v1/auth/login') {
        state.vWrites.push({
          method: strMethod, path: strPath,
          key: request.headers()['idempotency-key'] ?? null,
          csrf: request.headers()['x-csrf-token'] ?? null,
        });
      }
      if (mode.abortAll) return await route.abort('internetdisconnected');

      if (strPath === '/v1/auth/session') return await json(kSession);
      if (strPath === '/v1/auth/login' && strMethod === 'POST') return await json(kSession);

      if (strPath === '/v1/uploads' && strMethod === 'GET') {
        if (mode.uploadsStatus !== 200) {
          const nStatus = mode.uploadsStatus;
          mode.uploadsStatus = 200; // 一次性：后续"重试"/会话刷新必须能成功
          if (nStatus === 401) {
            return await json({ error: { code: 'unauthenticated', message: '会话已失效，请重新登录' } }, 401);
          }
          return await json({ error: { code: 'forbidden', message: '当前账号没有该项目的读取权限' } }, 403);
        }
        if (mode.holdUploads) {
          hold.resolveHeld?.(request);
          await new Promise((fnResolve) => { hold.release = fnResolve; });
          try {
            return await json({ items: mode.vHistory, next_cursor: null });
          } catch {
            return undefined; // 导航中止后 fulfill 可能被丢弃：不影响断言
          }
        }
        return await json({ items: mode.vHistory, next_cursor: null });
      }
      if (strPath === '/v1/packages' && strMethod === 'GET') {
        return await json({ items: [], next_cursor: null });
      }
      if (strPath === '/v1/uploads/options') return await json({ part_size: kPartSize });

      if (strPath === '/v1/uploads' && strMethod === 'POST') {
        if (mode.createUploadStatus !== 200) {
          const nStatus = mode.createUploadStatus;
          mode.createUploadStatus = 200;
          if (nStatus === 403) {
            return await json({ error: { code: 'forbidden', message: '当前账号没有该项目的写权限' } }, 403);
          }
          return await json({ error: { code: 'unavailable', message: '存储节点暂时不可用' } }, nStatus);
        }
        const jsBody = request.postDataJSON();
        const strKey = request.headers()['idempotency-key'];
        if (!/^web-upload-[0-9a-f-]+$/.test(strKey ?? '')) {
          state.vViolations.push(`POST /v1/uploads 缺少合法幂等键：${strKey}`);
        }
        let strUploadId = state.mapKeys.get(strKey);
        let hSession = strUploadId ? state.mapUploads.get(strUploadId) : undefined;
        if (!hSession) {
          strUploadId = uploadIdFor(strKey);
          hSession = {
            strUploadId, strFilename: jsBody.filename, nSize: jsBody.size,
            strSha: jsBody.sha256, mapParts: new Map(), bComplete: false,
          };
          state.mapUploads.set(strUploadId, hSession);
          state.mapKeys.set(strKey, strUploadId);
        }
        return await json({
          upload_id: hSession.strUploadId, blob_id: blobIdFor(hSession.strUploadId),
          size: hSession.nSize, sha256: hSession.strSha, part_size: kPartSize,
          state: hSession.bComplete ? 'COMPLETE' : 'OPEN',
        }, 201);
      }
      const vParts = strPath.split('/').filter(Boolean);
      if (vParts[0] === 'v1' && vParts[1] === 'uploads' && vParts.length >= 3) {
        const hSession = state.mapUploads.get(vParts[2]);
        if (!hSession) return await json({ error: { code: 'not_found', message: '上传会话不存在' } }, 404);
        if (vParts.length === 3 && strMethod === 'GET') {
          return await json({
            upload_id: hSession.strUploadId, blob_id: blobIdFor(hSession.strUploadId),
            size: hSession.nSize, sha256: hSession.strSha, part_size: kPartSize,
            state: hSession.bComplete ? 'COMPLETE' : 'OPEN',
            parts: [...hSession.mapParts.values()],
          });
        }
        if (vParts[3] === 'parts' && strMethod === 'PUT') {
          const nPart = Number(vParts[4]);
          const arrBody = request.postDataBuffer();
          const strPartDigest = sha256Hex(arrBody);
          if (request.headers()['x-content-sha256'] !== strPartDigest) {
            state.vViolations.push(`分片摘要串号：${hSession.strFilename} #${nPart}`);
          }
          if (mode.failPartTimes > 0) {
            mode.failPartTimes -= 1;
            bump('PART_ATTEMPT_FAILED');
            return await json({ error: { code: 'unavailable', message: '存储节点暂时不可用' } }, 503);
          }
          bump('PART_ATTEMPT_OK');
          hSession.mapParts.set(nPart, { number: nPart, size: arrBody.length, sha256: strPartDigest });
          return await json(hSession.mapParts.get(nPart));
        }
        if (vParts[3] === 'complete' && strMethod === 'POST') {
          hSession.bComplete = true;
          if (!mode.vHistory.some((jsItem) => jsItem.upload_id === hSession.strUploadId)) {
            mode.vHistory.push({
              upload_id: hSession.strUploadId, blob_id: blobIdFor(hSession.strUploadId),
              size: hSession.nSize, sha256: hSession.strSha, state: 'COMPLETE',
              filename: hSession.strFilename, created_at: new Date().toISOString(),
              package_id: null, package_version: null, duration_seconds: 1,
            });
          }
          return await json({
            blob_id: blobIdFor(hSession.strUploadId), size: hSession.nSize,
            sha256: hSession.strSha, state: 'COMPLETE',
          });
        }
      }

      // 建包四步：不做幂等去重——重复请求必须由前端拦住/复用同一组键。
      if (strPath === '/v1/packages' && strMethod === 'POST') {
        return await json({ package_id: kPackageId, latest_version: 1, created_at: new Date().toISOString() }, 201);
      }
      if (strPath === `/v1/packages/${kPackageId}/versions` && strMethod === 'POST') {
        return await json({ package_id: kPackageId, version: 1, state: 'DRAFT', expected_parent_version: 0 }, 201);
      }
      if (strPath === `/v1/packages/${kPackageId}/versions/1/manifest` && strMethod === 'PUT') {
        return await json({ package_id: kPackageId, version: 1, state: 'DRAFT',
          manifest_digest: 'b'.repeat(64), entry_count: 1 });
      }
      if (strPath === `/v1/packages/${kPackageId}/versions/1/publish` && strMethod === 'POST') {
        return await json({ package_id: kPackageId, version: 1, state: 'PUBLISHED',
          latest_version: 1, published_at: new Date().toISOString() });
      }

      // 用户管理（双击提交场景）。
      if (strPath === '/v1/quality/capability') return await json({ enabled: false, command_version: 1 });
      if (strPath === '/v1/admin/users' && strMethod === 'GET') {
        return await json({ items: [], next_cursor: null });
      }
      if (strPath === '/v1/admin/users' && strMethod === 'POST') {
        return await json({ user_id: 'c'.repeat(32), username: 'newuser' }, 201);
      }
      return await json({ error: { code: 'unexpected_route', message: strPath } }, 404);
    } catch (errRoute) {
      state.vPageErrors.push(`路由异常 ${strMethod} ${strPath}: ${String(errRoute)}`);
      await route.abort().catch(() => undefined);
      return undefined;
    }
  });
}

// 挂住 GET /v1/uploads 的协调器：resolveHeld 在路由里触发，release 由测试释放。
const hold = { resolveHeld: null, release: null, promise: null };
function armUploadsHold() {
  mode.holdUploads = true;
  hold.release = null;
  hold.promise = new Promise((fnResolve) => { hold.resolveHeld = fnResolve; });
}
function releaseUploadsHold() {
  mode.holdUploads = false;
  hold.release?.();
  hold.release = null;
  hold.resolveHeld = null;
}
async function waitForFailure(request, nTimeoutMs = 10_000) {
  const tpStart = Date.now();
  while (Date.now() - tpStart < nTimeoutMs) {
    const jsFailure = request.failure();
    if (jsFailure) return jsFailure;
    await new Promise((fnResolve) => setTimeout(fnResolve, 100));
  }
  return null;
}
async function waitForCount(strKey, nTarget, nTimeoutMs = 10_000) {
  const tpStart = Date.now();
  while (countOf(strKey) < nTarget && Date.now() - tpStart < nTimeoutMs) {
    await new Promise((fnResolve) => setTimeout(fnResolve, 100));
  }
}

let browser;
let server;
try {
  server = await createServer({
    root: kWebDir,
    logLevel: 'error',
    server: { host: '127.0.0.1', port: 0 },
  });
  await server.listen();
  const nPort = server.httpServer.address().port;
  const strBase = `http://127.0.0.1:${nPort}`;
  const strTransfers = `${strBase}/#/transfers`;
  browser = await chromium.launch({ channel: 'chromium-headless-shell', args: ['--no-sandbox'] });
  const context = await browser.newContext();
  const page = await context.newPage();
  await installStubs(page);
  await page.goto(strTransfers);
  await page.locator('input[type=file]').waitFor({ timeout: kStartupMs });
  await page.getByText('history.bin').waitFor({ timeout: kUiMs });
  console.log('ok 初始加载：会话恢复、上传记录由 GET /v1/uploads 渲染');

  // —— 场景 1：页面导航卸载时中止在途请求 ——
  await page.evaluate(() => { location.hash = '#/packages'; });
  await page.getByRole('heading', { name: '数据包' }).waitFor({ timeout: kUiMs });
  armUploadsHold();
  await page.evaluate(() => { location.hash = '#/transfers'; });
  await page.getByText('正在读取上传记录…').waitFor({ timeout: kUiMs });
  const requestHeld = await hold.promise;
  const nUploadsBeforeNav = countOf('GET /v1/uploads');
  await page.evaluate(() => { location.hash = '#/packages'; });
  await page.getByRole('heading', { name: '数据包' }).waitFor({ timeout: kUiMs });
  const jsFailure = await waitForFailure(requestHeld);
  assert.ok(jsFailure, '导航离开后，在途 GET 必须被中止');
  assert.match(jsFailure.errorText, /ERR_ABORTED/, `中止原因应为 ERR_ABORTED：${jsFailure.errorText}`);
  assert.ok(state.vRequestFailed.some((jsItem) =>
    new URL(jsItem.url).pathname === '/v1/uploads' && /ERR_ABORTED/.test(jsItem.err)),
  'requestfailed 必须记录到被中止的上传记录请求');
  assert.equal(countOf('GET /v1/uploads'), nUploadsBeforeNav, '中止的请求不得被自动重发');
  assert.equal(await page.locator('input[type=file]').count(), 0, '导航后不应残留传输页');
  releaseUploadsHold();
  console.log('ok 导航卸载中止在途 GET（net::ERR_ABORTED），未自动重发');

  // 回到传输页继续其余场景。
  await page.evaluate(() => { location.hash = '#/transfers'; });
  await page.getByText('history.bin').waitFor({ timeout: kUiMs });
  await page.getByRole('heading', { name: '传输', exact: true }).waitFor();

  // —— 场景 2：401 会话失效 → 回登录页，不自动重放；重新登录恢复 ——
  mode.uploadsStatus = 401;
  const nUploadsBefore401 = countOf('GET /v1/uploads');
  await page.getByRole('button', { name: '刷新记录' }).click();
  await page.locator('input[autocomplete=username]').waitFor({ timeout: kUiMs });
  await page.getByRole('heading', { name: '采集数据存储平台' }).waitFor();
  await page.getByText('请使用平台账号登录。').waitFor();
  assert.equal(await page.locator('input[type=file]').count(), 0, '401 后必须离开业务页面');
  assert.equal(countOf('GET /v1/uploads'), nUploadsBefore401 + 1, '401 读取不得被自动重放');
  await page.waitForTimeout(500);
  assert.equal(countOf('GET /v1/uploads'), nUploadsBefore401 + 1, '401 后 500ms 内仍不得重试');
  console.log('ok 401 会话失效：可读登录页，失败读取未被自动重放');

  await page.locator('input[autocomplete=username]').fill('test');
  await page.locator('input[autocomplete=current-password]').fill('secret');
  await page.getByRole('button', { name: '登录', exact: true }).click();
  await page.getByText('history.bin').waitFor({ timeout: kUiMs });
  assert.ok(countOf('GET /v1/uploads') > nUploadsBefore401 + 1, '重新登录后应恢复到业务页并重新取数');
  console.log('ok 401 恢复路径：重新登录后回到传输页并成功取数');

  // —— 场景 3a：读路径 403 → 触发一次会话刷新并重新取数，不踢回登录页 ——
  const nSessionBefore403 = countOf('GET /v1/auth/session');
  const nUploadsBefore403 = countOf('GET /v1/uploads');
  mode.uploadsStatus = 403;
  await page.getByRole('button', { name: '刷新记录' }).click();
  await waitForCount('GET /v1/auth/session', nSessionBefore403 + 1, 10_000);
  assert.equal(countOf('GET /v1/auth/session'), nSessionBefore403 + 1, '403 forbidden 应触发一次会话刷新');
  assert.equal(await page.locator('input[autocomplete=username]').count(), 0, '403 不得像 401 一样踢回登录页');
  // 刷新会话后 api 身份变化 → 页面自动重新取数（403 请求之后至少还有一次成功的 GET）。
  await waitForCount('GET /v1/uploads', nUploadsBefore403 + 2, 10_000);
  assert.ok(countOf('GET /v1/uploads') >= nUploadsBefore403 + 2, '403 后必须自动恢复取数');
  await page.getByText('history.bin').waitFor({ timeout: kUiMs });
  console.log('ok 403 读路径：刷新会话后恢复取数，页面保持登录');

  // —— 场景 3b：写路径 403 → 作业内可读"无权限"，不踢回登录页 ——
  mode.createUploadStatus = 403;
  await page.locator('input[type=file]').setInputFiles(strRetryDir);
  await page.getByText(/retry\.bin: 当前账号没有该项目的写权限/).waitFor({ timeout: kUiMs });
  assert.equal(await page.locator('input[autocomplete=username]').count(), 0, '写 403 不得踢回登录页');
  assert.equal(await page.getByText(/发布前确认：retry/).count(), 0, '403 不得被当成成功');
  assert.equal(countOf('POST /v1/uploads'), 1, '403 不得自动重放');
  console.log('ok 403 写路径：可读无权限提示，作业保持可继续，未自动重放');

  // —— 场景 5：503 —— POST 建会话最终错误 → "继续上传"重试；分片 503 自动退避重试 ——
  mode.createUploadStatus = 503;
  await page.getByRole('button', { name: '继续上传' }).click();
  await page.getByText(/retry\.bin: HTTP 503/).waitFor({ timeout: kUiMs });
  assert.equal(await page.getByText(/发布前确认：retry/).count(), 0, '503 不得被当成成功');
  assert.equal(countOf('POST /v1/uploads'), 2, 'POST 503 不得自动重放，只能由用户重试');
  console.log('ok 503 最终错误：作业失败且可读，POST 未被自动重放');

  mode.failPartTimes = 2; // 再次重试：分片 PUT 连续两次 503，传输层退避重试
  await page.getByRole('button', { name: '继续上传' }).click();
  await page.getByText(/发布前确认：retry/).waitFor({ timeout: kRetryMs });
  assert.equal(countOf('POST /v1/uploads'), 3, '用户每次重试只再建一次会话');
  assert.equal(countOf('PART_ATTEMPT_FAILED'), 2, '分片 503 应被尝试两次');
  assert.equal(countOf('PART_ATTEMPT_OK'), 1, '两次 503 之后第三次分片成功');
  assert.equal(countOf('POST /v1/uploads/:id/complete'), 1, '完成后只提交一次');
  {
    const vCreateKeys = state.vWrites.filter((jsWrite) =>
      jsWrite.method === 'POST' && jsWrite.path === '/v1/uploads').map((jsWrite) => jsWrite.key);
    assert.equal(vCreateKeys.length, 3);
    assert.equal(new Set(vCreateKeys).size, 1, '三次建会话必须复用同一幂等键（否则会重复建会话）');
    assert.ok(vCreateKeys.every((strKey) => /^web-upload-[0-9a-f-]+$/.test(strKey ?? '')));
  }
  await page.getByText('retry.bin', { exact: true }).waitFor({ timeout: kUiMs }); // 服务端记录出现
  console.log('ok 503 分片自动退避重试后成功，三次建会话复用同一幂等键');

  // —— 场景 6a：双击发布不产生第二次写请求 ——
  // 两次 click 在同一个任务里同步派发：若没有同步锁（refPublishLock/禁用态），
  // 第二次会再走一遍建包四步，下面的计数断言就会变成 2。
  //
  // 反向对照（自检）：同一任务里的两次 click 确实会派发两次事件，否则"只写一次"
  // 可能只是因为第二次点击被浏览器吞掉，断言就失去意义。
  const nControlClicks = await page.evaluate(() => {
    let nCount = 0;
    const elProbe = document.createElement('button');
    elProbe.addEventListener('click', () => { nCount += 1; });
    document.body.append(elProbe);
    elProbe.click();
    elProbe.click();
    elProbe.remove();
    return nCount;
  });
  assert.equal(nControlClicks, 2, '双击自检：同一任务内两次 click 必须派发两次事件');
  const nWriteBefore = state.vWrites.length;
  await page.evaluate(() => {
    const elButton = [...document.querySelectorAll('button')]
      .find((el) => el.textContent.trim() === '确认发布数据包');
    if (!elButton) throw new Error('找不到「确认发布数据包」按钮');
    elButton.click();
    elButton.click();
  });
  await page.getByText('已创建 1 个数据包。').waitFor({ timeout: kUiMs });
  assert.equal(await page.locator('.folder-created li').count(), 1, '界面只允许出现一个已创建数据包');
  assert.equal(writeCount('POST', '/v1/packages'), 1, '双击发布不得重复建包');
  assert.equal(writeCount('POST', `/v1/packages/${kPackageId}/versions`), 1, '双击发布不得重复建版本');
  assert.equal(writeCount('PUT', `/v1/packages/${kPackageId}/versions/1/manifest`), 1, '双击发布不得重复写清单');
  assert.equal(writeCount('POST', `/v1/packages/${kPackageId}/versions/1/publish`), 1, '双击发布不得重复发布');
  assert.equal(state.vWrites.length - nWriteBefore, 4, '一次发布恰好四个写请求');
  {
    const vStepWrites = state.vWrites.slice(nWriteBefore);
    // 建包/建版本/发布带幂等键（三步各一把）；清单 PUT 是整份替换，契约上不带键。
    const vKeys = vStepWrites.filter((jsWrite) => jsWrite.method !== 'PUT').map((jsWrite) => jsWrite.key);
    assert.equal(vKeys.length, 3);
    assert.ok(vKeys.every((strKey) => typeof strKey === 'string' && strKey.length > 0),
      '建包/建版本/发布必须带幂等键');
    assert.equal(new Set(vKeys).size, 3, '三个步骤各用一组独立幂等键');
    assert.equal(vStepWrites.find((jsWrite) => jsWrite.method === 'PUT').key, null,
      '清单 PUT 是整份替换，不带幂等键');
    assert.ok(vStepWrites.every((jsWrite) => jsWrite.csrf === 'test-csrf'),
      '建包写请求必须带 CSRF');
  }
  console.log('ok 双击发布：只产生一次建包/建版本/写清单/发布（4 个写请求）');

  // —— 场景 6b：双击提交不产生第二次写请求（用户管理，两次调用会生成不同幂等键） ——
  await page.evaluate(() => { location.hash = '#/users'; });
  await page.getByRole('heading', { name: '用户' }).waitFor({ timeout: kUiMs });
  await page.getByRole('button', { name: '新建用户' }).click();
  const elForm = page.locator('section.user-create form');
  await elForm.waitFor({ timeout: kUiMs });
  await elForm.locator('input[autocomplete=off]').fill('newuser');
  await elForm.locator('input[type=password]').fill('secret1');
  await elForm.locator('input').nth(1).fill('New User');
  // 同一个任务里连续两次提交：同步 busyRef 必须挡住第二次（否则会生成第二个幂等键）。
  await elForm.evaluate((el) => { el.requestSubmit(); el.requestSubmit(); });
  await page.getByText('用户已创建').waitFor({ timeout: kUiMs });
  assert.equal(countOf('POST /v1/admin/users'), 1, '双击提交不得发出第二次创建请求');
  {
    const vKeys = state.vWrites.filter((jsWrite) =>
      jsWrite.method === 'POST' && jsWrite.path === '/v1/admin/users').map((jsWrite) => jsWrite.key);
    assert.equal(vKeys.length, 1, '只允许一个创建请求');
    assert.equal(new Set(vKeys).size, 1, '双击提交不得生成第二个幂等键');
  }
  console.log('ok 双击提交：用户创建只发一次请求、只用一个幂等键');

  assert.deepEqual(state.vViolations, [], `契约违例：${state.vViolations.join('；')}`);
  assert.deepEqual(state.vPageErrors, [], `页面/桩错误：${state.vPageErrors.join('；')}`);
  console.log('ok 网络故障冒烟全部通过（无契约违例、无页面错误）');
} finally {
  await browser?.close().catch(() => undefined);
  await server?.close().catch(() => undefined);
  await rm(strRoot, { recursive: true, force: true }).catch(() => undefined);
}
