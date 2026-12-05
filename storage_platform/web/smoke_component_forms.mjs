// 关键表单与危险交互的**真实 DOM**组件冒烟（Vite + Chromium，不是读源码文本）。
//
// 现有 test_*.mjs 多为"读源码/定制 React 运行时"的契约测试，CreatePackage /
// PackageDetail / Users / Transfers 没有独立的组件级覆盖。本脚本用真实浏览器打开真实路由
// （hash 路由 + 整页外壳），只把 /v1 业务 API 换成脚本内的契约桩（与 smoke_batch5_a11y.mjs
// 同一套 page.route 做法），断言的是用户能观察到的东西：真实输入/点击后的 DOM 状态、
// 错误文案、焦点落点、确认框按钮，以及"取消就不写请求"。
//
// 覆盖：
//   1. CreatePackage：提交按钮禁用条件、清单路径四类非法输入（绝对路径 / .. 段 / 空串 /
//      反斜杠）、重复路径、采集时间与标签键校验、发布成功的四步写请求与 Manifest 内容。
//      反向断言：非法路径时写请求计数为 0；无 raw 条目时提示出现且提交按钮禁用。
//   2. Transfers：从 localStorage 恢复 PUBLISH 阶段文件夹作业 → 发布前确认卡 →
//      确认发布（四步写请求 + Manifest 两个 raw 条目）；取消发布（Escape）不写请求、
//      作业仍在本地；确认放弃后本地作业被清除且仍无建包请求。
//   3. Users：停用用户的"启用"确认框（默认焦点在取消、Escape 不写、确认后只 PATCH
//      disabled 字段）；质量工作流启用（幂等键、Escape 不写、焦点归还触发按钮）与历史补检。
//   4. PackageDetail：删除版本确认框（默认焦点、取消不发 DELETE、确认后 DELETE 与时间线
//      更新；409 失败在页面上可见且版本仍在）。
//
// 整轮只加载一次文档（其余检查用 hash 路由切换），既少踩这台机器上偶发的
// net::ERR_NETWORK_CHANGED，也把 180s 预算留给真正的断言。
//
// 运行：cd web && node smoke_component_forms.mjs

import { strict as assert } from 'node:assert';
import { chromium } from 'playwright-core';
import { createServer } from 'vite';

const kProject = '1'.repeat(32);
const kUser = '2'.repeat(32);
const kPackage = '4'.repeat(32);
const kBlobA = 'a'.repeat(32);
const kBlobB = 'b'.repeat(32);
const kDigest = 'c'.repeat(64);
const kManagedUser = '5'.repeat(32);

let nPass = 0;
let nFail = 0;
const vFailures = [];
const vPageErrors = [];
const vUnexpected = [];

// WSL 的无头 Chromium 偶发把 dev server 的模块请求报成 net::ERR_NETWORK_CHANGED
// （虚拟网卡抖动；本机在其它任务压满时更频繁），表现是整页一个元素都没有。这是**环境**
// 故障而不是被测行为：只有浏览器真的报了这类网络级失败时才重试一次，重试会打印原因；
// 应用层断言（元素缺失、行为不符）仍原样失败，判别力不受影响。
let bNetFlake = false;
let fnFlakeSignal = null;
const reNetFlake = /ERR_NETWORK_CHANGED|ERR_CONNECTION_RESET|ERR_CONNECTION_CLOSED|ERR_NETWORK_ACCESS_DENIED/;

async function runCheck(strName, fnRun) {
  for (let nTry = 0; nTry < 3; nTry += 1) {
    bNetFlake = false;
    const nStart = Date.now();
    try {
      await fnRun();
      nPass += 1;
      console.log(`ok ${strName}（${Date.now() - nStart}ms）`);
      return;
    } catch (err) {
      if (nTry < 2 && bNetFlake) {
        console.log(`retry（环境网络抖动） ${strName}`);
        continue;
      }
      nFail += 1;
      vFailures.push(strName);
      console.error(`FAIL ${strName}`);
      console.error(`  ${err && err.stack ? String(err.stack).split('\n').slice(0, 14).join('\n  ') : String(err)}`);
      return;
    }
  }
}

function json(route, jsBody, nStatus = 200) {
  return route.fulfill({
    status: nStatus,
    contentType: 'application/json',
    body: JSON.stringify(jsBody),
  });
}

// 夹具用户是管理员：一份会话即可覆盖新建数据包（data.manage）、用户管理（admin）与
// 传输页写权限，不必为每个检查换会话（换会话会重建整棵树并多打一次会话恢复）。
function sessionJson() {
  return {
    user: { id: kUser, username: 'tester', display_name: '测试员', admin: true },
    projects: [{
      project_id: kProject, name: '测试项目', can_write: true,
      permissions: ['data.read', 'data.manage', 'data.convert', 'annotation.edit',
        'quality.review', 'training.deliver'],
    }],
    current_project_id: kProject,
    csrf_token: 'csrf-forms',
    expires_at: new Date(Date.now() + 900_000).toISOString(),
  };
}

