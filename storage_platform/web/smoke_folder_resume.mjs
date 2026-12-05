// 浏览器冒烟：文件夹上传作业在「刷新 / 批次部分失败 / 本地存储不可用」下的恢复契约。
//
// 只桩 HTTP 契约，其余全部是真的：真实目录选择（webkitdirectory）、真实 Web Worker
// 摘要、真实 localStorage、真实 React 页面与刷新。断言都落在用户能看到的东西上
// （状态文案、错误提示、发布前确认卡、传输表的失败行），外加手工解析 localStorage
// 里的作业信封来确认"哪些文件真的已完成"。
//
// 反向断言（把行为改错就会失败）：
//   - 重选同一文件夹后，已完成文件不得再发 POST /v1/uploads（计数保持 1）；只补剩余文件。
//   - 路径/大小/修改时间任一不一致时，必须拒绝恢复且**一个上传请求都不发**。
//   - 批次里某个文件 complete 失败时，该文件不得被记成有 blobId，作业也不能进入 PUBLISH。
//   - 存储写失败时上传仍要完成（否则配额场景会卡在 UPLOAD）。
//
// 运行：node web/smoke_folder_resume.mjs（任意工作目录均可）。

import { strict as assert } from 'node:assert';
import { createHash } from 'node:crypto';
import { mkdir, mkdtemp, rename, rm, stat, utimes, writeFile } from 'node:fs/promises';
import { tmpdir } from 'node:os';
import { join } from 'node:path';
import { fileURLToPath } from 'node:url';
import { chromium } from 'playwright-core';
import { createServer } from 'vite';

const kWebDir = fileURLToPath(new URL('.', import.meta.url));
const kProject = '1'.repeat(32);
const kUserId = '6'.repeat(32);
const kPartSize = 4 << 20;
const kCaptureCount = 25;
const kBatchSize = 20; // Transfers.tsx 的批次大小；第一批发排序后前 20 个，第二批 21..25。
const kFailFile = 'a21.bin';
const kStartupMs = 60_000;
const kUiMs = 30_000;

const kSession = {
  user: { id: kUserId, username: 'test', display_name: 'Test' },
  projects: [{ project_id: kProject, name: '测试项目', can_write: true }],
  current_project_id: kProject,
  csrf_token: 'test-csrf',
  expires_at: new Date(Date.now() + 900000).toISOString(),
};

const strRoot = await mkdtemp(join(tmpdir(), 'sp-folder-resume-'));
const strCaptureDir = join(strRoot, 'capture');
const strQuotaDir = join(strRoot, 'quota');

function sha256Hex(arrData) {
  return createHash('sha256').update(arrData).digest('hex');
}
function uploadIdFor(strFilename, strKey) {
  return sha256Hex(`${strFilename}\n${strKey}`).slice(0, 32);
}
function blobIdFor(strUploadId) {
  return sha256Hex(`blob:${strUploadId}`).slice(0, 32);
}

await mkdir(strCaptureDir, { recursive: true });
await mkdir(strQuotaDir, { recursive: true });
for (let nIndex = 1; nIndex <= kCaptureCount; nIndex += 1) {
  const strName = `a${String(nIndex).padStart(2, '0')}.bin`;
  await writeFile(join(strCaptureDir, strName), Buffer.from(`${strName}:` + 'x'.repeat(256 + nIndex)));
}
await writeFile(join(strQuotaDir, 'q1.bin'), Buffer.from('quota-one'));
await writeFile(join(strQuotaDir, 'q2.bin'), Buffer.from('quota-two'));

