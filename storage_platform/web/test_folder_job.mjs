// 文件夹作业持久化与恢复核对的纯逻辑契约（web/src/transfers/folderJobStore.ts）。
// 浏览器无法跨刷新保留 File/目录句柄，恢复前必须核对路径、大小、修改时间；
// 本测试固定这些判据与存储损坏/写入失败的降级行为。
import { strict as assert } from 'node:assert';
import { execFileSync } from 'node:child_process';
import { mkdtempSync, rmSync } from 'node:fs';
import { tmpdir } from 'node:os';
import { join } from 'node:path';
import { pathToFileURL } from 'node:url';

const strRoot = new URL('.', import.meta.url).pathname;
const strTemp = mkdtempSync(join(tmpdir(), 'sp-folder-job-'));
try {
  const strOutput = join(strTemp, 'folder-job.mjs');
  execFileSync('node_modules/.bin/esbuild', [
    '--bundle', '--format=esm', '--platform=node', `--outfile=${strOutput}`,
  ], { cwd: strRoot, stdio: 'pipe', input:
    'export * from "./src/transfers/folderJobStore.ts";' });
  const lib = await import(pathToFileURL(strOutput).href);
  const {
    createFolderJobs, readFolderJobs, writeFolderJobs, clearFolderJobs, probeFolderJobStore,
    matchFolderSelection, updateFolderJobFile, markFolderJobPublishable,
    getFolderJobEntries, getFolderJobBytes, getFolderJobCompletedCount,
  } = lib;

  const memoryStore = () => {
    const map = new Map();
    return {
      getItem: (k) => (map.has(k) ? map.get(k) : null),
      setItem: (k, v) => { map.set(k, v); },
      removeItem: (k) => { map.delete(k); },
      _map: map,
    };
  };
  const file = (path, size, mtime) => ({ file: { size, lastModified: mtime }, strPath: path });
  const folder = (name, files) => ({ strName: name, vFiles: files });
  const id = (() => { let n = 0; return () => `id-${++n}`; })();
  const project = 'p'.repeat(32);

  const job = createFolderJobs([folder('capture', [
    file('b.mcap', 20, 2000), file('a.mcap', 10, 1000),
  ])], project, id)[0];
  assert.equal(job.strName, 'capture');
  assert.deepEqual(job.arrFiles.map((x) => x.strPath), ['a.mcap', 'b.mcap']);
  assert.equal(job.strStage, 'UPLOAD');
  assert.equal(job.meta.name, 'capture');
  assert.ok(job.keys.package && job.keys.version && job.keys.publish);
  console.log('ok 选择文件夹即生成作业计划：相对路径排序、幂等键、UPLOAD 阶段');

  const store = memoryStore();
  assert.equal(writeFolderJobs(store, project, [job]), true);
  assert.equal(probeFolderJobStore(store, project), true);
  assert.equal(store._map.size, 1, '探针不得遗留键或覆盖现有作业');
  assert.equal(probeFolderJobStore(null, project), false);
  assert.equal(probeFolderJobStore({ ...store, setItem() { throw new Error('quota'); } }, project), false);
  const loaded = readFolderJobs(store, project);
  assert.equal(loaded.length, 1);
  assert.deepEqual(loaded[0].arrFiles.map((x) => x.strPath), ['a.mcap', 'b.mcap']);
  assert.deepEqual(readFolderJobs(store, 'q'.repeat(32)), []);
  console.log('ok 作业写入/读回：项目隔离，文件身份信息完整');

  assert.equal(matchFolderSelection(job, folder('capture', [
    file('a.mcap', 10, 1000), file('b.mcap', 20, 2000),
  ])).bOk, true);
  assert.match(matchFolderSelection(job, folder('other', [
    file('a.mcap', 10, 1000), file('b.mcap', 20, 2000),
  ])).strError, /文件夹名不一致/);
  assert.match(matchFolderSelection(job, folder('capture', [
    file('a.mcap', 11, 1000), file('b.mcap', 20, 2000),
  ])).strError, /大小已变化/);
  assert.match(matchFolderSelection(job, folder('capture', [
    file('a.mcap', 10, 9999), file('b.mcap', 20, 2000),
  ])).strError, /修改时间已变化/);
  assert.match(matchFolderSelection(job, folder('capture', [
    file('a.mcap', 10, 1000),
  ])).strError, /数量不一致/);
  console.log('ok 恢复前核对：名称/数量/路径/大小/修改时间任一不符都拒绝');

  let jsNext = updateFolderJobFile(job, 'a.mcap', { strUploadId: 'c'.repeat(32) });
  assert.equal(jsNext.arrFiles[0].strUploadId, 'c'.repeat(32));
  assert.throws(() => getFolderJobEntries(jsNext), /未完成上传/);
  jsNext = updateFolderJobFile(jsNext, 'a.mcap', { strBlobId: 'a'.repeat(32) });
  jsNext = updateFolderJobFile(jsNext, 'b.mcap', { strBlobId: 'b'.repeat(32) });
  assert.equal(getFolderJobCompletedCount(jsNext), 2);
  assert.equal(getFolderJobBytes(jsNext), 30);
  const entries = getFolderJobEntries(jsNext);
  assert.deepEqual(entries.map((x) => [x.path, x.role, x.blob_id]), [
    ['a.mcap', 'raw', 'a'.repeat(32)], ['b.mcap', 'raw', 'b'.repeat(32)],
  ]);
  console.log('ok 上传状态回写：upload_id/blob_id、完成计数、发布清单');

  const jsPublish = markFolderJobPublishable(jsNext);
  assert.equal(jsPublish.strStage, 'PUBLISH');
  writeFolderJobs(store, project, [jsPublish]);
  assert.equal(readFolderJobs(store, project)[0].strStage, 'PUBLISH');
  const jsBroken = { ...jsPublish, arrFiles: jsPublish.arrFiles.map((x) => ({ ...x, strBlobId: undefined })) };
  writeFolderJobs(store, project, [jsBroken]);
  assert.deepEqual(readFolderJobs(store, project), []);
  console.log('ok PUBLISH 阶段必须所有文件有 Blob；损坏作业拒绝读回');
  writeFolderJobs(store, project, [jsPublish, jsBroken]);
  const vRecovered = readFolderJobs(store, project);
  assert.equal(vRecovered.length, 1);
  assert.equal(vRecovered[0].strStage, 'PUBLISH');
  console.log('ok 单条损坏只丢弃该作业，健康作业仍可恢复');

  const badStore = memoryStore();
  badStore.setItem = () => { throw new Error('quota'); };
  assert.equal(writeFolderJobs(badStore, project, [job]), false);
  assert.deepEqual(readFolderJobs(badStore, project), []);
  store.setItem('sp.folder.jobs.' + project, '{not-json');
  assert.deepEqual(readFolderJobs(store, project), []);
  clearFolderJobs(store, project);
  assert.deepEqual(readFolderJobs(store, project), []);
  console.log('ok 存储写入失败/损坏/清理：降级不抛错，损坏数据不冒充作业');
} finally {
  rmSync(strTemp, { recursive: true, force: true });
}
