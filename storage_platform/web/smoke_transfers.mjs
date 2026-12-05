// 真实浏览器、Web Worker 和磁盘文件句柄；API 固定为可验证的契约桩。
import { strict as assert } from 'node:assert';
import { createHash } from 'node:crypto';
import { mkdtemp, mkdir, rm, writeFile } from 'node:fs/promises';
import { tmpdir } from 'node:os';
import { join } from 'node:path';
import { chromium } from 'playwright-core';
import { createServer } from 'vite';
const strProject = '1'.repeat(32), strOtherProject = '2'.repeat(32);
const strPackage = '3'.repeat(32), strBlob = '4'.repeat(32), strUpload = '5'.repeat(32);
const arrSource = Buffer.alloc((8 << 20) + 79, 0x72);
const strUploadDir = await mkdtemp(join(tmpdir(), 'sp-upload-'));
await mkdir(join(strUploadDir, 'capture'));
await writeFile(join(strUploadDir, 'capture', 'source.mcap'), arrSource);
const strDigest = createHash('sha256').update(arrSource).digest('hex');
const session = { user: { id: '6'.repeat(32), username: 'test', display_name: 'Test' },
  projects: [{ project_id: strProject, name: '测试项目', can_write: true }, { project_id: strOtherProject, name: '其它项目', can_write: true }],
  current_project_id: strProject, csrf_token: 'test-csrf', expires_at: new Date(Date.now() + 900000).toISOString() };