// ————————————————————————————— 共享桩状态 —————————————————————————————
const vUploads = [
  {
    upload_id: '0'.repeat(30) + '01', blob_id: kBlobA, filename: 'episode_386.mcap',
    size: 2048, sha256: 'd'.repeat(64), state: 'COMPLETE',
    created_at: '2026-10-20T00:00:00Z', completed_at: '2026-10-20T00:01:00Z',
    duration_seconds: 60, package_id: null,
  },
  {
    upload_id: '0'.repeat(30) + '02', blob_id: kBlobB, filename: 'episode_386.hdf5',
    size: 4096, sha256: 'e'.repeat(64), state: 'COMPLETE',
    created_at: '2026-10-20T00:02:00Z', completed_at: '2026-10-20T00:03:00Z',
    duration_seconds: 60, package_id: null,
  },
];

const kJobFolder = 'capture_batch';
const kJobStoreKey = `sp.folder.jobs.${kProject}`;

function makePublishJob() {
  return {
    nVersion: 1,
    strProject: kProject,
    arrJobs: [{
      strId: 'job-1',
      strProject: kProject,
      strName: kJobFolder,
      arrFiles: [
        { strPath: 'f1.mcap', nSize: 1024, nLastModified: 1_700_000_000_000, strBlobId: kBlobA },
        { strPath: 'f2.mcap', nSize: 2048, nLastModified: 1_700_000_001_000, strBlobId: kBlobB },
      ],
      keys: { package: 'key-pkg-1', version: 'key-ver-1', publish: 'key-pub-1' },
      meta: { name: kJobFolder, device: '', task: '', captured_at: '', tags: [] },
      strStage: 'PUBLISH',
    }],
  };
}

// 每个检查开始前调用：清空写请求台账并重置被该检查修改的桩状态。
function resetState(jsState) {
  jsState.vWrites.length = 0;
  jsState.jsPatch = null;
  jsState.jsManifest = null;
  jsState.bDeleteConflict = false;
  jsState.vVersions = [
    { package_id: kPackage, version: 2, state: 'PUBLISHED', expected_parent_version: 1,
      latest_version: 2, published_at: '2026-10-22T00:00:00Z' },
    { package_id: kPackage, version: 1, state: 'PUBLISHED', expected_parent_version: 0,
      latest_version: 2, published_at: '2026-10-21T00:00:00Z' },
  ];
}

function countWrites(jsState, strMethod, rePath) {
  return jsState.vWrites.filter((item) => item.strMethod === strMethod
    && (rePath === undefined || rePath.test(item.strPath))).length;
}

async function attachApi(page, jsState) {
  await page.route('**/v1/**', async (route) => {
    const request = route.request();
    const url = new URL(request.url());
    const strPath = url.pathname;
    const strMethod = request.method();
    if (strPath.startsWith('/v1/auth/')) return json(route, sessionJson());
    if (strPath === '/v1/uploads' && strMethod === 'GET') {
      return json(route, { items: vUploads, next_cursor: null });
    }
    if (strPath === '/v1/packages' && strMethod === 'GET') {
      return json(route, { items: [], next_cursor: null });
    }
    if (strPath === '/v1/quality/capability' && strMethod === 'GET') {
      return json(route, { enabled: jsState.bQuality, command_version: 7 });
    }
    if (strPath === '/v1/admin/users' && strMethod === 'GET') {
      return json(route, { items: jsState.vUsers, next_cursor: null });
    }
    if (strPath === `/v1/admin/users/${kManagedUser}/projects` && strMethod === 'GET') {
      return json(route, { items: [] });
    }
    if (strPath === `/v1/packages/${kPackage}/versions` && strMethod === 'GET') {
      return json(route, { items: jsState.vVersions, next_cursor: null, latest_version: 2 });
    }
    if (strPath === `/v1/packages/${kPackage}/versions/1` && strMethod === 'GET') {
      return json(route, {
        package_id: kPackage, version: 1, latest_version: 2, state: 'PUBLISHED',
        manifest: { entries: [{ path: 'raw/v1.mcap', role: 'raw', blob_id: kBlobB }] },
        manifest_digest: kDigest, published_at: '2026-10-21T00:00:00Z',
      });
    }
    if (strPath === `/v1/packages/${kPackage}/versions/2` && strMethod === 'GET') {
      return json(route, {
        package_id: kPackage, version: 2, latest_version: 2, state: 'PUBLISHED',
        manifest: { entries: [{ path: 'raw/v2.mcap', role: 'raw', blob_id: kBlobA }] },
        manifest_digest: kDigest, published_at: '2026-10-22T00:00:00Z',
      });
    }
    // —— 以下都是写请求：先记账，再按端点回契约桩 ——
    const jsEntry = {
      strMethod,
      strPath,
      jsBody: (() => {
        try { return request.postDataJSON(); } catch { return null; }
      })(),
      jsHeaders: request.headers(),
    };
    jsState.vWrites.push(jsEntry);
    if (strPath === '/v1/packages' && strMethod === 'POST') {
      return json(route, { package_id: kPackage, latest_version: 1, created_at: '2026-10-26T00:00:00Z' });
    }
    if (strPath === `/v1/packages/${kPackage}/versions` && strMethod === 'POST') {
      return json(route, { package_id: kPackage, version: 1, state: 'DRAFT', expected_parent_version: 0 });
    }
    if (strPath === `/v1/packages/${kPackage}/versions/1/manifest` && strMethod === 'PUT') {
      jsState.jsManifest = jsEntry.jsBody;
      return json(route, {
        package_id: kPackage, version: 1, state: 'DRAFT', manifest_digest: kDigest, entry_count: 2,
      });
    }
    if (strPath === `/v1/packages/${kPackage}/versions/1/publish` && strMethod === 'POST') {
      return json(route, {
        package_id: kPackage, version: 1, state: 'PUBLISHED', latest_version: 1,
        published_at: '2026-10-26T01:00:00Z',
      });
    }
    if (strPath === `/v1/admin/users/${kManagedUser}` && strMethod === 'PATCH') {
      jsState.jsPatch = jsEntry.jsBody;
      if (jsState.jsPatch.disabled === false) jsState.vUsers[0].disabled = false;
      return json(route, { ...jsState.vUsers[0] });
    }
    if (strPath === '/v1/admin/features/quality-workflow' && strMethod === 'POST') {
      jsState.bQuality = true;
      return json(route, { enabled: true });
    }
    if (strPath === '/v1/admin/quality/backfill' && strMethod === 'POST') {
      return json(route, { added: 3, has_more: true });
    }
    const mDelete = new RegExp(`^/v1/packages/${kPackage}/versions/(\\d+)$`).exec(strPath);
    if (mDelete !== null && strMethod === 'DELETE') {
      const nVersion = Number(mDelete[1]);
      if (jsState.bDeleteConflict && nVersion === 1) {
        return json(route, { error: { code: 'invalid_state', message: '版本被训练清单引用' } }, 409);
      }
      jsState.vVersions = jsState.vVersions.filter((item) => item.version !== nVersion);
      return route.fulfill({ status: 204, body: '' });
    }
    vUnexpected.push(`${strMethod} ${strPath}`);
    return json(route, { error: { code: 'unexpected_route', message: strPath } }, 404);
  });
}

