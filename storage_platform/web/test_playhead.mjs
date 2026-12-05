import { strict as assert } from 'node:assert';
import { createRequire } from 'node:module';
import { readFileSync } from 'node:fs';
import vm from 'node:vm';
const require = createRequire(import.meta.url);
const ts = require('typescript');
const module = { exports: {} };
vm.runInNewContext(ts.transpileModule(readFileSync(new URL('src/annotation/playhead.ts', import.meta.url), 'utf8'),
  // 必须指定 ES2020 目标：playhead.ts 用 [...setListeners] 展开 Set，ES5 目标会把它降级成
  // 无法迭代 Set 的形式，订阅者永远收不到通知（表现为 0 !== 149）。
  { compilerOptions: { module: ts.ModuleKind.CommonJS, target: ts.ScriptTarget.ES2020 } })
  .outputText, { module, exports: module.exports });
const first = module.exports.createPlayhead();
const second = module.exports.createPlayhead();
let notifications = 0;
const unsubscribe = first.subscribe(() => { notifications += 1; });
for (let n = 0; n < 150; n += 1) first.set(n * 10_000);
assert.equal(first.getSnapshot(), 1_490_000);
assert.equal(notifications, 149);
assert.equal(second.getSnapshot(), 0, '换资源不会继承旧播放头');
first.set(NaN); first.set(Infinity); first.set(1_490_000);
assert.equal(notifications, 149);
unsubscribe();
first.set(-1);
assert.equal(first.getSnapshot(), 0);
assert.equal(notifications, 149, '卸载后不再收到通知');
console.log('ok 独立播放头、相同快照不通知、卸载订阅、非法值');