const vErrors = [], vLoopback = [], vDataRequests = [], mapParts = new Map();
let nGets = 0, nUploadActive = 0, nUploadPeak = 0, bUploadComplete = false;
const server = await createServer({ server: { host: '127.0.0.1', port: 0 }, logLevel: 'error' });
await server.listen();
const nPort = server.httpServer.address().port;
let browser;
try {
  browser = await chromium.launch({ channel: 'chromium-headless-shell', args: ['--no-sandbox'] });
  const page = await browser.newPage();
  await page.context().addCookies([{ name: 'sp_web_session', value: 'browser-session',
    url: `http://127.0.0.1:${nPort}`, httpOnly: true, sameSite: 'Strict' }]);
  page.on('pageerror', (errPage) => vErrors.push(String(errPage)));
  page.on('request', (request) => { if (/127\.0\.0\.1:7777|\/agent\/|\/v1\/auth\/agent-session/.test(request.url())) vLoopback.push(request.url()); });
  await page.addInitScript(() => {
    // OPFS 提供真实磁盘句柄；无头测试无需弹出操作系统目录授权窗口。
    window.showDirectoryPicker = async () => {
      const hRoot = await navigator.storage.getDirectory();
      return hRoot.getDirectoryHandle('downloads', { create: true });
    };
  });
  const version = { package_id: strPackage, version: 1, latest_version: 1, expected_parent_version: 0,
    state: 'PUBLISHED', manifest: { metadata: { tags: {} }, entries: [
      { path: 'raw/data.mcap', role: 'raw', blob_id: strBlob, size: arrSource.length, sha256: strDigest },
    ] } };
  await page.route('**/v1/**', async (route) => {
    const request = route.request(), strPath = new URL(request.url()).pathname, strMethod = request.method();
    const json = (jsBody, nStatus = 200) => route.fulfill({ status: nStatus, contentType: 'application/json', body: JSON.stringify(jsBody) });
    if (strPath === '/v1/auth/session') return json(session);
    if (strPath === '/v1/auth/project') { session.current_project_id = request.postDataJSON().project_id; return json(session); }
    if (strPath === '/v1/packages' && strMethod === 'GET') return json({ items: [], next_cursor: null });
    if (strPath === '/v1/conversions') return json({ items: [], next_cursor: null });
    if (strPath.endsWith('/versions')) return json({ items: [version], latest_version: 1, next_cursor: null });
    if (strPath.endsWith('/versions/1')) return json(version);
    if (strPath.startsWith('/v1/uploads') || strPath.startsWith('/v1/blobs')) {
      assert.equal(request.headers().authorization, undefined);
      assert.equal((await request.allHeaders()).cookie, 'sp_web_session=browser-session');
      assert.equal(request.headers()['x-project-id'], session.current_project_id);
      assert.equal(request.headers()['x-user-id'], session.user.id);
      if (!['GET', 'HEAD'].includes(strMethod)) assert.equal(request.headers()['x-csrf-token'], session.csrf_token);
      vDataRequests.push(strPath);
    }
    if (strPath === '/v1/uploads/options') return json({ part_size: 4 << 20 });
    if (strPath === '/v1/uploads' && strMethod === 'GET') return json({ items: bUploadComplete ? [{
      upload_id: strUpload, blob_id: strBlob, size: arrSource.length, sha256: strDigest,
      state: 'COMPLETE', filename: 'source.mcap', created_at: new Date().toISOString(),
      package_id: null, package_version: null, duration_seconds: 1,
    }] : [], next_cursor: null });
    if (strPath === '/v1/uploads') return json({ upload_id: strUpload, blob_id: strBlob, size: arrSource.length, sha256: strDigest, part_size: 4 << 20, state: 'OPEN' }, 201);
    if (strPath === `/v1/uploads/${strUpload}`) return json({ upload_id: strUpload, blob_id: strBlob, size: arrSource.length, sha256: strDigest, part_size: 4 << 20, state: 'OPEN', parts: [...mapParts.values()] });
    if (strPath.includes('/parts/')) {
      const nPart = Number(strPath.split('/').pop());
      const arrPart = request.postDataBuffer();
      const strPartDigest = createHash('sha256').update(arrPart).digest('hex');
      assert.equal(request.headers()['x-content-sha256'], strPartDigest);
      nUploadActive += 1; nUploadPeak = Math.max(nUploadPeak, nUploadActive);
      await new Promise((fnResolve) => setTimeout(fnResolve, 30));
      nUploadActive -= 1;
      mapParts.set(nPart, { number: nPart, size: arrPart.length, sha256: strPartDigest });
      return json(mapParts.get(nPart));
    }
    if (strPath.endsWith('/complete')) {
      assert.equal(mapParts.size, 3);
      bUploadComplete = true;
      return json({ blob_id: strBlob, size: arrSource.length, sha256: strDigest, state: 'COMPLETE' });
    }
    if (strPath === `/v1/blobs/${strBlob}`) {
      const mapHeaders = { 'Content-Length': String(arrSource.length), 'ETag': `"${strDigest}"`, 'X-Content-SHA256': strDigest };
      if (strMethod === 'HEAD') return route.fulfill({ status: 200, headers: mapHeaders, body: '' });
      nGets += 1;
      const nOffset = Number(/^bytes=(\d+)-$/.exec(request.headers().range)[1]);
      mapHeaders['Content-Length'] = String(arrSource.length - nOffset);
      mapHeaders['Content-Range'] = `bytes ${nOffset}-${arrSource.length - 1}/${arrSource.length}`;
      return route.fulfill({ status: 206, headers: mapHeaders, body: arrSource.subarray(nOffset) });
    }
    return json({ error: { code: 'unexpected_route', message: strPath } }, 404);
  });
  await page.route('**/health/**', (route) => route.fulfill({ contentType: 'application/json', body: JSON.stringify({ status: 'ok', database: true, storage: true }) }));
  await page.goto(`http://127.0.0.1:${nPort}/#/transfers`);
  await page.locator('input[type=file]').waitFor();
  await page.locator('input[type=file]').setInputFiles(join(strUploadDir, 'capture'));
  await page.getByText(/发布前确认：capture/).waitFor({ timeout: 20000 }).catch(async (errWait) => {
    console.error(await page.locator("body").innerText(), vErrors); throw errWait;
  });
  assert.equal(nUploadPeak, 1);
  assert.equal(await page.evaluate(() => Object.keys(localStorage).filter((strKey) => strKey.startsWith('sp.transfer.upload.')).length), 0);
  console.log('ok 文件夹上传、真实 WASM 摘要线程、分片校验与发布前确认');
  // 文件夹作业已落盘：刷新后不重传文件，直接恢复待发布单与幂等键。
  const jsStoredJob = await page.evaluate((strProjectId) => {
    const strRaw = localStorage.getItem('sp.folder.jobs.' + strProjectId);
    return strRaw ? JSON.parse(strRaw) : null;
  }, strProject);
  assert.ok(jsStoredJob && jsStoredJob.arrJobs?.[0]?.strStage === 'PUBLISH',
    '发布前作业必须以 PUBLISH 阶段持久化');
  assert.ok(jsStoredJob.arrJobs[0].arrFiles.every((jsFile) =>
    /^[0-9a-f]{32}$/.test(jsFile.strBlobId) && /^[0-9a-f]{32}$/.test(jsFile.strUploadId)),
  '作业文件必须记录 upload_id 与 blob_id');
  await page.reload();
  await page.getByText(/发布前确认：capture/).waitFor({ timeout: 20000 });
  console.log('ok 刷新后恢复文件夹作业，无需重传文件');
  await page.evaluate((strId) => { location.hash = `/package/${strId}`; }, strPackage);
  await page.getByRole('button', { name: '选择下载目录', exact: true }).click();
  await page.getByRole('button', { name: /整包下载/ }).click();
  await page.getByRole('button', { name: '确认下载', exact: true }).click();
  await page.evaluate(() => { location.hash = '/transfers'; });
  await page.waitForFunction(() => [...document.querySelectorAll('tbody tr')].filter((elRow) => elRow.textContent.includes('整包下载') && elRow.textContent.includes('完成')).length === 1, null, { timeout: 30000 });
  const jsFile = await page.evaluate(async ({ strPackage }) => {
    const hRoot = await navigator.storage.getDirectory();
    const hDownloads = await hRoot.getDirectoryHandle('downloads');
    const hVersion = await hDownloads.getDirectoryHandle(`${strPackage}-v1`);
    const hRaw = await hVersion.getDirectoryHandle('raw');
    const fileResult = await (await hRaw.getFileHandle('data.mcap')).getFile();
    const strDigest = [...new Uint8Array(await crypto.subtle.digest('SHA-256', await fileResult.arrayBuffer()))].map((nValue) => nValue.toString(16).padStart(2, '0')).join('');
    return { nSize: fileResult.size, strDigest, vNames: await Array.fromAsync(hRaw.keys()) };
  }, { strPackage });
  assert.equal(jsFile.nSize, arrSource.length);
  assert.equal(jsFile.strDigest, strDigest);
  assert.deepEqual(jsFile.vNames, ['data.mcap']);
  assert.equal(nGets, 1, '整包单文件应使用一个连续 GET');
  console.log('ok 浏览器整包下载、真实文件写入、单次 GET、摘要与临时段清理');
  const jsSafety = await page.evaluate(async () => {
    const { downloadToDirectory, downloadToFile } = await import('/src/transfers/operations.ts');
    const hRoot = await navigator.storage.getDirectory();
    const hDir = await hRoot.getDirectoryHandle('safety', { create: true });
    const byData = new TextEncoder().encode('download');
    const digest = async (blob) => [...new Uint8Array(await crypto.subtle.digest('SHA-256', await blob.arrayBuffer()))]
      .map((nValue) => nValue.toString(16).padStart(2, '0')).join('');
    const strSha = await digest(new Blob([byData]));
    let vChunks = [];
    const hasher = { hash: digest, begin: async () => { vChunks = []; },
      update: async (byChunk) => { vChunks.push(byChunk); },
      finish: async () => digest(new Blob(vChunks)) };
    const client = { request: async (_strPath, options) => options?.method === 'HEAD'
      ? new Response(null, { headers: { 'Content-Length': String(byData.length),
        'X-Content-SHA256': strSha, ETag: `"${strSha}"` } })
      : new Response(byData, { status: 206, headers: { 'Content-Range': `bytes 0-${byData.length - 1}/${byData.length}`,
        ETag: `"${strSha}"` } }) };
    // 使用真实 OPFS，在最终 create:true 时插入一个外来同名文件。
    const wrapped = {
      name: hDir.name,
      getDirectoryHandle: (...vArgs) => hDir.getDirectoryHandle(...vArgs),
      removeEntry: (...vArgs) => hDir.removeEntry(...vArgs),
      getFileHandle: async (strName, options) => {
        if (strName === 'race.bin' && options?.create) {
          const hForeign = await hDir.getFileHandle(strName, options);
          const hWriter = await hForeign.createWritable();
          await hWriter.write('USER ORIGINAL CONTENT'); await hWriter.close();
        }
        return hDir.getFileHandle(strName, options);
      },
    };
    let strFailure = '';
    try {
      await downloadToDirectory(client, { path: 'race.bin', blob_id: 'a'.repeat(32) }, wrapped,
        { strEndpoint: location.origin, strUserId: 'u', strProject: 'p' },
        hasher, new AbortController().signal, () => {});
    } catch (errRace) { strFailure = String(errRace); }
    const strForeign = await (await (await hDir.getFileHandle('race.bin')).getFile()).text();
    // 直接保存可覆盖用户选中的长文件，但必须截断，不能保留旧尾部。
    const hDirect = await hDir.getFileHandle('direct.bin', { create: true });
    const hSeed = await hDirect.createWritable();
    await hSeed.write('longer original file contents'); await hSeed.close();
    const hLock = await hDirect.createWritable({ mode: 'exclusive' });
    let bLockRejected = false;
    try { const hOther = await hDirect.createWritable({ mode: 'exclusive' }); await hOther.abort(); }
    catch (errLock) { bLockRejected = errLock.name === 'NoModificationAllowedError'; }
    await hLock.abort();
    await downloadToFile(client, { path: 'direct.bin', blob_id: 'a'.repeat(32) }, hDirect,
      hasher, new AbortController().signal, () => {});
    return { strFailure, strForeign, bLockRejected, strDirect: await (await hDirect.getFile()).text() };
  });
  assert.match(jsSafety.strFailure, /目标文件在下载期间出现/);
  assert.equal(jsSafety.strForeign, 'USER ORIGINAL CONTENT');
  assert.equal(jsSafety.bLockRejected, true);
  assert.equal(jsSafety.strDirect, 'download');
  console.log('ok 真实文件句柄的同名竞态保留、排他锁和直接保存截断');
  // 切换项目后仍然能读出原作业所属项目，队列跨页面保持。
  await page.getByRole('button', { name: '项目：测试项目', exact: true }).click();
  await page.getByRole('button', { name: /其它项目.*可写/ }).click();
  assert.ok((await page.locator('tbody').first().textContent()).includes(strProject));
  assert.equal(vLoopback.length, 0);
  assert.deepEqual(vErrors, []);
  assert.ok(vDataRequests.length > 0);
  console.log('ok 队列跨页面、项目归属保留、无旧客户端或会话签发请求、无页面错误');
} finally { await browser?.close(); await server.close(); await rm(strUploadDir, { recursive: true, force: true }); }