// 上传桩状态：一个进程内的小服务端，按幂等键返回同一会话，便于断言"是否重传"。
const state = {
  mapUploads: new Map(), // upload_id -> 会话（含 parts / 完成状态）
  mapKeys: new Map(), // Idempotency-Key -> upload_id
  mapCreateCount: new Map(),
  mapPartCount: new Map(),
  mapCompleteAttempts: new Map(),
  mapCompleteSuccess: new Map(),
  setTouched: new Set(), // 刷新之后仍被访问的文件名（用来抓"整批重传"）
  strFailCompleteFor: null,
  vViolations: [], // 契约断言不能在 route 里 assert（会挂住请求），收集后统一失败
  vRouteErrors: [],
};
function bump(mapCounts, strName) {
  mapCounts.set(strName, (mapCounts.get(strName) ?? 0) + 1);
}
function totals() {
  const sum = (mapCounts) => [...mapCounts.values()].reduce((nA, nB) => nA + nB, 0);
  return {
    creates: sum(state.mapCreateCount),
    parts: sum(state.mapPartCount),
    completes: sum(state.mapCompleteSuccess),
  };
}
function countsFor(strName) {
  return {
    creates: state.mapCreateCount.get(strName) ?? 0,
    parts: state.mapPartCount.get(strName) ?? 0,
    completes: state.mapCompleteSuccess.get(strName) ?? 0,
  };
}

// 把 /v1 全部桩成可核对的契约；未知路径 404 并在最后统一断言"没有意外端点"。
function installStubs(page) {
  page.on('pageerror', (errPage) => state.vRouteErrors.push(`pageerror: ${errPage}`));
  return page.route('**/v1/**', async (route) => {
    const request = route.request();
    const strPath = new URL(request.url()).pathname;
    const strMethod = request.method();
    const json = (jsBody, nStatus = 200) =>
      route.fulfill({ status: nStatus, contentType: 'application/json', body: JSON.stringify(jsBody) });
    try {
      if (strPath === '/v1/auth/session') return await json(kSession);
      if (strPath === '/v1/auth/login' && strMethod === 'POST') return await json(kSession);
      if (strPath === '/v1/uploads/options') return await json({ part_size: kPartSize });
      if (strPath === '/v1/uploads' && strMethod === 'GET') {
        return await json({ items: [], next_cursor: null });
      }
      if (strPath === '/v1/uploads' && strMethod === 'POST') {
        const jsBody = request.postDataJSON();
        const strKey = request.headers()['idempotency-key'];
        if (!/^web-upload-[0-9a-f-]+$/.test(strKey ?? '')) {
          state.vViolations.push(`POST /v1/uploads 缺少合法幂等键：${strKey}`);
        }
        // 同一幂等键必须落回同一上传会话（重试续传的前提）。
        let strUploadId = state.mapKeys.get(strKey);
        let hSession = strUploadId ? state.mapUploads.get(strUploadId) : undefined;
        if (!hSession) {
          strUploadId = uploadIdFor(jsBody.filename, strKey);
          hSession = {
            strUploadId, strFilename: jsBody.filename, nSize: jsBody.size,
            strSha: jsBody.sha256, mapParts: new Map(), bComplete: false,
          };
          state.mapUploads.set(strUploadId, hSession);
          state.mapKeys.set(strKey, strUploadId);
        }
        if (hSession.nSize !== jsBody.size || hSession.strSha !== jsBody.sha256) {
          state.vViolations.push(`同一幂等键的大小/摘要不一致：${jsBody.filename}`);
        }
        hSession.strFilename = jsBody.filename;
        bump(state.mapCreateCount, hSession.strFilename);
        state.setTouched.add(hSession.strFilename);
        return await json({
          upload_id: hSession.strUploadId, blob_id: blobIdFor(hSession.strUploadId),
          size: hSession.nSize, sha256: hSession.strSha, part_size: kPartSize,
          state: hSession.bComplete ? 'COMPLETE' : 'OPEN',
        }, 201);
      }
      const vParts = strPath.split('/').filter(Boolean); // ["v1","uploads",id,...]
      if (vParts[0] === 'v1' && vParts[1] === 'uploads' && vParts.length >= 3) {
        const hSession = state.mapUploads.get(vParts[2]);
        if (!hSession) {
          return await json({ error: { code: 'not_found', message: '上传会话不存在' } }, 404);
        }
        state.setTouched.add(hSession.strFilename);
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
          hSession.mapParts.set(nPart, { number: nPart, size: arrBody.length, sha256: strPartDigest });
          bump(state.mapPartCount, hSession.strFilename);
          return await json(hSession.mapParts.get(nPart));
        }
        if (vParts[3] === 'complete' && strMethod === 'POST') {
          bump(state.mapCompleteAttempts, hSession.strFilename);
          if (state.strFailCompleteFor === hSession.strFilename) {
            // 只失败一次：模拟对象存储瞬时 503 / 完成请求被打断，会话仍是 OPEN。
            state.strFailCompleteFor = null;
            return await json({ error: { code: 'unavailable', message: '对象存储暂时不可用（模拟 503）' } }, 503);
          }
          hSession.bComplete = true;
          bump(state.mapCompleteSuccess, hSession.strFilename);
          return await json({
            blob_id: blobIdFor(hSession.strUploadId), size: hSession.nSize,
            sha256: hSession.strSha, state: 'COMPLETE',
          });
        }
      }
      return await json({ error: { code: 'unexpected_route', message: strPath } }, 404);
    } catch (errRoute) {
      state.vRouteErrors.push(`路由异常 ${strMethod} ${strPath}: ${String(errRoute)}`);
      await route.abort().catch(() => undefined);
      return undefined;
    }
  });
}

