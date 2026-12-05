// 传输记录合并规则（web/src/transfers/history.ts）契约测试。
//
// 覆盖的判据：
// - 列表显示名优先服务端保存的原始文件名，旧记录（无文件名）回落到上传 ID 前缀；
// - 本地"成功"上传行在服务端已返回同一 blob 后不再渲染（服务端是完成记录的唯一来源），
//   但在途/失败/下载作业必须始终可见——错误不能因为重拉列表而消失。
import { strict as assert } from 'node:assert';
import { execFileSync } from 'node:child_process';
import { mkdtempSync, rmSync } from 'node:fs';
import { tmpdir } from 'node:os';
import { join } from 'node:path';
import { pathToFileURL } from 'node:url';

const strRoot = new URL('.', import.meta.url).pathname;
const strTemp = mkdtempSync(join(tmpdir(), 'sp-transfer-history-'));
try {
  const strOutput = join(strTemp, 'history.mjs');
  execFileSync('node_modules/.bin/esbuild', [
    'src/transfers/history.ts', '--bundle', '--format=esm', '--platform=node', `--outfile=${strOutput}`,
  ], { cwd: strRoot, stdio: 'pipe' });
  const { uploadDisplayName, shouldShowLocalJob, formatDuration } = await import(pathToFileURL(strOutput).href);

  const strUpload = 'a'.repeat(32), strBlob = 'b'.repeat(32);
  assert.equal(uploadDisplayName({ filename: 'episode_386.mcap', upload_id: strUpload }), 'episode_386.mcap');
  assert.equal(uploadDisplayName({ filename: '   ', upload_id: strUpload }), '上传 aaaaaaaa');
  assert.equal(uploadDisplayName({ filename: '', upload_id: strUpload }), '上传 aaaaaaaa');
  console.log('ok 显示名优先 filename，旧记录回落到 upload_id 前缀');

  assert.equal(formatDuration(0), '0 秒');
  assert.equal(formatDuration(59), '59 秒');
  assert.equal(formatDuration(60), '1 分');
  assert.equal(formatDuration(61), '1 分 1 秒');
  assert.equal(formatDuration(3600), '1 小时');
  assert.equal(formatDuration(3660), '1 小时 1 分');
  assert.equal(formatDuration(null), '—');
  assert.equal(formatDuration(-1), '—');
  console.log('ok 传输耗时格式化（秒/分/小时、未知与负值）');

  const job = (overrides) => ({
    strId: 'job-1', strProject: 'p1', strKind: 'upload', strState: 'SUCCEEDED',
    strSource: 'a.mcap', strTarget: '服务端 Blob', strPhase: '完成', nDone: 1, nTotal: 1,
    dSpeed: 0, strBlobId: strBlob, ...overrides,
  });
  assert.equal(shouldShowLocalJob(job()), false,
    '成功上传一律由服务端记录展示（完成记录唯一来源），删除后本地行也不能复活');
  assert.equal(shouldShowLocalJob(job({ strState: 'FAILED' })), true,
    '失败行必须保留：服务端 COMPLETE 记录不能替代错误提示');
  assert.equal(shouldShowLocalJob(job({ strState: 'RUNNING' })), true,
    '在途行必须保留（进度是本地瞬时状态）');
  assert.equal(shouldShowLocalJob(job({ strKind: 'download', strState: 'SUCCEEDED' })), true,
    '下载没有服务端历史记录，始终由本地渲染');
  console.log('ok 本地成功上传不渲染，在途/失败/下载行保留');
} finally {
  rmSync(strTemp, { recursive: true, force: true });
}
