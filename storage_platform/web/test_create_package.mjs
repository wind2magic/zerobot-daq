// “新建数据包”纯逻辑契约测试（web/src/packages/create.ts）。
//
// 覆盖判据：
// - 清单路径校验与后端口径一致（相对路径、无空段/./..、无冒号/反斜杠/控制字符、≤1024 字节、
//   不重复、文件与后代不共存）；
// - 发布要求至少一个 raw 条目；
// - 元数据归一（空字段省略、采集时间转 UTC、重复标签键拒绝）；
// - 建包四步的调用顺序与入参（父版本 0、发布用服务端返回的 manifest_digest、幂等键复用），
//   失败即抛出、不产生“部分成功”的假结果。
import { strict as assert } from 'node:assert';
import { execFileSync } from 'node:child_process';
import { mkdtempSync, rmSync } from 'node:fs';
import { tmpdir } from 'node:os';
import { join } from 'node:path';
import { pathToFileURL } from 'node:url';

const strRoot = new URL('.', import.meta.url).pathname;
const strTemp = mkdtempSync(join(tmpdir(), 'sp-create-package-'));
try {
  const strOutput = join(strTemp, 'create.mjs');
  execFileSync('node_modules/.bin/esbuild', [
    '--bundle', '--format=esm', '--platform=node', `--outfile=${strOutput}`,
  ], { cwd: strRoot, stdio: 'pipe', input:
    'export * from "./src/packages/create.ts"; export { SpApiError } from "./src/api/models/common.ts";' });
  const lib = await import(pathToFileURL(strOutput).href);
  const {
    defaultEntryPath, validateEntries, normalizeMetadata, buildManifest,
    createPublishedPackage, makeIdempotencyKey, newPackageKeys,
  } = lib;

  const strBlobA = 'a'.repeat(32), strBlobB = 'b'.repeat(32);
  const entry = (overrides) => ({ path: 'raw/a.mcap', role: 'raw', blob_id: strBlobA, ...overrides });

  assert.equal(defaultEntryPath('episode 386.mcap', strBlobA), 'raw/episode 386.mcap');
  assert.equal(defaultEntryPath('a/b\\c:d', strBlobA), 'raw/a_b_c_d');
  assert.equal(defaultEntryPath('', strBlobA), 'raw/blob-aaaaaaaa');
  assert.equal(defaultEntryPath('   ', strBlobA), 'raw/blob-aaaaaaaa');
  console.log('ok 默认清单路径：raw/<文件名>，分隔符/控制字符替换为空文件回落 Blob 前缀');

  assert.equal(validateEntries([entry({})]), null);
  assert.match(validateEntries([]), /至少选择一个/);
  assert.match(validateEntries([entry({ role: 'auxiliary' })]), /至少一个 raw/);
  assert.match(validateEntries([entry({}), entry({})]), /重复/);
  assert.match(validateEntries([entry({ path: 'raw/a' }), entry({ path: 'raw/a/b' })]), /后代/);
  assert.match(validateEntries([entry({ path: '/abs' })]), /相对路径/);
  assert.match(validateEntries([entry({ path: 'raw/dir/' })]), /结尾/);
  assert.match(validateEntries([entry({ path: 'raw//x' })]), /空段/);
  assert.match(validateEntries([entry({ path: './x' })]), /空段/);
  assert.match(validateEntries([entry({ path: 'raw\\a' })]), /反斜杠/);
  assert.match(validateEntries([entry({ path: 'raw/a:b' })]), /冒号/);
  assert.match(validateEntries([entry({ path: 'a'.repeat(1025) })]), /1024/);
  assert.match(validateEntries([entry({ blob_id: 'XYZ' })]), /Blob ID 非法/);
  console.log('ok 清单路径/角色/Blob 校验与发布前置条件');

  const metaBase = { name: '', device: '', task: '', captured_at: '', tags: [] };
  assert.deepEqual(normalizeMetadata(metaBase), { metadata: {} });
  assert.deepEqual(normalizeMetadata({
    name: ' episode_386 ', device: ' robot-01 ', task: ' capture-001 ',
    captured_at: '2026-09-24T03:00:00Z', tags: [{ key: ' scene ', value: 'warehouse' }, { key: '', value: 'ignored' }],
  }), { metadata: {
    name: 'episode_386', device: 'robot-01', task: 'capture-001',
    captured_at: '2026-09-24T03:00:00.000Z', tags: { scene: 'warehouse' },
  } });
  assert.match(normalizeMetadata({ ...metaBase, captured_at: 'not-a-date' }).error, /采集时间/);
  assert.match(normalizeMetadata({
    ...metaBase, tags: [{ key: 'scene', value: 'a' }, { key: 'scene', value: 'b' }],
  }).error, /标签键重复/);
  console.log('ok 元数据归一：空字段省略、采集时间转 UTC、重复标签键拒绝');

  const built = buildManifest({
    name: 'episode_386', device: 'robot-01', task: '', captured_at: '', tags: [],
  }, [entry({}), entry({ path: 'raw/b.mcap', role: 'auxiliary', blob_id: strBlobB })]);
  assert.equal(built.manifest.entries.length, 2);
  assert.deepEqual(built.manifest.metadata, { name: 'episode_386', device: 'robot-01' });
  assert.match(buildManifest(metaBase, [entry({ path: '../x' })]).error, /空段/);
  console.log('ok buildManifest 组装与错误透出');

  const vCalls = [];
  const vSteps = [];
  const keys = { package: 'k-pkg', version: 'k-ver', publish: 'k-pub' };
  const client = {
    createPackage: async (key) => { vCalls.push(['package', key]); return { package_id: 'p'.repeat(32) }; },
    createVersion: async (id, parent, opts, key) => {
      vCalls.push(['version', id, parent, key]);
      return { version: 1 };
    },
    setManifest: async (id, version, manifest) => {
      vCalls.push(['manifest', id, version, manifest.entries.length]);
      return { manifest_digest: 'd'.repeat(64) };
    },
    publishVersion: async (id, version, digest, key) => {
      vCalls.push(['publish', id, version, digest, key]);
      return { published_at: '2026-10-21T07:00:00Z' };
    },
  };
  const res = await createPublishedPackage(client, built.manifest, keys, (step) => vSteps.push(step));
  assert.deepEqual(vCalls, [
    ['package', 'k-pkg'],
    ['version', 'p'.repeat(32), 0, 'k-ver'],
    ['manifest', 'p'.repeat(32), 1, 2],
    ['publish', 'p'.repeat(32), 1, 'd'.repeat(64), 'k-pub'],
  ]);
  assert.deepEqual(vSteps, ['创建数据包', '创建版本', '写入清单', '发布']);
  assert.equal(res.package_id, 'p'.repeat(32));
  assert.equal(res.version, 1);
  console.log('ok 建包四步顺序、父版本 0、发布摘要与幂等键');

  const failing = {
    ...client,
    publishVersion: async () => { throw new Error('publish boom'); },
  };
  await assert.rejects(createPublishedPackage(failing, built.manifest, keys), /publish boom/);
  console.log('ok 任一步失败直接抛出，不伪造成功结果');

  let bPublished = false;
  let nPublishCalls = 0;
  const replay = {
    ...client,
    setManifest: async (...vArgs) => {
      if (bPublished) {
        throw new lib.SpApiError({ status: 409, code: "invalid_state", message: "published" });
      }
      return client.setManifest(...vArgs);
    },
    publishVersion: async () => {
      bPublished = true; nPublishCalls += 1;
      throw new Error("response lost after commit");
    },
    getVersion: async () => ({ state: "PUBLISHED", manifest: built.manifest,
      manifest_digest: "d".repeat(64), published_at: "2026-10-22T00:00:00Z" }),
  };
  await assert.rejects(createPublishedPackage(replay, built.manifest, keys), /response lost/);
  assert.equal((await createPublishedPackage(replay, built.manifest, keys)).published_at,
    "2026-10-22T00:00:00Z");
  assert.equal(nPublishCalls, 1);
  const reordered = { entries: built.manifest.entries, metadata: { device: "robot-01", name: "episode_386" } };
  assert.equal((await createPublishedPackage(replay, reordered, keys)).manifest_digest, "d".repeat(64));
  await assert.rejects(createPublishedPackage(replay, { ...built.manifest, metadata: {} }, keys));
  replay.getVersion = async () => ({ state: "DRAFT", manifest: built.manifest });
  await assert.rejects(createPublishedPackage(replay, built.manifest, keys));
  console.log("ok 发布已提交但响应丢失可恢复，清单不同或未发布时保持失败");

  assert.match(makeIdempotencyKey('web-pkg'), /^web-pkg-[0-9a-f]{32}$/);
  const k1 = newPackageKeys(), k2 = newPackageKeys();
  assert.notEqual(k1.package, k2.package);
  assert.ok([k1.package, k1.version, k1.publish].every((key) => key.length <= 128));
  console.log('ok 幂等键格式与每次提交换组');
} finally {
  rmSync(strTemp, { recursive: true, force: true });
}