async function waitForTransfersUI(page) {
  try {
    await page.locator('input[type=file]').waitFor({ timeout: kStartupMs });
  } catch (errWait) {
    const strBody = await page.locator('body').innerText().catch(() => '(无法读取页面文本)');
    throw new Error(
      `传输页未在 ${kStartupMs}ms 内渲染：${strBody.slice(0, 500)}；错误=${state.vRouteErrors.join(' | ')}`,
      { cause: errWait },
    );
  }
}

function readJob(page) {
  return page.evaluate((strProject) => {
    const strRaw = localStorage.getItem(`sp.folder.jobs.${strProject}`);
    return strRaw ? JSON.parse(strRaw) : null;
  }, kProject);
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
  const strUrl = `http://127.0.0.1:${nPort}/#/transfers`;
  browser = await chromium.launch({ channel: 'chromium-headless-shell', args: ['--no-sandbox'] });

  // —— 场景 1/2：批次部分失败 → UPLOAD 阶段刷新仍在 → 重选只补剩余文件 ——
  const context = await browser.newContext();
  const page = await context.newPage();
  await installStubs(page);
  await page.goto(strUrl);
  await waitForTransfersUI(page);
  state.strFailCompleteFor = kFailFile;
  await page.locator('input[type=file]').setInputFiles(strCaptureDir);

  await page.getByText(/有 1 个文件上传失败/).waitFor({ timeout: kUiMs });
  await page.getByText(/上传未完成，可重新选择同一文件夹后继续/).waitFor();
  {
    const elRow = page.locator('.transfer-jobs-table tbody tr').filter({ hasText: `capture/${kFailFile}` });
    assert.equal(await elRow.count(), 1, '失败文件必须出现在传输作业表');
    const strRowText = await elRow.innerText();
    assert.ok(strRowText.includes('失败'), `失败文件必须标为失败，而不是完成：${strRowText}`);
    // POST 的 5xx 不自动重放，界面展示传输层归一的 HTTP 状态（不是"完成"）。
    assert.ok(strRowText.includes('HTTP 503'), `失败原因必须可读：${strRowText}`);
    const strNote = await page.locator('.card').first().innerText();
    assert.match(strNote, new RegExp(`${kFailFile}: HTTP 503`), '批次失败说明必须点名文件与原因');
  }
  assert.equal(await page.getByText(/发布前确认：capture/).count(), 0, '有文件失败时不能进入发布阶段');
  assert.equal(await page.getByText(/已创建 .* 个数据包/).count(), 0, '失败时不得创建数据包');

  // 已完成 24/25：每个成功文件立即落盘；第二批里 a21 的 complete 失败。
  await page.getByText(/已完成 24\/25 个文件/).waitFor();
  const jsJobFail = (await readJob(page)).arrJobs[0];
  assert.equal(jsJobFail.strStage, 'UPLOAD', '失败后作业必须留在 UPLOAD 阶段');
  assert.equal(jsJobFail.arrFiles.filter((jsFile) => jsFile.strBlobId).length, kCaptureCount - 1);
  assert.equal(jsJobFail.arrFiles.find((jsFile) => jsFile.strPath === kFailFile).strBlobId, undefined,
    'complete 失败的文件不得被记成已完成（「不把失败当成功」的核心断言）');
  assert.equal(state.mapCompleteSuccess.get(kFailFile) ?? 0, 0);
  for (let nIndex = 1; nIndex <= kBatchSize; nIndex += 1) {
    const strName = `a${String(nIndex).padStart(2, '0')}.bin`;
    assert.deepEqual(countsFor(strName), { creates: 1, parts: 1, completes: 1 }, `${strName} 完成一次`);
  }
  for (const strName of ['a22.bin', 'a23.bin', 'a24.bin', 'a25.bin']) {
    assert.equal(state.mapCompleteSuccess.get(strName), 1, `${strName} 在同一批次里成功`);
  }
  console.log('ok 批次部分失败：失败文件未被记成完成，作业留在 UPLOAD 阶段（24/25）');

  // 刷新：作业必须仍在 UPLOAD 阶段，并提示重选同一文件夹。
  await page.reload();
  await page.getByText(/上次文件夹上传未完成：「capture」/).waitFor({ timeout: kUiMs });
  await page.getByText(/已完成 24\/25 个文件/).waitFor();
  assert.equal(await page.getByText(/发布前确认：capture/).count(), 0);
  assert.equal((await readJob(page)).arrJobs[0].strStage, 'UPLOAD');
  console.log('ok 刷新后 UPLOAD 阶段作业仍在，提示重选同一文件夹（24/25）');

  // 重选同一份文件夹（文件一个字节都没改）：只补 a21。
  state.setTouched = new Set();
  const nCreateBaseline = totals().creates;
  await page.locator('input[type=file]').setInputFiles(strCaptureDir);
  await page.getByText(/发布前确认：capture/).waitFor({ timeout: kStartupMs });
  await page.getByText(/25 个文件已上传/).waitFor();

  // 刷新后只允许碰 a21：已完成文件若被重传，create 计数会变成 2。
  assert.deepEqual([...state.setTouched].sort(), ['a21.bin'],
    '重选后只允许补剩余文件，不得再碰已完成的 a01..a20');
  for (let nIndex = 1; nIndex <= kBatchSize; nIndex += 1) {
    const strName = `a${String(nIndex).padStart(2, '0')}.bin`;
    assert.deepEqual(countsFor(strName), { creates: 1, parts: 1, completes: 1 },
      `${strName} 已完成后不得被重新上传`);
  }
  // a21 靠上传会话续传（GET 会话 → 跳过已存在分片 → 只补 complete）；其余 4 个保持已完成状态。
  assert.deepEqual(countsFor(kFailFile), { creates: 1, parts: 1, completes: 1 });
  assert.equal(state.mapCompleteAttempts.get(kFailFile), 2, 'a21 的 complete 应失败一次、续传成功一次');
  for (const strName of ['a22.bin', 'a23.bin', 'a24.bin', 'a25.bin']) {
    assert.deepEqual(countsFor(strName), { creates: 1, parts: 1, completes: 1 }, `${strName} 不得重传`);
  }
  assert.equal(totals().creates - nCreateBaseline, 0, '刷新后不允许新建会话（仅 a21 走续传）');
  assert.equal(await page.getByText(/发布前确认：capture/).count(), 1);
  const jsJobDone = (await readJob(page)).arrJobs[0];
  assert.equal(jsJobDone.strStage, 'PUBLISH');
  assert.equal(jsJobDone.arrFiles.filter((jsFile) => jsFile.strBlobId).length, kCaptureCount);
  console.log('ok 重选同一文件夹只补失败的 1 个文件；已完成文件零重传，作业进入 PUBLISH');

  // —— 场景 3/4/5：拒绝恢复。每个场景都用一次真实上传（complete 失败）留下 UPLOAD 作业，
  //    然后只改目标文件的一个维度；不依赖"改回原值"，避免把测试建立在文件系统时间精度上。——
  async function openUploadStageJob(strFolder, strFile, strBody) {
    const strDir = join(strRoot, strFolder);
    await mkdir(strDir, { recursive: true });
    await writeFile(join(strDir, strFile), Buffer.from(strBody));
    const contextJob = await browser.newContext();
    const pageJob = await contextJob.newPage();
    await installStubs(pageJob);
    await pageJob.goto(strUrl);
    await waitForTransfersUI(pageJob);
    state.strFailCompleteFor = strFile;
    await pageJob.locator('input[type=file]').setInputFiles(strDir);
    await pageJob.getByText(/有 1 个文件上传失败/).waitFor({ timeout: kUiMs });
    await pageJob.reload();
    await pageJob.getByText(new RegExp(`上次文件夹上传未完成：「${strFolder}」`)).waitFor({ timeout: kStartupMs });
    await pageJob.getByText(/已完成 0\/1 个文件/).waitFor();
    return { context: contextJob, page: pageJob, strDir };
  }
  async function expectRejected(pageJob, strDir, strErrorPattern) {
    const nBefore = totals();
    await pageJob.locator('input[type=file]').setInputFiles(strDir);
    await pageJob.getByText(strErrorPattern).waitFor({ timeout: 10000 });
    assert.deepEqual(totals(), nBefore, `拒绝恢复时不得发起上传（${strErrorPattern}）`);
    assert.equal((await readJob(pageJob)).arrJobs[0].strStage, 'UPLOAD', '拒绝后作业仍在 UPLOAD');
  }

  // 大小不一致
  {
    const jsJob = await openUploadStageJob('ms_size', 'size.bin', 'size-original');
    await writeFile(join(jsJob.strDir, 'size.bin'), Buffer.from('size-original-plus'));
    await expectRejected(jsJob.page, jsJob.strDir, /文件大小已变化：size\.bin/);
    console.log('ok 大小不一致拒绝恢复，UI 给出可读错误，未发起任何上传');
    await jsJob.context.close();
  }
  // 修改时间不一致（内容与大小都不变）
  {
    const jsJob = await openUploadStageJob('ms_mtime', 'mtime.bin', 'mtime-original');
    const nMtime = Math.floor((await stat(join(jsJob.strDir, 'mtime.bin'))).mtimeMs);
    await utimes(join(jsJob.strDir, 'mtime.bin'), new Date(nMtime + 5000), new Date(nMtime + 5000));
    await expectRejected(jsJob.page, jsJob.strDir, /文件修改时间已变化：mtime\.bin/);
    console.log('ok 修改时间不一致拒绝恢复，UI 给出可读错误，未发起任何上传');
    await jsJob.context.close();
  }
  // 路径不一致：同名文件被换名；再补一个多余文件走数量校验。
  {
    const jsJob = await openUploadStageJob('ms_path', 'path.bin', 'path-original');
    await rename(join(jsJob.strDir, 'path.bin'), join(jsJob.strDir, 'path-renamed.bin'));
    await expectRejected(jsJob.page, jsJob.strDir, /缺少文件：path\.bin/);
    await rename(join(jsJob.strDir, 'path-renamed.bin'), join(jsJob.strDir, 'path.bin'));
    await writeFile(join(jsJob.strDir, 'extra.bin'), Buffer.from('extra'));
    await expectRejected(jsJob.page, jsJob.strDir, /文件数量不一致：需要 1 个，实际 2 个/);
    console.log('ok 路径不一致（换名）与文件数量不一致均拒绝恢复，UI 错误可读，未发起任何上传');
    await jsJob.context.close();
  }

  // —— 场景 6：一次写失败后恢复，成功持久化后清除降级提示 ——
  const contextQuota = await browser.newContext();
  const pageQuota = await contextQuota.newPage();
  await installStubs(pageQuota);
  await pageQuota.addInitScript(() => {
    let nFolderWrites = 0;
    const fnSetItem = Storage.prototype.setItem;
    Storage.prototype.setItem = function setItem(strKey, strValue) {
      if (String(strKey).startsWith('sp.folder.jobs.') && !String(strKey).endsWith('.probe')) {
        nFolderWrites += 1;
        window.__folderJobWrites = nFolderWrites;
        if (nFolderWrites === 2) {
          throw new DOMException('The quota has been exceeded.', 'QuotaExceededError');
        }
      }
      return fnSetItem.call(this, strKey, strValue);
    };
  });
  await pageQuota.goto(strUrl);
  await waitForTransfersUI(pageQuota);
  await pageQuota.locator('input[type=file]').setInputFiles(strQuotaDir);
  await pageQuota.getByText(/发布前确认：quota/).waitFor({ timeout: kStartupMs });
  assert.equal(await pageQuota.getByText(/浏览器存储不可用/).count(), 0,
    '最后一次成功持久化后应清除降级提示');
  const nFolderWrites = await pageQuota.evaluate(() => window.__folderJobWrites ?? 0);
  assert.ok(nFolderWrites >= 3, `应经历一次失败写入和后续成功写入，实际 ${nFolderWrites} 次`);
  const jsQuotaJob = (await readJob(pageQuota)).arrJobs[0];
  assert.equal(jsQuotaJob.strStage, 'PUBLISH', '失败写入后的重试必须把发布阶段快照落盘');
  assert.equal(jsQuotaJob.arrFiles.filter((jsFile) => jsFile.strBlobId).length, 2);
  for (const strName of ['q1.bin', 'q2.bin']) {
    assert.deepEqual(countsFor(strName), { creates: 1, parts: 1, completes: 1 },
      `${strName} 在存储失败下仍要传完`);
  }
  console.log('ok localStorage 单次写入失败：上传完成，成功持久化后清除提示');

  // 刷新后作业仍可恢复（最后一次写入成功），不残留告警、页面不崩。
  await pageQuota.reload();
  await waitForTransfersUI(pageQuota);
  await pageQuota.getByText(/发布前确认：quota/).waitFor({ timeout: kUiMs });
  assert.equal(await pageQuota.getByText(/浏览器存储不可用/).count(), 0);
  assert.equal(await pageQuota.getByText(/上次文件夹上传未完成/).count(), 0);
  console.log('ok 存储写入失败后刷新：发布阶段作业仍可恢复，页面正常');

  // —— 场景 7：永久配额失败，上传开始/完成/刷新后均保留可见警告 ——
  const contextPermanent = await browser.newContext();
  const pagePermanent = await contextPermanent.newPage();
  await installStubs(pagePermanent);
  await pagePermanent.addInitScript(() => {
    const fnSetItem = Storage.prototype.setItem;
    Storage.prototype.setItem = function (key, value) {
      if (String(key).startsWith('sp.folder.jobs.')) {
        throw new DOMException('Quota exhausted', 'QuotaExceededError');
      }
      return fnSetItem.call(this, key, value);
    };
  });
  await pagePermanent.goto(strUrl);
  await waitForTransfersUI(pagePermanent);
  const warning = pagePermanent.getByRole('status').filter({ hasText: '浏览器存储不可用' });
  await warning.waitFor();
  const beforePermanent = totals();
  await pagePermanent.locator('input[type=file]').setInputFiles(strQuotaDir);
  await warning.waitFor({ state: 'visible' });
  await pagePermanent.getByText(/发布前确认：quota/).waitFor({ timeout: kStartupMs });
  assert.equal(await warning.isVisible(), true, '上传完成后不能清除持久降级警告');
  assert.equal(totals().completes - beforePermanent.completes, 2, '存储永久失败仍真实完成上传');
  assert.equal(await readJob(pagePermanent), null, '永久失败不能伪造已持久化作业');
  await pagePermanent.reload();
  await waitForTransfersUI(pagePermanent);
  await warning.waitFor({ state: 'visible' });
  assert.equal(await pagePermanent.getByText(/发布前确认：quota/).count(), 0);
  assert.equal(await readJob(pagePermanent), null);
  console.log('ok 永久配额失败：上传仍完成；开始、完成、刷新后均明确说明恢复降级');
  await contextPermanent.close();

  assert.deepEqual(state.vViolations, [], `契约违例：${state.vViolations.join('；')}`);
  assert.deepEqual(state.vRouteErrors, [], `浏览器/桩错误：${state.vRouteErrors.join('；')}`);
  console.log('ok 文件夹恢复冒烟全部通过（无契约违例、无页面错误）');
} finally {
  await browser?.close().catch(() => undefined);
  await server?.close().catch(() => undefined);
  await rm(strRoot, { recursive: true, force: true }).catch(() => undefined);
}
