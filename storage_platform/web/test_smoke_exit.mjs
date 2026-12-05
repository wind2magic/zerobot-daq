// 执行真实入口代码：清理 Promise 无活动句柄时，超时/信号不能自然退出为成功。
import { strict as assert } from 'node:assert';
import { readFileSync } from 'node:fs';
import { spawnSync } from 'node:child_process';
import { pathToFileURL } from 'node:url';

const files = ['smoke_real_backend.mjs', 'smoke_real_annotation.mjs'];
const root = process.env.SP_SMOKE_EXIT_SOURCE_ROOT ?
  pathToFileURL(process.env.SP_SMOKE_EXIT_SOURCE_ROOT + '/') : new URL('./', import.meta.url);
for (const file of files) {
  const source = readFileSync(new URL(file, root), 'utf8');
  const offset = source.indexOf('// ---- 入口：超时看门狗 + 信号处理 + 统一清理 ----');
  assert.ok(offset >= 0, `${file}: missing entry point`);
  const entry = source.slice(offset);
  for (const scenario of ['timeout', 'SIGTERM', 'SIGINT', 'failure', 'signal-cleanup', 'success']) {
    const code = `
      let bTimedOut = false;
      const kTotalTimeoutMs = ${scenario === 'timeout' ? 10 : 1000};
      const nPass = 1, vFailures = [], strPackage = 'test', nSourceVersion = 1;
      const jsStats = new Proxy({nStartMs: Date.now()}, {get: (o,k) => o[k] ?? 0});
      const cleanupResult = ${scenario === 'success' ? 'Promise.resolve()' :
        scenario === 'signal-cleanup' ? 'new Promise(resolve => setTimeout(resolve, 30))' : 'new Promise(() => {})'};
      const cleanup = () => cleanupResult;
      const main = () => ${scenario === 'failure' ? "Promise.reject(new Error('failed'))" :
        ['success', 'signal-cleanup'].includes(scenario) ? 'Promise.resolve()' : 'new Promise(() => {})'};
      ${scenario.startsWith('SIG') ? `setTimeout(() => process.kill(process.pid, '${scenario}'), 10);` : ''}
      ${scenario === 'signal-cleanup' ? "setTimeout(() => process.kill(process.pid, 'SIGTERM'), 10);" : ''}
      ${entry}`;
    const result = spawnSync(process.execPath, ['--input-type=module', '-e', code], {
      encoding: 'utf8', timeout: 2500,
    });
    const expected = {timeout: 3, SIGTERM: 143, SIGINT: 130, failure: 1, 'signal-cleanup': 143, success: 0}[scenario];
    assert.equal(result.error, undefined, `${file}/${scenario}: ${result.error}`);
    assert.equal(result.status, expected, `${file}/${scenario}: ${result.stderr}`);
    assert.equal(result.stdout.includes('=== 通过 ==='), scenario === 'success');
    console.log(`ok ${file} ${scenario} exit=${expected}`);
  }
}