function errorAlert(page, strText) {
  return page.locator('p.error[role="alert"]').filter({ hasText: strText });
}

// 确认框（ConfirmDialog）在 portal 里：断言标题/按钮文案/默认焦点，调用方负责关闭。
async function readDialog(page) {
  const locDialog = page.getByRole('alertdialog');
  await locDialog.waitFor({ timeout: 10_000 });
  const strTitle = (await locDialog.locator('h2').textContent()) ?? '';
  const vButtons = await locDialog.locator('.confirm-actions button').allTextContents();
  const strFocus = await page.evaluate(() => (document.activeElement?.textContent ?? '').trim());
  return { locDialog, strTitle: strTitle.trim(), vButtons, strFocus };
}

async function focusedText(page) {
  return page.evaluate(() => (document.activeElement?.textContent ?? '').trim());
}

// ————————————————————————————— 路由与页面就绪 —————————————————————————————
// 一个文档只加载一次：之后都用 hash 切换（SPA 内部导航，不重新拉模块）。每个检查开头
// 调 openHash 并把锚点选择器传进来，锚点出现即说明目标页已挂载。
// 锚点必须**只属于目标页**（各页唯一控件）：否则从 A 页跳到 B 页时，A 页残留的
// 同名元素会让等待立刻返回，后续交互就打在即将卸载的旧 DOM 上。
const kAnchors = {
  createPackage: 'input[aria-label="选择要上传的文件夹"]',
  packageList: '.pager',
  transfers: 'input[aria-label="选择要上传的文件夹（可多选）"]',
  users: '.users-page',
  packageDetail: '.timeline',
};

