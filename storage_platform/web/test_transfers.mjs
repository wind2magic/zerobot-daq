import { strict as assert } from 'node:assert';
import { createHash } from 'node:crypto';
import { File } from 'node:buffer';
import { execFileSync } from 'node:child_process';
import { mkdtempSync, rmSync } from 'node:fs';
import { tmpdir } from 'node:os';
import { join } from 'node:path';
import { pathToFileURL } from 'node:url';
const strRoot = new URL('.', import.meta.url).pathname;
const strTemp = mkdtempSync(join(tmpdir(), 'sp-transfers-'));
async function bundle(strSource) {
  const strOutput = join(strTemp, strSource + '.mjs');
  execFileSync('node_modules/.bin/esbuild', [`src/transfers/${strSource}.ts`, '--bundle', '--format=esm', '--platform=node', `--outfile=${strOutput}`], { cwd: strRoot, stdio: 'pipe' });
  return import(pathToFileURL(strOutput).href);
}
try {
  const ops = await bundle('operations');
  const { groupFolderSelection } = await bundle('folderUpload');
  {
    const mk = (name, rel) => {
      const f = new File(['x'], name);
      Object.defineProperty(f, 'webkitRelativePath', { value: rel, configurable: true });
      return f;
    };
    const vGroups = groupFolderSelection([
      mk('a.bin', 'alpha/data/a.bin'),
      mk('b.bin', 'beta/b.bin'),
      mk('nested.bin', 'alpha/meta/nested.bin'),
    ]);
    assert.deepEqual(vGroups.map((g) => g.strName), ['alpha', 'beta']);
    assert.deepEqual(vGroups[0].vFiles.map((f) => f.strPath), ['data/a.bin', 'meta/nested.bin']);
    assert.equal(vGroups[1].vFiles[0].strPath, 'b.bin');
    console.log('ok 文件夹选择按顶层目录分组，包内保留相对路径');
  }
  const { TransferTransport, retryBackoffMs, retryDelayMs } = await bundle('transport');
  const { hashBlob, hashFileParts } = await bundle('hash-core');
  const { validateEntries } = await bundle('filesystem');
  const mapStorage = new Map();
  globalThis.localStorage = { getItem: (strKey) => mapStorage.get(strKey) ?? null,
    setItem: (strKey, strValue) => mapStorage.set(strKey, strValue), removeItem: (strKey) => mapStorage.delete(strKey) };
  // 明文 HTTP（非安全上下文）下 crypto.randomUUID 不存在——传输作业不得因此
  // 全部失败。用只有 getRandomValues 的 crypto 模拟该环境；旧实现调 randomUUID 会抛错。
  const webcrypto = (await import('node:crypto')).webcrypto;
  Object.defineProperty(globalThis, 'crypto', {
    value: { getRandomValues: (arr) => webcrypto.getRandomValues(arr) },
    configurable: true, writable: true,
  });
  const digest = (arrData) => createHash('sha256').update(arrData).digest('hex');
  const createHasher = () => {
    let hHash;
    return { hash: hashBlob, begin: async () => { hHash = createHash('sha256'); },
      update: async (arrData) => hHash.update(arrData), finish: async () => hHash.digest('hex') };
  };
  // 分片级哈希计数：整文件 9 字节、存储键 JSON 都远大于 3，故 size===3 只可能是分片。
  const nPartHashes = { n: 0 };
  const createCountingHasher = () => {
    const base = createHasher();
    return { ...base, hash: async (blob, fnProgress) => {
      if (blob.size === 3) nPartHashes.n += 1;
      return base.hash(blob, fnProgress);
    } };
  };
  const scope = { strEndpoint: 'https://storage.test', strUserId: 'u1', strProject: 'p1',
    fnGetCsrf: () => 'csrf-current', fnOnAuthError: async () => {} };
  for (const arrSource of [Buffer.alloc(0), Buffer.from('123456789'), Buffer.alloc((1 << 20) + 37, 0x91)]) {
    assert.equal(await hashBlob(new Blob([arrSource])), digest(arrSource));
  }
  console.log('ok 空文件与跨块增量摘要');
  for (const nSize of [0, 11, (1 << 20) + 19, (2 << 20) + 7]) {
    const bytes = Buffer.alloc(nSize, 0x45);
    const source = new Blob([bytes]);
    let nReadBytes = 0;
    const originalSlice = source.slice.bind(source);
    source.slice = (start, end) => { nReadBytes += Math.min(end, source.size) - start; return originalSlice(start, end); };
    const hashes = await hashFileParts(source, 700_001);
    assert.equal(nReadBytes, nSize, '整体与分片摘要只扫描一遍源字节');
    assert.equal(hashes.strDigest, digest(bytes));
    assert.deepEqual(hashes.vPartDigests, Array.from({ length: Math.ceil(nSize / 700_001) },
      (_, n) => digest(bytes.subarray(n * 700_001, (n + 1) * 700_001))));
  }

  const arrSource = Buffer.from('123456789');
  const fileSource = new File([arrSource], 'source.mcap');
  const strUpload = 'a'.repeat(32), strBlob = 'b'.repeat(32);
  let nCreated = 0, bInterrupt = true;
  const mapParts = new Map();
  const session = () => ({ upload_id: strUpload, blob_id: strBlob, size: arrSource.length,
    sha256: digest(arrSource), part_size: 3, state: 'OPEN', parts: [...mapParts.values()] });
  const clientUpload = {
    json: async (strPath, strMethod, jsBody, mapHeaders) => {
      if (strPath === '/v1/uploads') {
        nCreated += 1;
        assert.equal(jsBody.sha256, digest(arrSource));
        assert.equal(jsBody.filename, 'source.mcap', '创建上传时携带展示文件名（服务端列表回显）');
        assert.ok([...mapStorage.values()].some((strValue) => JSON.parse(strValue).strKey === mapHeaders['Idempotency-Key']));
        return session();
      }
      if (strPath.endsWith('/complete')) {
        assert.equal(mapParts.size, 3);
        return { blob_id: strBlob, size: arrSource.length, sha256: digest(arrSource), state: 'COMPLETE' };
      }
      return session();
    },
    request: async (strPath, jsInit) => {
      const nPart = Number(strPath.split('/').pop());
      if (nPart === 1 && bInterrupt) throw new Error('断网');
      assert.ok(!mapParts.has(nPart), '续传不得重复发送已存在分片');
      const arrPart = new Uint8Array(await jsInit.body.arrayBuffer());
      assert.equal(jsInit.headers['X-Content-SHA256'], digest(arrPart));
      mapParts.set(nPart, { number: nPart, size: arrPart.length, sha256: digest(arrPart) });
      return new Response('{}');
    },
  };
  let nCompletedCallbacks = 0;
  const fnCompleted = (strCompletedBlob) => {
    nCompletedCallbacks += 1;
    assert.equal(strCompletedBlob, strBlob);
    assert.equal(mapStorage.size, 1, '文件夹完成状态必须在单文件恢复记录清理前持久化');
  };
  await assert.rejects(ops.uploadFile(fileSource, scope, clientUpload, createHasher(), new AbortController().signal, () => {}, undefined, undefined, fnCompleted), /断网/);
  assert.equal(nCompletedCallbacks, 0, '未完成上传不得回报成功');
  assert.equal(mapParts.size, 1);
  bInterrupt = false;
  nPartHashes.n = 0;
  assert.equal(await ops.uploadFile(fileSource, scope, clientUpload, createCountingHasher(), new AbortController().signal, () => {}, undefined, undefined, fnCompleted), strBlob);
  assert.equal(nCompletedCallbacks, 1, '恢复完成后必须恰好一次回报 Blob');
  assert.equal(nCreated, 1);
  assert.equal(mapStorage.size, 0);
  // 9 字节 / 3 字节一片 = 3 片；第 0 片已上传，恢复时只允许对第 1、2 片求摘要。
  // 旧实现先哈希再查 partExisting，这里会是 3（已存在分片被整段重读重算）。
  assert.equal(nPartHashes.n, 2, '恢复时不得重算已上传分片的摘要');
  console.log('ok 上传恢复、分片校验、持久化幂等键与清理、恢复不重算已上传分片');

  // 已存在分片长度不符 → 停止续传（重排后仍保留该保护；不做摘要，长度即可判定）。
  {
    const arrChanged = Buffer.from('123456789');
    const clientMismatch = {
      json: async () => ({ upload_id: strUpload, blob_id: strBlob, size: arrChanged.length,
        sha256: digest(arrChanged), part_size: 3, state: 'OPEN',
        parts: [{ number: 0, size: 2, sha256: digest(Buffer.from('12')) }] }),
      request: async () => { throw new Error('已存在的分片不得重传'); },
    };
    await assert.rejects(
      ops.uploadFile(new File([arrChanged], 'changed.mcap'), scope, clientMismatch, createHasher(),
        new AbortController().signal, () => {}),
      /源文件已变化或服务端分片不一致/);
    mapStorage.clear();
    console.log('ok 已存在分片长度不符时停止续传');
  }

  // localStorage 写失败（QuotaExceededError/隐私模式）不得中断上传，也不得留下残留键。
  {
    const arrSmall = Buffer.from('quota-failure');
    const strUploadQuota = 'c'.repeat(32), strBlobQuota = 'd'.repeat(32);
    const sessionQuota = { upload_id: strUploadQuota, blob_id: strBlobQuota, size: arrSmall.length,
      sha256: digest(arrSmall), part_size: arrSmall.length, state: 'OPEN', parts: [] };
    const mapWrites = new Map();
    let nWriteAttempts = 0;
    const storeFailing = {
      getItem: (strKey) => mapWrites.get(strKey) ?? null,
      // 真实 QuotaExceededError 可能发生在"已写入一部分之后"：这里模拟残留半条记录，
      // 断言失败路径会清掉它，否则下次恢复会拿旧键去查一个不存在的会话。
      setItem: (strKey, strValue) => {
        nWriteAttempts += 1;
        mapWrites.set(strKey, strValue);
        throw new DOMException('配额已满', 'QuotaExceededError');
      },
      removeItem: (strKey) => mapWrites.delete(strKey),
    };
    const clientQuota = {
      json: async (strPath) => strPath === '/v1/uploads' ? sessionQuota
        : strPath.endsWith('/complete')
          ? { blob_id: strBlobQuota, size: arrSmall.length, sha256: digest(arrSmall), state: 'COMPLETE' }
          : sessionQuota,
      request: async () => new Response('{}'),
    };
    let nQuotaProgress = 0;
    const strBlobQuotaResult = await ops.uploadFile(new File([arrSmall], 'quota.bin'), scope,
      clientQuota, createHasher(), new AbortController().signal,
      () => { nQuotaProgress += 1; }, storeFailing);
    assert.equal(strBlobQuotaResult, strBlobQuota, '恢复信息写失败不得中断上传');
    assert.ok(nWriteAttempts > 0, '上传确实尝试写恢复信息（注入的存储被使用）');
    assert.equal(mapWrites.size, 0, '写入失败后必须清理残留的恢复键');
    assert.ok(nQuotaProgress > 0, '进度回调仍应推进到完成');
    console.log('ok 恢复信息写入失败（QuotaExceededError）不中断上传且清理残留键');
  }

  // 退避抖动：传输与下载共用同一实现；固定值会让多个作业在同一毫秒一起重试。
  {
    const fnRandom = Math.random;
    Math.random = () => 0.5;
    try {
      assert.equal(retryBackoffMs(0), 500);
      assert.equal(retryBackoffMs(3), 4000);
      assert.equal(retryBackoffMs(10), 10000, '退避有 10s 上限');
      assert.equal(retryDelayMs(0), 750, '500ms + 0.5*500ms 抖动');
      assert.equal(retryDelayMs(10), 10250, '抖动加在上限之上，不缩短等待');
      assert.equal(retryDelayMs(0, 3000), 3250, 'Retry-After 作为下限，再加抖动');
    } finally { Math.random = fnRandom; }
    console.log('ok 重试退避：指数上限 + 抖动 + Retry-After 下限（传输与下载共用）');
  }
  let nRequests = 0, strCsrf = 'csrf-first', nAuthErrors = 0;
  const scoped = { ...scope, fnGetCsrf: () => strCsrf,
    fnOnAuthError: async (errAuth) => { nAuthErrors += 1; assert.ok([401, 403].includes(errAuth.status)); strCsrf = 'csrf-refreshed'; } };
  globalThis.fetch = async (strUrl, jsInit) => {
    assert.equal(jsInit.credentials, 'include');
    assert.equal(jsInit.headers.get('Authorization'), null);
    assert.equal(jsInit.headers.get('X-Project-ID'), 'p1');
    assert.equal(jsInit.headers.get('X-User-ID'), 'u1');
    assert.equal(jsInit.headers.get('X-CSRF-Token'), strCsrf);
    nRequests += 1;
    return new Response(JSON.stringify({ error: { code: 'csrf_failed' } }), { status: 403 });
  };
  const transport = new TransferTransport(scoped, new AbortController().signal);
  await assert.rejects(transport.request('/v1/uploads', { method: 'POST' }), (errAuth) => errAuth.code === 'csrf_failed');
  assert.equal(nRequests, 1, '鉴权失败的写请求不得自动重放');
  assert.equal(nAuthErrors, 1);
  globalThis.fetch = async (strUrl, jsInit) => {
    assert.equal(jsInit.headers.get('X-CSRF-Token'), 'csrf-refreshed');
    return new Response('{}');
  };
  await transport.request('/v1/uploads', { method: 'POST' });
  globalThis.fetch = async (strUrl, jsInit) => {
    assert.equal(jsInit.headers.get('X-CSRF-Token'), null);
    nRequests += 1;
    return new Response(JSON.stringify({ error: { code: 'session_expired' } }), { status: 401 });
  };
  await assert.rejects(transport.request('/v1/blobs/id'), (errAuth) => errAuth.status === 401);
  assert.equal(nRequests, 2);
  assert.equal(nAuthErrors, 2);
  const controller = new AbortController();
  globalThis.fetch = async () => { queueMicrotask(() => controller.abort()); return new Response('{}', { status: 429, headers: { 'Retry-After': '10' } }); };
  await assert.rejects(new TransferTransport(scope, controller.signal).request('/v1/blobs/id'));
  console.log('ok Cookie 传输、项目与用户固定、CSRF 刷新、401 不重放、限流等待可取消');
  class MemoryFile {
    constructor(strName, arrData = new Uint8Array()) {
      this.name = strName; this.arrData = arrData; this.nModified = Date.now();
    }
    async getFile() { return new File([this.arrData], this.name, { lastModified: this.nModified }); }
    async isSameEntry(hOther) { return this === hOther; }
    async createWritable(options) {
      if (!/^\d+$/.test(this.name) && this.name !== "target-created") {
        assert.equal(options?.mode, "exclusive", "最终文件写入必须请求排他锁");
      }
      if (this.bFailWriter) { this.bFailWriter = false; throw new Error('写入器创建失败'); }
      const vParts = [];
      return { write: async (arrData) => vParts.push(typeof arrData === 'string' ? Buffer.from(arrData) : new Uint8Array(arrData)),
        close: async () => { this.arrData = Buffer.concat(vParts); }, abort: async () => {} };
    }
  }
  class MemoryDirectory {
    constructor(strName) { this.name = strName; this.mapEntries = new Map(); }
    async getFileHandle(strName, jsOptions = {}) {
      if (!this.mapEntries.has(strName)) {
        if (!jsOptions.create) throw new DOMException('missing', 'NotFoundError');
        this.mapEntries.set(strName, new MemoryFile(strName));
      }
      const hFile = this.mapEntries.get(strName);
      if (!(hFile instanceof MemoryFile)) throw new DOMException('type', 'TypeMismatchError');
      return hFile;
    }
    async getDirectoryHandle(strName, jsOptions = {}) {
      if (!this.mapEntries.has(strName)) {
        if (!jsOptions.create) throw new DOMException('missing', 'NotFoundError');
        this.mapEntries.set(strName, new MemoryDirectory(strName));
      }
      const hDir = this.mapEntries.get(strName);
      if (!(hDir instanceof MemoryDirectory)) throw new DOMException('type', 'TypeMismatchError');
      return hDir;
    }
    async removeEntry(strName) { this.mapEntries.delete(strName); }
  }
  const arrDownload = Buffer.alloc(ops.kDownloadBlockSize + 257, 0x73);
  const strDigest = digest(arrDownload);
  const entry = { path: 'dataset/data.bin', blob_id: strBlob, size: arrDownload.length, sha256: strDigest, role: 'raw' };
  const vRanges = [];
  const clientDownload = { request: async (strPath, jsInit = {}) => {
    const mapHeaders = { 'Content-Length': String(arrDownload.length), 'ETag': `"${strDigest}"`, 'X-Content-SHA256': strDigest };
    if (jsInit.method === 'HEAD') return new Response(null, { headers: mapHeaders });
    const nStart = Number(/^bytes=(\d+)-$/.exec(jsInit.headers.Range)[1]);
    vRanges.push(nStart);
    mapHeaders['Content-Range'] = `bytes ${nStart}-${arrDownload.length - 1}/${arrDownload.length}`;
    return new Response(arrDownload.subarray(nStart), { status: 206, headers: mapHeaders });
  } };
  const hRoot = new MemoryDirectory('downloads');
  const controllerDownload = new AbortController();
  await assert.rejects(ops.downloadToDirectory(clientDownload, entry, hRoot, scope, createHasher(), controllerDownload.signal,
    (jsProgress) => { if (jsProgress.nDone === ops.kDownloadBlockSize) controllerDownload.abort(); }));
  assert.deepEqual(vRanges, [0]);
  await ops.downloadToDirectory(clientDownload, entry, hRoot, scope, createHasher(), new AbortController().signal, () => {});
  assert.deepEqual(vRanges, [0, ops.kDownloadBlockSize]);
  const hDataset = await hRoot.getDirectoryHandle('dataset');
  assert.deepEqual((await hDataset.getFileHandle('data.bin')).arrData, arrDownload);
  assert.equal(hDataset.mapEntries.size, 1);
  await ops.downloadToDirectory(clientDownload, entry, hRoot, scope, createHasher(), new AbortController().signal, () => {});
  assert.equal(vRanges.length, 2);
  console.log('ok 连续 GET、磁盘断点恢复、整文件校验、临时清理与同内容跳过');
  (await hDataset.getFileHandle('data.bin')).arrData = Buffer.from('different');
  await assert.rejects(ops.downloadToDirectory(clientDownload, entry, hRoot, scope, createHasher(), new AbortController().signal, () => {}), /内容不同/);
  assert.deepEqual((await hDataset.getFileHandle('data.bin')).arrData, Buffer.from('different'));
  console.log('ok 拒绝覆盖不同内容的既有文件');
  // 下载断点重试必须带抖动（此前是固定的 500 * 2^n）。捕获 setTimeout 的等待时长：
  // 一次网络错误 → 0 次重试 → 500ms 基数 + 0.25*500ms 抖动。
  {
    const arrRetry = Buffer.alloc(ops.kDownloadBlockSize + 1, 0x61);
    const strRetryDigest = digest(arrRetry);
    const entryRetry = { ...entry, path: 'retry-download.bin', size: arrRetry.length,
      sha256: strRetryDigest };
    let bFailOnce = true;
    const clientRetry = { request: async (strPath, jsInit = {}) => {
      const mapHeaders = { 'Content-Length': String(arrRetry.length),
        'ETag': `"${strRetryDigest}"`, 'X-Content-SHA256': strRetryDigest };
      if (jsInit.method === 'HEAD') return new Response(null, { headers: mapHeaders });
      if (bFailOnce) { bFailOnce = false; throw new Error('断网'); }
      const nStart = Number(/^bytes=(\d+)-$/.exec(jsInit.headers.Range)[1]);
      mapHeaders['Content-Range'] = `bytes ${nStart}-${arrRetry.length - 1}/${arrRetry.length}`;
      return new Response(arrRetry.subarray(nStart), { status: 206, headers: mapHeaders });
    } };
    const hRetryRoot = new MemoryDirectory('retry-root');
    const fnSetTimeout = globalThis.setTimeout;
    const fnRandom = Math.random;
    const vDelays = [];
    Math.random = () => 0.25;
    globalThis.setTimeout = (fn, nDelay, ...vRest) => {
      vDelays.push(nDelay);
      return fnSetTimeout(fn, 0, ...vRest);
    };
    try {
      await ops.downloadToDirectory(clientRetry, entryRetry, hRetryRoot, scope, createHasher(),
        new AbortController().signal, () => {});
    } finally {
      globalThis.setTimeout = fnSetTimeout;
      Math.random = fnRandom;
    }
    assert.deepEqual(vDelays, [500 + 0.25 * 500], '下载重试等待为 500ms + 抖动');
    assert.equal((await hRetryRoot.getFileHandle('retry-download.bin')).arrData.toString(),
      arrRetry.toString());
    console.log('ok 下载断点重试带抖动且重试后完成');
  }

  const hBrokenRoot = new MemoryDirectory('broken');
  const originalGet = hBrokenRoot.getFileHandle.bind(hBrokenRoot);
  let bFail = true;
  hBrokenRoot.getFileHandle = async (...vArgs) => {
    const hFile = await originalGet(...vArgs);
    if (vArgs[0] === 'data.bin' && vArgs[1]?.create && bFail) { bFail = false; hFile.bFailWriter = true; }
    return hFile;
  };
  const entryFlat = { ...entry, path: 'data.bin' };
  await assert.rejects(ops.downloadToDirectory(clientDownload, entryFlat, hBrokenRoot, scope, createHasher(), new AbortController().signal, () => {}), /写入器/);
  const nBefore = vRanges.length;
  await ops.downloadToDirectory(clientDownload, entryFlat, hBrokenRoot, scope, createHasher(), new AbortController().signal, () => {});
  assert.equal(vRanges.length, nBefore);
  assert.deepEqual((await hBrokenRoot.getFileHandle('data.bin')).arrData, arrDownload);
  console.log('ok 合并阶段空占位文件恢复并复用全部分段');
  for (const strWindow of ["acquire", "write", "failure"]) {
    const hRaceRoot = new MemoryDirectory(`race-${strWindow}`);
    const fnGet = hRaceRoot.getFileHandle.bind(hRaceRoot);
    const hUserFile = new MemoryFile("data.bin", Buffer.from("USER ORIGINAL CONTENT"));
    hRaceRoot.getFileHandle = async (strName, options) => {
      if (strName === "data.bin" && options?.create && strWindow === "acquire") {
        hRaceRoot.mapEntries.set(strName, hUserFile);
      }
      return fnGet(strName, options);
    };
    await assert.rejects(ops.downloadToDirectory(clientDownload, entryFlat, hRaceRoot, scope,
      createHasher(), new AbortController().signal, (progress) => {
        if (progress.strPhase === "校验并写入" && strWindow !== "acquire") {
          hRaceRoot.mapEntries.set("data.bin", hUserFile);
          if (strWindow === "failure") throw new Error("模拟写入失败");
        }
      }), /出现|变化|模拟写入失败/);
    assert.equal(hRaceRoot.mapEntries.get("data.bin"), hUserFile);
    assert.equal(hUserFile.arrData.toString(), "USER ORIGINAL CONTENT");
  }
  console.log("ok 目标获取/写入/失败窗口出现用户文件时保留原内容，清理不删除目标");
  const hWrong = new MemoryFile('wrong', Buffer.from('old'));
  await assert.rejects(ops.downloadToFile(clientDownload, entry, hWrong,
    { ...createHasher(), finish: async () => '0'.repeat(64) }, new AbortController().signal, () => {}), /SHA-256/);
  assert.deepEqual(hWrong.arrData, Buffer.from('old'));
  console.log('ok 校验失败不提交保存文件');
  const entryHuge = { ...entry, size: ops.kBufferedDownloadLimit + 1 };
  const clientHuge = { request: async () => new Response(null, { headers: { 'Content-Length': String(entryHuge.size), 'ETag': `"${strDigest}"`, 'X-Content-SHA256': strDigest } }) };
  await assert.rejects(ops.downloadBuffered(clientHuge, entryHuge, createHasher(), new AbortController().signal, () => {}), /64 MiB/);
  const blobResult = await ops.downloadBuffered(clientDownload, entry, createHasher(), new AbortController().signal, () => {});
  assert.equal(await hashBlob(blobResult), strDigest);
  console.log('ok 兼容下载内存上限与完整校验');
  // 取消必须覆盖响应头之后的正文读取：网络停在 reader.read() 时也要立即释放。
  {
    const arrStalled = new Uint8Array([1, 2, 3, 4]);
    const strStalledDigest = digest(arrStalled);
    let fnPendingRead = null;
    let nReaderCancels = 0;
    const hSlowReader = {
      read: () => new Promise((fnResolve) => { fnPendingRead = fnResolve; }),
      cancel: async () => { nReaderCancels += 1; fnPendingRead?.({ done: true, value: undefined }); },
      releaseLock: () => {},
    };
    const entryStalled = { ...entry, path: 'stalled/data.bin', size: arrStalled.length,
      sha256: strStalledDigest };
    const clientStalled = { request: async (_strPath, jsInit = {}) => {
      const mapHeaders = { 'Content-Length': String(arrStalled.length),
        'ETag': `"${strStalledDigest}"`, 'X-Content-SHA256': strStalledDigest };
      if (jsInit.method === 'HEAD') return new Response(null, { headers: mapHeaders });
      mapHeaders['Content-Range'] = `bytes 0-${arrStalled.length - 1}/${arrStalled.length}`;
      return { status: 206, headers: new Headers(mapHeaders),
        body: { getReader: () => hSlowReader } };
    } };
    const controllerStalled = new AbortController();
    const pStalled = ops.downloadBuffered(clientStalled, entryStalled, createHasher(),
      controllerStalled.signal, () => {});
    // 让下载进入正文 read()（此时响应头已到、request 已返回），再取消。
    for (let n = 0; n < 20; n += 1) await Promise.resolve();
    controllerStalled.abort(new DOMException('已取消', 'AbortError'));
    const strOutcome = await Promise.race([
      pStalled.then(() => 'resolved', (err) => err?.name ?? String(err)),
      new Promise((fnResolve) => setTimeout(() => fnResolve('timeout'), 1000)),
    ]);
    assert.equal(strOutcome, 'AbortError', '响应头之后取消必须中止正文读取');
    assert.ok(nReaderCancels >= 1, '取消时须 cancel 正文 reader 以释放连接');
    console.log('ok 响应头之后取消仍中止正文读取并释放 reader');
  }
  // 底层 cancel promise 永不 settle：取消后的清理不得等待它，执行必须及时结束。
  {
    const arrStalled = new Uint8Array([9]);
    const strStalledDigest = digest(arrStalled);
    let fnPendingRead = null;
    let bReleased = false;
    const hStuckCancelReader = {
      // 与真实 ReadableStream 一致：cancel 先让挂起的 read 结束，但返回的 promise 永不 settle。
      read: () => new Promise((fnResolve) => { fnPendingRead = fnResolve; }),
      cancel: () => { fnPendingRead?.({ done: true, value: undefined }); return new Promise(() => {}); },
      releaseLock: () => { bReleased = true; },
    };
    const entryStuck = { ...entry, path: 'stuck-cancel/data.bin', size: arrStalled.length,
      sha256: strStalledDigest };
    const clientStuck = { request: async (_strPath, jsInit = {}) => {
      const mapHeaders = { 'Content-Length': String(arrStalled.length),
        'ETag': `"${strStalledDigest}"`, 'X-Content-SHA256': strStalledDigest };
      if (jsInit.method === 'HEAD') return new Response(null, { headers: mapHeaders });
      mapHeaders['Content-Range'] = `bytes 0-${arrStalled.length - 1}/${arrStalled.length}`;
      return { status: 206, headers: new Headers(mapHeaders),
        body: { getReader: () => hStuckCancelReader } };
    } };
    const controllerStuck = new AbortController();
    const pStuck = ops.downloadBuffered(clientStuck, entryStuck, createHasher(),
      controllerStuck.signal, () => {});
    for (let n = 0; n < 20; n += 1) await Promise.resolve();
    controllerStuck.abort(new DOMException('已取消', 'AbortError'));
    const strOutcome = await Promise.race([
      pStuck.then(() => 'resolved', (err) => err?.name ?? String(err)),
      new Promise((fnResolve) => setTimeout(() => fnResolve('timeout'), 1000)),
    ]);
    assert.equal(strOutcome, 'AbortError', 'cancel promise 不 settle 时取消仍要及时结束');
    assert.ok(bReleased, '取消后应释放 reader 锁（不能等待底层 cancel）');
    console.log('ok 底层 cancel 不 settle 时清理不挂起且释放 reader');
  }
  // 取消在响应头之后发生也必须让执行 promise settle，从而归还并发位。
  {
    const { TransferManager } = await bundle('manager');
    const makeStalledClient = () => {
      let fnPending = null;
      const hReader = {
        read: () => new Promise((fnResolve) => { fnPending = fnResolve; }),
        cancel: async () => { fnPending?.({ done: true, value: undefined }); },
        releaseLock: () => {},
      };
      return { request: async (_strPath, jsInit = {}) => {
        const arrBody = new Uint8Array([7]);
        const strBodyDigest = digest(arrBody);
        const mapHeaders = { 'Content-Length': '1', 'ETag': `"${strBodyDigest}"`,
          'X-Content-SHA256': strBodyDigest };
        if (jsInit.method === 'HEAD') return new Response(null, { headers: mapHeaders });
        mapHeaders['Content-Range'] = 'bytes 0-0/1';
        return { status: 206, headers: new Headers(mapHeaders),
          body: { getReader: () => hReader } };
      } };
    };
    const queue = new TransferManager();
    let nStarts = 0;
    const fnSubmit = (strName) => queue.submit('download', 'p', strName, 'dest', async (signal) => {
      nStarts += 1;
      const arrBody = new Uint8Array([7]);
      return ops.downloadBuffered(makeStalledClient(),
        { ...entry, path: strName, size: 1, sha256: digest(arrBody) },
        createHasher(), signal, () => {});
    });
    fnSubmit('a.bin'); fnSubmit('b.bin');
    for (let n = 0; n < 30; n += 1) await Promise.resolve();
    assert.equal(nStarts, 2, '两个并发位均被占用');
    fnSubmit('c.bin');
    for (let n = 0; n < 30; n += 1) await Promise.resolve();
    assert.equal(nStarts, 2, '无空闲并发位时第三个作业保持等待');
    const strFirstId = queue.getSnapshot()[0].strId;
    queue.cancel(strFirstId);
    for (let n = 0; n < 100; n += 1) await Promise.resolve();
    assert.equal(nStarts, 3, '响应头之后取消也必须释放并发位并启动下一个作业');
    queue.cancelAll();
    console.log('ok 响应头之后取消释放并发位');
  }
  for (const strPath of ['../escape', '/absolute', 'a\\b', 'C:/data', 'CON.txt', 'a./b']) assert.throws(() => validateEntries([{ ...entry, path: strPath }]));
  assert.throws(() => validateEntries([{ ...entry, path: 'Data' }, { ...entry, path: 'data/file' }]));
  assert.throws(() => validateEntries([{ ...entry, path: 'data.bin' }, { ...entry, path: 'DATA.BIN' }]));
  console.log('ok 路径穿越、Windows 保留名、大小写与文件目录冲突');
  // 整包下载把包 ID/版本拼进 URL 路径段：非法值必须当场拒绝**且不发请求**。
  // encodeURIComponent('..') 仍是 '..'，编码不能代替校验（§8.3）。
  const { TransferManager } = await bundle('manager');
  let nFetchCalls = 0;
  globalThis.fetch = async () => { nFetchCalls += 1; return new Response('{}'); };
  const manager = new TransferManager();
  {
    // 注入一个等待取消确认的作业，精确覆盖旧操作尚未退出时的暂停/继续与取消/重试。
    const queue = new TransferManager();
    const completions = [];
    let nStarts = 0;
    let nLive = 0;
    const operation = async (signal, progress) => {
      nStarts += 1; nLive += 1;
      assert.equal(nLive, 1, '同一作业不允许旧执行与新执行重叠');
      await new Promise((resolve) => completions.push(resolve));
      progress({ strPhase: '上传', nDone: 99, nTotal: 100 });
      nLive -= 1;
      signal.throwIfAborted();
      return 'done';
    };
    queue.submit('upload', 'p', 'source', 'target', operation);
    const id = queue.getSnapshot()[0].strId;
    queue.pause(id); queue.resume(id);
    assert.equal(nStarts, 1, '暂停执行未退出前不能重新启动');
    completions.shift()();
    for (let n = 0; n < 10; n += 1) await Promise.resolve();
    assert.equal(nStarts, 2);
    queue.cancel(id); queue.retry(id);
    assert.equal(nStarts, 2, '取消执行未退出前重试必须等待');
    completions.shift()();
    for (let n = 0; n < 10; n += 1) await Promise.resolve();
    assert.equal(nStarts, 3);
    assert.equal(queue.getSnapshot()[0].nDone, 0, '旧操作迟到进度不污染重试');
    completions.shift()();
    for (let n = 0; n < 10; n += 1) await Promise.resolve();
    assert.equal(queue.getSnapshot()[0].strState, 'SUCCEEDED');
  }

  {
    const mapStore = new Map();
    globalThis.sessionStorage = {
      getItem: (k) => mapStore.has(k) ? mapStore.get(k) : null,
      setItem: (k, v) => mapStore.set(k, String(v)),
      removeItem: (k) => mapStore.delete(k),
    };
    const qBefore = new TransferManager();
    const never = () => new Promise(() => {});
    qBefore.submit('upload', 'p', 'interrupted.bin', 'server', never);
    const vSaved = JSON.parse(mapStore.get('sp.transfers.interrupted') || '[]');
    assert.equal(vSaved.length, 1, '在途作业须写入会话中断快照');
    const qAfter = new TransferManager();
    assert.equal(qAfter.getInterruptedSnapshot().length, 1, '刷新后须读回中断快照');
    qAfter.clearInterrupted();
    assert.equal(mapStore.has('sp.transfers.interrupted'), false, '确认后清除中断快照');
    delete globalThis.sessionStorage;
  }

  assert.throws(() => manager.downloadPackage('../etc/passwd', 1, scope, { name: 'dest' }), /数据包 ID 非法/);
  assert.throws(() => manager.downloadPackage('A'.repeat(32), 1, scope, { name: 'dest' }), /数据包 ID 非法/);
  assert.throws(() => manager.downloadPackage('a'.repeat(32), 0, scope, { name: 'dest' }), /版本号非法/);
  assert.throws(() => manager.downloadPackage('a'.repeat(32), 1.5, scope, { name: 'dest' }), /版本号非法/);
  assert.equal(nFetchCalls, 0);
  assert.equal(manager.getSnapshot().length, 0);
  console.log('ok 整包下载拒绝非法包 ID/版本，且不发请求');
} finally { rmSync(strTemp, { recursive: true, force: true }); }