async function openHash(page, strHash, strAnchor) {
  if (await page.locator('[role="alertdialog"]').count() > 0) {
    await page.keyboard.press('Escape');
    await page.getByRole('alertdialog').waitFor({ state: 'detached', timeout: 10_000 });
  }
  await page.evaluate((strTarget) => { window.location.hash = strTarget; }, strHash);
  await page.waitForFunction(({ strTarget, strSelector }) =>
    window.location.hash.replace(/^#/, '') === strTarget
    && document.querySelector(strSelector) !== null,
  { strTarget: strHash, strSelector: strAnchor }, { timeout: 30_000, polling: 100 });
}

async function waitMounted(page, nTimeout) {
  await page.waitForFunction(() => {
    const elRoot = document.getElementById('root');
    return elRoot !== null && elRoot.childElementCount > 0;
  }, null, { timeout: nTimeout, polling: 200 });
  await page.waitForFunction(() => document.body.textContent !== null
    && !document.body.textContent.includes('正在恢复会话'), null, { timeout: nTimeout, polling: 200 });
}

// 整页加载（只用于开轮）：模块请求报网络级失败时立刻重试，而不是白等超时。
async function loadFirstRoute(page, strOrigin, strHash, strAnchor) {
  let optError = null;
  for (let nTry = 0; nTry < 4; nTry += 1) {
    let fnSignal = null;
    const hFlake = new Promise((fnResolve) => { fnSignal = fnResolve; });
    fnFlakeSignal = fnSignal;
    try {
      await page.goto(`${strOrigin}/${strHash}`, { waitUntil: 'domcontentloaded', timeout: 45_000 });
      await Promise.race([
        (async () => {
          await waitMounted(page, 20_000);
          await page.waitForSelector(strAnchor, { timeout: 20_000 });
        })(),
        hFlake.then(() => { throw new Error('模块请求网络级失败（net::ERR_NETWORK_CHANGED）'); }),
      ]);
      return;
    } catch (err) {
      optError = err;
      bNetFlake = true;
      console.log(`  重试整页加载（第 ${nTry + 1} 次失败）：${String(err.message).split('\n')[0]}`);
    } finally {
      fnFlakeSignal = null;
    }
  }
  throw optError;
}

// ————————————————————————————— 1. 新建数据包 —————————————————————————————
async function attachTwoEntries(page) {
  for (const strName of ['episode_386.mcap', 'episode_386.hdf5']) {
    await page.getByRole('checkbox', { name: `选择 ${strName}` }).check();
  }
  const vPaths = page.getByLabel('清单路径');
  await vPaths.first().waitFor({ timeout: 10_000 });
  assert.equal(await vPaths.count(), 2, '两个已上传文件应生成两行清单条目');
  return vPaths;
}

async function submitPublish(page) {
  await page.getByRole('button', { name: '创建并发布数据包' }).click();
}

async function checkCreatePackageValidation(page, jsState) {
  resetState(jsState);
  await openHash(page, '/packages/new', kAnchors.createPackage);
  const locSubmit = page.getByRole('button', { name: '创建并发布数据包' });
  await locSubmit.waitFor({ timeout: 10_000 });
  // 反向断言 1：未选择文件时提交按钮禁用（真实 disabled 属性）。
  assert.equal(await locSubmit.isDisabled(), true, '未选择文件时提交按钮必须禁用');
  const vPaths = await attachTwoEntries(page);
  assert.equal(await vPaths.first().inputValue(), 'raw/episode_386.mcap',
    '默认清单路径应为 raw/<文件名>');
  assert.equal(await locSubmit.isDisabled(), false, '有条目且有 raw 时应可提交');

  // 反向断言 2：把两行角色都改成 auxiliary → 出现"至少一个 raw"提示且按钮禁用。
  const vRoles = page.getByLabel('条目角色');
  await vRoles.nth(0).selectOption('auxiliary');
  await vRoles.nth(1).selectOption('auxiliary');
  await errorAlert(page, '发布要求至少一个 raw 条目').waitFor({ timeout: 10_000 });
  assert.equal(await locSubmit.isDisabled(), true, '缺少 raw 条目时提交按钮必须禁用');
  await vRoles.nth(0).selectOption('raw');
  await vRoles.nth(1).selectOption('raw');
  await errorAlert(page, '发布要求至少一个 raw 条目').waitFor({ state: 'detached', timeout: 10_000 });

  // 反向断言 3：四类非法清单路径都只给错误文案，且不产生任何写请求。
  const vBadPaths = [
    { strInput: '/abs/x.mcap', strText: '清单路径必须是相对路径：/abs/x.mcap' },
    { strInput: 'raw/../escape.mcap', strText: '清单路径包含空段或 . / ..：raw/../escape.mcap' },
    { strInput: '', strText: '清单路径不能为空' },
    { strInput: 'raw/b\\c.mcap', strText: '清单路径不能包含反斜杠：raw/b\\c.mcap' },
  ];
  for (const jsCase of vBadPaths) {
    await vPaths.first().fill(jsCase.strInput);
    await submitPublish(page);
    await errorAlert(page, jsCase.strText).waitFor({ timeout: 10_000 });
    assert.equal(countWrites(jsState, 'POST'), 0,
      `非法路径「${jsCase.strInput}」不得发出建包请求`);
    assert.equal(jsState.vWrites.length, 0, '非法路径不得发出任何写请求');
  }
  // 重复路径：两行同路径。
  await vPaths.first().fill('raw/dup.mcap');
  await vPaths.nth(1).fill('raw/dup.mcap');
  await submitPublish(page);
  await errorAlert(page, '清单路径重复：raw/dup.mcap').waitFor({ timeout: 10_000 });
  assert.equal(jsState.vWrites.length, 0, '重复路径不得发出任何写请求');

  // 元数据校验：非法采集时间 / 重复标签键。
  await vPaths.first().fill('raw/a.mcap');
  await vPaths.nth(1).fill('raw/b.mcap');
  await page.getByLabel('采集时间').fill('not-a-date');
  await submitPublish(page);
  await errorAlert(page, '采集时间不是合法时间：not-a-date').waitFor({ timeout: 10_000 });
  await page.getByLabel('采集时间').fill('2026-09-24T03:00:00Z');
  await page.getByRole('button', { name: '添加标签' }).click();
  const vTagKeys = page.getByLabel(/标签键 \d/);
  assert.equal(await vTagKeys.count(), 2, '应有两行标签键');
  await vTagKeys.nth(0).fill('scene');
  await vTagKeys.nth(1).fill('scene');
  await submitPublish(page);
  await errorAlert(page, '标签键重复：scene').waitFor({ timeout: 10_000 });
  assert.equal(jsState.vWrites.length, 0, '元数据校验失败不得发出任何写请求');
  assert.equal(page.url().includes('#/packages/new'), true, '校验失败应留在建包页');
}

async function checkCreatePackagePublish(page, jsState) {
  resetState(jsState);
  // 先离开再回来，保证拿到一个干净的表单（页面组件随路由卸载而丢弃状态）。
  await openHash(page, '/packages', kAnchors.packageList);
  await openHash(page, '/packages/new', kAnchors.createPackage);
  const vPaths = await attachTwoEntries(page);
  // 改一条清单路径：用户编辑过的路径必须原样进入 Manifest。
  await vPaths.nth(1).fill('meta/episode_386.hdf5');
  await page.getByLabel('数据包名称').fill('episode_386');
  await page.getByLabel('设备').fill('robot-01');
  await page.getByLabel('任务').fill('capture-001');
  await page.getByLabel('采集时间').fill('2026-09-24T03:00:00Z');
  await page.getByLabel(/标签键 1/).fill('scene');
  await page.getByLabel(/标签值 1/).fill('warehouse');
  await submitPublish(page);
  await page.getByRole('heading', { name: '发布成功' }).waitFor({ timeout: 20_000 });
  assert.equal(await page.getByRole('link', { name: '查看数据包详情 →' }).getAttribute('href'),
    `#/package/${kPackage}`, '发布成功后应给出详情链接');

  // 四步写请求齐全且顺序固定（建包 → 建版本 → 写清单 → 发布）。
  assert.deepEqual(jsState.vWrites.map((item) => `${item.strMethod} ${item.strPath}`), [
    'POST /v1/packages',
    `POST /v1/packages/${kPackage}/versions`,
    `PUT /v1/packages/${kPackage}/versions/1/manifest`,
    `POST /v1/packages/${kPackage}/versions/1/publish`,
  ]);
  for (const item of jsState.vWrites) {
    assert.equal(item.jsHeaders['x-csrf-token'], 'csrf-forms', '写请求必须携带 CSRF');
    assert.equal(item.jsHeaders['x-project-id'], kProject, '写请求必须绑定当前项目');
  }
  // 幂等键只属于 api.md 列出的三个端点（清单 PUT 不要求、也不应带）。
  assert.equal(jsState.vWrites[2].jsHeaders['idempotency-key'], undefined,
    '清单 PUT 不在幂等键端点清单内');
  // 一次提交内三个幂等键：建包/建版本/发布各一个且互不相同（重试复用同一组）。
  const vKeys = [
    jsState.vWrites[0].jsHeaders['idempotency-key'],
    jsState.vWrites[1].jsHeaders['idempotency-key'],
    jsState.vWrites[3].jsHeaders['idempotency-key'],
  ];
  assert.equal(new Set(vKeys).size, 3, '三个幂等键必须互不相同');
  // Manifest 内容：两条 raw 条目 + 归一后的元数据（采集时间转 UTC RFC3339）。
  assert.deepEqual(jsState.jsManifest.entries.map((item) => [item.path, item.role]), [
    ['raw/episode_386.mcap', 'raw'], ['meta/episode_386.hdf5', 'raw'],
  ]);
  assert.deepEqual(jsState.jsManifest.metadata, {
    name: 'episode_386', device: 'robot-01', task: 'capture-001',
    captured_at: '2026-09-24T03:00:00.000Z', tags: { scene: 'warehouse' },
  });
}

// ————————————————————————————— 2. 传输页文件夹发布 —————————————————————————————
async function seedFolderJob(page) {
  await page.evaluate(({ strKey, strRaw }) => {
    window.localStorage.setItem(strKey, strRaw);
  }, { strKey: kJobStoreKey, strRaw: JSON.stringify(makePublishJob()) });
}

async function checkTransfersPublish(page, jsState) {
  resetState(jsState);
  await seedFolderJob(page);
  await openHash(page, '/transfers', kAnchors.transfers);
  const locReview = page.getByRole('region', { name: '待发布数据包审核' });
  await locReview.waitFor({ timeout: 10_000 });
  assert.equal((await locReview.locator('h3').textContent())?.trim(), `发布前确认：${kJobFolder}`);
  assert.match((await locReview.textContent()) ?? '', /2 个文件/, '应显示已上传文件数');
  assert.equal(await locReview.getByLabel('数据包名称').inputValue(), kJobFolder);
  // 元数据回填进发布单并随 Manifest 提交。
  await locReview.getByLabel('设备').fill('robot-09');
  await locReview.getByLabel('任务').fill('capture-002');
  await locReview.getByRole('button', { name: '确认发布数据包' }).click();
  const locCreated = page.getByRole('list', { name: '已创建的数据包' });
  await locCreated.waitFor({ timeout: 20_000 });
  assert.match((await locCreated.textContent()) ?? '', /已发布/);
  assert.equal(await locCreated.locator('a').getAttribute('href'), `#/package/${kPackage}`);
  assert.deepEqual(jsState.vWrites.map((item) => `${item.strMethod} ${item.strPath}`), [
    'POST /v1/packages',
    `POST /v1/packages/${kPackage}/versions`,
    `PUT /v1/packages/${kPackage}/versions/1/manifest`,
    `POST /v1/packages/${kPackage}/versions/1/publish`,
  ]);
  assert.deepEqual(jsState.jsManifest.entries.map((item) => [item.path, item.role]), [
    ['f1.mcap', 'raw'], ['f2.mcap', 'raw'],
  ]);
  assert.equal(jsState.jsManifest.metadata.device, 'robot-09');
  // 幂等键来自作业（刷新后重试仍落到同一个包）。
  assert.equal(jsState.vWrites[0].jsHeaders['idempotency-key'], 'key-pkg-1');
  assert.equal(jsState.vWrites[1].jsHeaders['idempotency-key'], 'key-ver-1');
  assert.equal(jsState.vWrites[3].jsHeaders['idempotency-key'], 'key-pub-1');
  // 发布成功后本地作业被清除（不再要求重选文件夹/重复发布）。
  assert.equal(await page.evaluate((strKey) => window.localStorage.getItem(strKey), kJobStoreKey),
    null, '发布成功后应清除本地文件夹作业');
}

async function checkTransfersCancel(page, jsState) {
  resetState(jsState);
  // 重新写入待发布作业，并离开再回到传输页以触发重新读取（挂载时读一次 localStorage）。
  await seedFolderJob(page);
  await openHash(page, '/packages', kAnchors.packageList);
  await openHash(page, '/transfers', kAnchors.transfers);
  const locReview = page.getByRole('region', { name: '待发布数据包审核' });
  await locReview.waitFor({ timeout: 10_000 });

  // 取消发布 → 确认框（默认焦点在"保留"）→ Escape 返回：不写任何请求。
  await locReview.getByRole('button', { name: '取消发布' }).click();
  const jsDialog = await readDialog(page);
  assert.equal(jsDialog.strTitle, '放弃整个文件夹作业？');
  assert.deepEqual(jsDialog.vButtons.map((item) => item.trim()), ['保留', '放弃作业']);
  assert.equal(jsDialog.strFocus, '保留', '确认框默认焦点必须落在取消按钮');
  const strDetails = (await jsDialog.locDialog.locator('.confirm-details').textContent()) ?? '';
  assert.match(strDetails, new RegExp(kJobFolder));
  assert.match(strDetails, /2\/2 已上传/);
  await page.keyboard.press('Escape');
  await page.getByRole('alertdialog').waitFor({ state: 'detached', timeout: 10_000 });
  assert.equal(jsState.vWrites.length, 0, 'Escape 取消不得写请求');
  assert.notEqual(await page.evaluate((strKey) => window.localStorage.getItem(strKey), kJobStoreKey),
    null, '取消后本地作业必须仍在');
  // 焦点归还触发按钮（不是留在已关闭的弹层里）。
  assert.equal(await focusedText(page), '取消发布', '关闭确认框后焦点应归还触发按钮');
  assert.equal(await locReview.isVisible(), true, '取消后发布单仍应可见');

  // 再点一次并确认放弃：本地作业清除、页面提示、仍然没有任何建包写请求。
  await locReview.getByRole('button', { name: '取消发布' }).click();
  const jsDialog2 = await readDialog(page);
  assert.equal(jsDialog2.strFocus, '保留');
  await jsDialog2.locDialog.getByRole('button', { name: '放弃作业' }).click();
  await page.getByRole('status').filter({ hasText: '已放弃文件夹作业' }).first()
    .waitFor({ timeout: 10_000 });
  await locReview.waitFor({ state: 'detached', timeout: 10_000 });
  assert.equal(jsState.vWrites.length, 0, '放弃作业不得写建包请求');
  assert.equal(await page.evaluate((strKey) => window.localStorage.getItem(strKey), kJobStoreKey),
    null, '确认放弃后应清除本地作业');
}

// ————————————————————————————— 3. 用户管理 —————————————————————————————
async function openUserMenu(page) {
  const locRow = page.locator('.user-row').filter({ hasText: '停用成员' });
  await locRow.waitFor({ timeout: 10_000 });
  await locRow.getByLabel('更多操作').click();
  return locRow;
}

async function checkUsersEnable(page, jsState) {
  resetState(jsState);
  jsState.vUsers = [{
    user_id: kManagedUser, username: 'disabled_one', display_name: '停用成员',
    admin: false, disabled: true,
  }];
  await openHash(page, '/users', kAnchors.users);
  const locRow = await openUserMenu(page);
  // 停用用户的行内状态与菜单项都反映"已停用 / 启用"。
  assert.match((await locRow.textContent()) ?? '', /已停用/);
  await locRow.getByRole('button', { name: '启用', exact: true }).click();
  const jsDialog = await readDialog(page);
  assert.equal(jsDialog.strTitle, '启用该用户？');
  assert.deepEqual(jsDialog.vButtons.map((item) => item.trim()), ['取消', '启用用户']);
  assert.equal(jsDialog.strFocus, '取消', '启用确认框默认焦点必须落在取消');
  assert.match((await jsDialog.locDialog.locator('.confirm-details').textContent()) ?? '', /停用成员/);
  await page.keyboard.press('Escape');
  await page.getByRole('alertdialog').waitFor({ state: 'detached', timeout: 10_000 });
  assert.equal(jsState.vWrites.length, 0, 'Escape 取消启用不得写请求');
  const assertMenuFocus = async () => {
    assert.equal(await locRow.getByLabel('更多操作').evaluate((el) =>
      document.activeElement === el && el.getClientRects().length > 0), true,
    '确认框关闭后焦点必须回到可见的菜单入口');
  };
  await assertMenuFocus();
  await locRow.getByLabel('更多操作').press('Enter');
  await locRow.getByRole('button', { name: '启用', exact: true }).click();
  await (await readDialog(page)).locDialog.getByRole('button', { name: '取消', exact: true }).click();
  await page.getByRole('alertdialog').waitFor({ state: 'detached' });
  await assertMenuFocus();
  assert.equal(jsState.vWrites.length, 0, '取消启用不得写请求');
  assert.match((await locRow.textContent()) ?? '', /已停用/, '取消后用户仍为停用');

  // 确认启用：只发送本次切换的字段（不把列表快照里的 admin 一并回传）。
  await locRow.getByLabel('更多操作').click();
  await locRow.getByRole('button', { name: '启用', exact: true }).click();
  await (await readDialog(page)).locDialog.getByRole('button', { name: '启用用户' }).click();
  await page.getByRole('status').filter({ hasText: '用户已启用' }).first()
    .waitFor({ timeout: 10_000 });
  assert.deepEqual(jsState.jsPatch, { disabled: false },
    '启用请求只能包含 disabled，不得回传 admin/username');
  assert.equal(countWrites(jsState, 'PATCH'), 1, '只允许一次 PATCH');
  await assertMenuFocus();
  // 列表刷新后该行状态翻转为"启用"（真实 DOM 状态，不是本地文案）。
  await page.locator('.user-row').filter({ hasText: '停用成员' })
    .locator('.state.succeeded').first().waitFor({ timeout: 10_000 });
}

async function checkUsersQuality(page, jsState) {
  resetState(jsState);
  jsState.bQuality = false;
  jsState.vUsers = [];
  await openHash(page, '/users', kAnchors.users);
  const locCard = page.getByRole('region', { name: '质量流程管理' });
  await locCard.waitFor({ timeout: 10_000 });
  const locEnable = locCard.getByRole('button', { name: '启用质量工作流' });
  const locBackfill = locCard.getByRole('button', { name: /历史补检/ });
  await page.getByText('未启用', { exact: true }).first().waitFor({ timeout: 10_000 });
  assert.equal(await locEnable.isDisabled(), false);
  // 未启用时不能补检（入口禁用，而不是等 409）。
  assert.equal(await locBackfill.isDisabled(), true, '未启用时"历史补检一批"必须禁用');

  await locEnable.click();
  const jsDialog = await readDialog(page);
  assert.equal(jsDialog.strTitle, '启用质量工作流？');
  assert.equal(jsDialog.strFocus, '取消');
  // 触发按钮常驻可见：Escape 关闭后焦点必须回到它（而非落到 body），且不发写请求。
  await page.keyboard.press('Escape');
  await page.getByRole('alertdialog').waitFor({ state: 'detached', timeout: 10_000 });
  assert.equal(countWrites(jsState, 'POST', /quality-workflow$/), 0, 'Escape 取消启用不得发请求');
  assert.equal(await focusedText(page), '启用质量工作流', '关闭确认框后焦点应归还触发按钮');

  await locEnable.click();
  await (await readDialog(page)).locDialog.getByRole('button', { name: '确认启用' }).click();
  await page.getByRole('status').filter({ hasText: '质量工作流已启用' })
    .first().waitFor({ timeout: 10_000 });
  const jsEnable = jsState.vWrites.find((item) => item.strPath === '/v1/admin/features/quality-workflow');
  assert.notEqual(jsEnable, undefined, '必须发出启用请求');
  assert.match(jsEnable.jsHeaders['idempotency-key'] ?? '', /^[0-9a-f-]{36}$/, '启用必须携带幂等键');
  // 启用后补检入口解锁，补检给出本批结果。
  await locBackfill.waitFor({ timeout: 10_000 });
  assert.equal(await locBackfill.isDisabled(), false, '启用后"历史补检一批"应解锁');
  await locBackfill.click();
  await page.getByRole('status').filter({ hasText: '本批补检 3 条' })
    .first().waitFor({ timeout: 10_000 });
  assert.equal(countWrites(jsState, 'POST', /\/v1\/admin\/quality\/backfill$/), 1);
}

// ————————————————————————————— 4. 数据包版本删除 —————————————————————————————
async function checkPackageDetailDelete(page, jsState) {
  resetState(jsState);
  await openHash(page, `/package/${kPackage}`, kAnchors.packageDetail);
  const locTimeline = page.locator('.timeline');
  await locTimeline.waitFor({ timeout: 10_000 });
  await locTimeline.getByRole('button', { name: 'v2', exact: true }).waitFor({ timeout: 10_000 });
  // 默认展开最高版本，并加载其清单（真实渲染，不是静态文本）。
  await page.locator('.timeline table tbody tr').filter({ hasText: 'raw/v2.mcap' })
    .waitFor({ timeout: 10_000 });

  const vDeleteButtons = locTimeline.getByRole('button', { name: '删除版本' });
  assert.equal(await vDeleteButtons.count(), 2, '两个已发布版本各有一个删除入口');
  // 取消：默认焦点在"取消"，点取消后不发 DELETE、版本仍在。
  await vDeleteButtons.first().click();
  const jsDialog = await readDialog(page);
  assert.equal(jsDialog.strTitle, '删除数据包 v2？');
  assert.deepEqual(jsDialog.vButtons.map((item) => item.trim()), ['取消', '确认删除']);
  assert.equal(jsDialog.strFocus, '取消', '删除确认框默认焦点必须落在取消');
  const strDetails = (await jsDialog.locDialog.locator('.confirm-details').textContent()) ?? '';
  assert.match(strDetails, /数据包/);
  assert.match(strDetails, /v2/);
  await jsDialog.locDialog.getByRole('button', { name: '取消' }).click();
  await page.getByRole('alertdialog').waitFor({ state: 'detached', timeout: 10_000 });
  assert.equal(countWrites(jsState, 'DELETE'), 0, '取消删除不得发出 DELETE');
  assert.equal(await focusedText(page), '删除版本', '关闭确认框后焦点应归还删除按钮');
  assert.equal(await locTimeline.getByRole('button', { name: 'v2', exact: true }).count(), 1,
    '取消后 v2 仍在时间线上');

  // 确认删除：DELETE 打到 v2，时间线刷新为只剩 v1。
  await vDeleteButtons.first().click();
  await (await readDialog(page)).locDialog.getByRole('button', { name: '确认删除' }).click();
  await locTimeline.getByRole('button', { name: 'v2', exact: true })
    .waitFor({ state: 'detached', timeout: 20_000 });
  assert.equal(countWrites(jsState, 'DELETE', new RegExp('/versions/2$')), 1, '必须对 v2 发出一次 DELETE');

  // 失败可见：删除被引用的版本返回 409，页面显示错误且版本仍在。
  jsState.bDeleteConflict = true;
  const vLeft = locTimeline.getByRole('button', { name: '删除版本' });
  assert.equal(await vLeft.count(), 1, '删除 v2 后应只剩 v1 的删除入口');
  await vLeft.first().click();
  const jsDialog3 = await readDialog(page);
  assert.equal(jsDialog3.strTitle, '删除数据包 v1？');
  await jsDialog3.locDialog.getByRole('button', { name: '确认删除' }).click();
  await page.getByRole('alert').filter({ hasText: '409 invalid_state' })
    .waitFor({ timeout: 10_000 });
  assert.equal(await locTimeline.getByRole('button', { name: 'v1', exact: true }).count(), 1,
    '删除失败后 v1 必须仍在时间线上');
}

async function main() {
  // port 0 会被 Vite 当成"未配置"而落回 5173，与本机其它并行 dev server 撞车；
  // 这里自己挑一个高位端口，strictPort=false 保证占用时自动顺延。
  const nWantedPort = 5400 + Math.floor(Math.random() * 500);
  const server = await createServer({
    server: { host: '127.0.0.1', port: nWantedPort, strictPort: false }, logLevel: 'error',
  });
  let browser;
  try {
    await server.listen();
    const strOrigin = `http://127.0.0.1:${server.httpServer.address().port}`;
    browser = await chromium.launch({ channel: 'chromium-headless-shell', args: ['--no-sandbox'] });
    const page = await browser.newPage({ viewport: { width: 1440, height: 900 } });
    page.on('pageerror', (errPage) => vPageErrors.push(String(errPage)));
    page.on('requestfailed', (req) => {
      if (reNetFlake.test(req.failure()?.errorText ?? '')) {
        bNetFlake = true;
        fnFlakeSignal?.();
      }
    });
    const jsState = {
      vWrites: [], vUsers: [], bQuality: false, jsPatch: null,
      jsManifest: null, bDeleteConflict: false, vVersions: [],
    };
    await attachApi(page, jsState);
    await loadFirstRoute(page, strOrigin, '#/packages/new', kAnchors.createPackage);

    await runCheck('CreatePackage：路径/元数据校验与反向断言',
      () => checkCreatePackageValidation(page, jsState));
    await runCheck('CreatePackage：发布成功四步写请求',
      () => checkCreatePackagePublish(page, jsState));
    await runCheck('Transfers：文件夹发布前确认', () => checkTransfersPublish(page, jsState));
    await runCheck('Transfers：取消发布不写请求', () => checkTransfersCancel(page, jsState));
    await runCheck('Users：启用用户确认', () => checkUsersEnable(page, jsState));
    await runCheck('Users：质量工作流启用与补检', () => checkUsersQuality(page, jsState));
    await runCheck('PackageDetail：删除版本确认', () => checkPackageDetailDelete(page, jsState));
  } finally {
    await browser?.close();
    await server.close();
  }
  assert.deepEqual(vUnexpected, [], `出现未桩接的请求：${vUnexpected.join(', ')}`);
  assert.deepEqual(vPageErrors, [], `页面运行期异常：${vPageErrors.join(' | ')}`);
  console.log(`\n${nPass} passed, ${nFail} failed`);
  if (nFail > 0) {
    console.error(`失败用例：${vFailures.join('、')}`);
    process.exitCode = 1;
  }
}

await main();
