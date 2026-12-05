// 血缘路由的真实浏览器生命周期验证（stage3b）。
//
// 目的：用**真实 Chromium + vite dev server + page.route 契约桩**验证只有 UI 层才能
// 证明的 React 生命周期行为——纯 model helper 单测覆盖不到。
//
// 默认运行 **3 个可独立验收的场景 A / B / C1**；C2 是未来套件，需显式
// `--future-cas-race` 才执行（它模拟一个尚未实现的服务端契约，不允许反过来阻断前三者）。
//
//   A. route key 切换：A 报告的响应延迟到 B 已挂载后才返回，不能污染 B。
//   B. 卸载代际：导出（下载）在途时切走，迟到响应不落地、不触发浏览器下载。
//      清理（purge）需要 data.manage 且会把报告变成 410，属另一条路径；本脚本不覆盖，
//      在报告末尾如实标注为未测，不用桩假装覆盖。
//   C1. **真实** 409（导入任务 cancel）：错误如实呈现、请求按契约发出（字段/头/值如界面所见）、
//       且页面**不自动刷新**。注意本节只验证浏览器发出的请求形状与服务端错误的呈现，
//       不验证后端是否真的做了 CAS 校验（那需要真实后端，本脚本不覆盖）。
//       并记录一处已知偏差（待修）：真实 409 不含 details.current_revision，
//       而 lineageCurrentRevision 读该字段，故"409 → 自动 reload"分支对真实服务端不可达。
//   C2. [未来套件 / 模拟契约增强] 409 → reload 与 poll 的竞态：rev4 不得覆盖 rev5。
//       明确标注为模拟：假设服务端未来会在 409 中给出 details.current_revision。
//       它不是端到端事实，只用于把届时需要的时序纪律先固化下来。
//
// 时序纪律（关键）：
//   - 不用 sleep 猜时序：所有"谁先谁后"用 deferred 握手（Promise + 显式 resolve）与
//     page.waitForFunction/waitFor 的显式超时控制；
//   - 每个 deferred 都带超时，超时即失败（不静默跳过）；
//   - 仅清理本进程 spawn 的 vite server 与 browser，不 pkill；
//   - 全程离线：page.route 拦截所有 /v1/** 请求，不发起真实网络。
//
// 针对 StrictMode 的相位纪律（C2；vite dev 下 main.tsx 挂载 <React.StrictMode>）：
//   - 开发模式下每个 effect 会**立即重新执行一次**，首挂的初始 GET 实际可能发 2 次；
//     因此"第 N 次 getImport 就是 poll / 就是 reload"的序号假定不成立。
//   - 改用**显式相位**（PHASE_BOOT / PHASE_AWAIT_POLL / PHASE_RELOAD）：相位只在测试的
//     显式步骤里迁移，路由按"读到的相位"标注这次 GET 的角色，并在**发送 409 之前**
//     就切到 RELOAD，保证 409 触发的刷新一定被标为 reload、不与在途 poll 混淆。
//   - poll 由 model.createPollLoop 的 setInterval（kImportPollIntervalMs=3000）驱动，
//     且**首个 tick 也要等满一个间隔**；若不控制时钟，动作（cancel）会先于 poll 发出，
//     409 触发的 reload 就会顶替"第 2 次 GET"被当成 poll 挂住——这是原脚本的挂死根因。
//     本脚本用 repo 既有的 addInitScript 只读 instrumentation 受控驱动 setInterval
//     （只接管回调调度，回调本身原样调用，不改任何业务状态）。
//   - "响应已写出/settle"不等于"已被解析并提交"，双 rAF 也不是提交证明。C2 的判据：
//       (1) rev4 带唯一哨兵 transfer_id（正常数据不会出现），
//       (2) MutationObserver 记录哨兵是否曾进入 DOM，
//       (3) 只读 DOM 提交计数器作为"这次读取是否引起重渲染"的判别（仅诊断），
//       (4) 最终 revision 仍为 rev5。
//     注意：页面只在 `loading && task === null` 时渲染 LoadingCard
//     （LineageImportDetail.tsx:255-259），任务已渲染后重读不会再出现该文案，
//     因此"加载提示消失"对 reload 是**无效哨兵**，本脚本不使用它。
//
// 预期内的失败不计为页面异常：409 会让浏览器把非 2xx 记为 console error 级日志，
// 这是预期行为；只有 `pageerror`（未捕获 JS 异常）才算异常。
//
// 运行：node web/smoke_lineage_lifecycle.mjs                    # 默认：A / B / C1
//       node web/smoke_lineage_lifecycle.mjs --future-cas-race  # 另跑 C2（未来套件/模拟）
// 退出码：0 全部通过；1 有失败；2 环境缺失（无浏览器/无法启动 vite）

import { strict as assert } from 'node:assert';
import { chromium } from 'playwright-core';
import { createServer } from 'vite';

// C2（409→reload 与 poll 竞态）默认不运行：它依赖"服务端 409 携带 details.current_revision"
// 这一**尚未实现**的契约，属未来套件；只有显式 --future-cas-race 才执行，
// 以免预测中的产品缺陷阻断 A / B / C1 三个真实场景。
const bEnableFutureCasRace = process.argv.includes('--future-cas-race');

// 单个网络请求在浏览器侧 settlement 的等待上限（结束后才读 DOM，避免过早断言）。
const kNetSettle = 5_000;

const ID = (c) => c.repeat(32);
const SHA = (c) => c.repeat(64);
const kTimeout = 15_000; // 单个握手的显式上限（毫秒）

const strProject = ID('1');
const strQueryA = ID('a');
const strQueryB = ID('b');
const strImport = ID('4');

// C 场景的显式相位：每个 getImport 请求被标注为"属于哪个阶段"，而不是靠序号。
const PHASE_BOOT = 'BOOT';                 // 首挂的初始读取（StrictMode 下可能 2 次）
const PHASE_AWAIT_POLL = 'AWAIT_POLL';     // 初始读已落地，等 poll 进入在途
const PHASE_RELOAD = 'RELOAD';             // 409 触发的刷新读取
// rev4 文案里的唯一哨兵：只在 reload 的 rev4 响应里出现，正常数据绝不会带它，
// 因此"哨兵从未出现在 DOM"就是"这次迟到响应没有被应用"的正向可观测证据。
const kStaleSentinel = 'STALE-REV4-FROM-SUPERSEDED-RELOAD';

const session = {
  user: { id: ID('6'), username: 'test', display_name: 'Test' },
  projects: [{ project_id: strProject, name: '测试项目', can_write: true }],
  current_project_id: strProject,
  csrf_token: 'test-csrf',
  expires_at: new Date(Date.now() + 900_000).toISOString(),
};

const kCoverage = {
  scope: 'REGISTERED_EVIDENCE',
  native_backfill_state: 'PARTIAL',
  usage: 'partial',
  known_training_members: 100,
  confirmed_training_members: 80,
  unconfirmed_training_members: 20,
  reasons: ['USAGE_PARTIAL'],
};

/** 服务端真实 query_page 形状（backend buildPage：revision=1）。 */
const mkQueryPage = (strQueryId, strSha, extra = {}) => ({
  query_id: strQueryId,
  project_id: strProject,
  direction: 'TRACE',
  root: { kind: 'release', id: 'release-1' },
  purposes: ['source'],
  as_of_registration_seq: 10,
  observed_at: '2026-11-10T00:00:00Z',
  nodes: [{ node_id: ID('1'), ref: { kind: 'episode', id: 'biz-0001' }, state: 'KNOWN' }],
  edges: [],
  gaps: [],
  impacts: [],
  coverage: { ...kCoverage },
  counts: { nodes: 1, edges: 0, gaps: 0, impacts: 0 },
  truncated: false,
  truncation_reasons: [],
  revision: 1,
  report_sha256: strSha,
  next_cursor: null,
  has_next_page: false,
  availability_overlay: { checked_at: '2026-11-10T00:00:00Z', items: [] },
  ...extra,
});

/** 服务端真实 capability 形状（页面据此判定 enabled / limits）。 */
const kCapability = {
  enabled: true,
  command_version: 11,
  automatic_registration: true,
  external_import: true,
  supported_kinds: ['episode'],
  limits: {
    max_depth_default: 16, max_depth: 32,
    max_nodes_default: 1000, max_nodes: 5000,
    max_edges_default: 5000, max_edges: 20000,
    max_scan_edges: 100000, query_timeout_ms: 2000,
    max_report_bytes: 16777216, max_index_bytes: 8388608,
    max_records_per_import: 10000,
  },
  registration_seq: 10,
  index_watermark: 10,
  backfill_state: 'PARTIAL',
};

const mkImportTask = (nRevision, strState = 'RUNNING', extra = {}) => ({
  import_id: strImport,
  project_id: strProject,
  revision: nRevision,
  state: strState,
  source_ref: { package_id: ID('2'), version: 1, manifest_digest: SHA('3') },
  transfer_id: 'transfer-basic-001',
  processed: 1,
  total: 5,
  initial_counts: {
    accepted: 0, already_received: 0, pending_reference: 0, invalid: 0,
    conflict: 0, unsupported: 0, canceled: 0,
  },
  current_counts: {
    accepted: 1, already_received: 0, pending_reference: 0, invalid: 0,
    conflict: 0, unsupported: 0, canceled: 0,
  },
  attempt: 0,
  max_attempts: 3,
  cancel_requested: false,
  last_error_code: null,
  created_at: '2026-11-10T00:00:00Z',
  started_at: '2026-11-10T00:00:01Z',
  completed_at: null,
  ...extra,
});

/**
 * 带显式超时的 deferred：谁先谁后由测试显式 resolve，而不是 sleep 猜测。
 *
 * 超时不得在定时器回调里 throw（那是未捕获异常），而是 reject 这个 promise——
 * 等待方 await 时会得到明确错误；同时 ``bTimedOut`` 供断言区分"超时"与"已放行"。
 */
const mkDeferred = (strLabel) => {
  let resolveFn = null;
  let rejectFn = null;
  let bSettled = false;
  let bTimedOut = false;
  const promise = new Promise((res, rej) => {
    resolveFn = res;
    rejectFn = rej;
  });
  // 避免未 await 时产生 unhandledRejection：只在被 await 时才暴露超时。
  promise.catch(() => {});
  const timer = setTimeout(() => {
    if (bSettled) return;
    bTimedOut = true;
    bSettled = true;
    rejectFn(new Error(`deferred 超时未放行: ${strLabel}（${kTimeout}ms）`));
  }, kTimeout);
  timer.unref?.();
  return {
    promise,
    label: strLabel,
    resolve: (v) => {
      if (bSettled) return;
      bSettled = true;
      clearTimeout(timer);
      resolveFn(v);
    },
    get settled() {
      return bSettled;
    },
    get timedOut() {
      return bTimedOut;
    },
  };
};

const vFailures = [];
const check = (bCond, strWhat) => {
  if (bCond) console.log(`  ok  ${strWhat}`);
  else {
    vFailures.push(strWhat);
    console.error(`FAIL ${strWhat}`);
  }
};
const section = (strTitle) => console.log(`\n${strTitle}`);

/** 等页面里出现指定文本（显式超时，不 sleep）。 */
const waitText = (page, strText, nTimeout = kTimeout) =>
  page.waitForFunction(
    (needle) => document.body.innerText.includes(needle),
    strText,
    { timeout: nTimeout },
  );

/** 读详情页 revision 的 dd（紧随 dt，textContent === 'revision'）。 */
const kReadRevisionScript = () => {
  for (const el of document.querySelectorAll('dl dt')) {
    if (el.textContent.trim() === 'revision') {
      const dd = el.nextElementSibling;
      return dd === null ? null : dd.textContent.trim();
    }
  }
  return null;
};

/** 页内版本：等 revision 的 dd 等于指定文本（与 kReadRevisionScript 同一判定）。 */
const kWaitRevisionScript = (value) => {
  for (const el of document.querySelectorAll('dl dt')) {
    if (el.textContent.trim() === 'revision') {
      const dd = el.nextElementSibling;
      return dd !== null && dd.textContent.trim() === value;
    }
  }
  return false;
};

const waitRevision = (page, strValue, nTimeout = kTimeout) =>
  page.waitForFunction(kWaitRevisionScript, strValue, { timeout: nTimeout });

let server = null;
let browser = null;
try {
  server = await createServer({ server: { host: '127.0.0.1', port: 0 }, logLevel: 'error' });
  await server.listen();
  const nPort = server.httpServer.address().port;
  const strOrigin = `http://127.0.0.1:${nPort}`;

  browser = await chromium.launch({ channel: 'chromium-headless-shell', args: ['--no-sandbox'] });

  // -------------------------------------------------------------------------
  // A. route key 下 A 的迟到响应不得污染 B
  // -------------------------------------------------------------------------
  section('A. route keyed：A 响应跨导航到 B 后不污染 B');
  {
    const ctx = await browser.newContext({ acceptDownloads: true });
    await ctx.addCookies([{
      name: 'sp_web_session', value: 'browser-session', url: strOrigin,
      httpOnly: true, sameSite: 'Strict',
    }]);
    const page = await ctx.newPage();
    const vErrors = [];
    page.on('pageerror', (e) => vErrors.push(String(e)));
    page.on('console', (m) => { if (m.type() === 'error') vErrors.push(m.text()); });

    const dGateA = mkDeferred('A 的 query_page 响应');
    // 显式握手：A 的请求真的到达（而不是靠"页面显示在读"倒推）。
    const dAStarted = mkDeferred('A 的 query_page 请求到达');
    const dBStarted = mkDeferred('B 的 query_page 请求到达');
    let nQueryACalls = 0;
    let nQueryBCalls = 0;
    // 记录 A 的每一次实际请求对象（StrictMode 下可能不止一次），用于在放行后
    // 从**浏览器侧**确认它们都已结束或已被取消，而不是只靠双帧推断。
    const vARequests = [];
    const strQueryAPath = `/v1/lineage/queries/${strQueryA}`;
    page.on('request', (req) => {
      if (new URL(req.url()).pathname === strQueryAPath) vARequests.push(req);
    });

    await page.route('**/v1/**', async (route) => {
      const req = route.request();
      const strPath = new URL(req.url()).pathname;
      const json = (jsBody, nStatus = 200) =>
        route.fulfill({ status: nStatus, contentType: 'application/json', body: JSON.stringify(jsBody) });

      if (strPath === '/v1/auth/session') return json(session);
      if (strPath === '/v1/lineage/capability') return json(kCapability);
      if (strPath === `/v1/lineage/queries/${strQueryA}`) {
        nQueryACalls += 1;
        dAStarted.resolve();
        // 关键：A 的响应挂起，直到 B 已渲染后才放行。
        await dGateA.promise;
        return json(mkQueryPage(strQueryA, SHA('a'), {
          // 用 A 专属可识别节点，便于断言它没有出现在 B。
          nodes: [{ node_id: ID('f'), ref: { kind: 'episode', id: 'only-in-report-A' }, state: 'KNOWN' }],
        }));
      }
      if (strPath === `/v1/lineage/queries/${strQueryB}`) {
        nQueryBCalls += 1;
        dBStarted.resolve();
        return json(mkQueryPage(strQueryB, SHA('b')));
      }
      return json({ error: { code: 'not_found', message: `未桩: ${strPath}` } }, 404);
    });

    await page.goto(`${strOrigin}/#/lineage/queries/${strQueryA}`);
    await dAStarted.promise;
    await page.waitForFunction(
      () => document.body.innerText.includes('正在读取固定报告'),
      null,
      { timeout: kTimeout },
    );
    check(nQueryACalls >= 1, 'A 已发起 query_page 且处于在读状态');
    check(dGateA.settled === false, 'A 的响应此时仍被挂住（未返回）');

    // 切到 B（A 的响应仍挂起）。
    await page.evaluate((strId) => { window.location.hash = `#/lineage/queries/${strId}`; }, strQueryB);
    await dBStarted.promise;
    await waitText(page, `query ${strQueryB}`);
    check(nQueryBCalls >= 1, 'B 已加载出自身报告头');

    // 现在放行 A 的迟到响应。
    dGateA.resolve();
    // 先从**浏览器侧**确认 A 的每次请求都已有结局（finished 或 failed/被取消）；
    // 这比双帧更能证明"对应响应已在浏览器内被处理完，不会再回溯"。
    // 只等那些仍未 settlement 的请求，并给显式上限；若某次 A 请求在切走后被页面 abort，
    // requestfailed 同样是合法结局（StrictMode 会重跑 effect，可能有多次请求）。
    const vOutcomes = [];
    for (const req of vARequests) {
      const nStatus = await Promise.race([
        req.response().then((res) => (res === null ? 'no-response' : res.status())).catch(() => 'failed'),
        new Promise((res) => setTimeout(() => res('timeout'), kNetSettle)),
      ]);
      vOutcomes.push(nStatus);
    }
    check(vARequests.length >= 1, `记录到 A 的真实请求（${vARequests.length} 次，StrictMode 可多于 1）`);
    check(vOutcomes.every((x) => x !== 'timeout'),
      `A 的请求均已在浏览器侧有结局（${JSON.stringify(vOutcomes)}；failed=被取消也合法）`);
    // 然后再让出一个 React 提交窗口：现在才看 DOM，避免"响应尚未处理完就断言"。
    await page.evaluate(() => new Promise((res) => {
      setTimeout(() => requestAnimationFrame(() => requestAnimationFrame(() => res(null))), 0);
    }));

    const strBody = await page.evaluate(() => document.body.innerText);
    check(strBody.includes(`query ${strQueryB}`), 'B 仍是当前报告');
    check(!strBody.includes('only-in-report-A'), 'A 的迟到响应没有污染 B 的节点表');
    check(!strBody.includes(`query ${strQueryA}`), 'B 页面不显示 A 的 query_id');
    check(vErrors.length === 0, `A 场景无页面错误${vErrors.length > 0 ? `: ${vErrors[0]}` : ''}`);
    await ctx.close();
  }

  // -------------------------------------------------------------------------
  // B. 导出/清理的在途请求在卸载后不落地
  // -------------------------------------------------------------------------
  section('B. 卸载代际：在途导出的迟到响应不落地、不触发下载');
  {
    const ctx = await browser.newContext({ acceptDownloads: true });
    await ctx.addCookies([{
      name: 'sp_web_session', value: 'browser-session', url: strOrigin,
      httpOnly: true, sameSite: 'Strict',
    }]);
    const page = await ctx.newPage();
    const vErrors = [];
    page.on('pageerror', (e) => vErrors.push(String(e)));

    const strExportBody = JSON.stringify({ report: { query_id: strQueryA }, report_sha256: SHA('a') });
    const dGateExport = mkDeferred('A 的 export 响应');
    // 显式握手：导出请求真的到达路由（而不是只看按钮文案）。
    const dExportStarted = mkDeferred('A 的 export 请求到达');
    // 正向确认：迟到响应的**响应体真的交付给页面**之后，才可能谈及"是否落地/是否下载"。
    // （route.fulfill 返回不代表页面侧已收到；必须用 route 级 response 事件确认。）
    const dExportDelivered = mkDeferred('A 的 export 响应已交付页面');
    const vDownloads = [];
    const vDelivered = [];
    page.on('download', (d) => vDownloads.push(d.suggestedFilename()));
    const strExportPath = `/v1/lineage/queries/${strQueryA}/export`;
    page.on('response', (res) => {
      if (new URL(res.url()).pathname !== strExportPath) return;
      if (dExportDelivered.settled) return;
      vDelivered.push(res.status());
      // 交付握手升级为"正文已读完"：finished() 等响应体真正送达浏览器；
      // 若页面在正文途中取消/失败，返回 Error，同样交付一个明确结局。
      res.finished().then(
        (err) => dExportDelivered.resolve(
          err === null ? res.status() : `finished-error:${String(err).slice(0, 60)}`,
        ),
        (e) => dExportDelivered.resolve(`finished-threw:${String(e).slice(0, 60)}`),
      );
    });
    page.on('requestfailed', (req) => {
      // 导出若被页面 abort 也是合法结局（代际作废后不再需要响应）。
      if (new URL(req.url()).pathname !== strExportPath) return;
      if (dExportDelivered.settled) return;
      dExportDelivered.resolve(`failed:${req.failure()?.errorText ?? 'unknown'}`);
    });

    await page.route('**/v1/**', async (route) => {
      const req = route.request();
      const strPath = new URL(req.url()).pathname;
      const json = (jsBody, nStatus = 200) =>
        route.fulfill({ status: nStatus, contentType: 'application/json', body: JSON.stringify(jsBody) });

      if (strPath === '/v1/auth/session') return json(session);
      if (strPath === '/v1/lineage/capability') return json(kCapability);
      if (strPath === `/v1/lineage/queries/${strQueryA}`) return json(mkQueryPage(strQueryA, SHA('a')));
      if (strPath === `/v1/lineage/queries/${strQueryB}`) return json(mkQueryPage(strQueryB, SHA('b')));
      if (strPath === `/v1/lineage/queries/${strQueryA}/export`) {
        dExportStarted.resolve();
        await dGateExport.promise; // 挂起，模拟慢导出
        return route.fulfill({
          status: 200,
          contentType: 'application/json; charset=utf-8',
          headers: { 'Content-Disposition': `attachment; filename="lineage-${strQueryA}-10.json"` },
          body: strExportBody,
        });
      }
      return json({ error: { code: 'not_found', message: `未桩: ${strPath}` } }, 404);
    });

    await page.goto(`${strOrigin}/#/lineage/queries/${strQueryA}`);
    await waitText(page, '报告身份与条件');

    // 触发导出（真实按钮，文案就是“导出 JSON”）；导出请求随即挂起。
    await page.getByRole('button', { name: '导出 JSON', exact: true }).click({ timeout: kTimeout });
    // 握手：导出请求已到达路由（在途），再用 DOM 条件确认按钮进入 busy 文案。
    await dExportStarted.promise;
    await page.waitForFunction(
      () => document.body.innerText.includes('正在取 JSON'),
      null,
      { timeout: kTimeout },
    );
    check(dGateExport.settled === false, '导出响应此时仍被挂住（在途）');

    // 导出在途时切到 B（组件卸载 → 代际作废）。
    await page.evaluate((strId) => { window.location.hash = `#/lineage/queries/${strId}`; }, strQueryB);
    await waitText(page, `query ${strQueryB}`);

    // 放行迟到的导出响应。
    dGateExport.resolve();
    // 关键：先等这次响应**真的交付/或被取消**（正向握手），而不是放行后立刻数下载。
    const strDelivered = await dExportDelivered.promise;
    check(typeof strDelivered === 'number' || /^(failed:|finished-)/.test(String(strDelivered)),
      `导出响应结局已确认（状态 / 正文读完或被取消：${strDelivered}）`);
    // 再等 B 自身进入稳定态（导出按钮可点、无 busy 文案），作为"这次交付已被处理完"的
    // 可观察收尾；随后额外让出一次宏任务 + 两帧，确保若有的 anchor.click 已发生。
    await page.waitForFunction(
      () => document.body.innerText.includes('导出 JSON')
        && !document.body.innerText.includes('正在取 JSON'),
      null,
      { timeout: kTimeout },
    );
    await page.evaluate(() => new Promise((res) => {
      setTimeout(() => requestAnimationFrame(() => requestAnimationFrame(() => res(null))), 0);
    }));

    const strBody = await page.evaluate(() => document.body.innerText);
    check(!strBody.includes(`lineage-${strQueryA}-10.json`), 'B 页面没有出现 A 的导出文件名提示');
    check(
      !strBody.includes(`已开始下载 lineage-${strQueryA}`),
      'B 页面没有出现 A 的“已开始下载”通知',
    );
    check(vDownloads.length === 0, `卸载后迟到的导出不触发浏览器下载（实际 ${vDownloads.length} 次）`);
    // 确认这次确实交付过（否则"0 下载"可能只是因为页面根本没收响应，属伪证据）。
    check(vDelivered.length >= 1,
      `导出响应在页面侧确有交付记录（${vDelivered.length} 次），"0 下载"不是空证据`);
    check(vErrors.length === 0, `B 场景无页面错误${vErrors.length > 0 ? `: ${vErrors[0]}` : ''}`);
    await ctx.close();
  }

  // -------------------------------------------------------------------------
  // C1. 真实服务端 409（导入任务 cancel）：错误如实呈现、请求如界面所见地发出、不自动刷新
  // -------------------------------------------------------------------------
  //
  // 这一节只断言**今天真实可达**的行为。真实服务端（src/engine/engine_lineage.cpp）：
  //   - import 的 CAS 用的是 `expected_epoch`，冲突时 apply 返回
  //     `{"current_epoch": N}` 并放在**response** 字段里；
  //   - translateLineageCommit 只把 code/message 搬进 HTTP 层
  //     （lineageError(nStatus, code, jsResult.value("message"))，不转发 response）；
  //   - 因此真实 409 体只有 {"error":{"code","message"}}，
  //     而 web 侧 lineageCurrentRevision 读的是 `details.current_revision`
  //     （src/api/lineage.ts:825-828）→ LineageImportDetail.tsx:208-211 的
  //     "409 → 自动 reload" 分支**对真实服务端不可达**。
  // 这一节据实断言"错误已呈现 + 请求按契约发出 + 不自动刷新"，并把客户端/服务端字段差异
  // 作为已知偏差报告出来（待修），而不是用桩塞字段把不可达分支伪装成端到端。
  section('C1. 真实 409：错误如实呈现、请求如界面所见地发出、不自动刷新（已定位不可达分支）');
  {
    const ctx = await browser.newContext();
    await ctx.addCookies([{
      name: 'sp_web_session', value: 'browser-session', url: strOrigin,
      httpOnly: true, sameSite: 'Strict',
    }]);
    const page = await ctx.newPage();
    const vPageErrors = [];
    const vConsoleErrors = [];
    page.on('pageerror', (e) => vPageErrors.push(String(e)));
    page.on('console', (m) => { if (m.type() === 'error') vConsoleErrors.push(m.text()); });

    // 冻结轮询时钟：C1 要断言"409 之后没有自动刷新"，如果真轮询在 3 秒时自己发一次
    // getImport，就会与"无自动刷新"混在一起无法区分。这里让本页轮询的 setInterval
    // 只登记不派发（回调原样调用，产品语义不变），把"是否新增 GET"变成纯粹由页面
    // 的 409 处理路径决定。
    await page.addInitScript(() => {
      const fnSetInterval = window.setInterval.bind(window);
      window.setInterval = function patchedSetInterval(fnCallback, nDelay) {
        if (typeof fnCallback !== 'function' || nDelay !== 3000) {
          return fnSetInterval(fnCallback, nDelay);
        }
        // 冻结：返回一个有效的句柄，但从不派发；clearInterval 仍然可清。
        return { __lineageFrozen: true };
      };
    });

    const vGetLog = [];
    const vPostLog = [];

    await page.route('**/v1/**', async (route) => {
      const req = route.request();
      const strPath = new URL(req.url()).pathname;
      const strMethod = req.method();
      const json = (jsBody, nStatus = 200) =>
        route.fulfill({ status: nStatus, contentType: 'application/json', body: JSON.stringify(jsBody) });

      if (strPath === '/v1/auth/session') return json(session);
      if (strPath === '/v1/lineage/capability') return json(kCapability);
      if (strPath === `/v1/lineage/imports/${strImport}` && strMethod === 'GET') {
        vGetLog.push(Date.now());
        // 真实服务端逐个 GET 都会回当前 revision；本场景固定 rev3。
        return json(mkImportTask(3));
      }
      if (strPath === `/v1/lineage/imports/${strImport}/items`) {
        return json({
          next_cursor: null, watermark: 10, observed_at: '2026-11-10T00:00:00Z', truncated: false,
          items: [],
        });
      }
      if (strPath === `/v1/lineage/imports/${strImport}/cancel` && strMethod === 'POST') {
        let jsBody = null;
        try {
          jsBody = JSON.parse(req.postData() ?? 'null');
        } catch {
          jsBody = null;
        }
        const jsHeaders = req.headers();
        vPostLog.push({
          body: jsBody,
          csrf: jsHeaders['x-csrf-token'] ?? null,
          idem: jsHeaders['idempotency-key'] ?? null,
        });
        // 真实服务端实际发出的 409 体（engine_lineage.cpp：只回 code/message，
        // current_epoch 留在被丢弃的 response 里）。不伪造 details.current_revision。
        return json({
          error: { code: 'lineage_revision_conflict', message: '导入任务 epoch 已变化' },
        }, 409);
      }
      return json({ error: { code: 'not_found', message: `未桩: ${strPath}` } }, 404);
    });

    await page.goto(`${strOrigin}/#/lineage/imports/${strImport}`);
    await waitText(page, '任务动作');
    await waitRevision(page, '3');
    check((await page.evaluate(kReadRevisionScript)) === '3', '初次加载展示 revision 3');

    // 记录点击时刻，用于校验"之后没有自动刷新"。
    const nGetBeforeClick = vGetLog.length;
    await page.locator('textarea').fill('确认取消');
    await page.getByRole('button', { name: '请求取消', exact: true }).click({ timeout: kTimeout });

    // 409 错误经由真实渲染路径（LineageErrorNotice，role=alert）呈现。
    const locAlert = page.getByRole('alert').filter({ hasText: '任务动作失败（输入已保留）' });
    await locAlert.waitFor({ timeout: kTimeout });
    const strAlertText = await locAlert.innerText();
    check(strAlertText.includes('409 lineage_revision_conflict'),
      `错误提示显示 409 + code（实际：${strAlertText.split('\n')[1] ?? strAlertText}）`);
    check(strAlertText.includes('记录已被更新'),
      'hint 由 code 映射产生（说明解析到 code，而非仅凭状态码）');

    // 请求形状：浏览器实际发出的 expected_revision 必须等于界面当前展示的 revision（3）。
    // 这里只核对"页面发出了什么"，不声称后端据此完成了 CAS。
    check(vPostLog.length === 1, `cancel 只发出一次 POST（实际 ${vPostLog.length}）`);
    const jsPost = vPostLog[0] ?? null;
    check(jsPost !== null && jsPost.body !== null && jsPost.body.expected_revision === 3,
      `POST body.expected_revision == 3（实际 ${JSON.stringify(jsPost === null ? null : jsPost.body)}）`);
    check(jsPost !== null && jsPost.body !== null && jsPost.body.reason === '确认取消',
      'POST body.reason 就是界面输入（请求体完整）');
    check(jsPost !== null && jsPost.csrf === 'test-csrf', 'POST 携带会话 CSRF 头');
    check(jsPost !== null && typeof jsPost.idem === 'string' && jsPost.idem.length > 0,
      'POST 携带幂等键（血缘写请求契约）');

    // 明确断言"不自动刷新"：给一段可观测的宽限窗口（受控时钟不派发 poll），
    // 期间不得出现新的 getImport，且 revision 不得变化。
    // 宽限窗口用 waitForTimeout 是刻意的：要证明的是"什么都不发生"，没有可等待的
    // DOM 条件。轮询时钟已在上面冻结，因此这段时间里任何新增 getImport 都只可能来自
    // 409 → reload 分支（而不是真轮询），断言才成立。
    await page.waitForTimeout(1_000);
    check(vGetLog.length === nGetBeforeClick,
      `409 之后没有自动刷新（点击前后 getImport 次数不变：${nGetBeforeClick} → ${vGetLog.length}）`);
    check((await page.evaluate(kReadRevisionScript)) === '3', '409 之后 revision 仍为 3（未被自动刷新覆盖）');
    // 理由输入保留（真实交互契约：失败不吞输入）。
    check((await page.locator('textarea').inputValue()) === '确认取消', '409 之后理由输入保留');

    // 未捕获 JS 错误才算失败：预期内的 409 会以 console error 形式出现（浏览器把
    // 非 2xx 记为 error 级网络日志），这不是脚本异常，不能当作失败。
    check(vPageErrors.length === 0,
      `C1 无未捕获页面异常${vPageErrors.length > 0 ? `: ${vPageErrors[0]}` : ''}`);

    // --- 已知偏差（待修，非本脚本失败）：把可观察事实记录清楚 -----------------
    // 客户端期待 details.current_revision，服务端不发该字段；因此自动刷新分支不可达。
    console.log('  note 已知偏差：真实 409 只含 error.code/message；'
      + 'lineageCurrentRevision 读 details.current_revision → 自动刷新分支不可达（待修）');
    if (vConsoleErrors.length > 0) {
      console.log(`  note 预期内的 409 产生 ${vConsoleErrors.length} 条 console error（非未捕获异常）`);
    }
    await ctx.close();
  }

  // -------------------------------------------------------------------------
  // C2. [未来套件 / 模拟契约增强] 409 → reload 与 poll 的竞态：rev4 不得覆盖 rev5
  // -------------------------------------------------------------------------
  //
  // **这一节不是端到端事实**：它假设服务端 409 携带 details.current_revision 且页面
  // 据此自动 reload（当前服务端不发该字段，见 C1）。因此本节用**显式标注的契约增强桩**
  // 模拟"未来产品行为"，用于把届时需要的时序纪律先固化下来。
  // 若产品决定走这条路径，应同步修正引擎（translateLineageCommit 转发 response 或
  // 改为发 details.current_revision）与本脚本的 C2 桩为真实形状。
  //
  // 时序纪律（针对 StrictMode + 真轮询）：
  //   - 不按 getImport 序号假定"第 2 次是 poll / 第 3 次是 reload"：改用**显式相位**
  //     （BOOT → AWAIT_POLL → RELOAD），相位只在测试步骤里迁移；
  //   - poll 由 createPollLoop 的 setInterval(3000) 驱动且首个 tick 也要等满间隔，
  //     故用只读 instrumentation 受控派发（回调原样调用，单飞/代际仍由产品代码决定），
  //     使 poll 成为明确的"下一阶段"；
  //   - "响应已写出/settle" 不等于"已被解析并提交"；双 rAF 也不是提交证明。
  //   - 本节的判据：rev4 带唯一哨兵 transfer_id + MutationObserver + 最终 revision 仍为 5。
  //     **不使用**"加载提示消失"：页面只在 loading && task === null 时渲染 LoadingCard
  //     （LineageImportDetail.tsx:255-259），任务已渲染后该文案永不出现，判据恒真。
  //
  // 默认不运行：只有显式传入 `--future-cas-race` 才执行本节（见文件末尾的开关说明）。
  if (!bEnableFutureCasRace) {
    console.log('\nC2. [未来套件/模拟] 未运行：默认只跑真实 Chromium + HTTP 契约桩的 A / B / C1。');
    console.log('    如需运行（模拟契约增强，非端到端事实）：node web/smoke_lineage_lifecycle.mjs --future-cas-race');
  } else {
  section('C2. [未来套件/模拟] 409 触发 reload 的 rev4 不得覆盖已落地的 poll rev5');
  {
    const ctx = await browser.newContext();
    await ctx.addCookies([{
      name: 'sp_web_session', value: 'browser-session', url: strOrigin,
      httpOnly: true, sameSite: 'Strict',
    }]);
    const page = await ctx.newPage();
    const vPageErrors = [];
    page.on('pageerror', (e) => vPageErrors.push(String(e)));
    // 预期内的 409 会以 console error 出现，不计入"未捕获异常"。
    // 相位与握手都在监听器之前声明（监听器会引用它们）。
    let strPhase = PHASE_BOOT;
    let strPollSeenPhase = null;
    let strReloadSeenPhase = null;
    const dPollInFlight = mkDeferred('poll 请求在途');
    const dReloadInFlight = mkDeferred('reload 请求在途');
    const dGatePoll = mkDeferred('放行 poll 的 rev5');
    const dGateReload = mkDeferred('放行 reload 的 rev4');
    const dReloadDelivered = mkDeferred('reload 响应已由浏览器交付页面');

    // reload 的响应是否真的到达浏览器（交付握手；不等同于"已被解析/提交"）。
    // getImport 的 URL 没有查询串，因此按**精确路径**匹配，避免前缀匹配到 /items 或
    // 误判初次读取；只有当 RELOAD 相位已被路由观测到之后，才把交付记为 reload 的交付。
    const strImportPath = `/v1/lineage/imports/${strImport}`;
    const isImportGet = (strUrl) => {
      const u = new URL(strUrl);
      return u.pathname === strImportPath;
    };
    page.on('response', (res) => {
      if (!isImportGet(res.url())) return;
      if (dReloadDelivered.settled || strReloadSeenPhase !== PHASE_RELOAD) return;
      dReloadDelivered.resolve(res.status());
    });
    page.on('requestfailed', (req) => {
      if (!isImportGet(req.url())) return;
      if (dReloadDelivered.settled || strReloadSeenPhase !== PHASE_RELOAD) return;
      dReloadDelivered.resolve(`failed:${req.failure()?.errorText ?? 'unknown'}`);
    });

    await page.addInitScript(() => {
      const g = window;
      g.__lineageProbe = { arms: 0, records: [], domCommits: 0 };
      const fnSetInterval = window.setInterval.bind(window);
      const fnClearInterval = window.clearInterval.bind(window);
      window.setInterval = function patchedSetInterval(fnCallback, nDelay) {
        // 只接管本页轮询（kImportPollIntervalMs === 3000）；其余交回浏览器。
        if (typeof fnCallback !== 'function' || nDelay !== 3000) {
          return fnSetInterval(fnCallback, nDelay);
        }
        let bPending = true;
        const jsHandle = {
          __lineageControlled: true,
          isPending: () => bPending,
          fire: () => {
            if (!bPending) return false;
            bPending = false;
            fnCallback();
            return true;
          },
          clear: () => { bPending = false; },
        };
        g.__lineageProbe.arms += 1;
        g.__lineageProbe.records.push(jsHandle);
        return jsHandle;
      };
      window.clearInterval = function patchedClearInterval(h) {
        if (h && h.__lineageControlled === true) { h.clear(); return; }
        return fnClearInterval(h);
      };

      // 只读提交计数：记录 React 是否真的把某次状态变化提交进了 DOM。
      // 不是"证明提交完成"的凭证，而是"这次读取有没有引起任何重渲染"的判别器：
      // 若 reload 的 rev4 被 applyPolledTask 拒绝，页面不会有任何 DOM 变化；
      // 若被错误接受，transfer_id 哨兵必然出现（另由 MutationObserver 判定）。
      document.addEventListener('DOMContentLoaded', () => {
        const ob = new MutationObserver(() => { g.__lineageProbe.domCommits += 1; });
        ob.observe(document.body, { childList: true, subtree: true, characterData: true });
      });
    });

    const countPending = () => page.evaluate(
      () => window.__lineageProbe.records.filter((h) => h.isPending()).length,
    );
    const fireArmedIntervals = () => page.evaluate(() => {
      let n = 0;
      for (const h of window.__lineageProbe.records) if (h.fire()) n += 1;
      return n;
    });

    // 相位状态机：BOOT → AWAIT_POLL → RELOAD（声明在监听器之前，见上）。

    await page.route('**/v1/**', async (route) => {
      const req = route.request();
      const strPath = new URL(req.url()).pathname;
      const strMethod = req.method();
      const json = (jsBody, nStatus = 200) =>
        route.fulfill({ status: nStatus, contentType: 'application/json', body: JSON.stringify(jsBody) });

      if (strPath === '/v1/auth/session') return json(session);
      if (strPath === '/v1/lineage/capability') return json(kCapability);
      if (strPath === `/v1/lineage/imports/${strImport}` && strMethod === 'GET') {
        const strSeen = strPhase;
        if (strSeen === PHASE_BOOT) {
          // 同一批初始 GET（StrictMode 下可能 2 次）都返回 rev3。
          return json(mkImportTask(3));
        }
        if (strSeen === PHASE_AWAIT_POLL) {
          strPollSeenPhase = strSeen;
          dPollInFlight.resolve();
          await dGatePoll.promise;
          // 返回 rev5；页面消费由测试用"DOM 提交为 rev5"确认（见下方哨兵说明）。
          return json(mkImportTask(5));
        }
        strReloadSeenPhase = strSeen;
        dReloadInFlight.resolve();
        await dGateReload.promise;
        // 迟到的旧 revision；transfer_id 用作唯一哨兵（正常数据不会是它）。
        return json(mkImportTask(4, 'RUNNING', { transfer_id: kStaleSentinel }));
      }
      if (strPath === `/v1/lineage/imports/${strImport}/items`) {
        return json({
          next_cursor: null, watermark: 10, observed_at: '2026-11-10T00:00:00Z', truncated: false,
          items: [],
        });
      }
      if (strPath === `/v1/lineage/imports/${strImport}/cancel` && strMethod === 'POST') {
        // 【模拟契约增强】真实服务端不发 details.current_revision（见 C1）；
        // 这里显式模拟"未来会发"，以覆盖届时页面自动 reload 的时序。
        return json({
          error: { code: 'lineage_revision_conflict', message: '导入任务 epoch 已变化' },
          details: { current_revision: 5 },
        }, 409);
      }
      return json({ error: { code: 'not_found', message: `未桩: ${strPath}` } }, 404);
    });

    // 关于正向消费哨兵的说明（重要，避免无效证据）：
    // 页面只在 `loading && task === null` 时渲染 LoadingCard
    // （LineageImportDetail.tsx:255-259）；一旦 rev3 渲染过，task 不再是 null，
    // 重读期间**不会**再出现该文案。因此"加载提示消失"对 reload 而言恒为真，是**无效哨兵**。
    // 本节改用两个可观察事实：
    //   (1) 页面自己的读取链已把结果交给 setState：由 addInitScript 的 DOM 提交计数器
    //       观察 DOM 是否真的发生过提交；
    //   (2) rev4 若被错误接受，其哨兵 transfer_id 必然进入 DOM（MutationObserver 捕获）。
    // 二者共同把"这次响应被消费"与"没有被应用"分开。

    await page.goto(`${strOrigin}/#/lineage/imports/${strImport}`);
    await waitText(page, '任务动作');
    await waitRevision(page, '3');
    check((await page.evaluate(kReadRevisionScript)) === '3', '（模拟前提）初次加载展示 revision 3');

    // 明确进入 next phase：poll。
    strPhase = PHASE_AWAIT_POLL;
    await page.waitForFunction(() => window.__lineageProbe.arms >= 1, null, { timeout: kTimeout });
    check((await countPending()) >= 1, 'poll 定时器已注册且未派发（受控时钟）');

    await page.locator('textarea').fill('确认取消');
    const nFired = await fireArmedIntervals();
    check(nFired >= 1, `受控时钟派发了 1 轮 poll（实际 ${nFired}）`);
    await dPollInFlight.promise;
    check(strPollSeenPhase === PHASE_AWAIT_POLL, 'poll 请求按相位识别（非按序号）');

    // poll 在途时才点 cancel。
    // 先把相位切到 RELOAD，保证 409 触发的刷新若发生，一定被标为 RELOAD，
    // 不会与在途 poll 混淆。
    strPhase = PHASE_RELOAD;
    await page.getByRole('button', { name: '请求取消', exact: true }).click({ timeout: kTimeout });
    const locAlertC2 = page.getByRole('alert').filter({ hasText: '409 lineage_revision_conflict' });
    await locAlertC2.waitFor({ timeout: kTimeout });
    const strAlertC2 = await locAlertC2.innerText();
    check(strAlertC2.includes('409 lineage_revision_conflict'),
      '（模拟）409 已呈现为可见错误提示');

    await dReloadInFlight.promise;
    check(strReloadSeenPhase === PHASE_RELOAD, 'reload 请求按相位识别（RELOAD）');

    // 放行 poll 的 rev5，等 DOM 提交出 rev5（加载提示在此阶段早已不适用，见上）。
    dGatePoll.resolve();
    await waitRevision(page, '5');
    check((await page.evaluate(kReadRevisionScript)) === '5',
      'poll 的 rev5 已落地（DOM 提交为 rev5）');

    // 布置哨兵观察：rev4 若被应用，其 transfer_id 会进入 DOM。
    await page.evaluate((needle) => {
      window.__staleNeedle = needle;
      window.__staleSeen = false;
      const fnScan = () => {
        if (document.body !== null
          && document.body.innerText.includes(window.__staleNeedle)) {
          window.__staleSeen = true;
        }
      };
      fnScan();
      window.__staleObserver = new MutationObserver(fnScan);
      window.__staleObserver.observe(document.body, {
        childList: true, subtree: true, characterData: true,
      });
    }, kStaleSentinel);

    // 放行迟到的 rev4：此时用**加载提示再次出现并再次消失**作为"这一次读取已消费完"
    // 的正向信号（reload 会 setLoading(true) 重新进入 loading && task!==null 之外的
    // 短暂态；若页面根本没发起/消费该读取，就不会有这段转换，超时即失败）。
    const nRevBeforeRelease = await page.evaluate(kReadRevisionScript);
    const nCommitsBefore = await page.evaluate(() => window.__lineageProbe.domCommits);
    dGateReload.resolve();
    // reload 消费完成的正向哨兵：等一个稳定的 DOM 提交窗口后再读取 revision。
    // 说明：rev4 被 applyPolledTask 拒绝时不会产生可见变化，因此"提交完成"由
    // ①该请求已在 route 侧 fulfill（dGateReload 已放行）
    // ②浏览器已收到响应（page.on('response') 握手）
    // ③哨兵从未出现 + revision 未变
    // 三条共同确认，而不是用双 rAF 单独claim提交完成。
    await dReloadDelivered.promise;
    await page.evaluate(() => new Promise((res) => {
      setTimeout(() => requestAnimationFrame(() => requestAnimationFrame(() => res(null))), 0);
    }));

    const strRevisionAfter = await page.evaluate(kReadRevisionScript);
    const bStaleSeen = await page.evaluate(() => window.__staleSeen === true);
    const nCommitsAfter = await page.evaluate(() => window.__lineageProbe.domCommits);
    // 诊断（不作通过依据）：rev4 被拒时页面通常无 DOM 提交；有提交也不代表被接受，
    // 因为 rev4 与 rev5 的字段差异都会渲染。真正判据是 revision 与哨兵。
    console.log(`  note reload 放行期间 DOM 提交次数变化：${nCommitsBefore} → ${nCommitsAfter}`);
    check(strRevisionAfter === '5',
      `迟到 rev4 未覆盖 rev5（放行前 ${nRevBeforeRelease}，之后 ${strRevisionAfter}）`);
    check(!bStaleSeen, 'rev4 的哨兵文案从未进入 DOM（迟到响应未被应用）');
    check(vPageErrors.length === 0,
      `C2 无未捕获页面异常${vPageErrors.length > 0 ? `: ${vPageErrors[0]}` : ''}`);
    await ctx.close();
  }
  }
} catch (e) {
  // 环境缺失（无法启动 vite / 无浏览器）与真实断言失败要区分退出码。
  if (/Executable doesn't exist|Cannot find package 'vite'|channel.*not found/i.test(String(e))) {
    console.error(`环境缺失：${e}`);
    process.exit(2);
  }
  console.error(`运行失败：${e}`);
  vFailures.push(String(e));
} finally {
  // 只关闭本进程 spawn 的 browser 与 vite server；关闭失败记为失败，不静默吞掉。
  if (browser !== null) {
    await browser.close().catch((e) => vFailures.push(`browser.close 失败: ${e}`));
  }
  if (server !== null) {
    await server.close().catch((e) => vFailures.push(`server.close 失败: ${e}`));
  }
}

// 显式列出本脚本**没有**覆盖的面，避免把"脚本通过"当成"生命周期全验收"。
console.log('');
console.log('未测（本脚本不覆盖）：');
console.log('  - purge 需要 data.manage；其 410 落地与导出同源的卸载代际未在本脚本复现');
console.log('  - 项目/会话切换（strSessionKey 变化）的重挂载未覆盖');
console.log('  - 服务端真实鉴权/权限变更：全部走 page.route 契约桩，非服务端事实');
console.log('  - change of endpoint/client 身份（同实例 effect 重跑）可达性未验证');
console.log('');
console.log('场景口径（共 3 个可独立验收的场景 + 1 个未来套件）：');
console.log('  A  真实计分：route key 下 A 的迟到响应不污染 B');
console.log('  B  真实计分：卸载代际下在途导出的迟到响应不落地、不触发下载');
console.log('  C1 真实计分：真实 409 错误如实呈现、请求如界面所见地发出、不自动刷新');
if (bEnableFutureCasRace) {
  console.log('  C2 仅未来套件（本进程已运行）：409→reload 与 poll 竞态'
    + '（模拟 details.current_revision，非端到端）');
} else {
  console.log('  C2 仅未来套件：本轮**未运行**（需 --future-cas-race；模拟 details.current_revision，非端到端）');
}
console.log('');
console.log('已知偏差（待修，不计入本脚本失败）：');
console.log('  - 真实 409（导入任务）体只有 error.code/message；引擎把 current_epoch 放在被');
console.log('    translateLineageCommit 丢弃的 response 里，而 web 侧 lineageCurrentRevision');
console.log('    读 details.current_revision（web/src/api/lineage.ts:825-828），');
console.log('    因此 LineageImportDetail.tsx:208-211 的自动刷新分支对真实服务端不可达。');
console.log('    修复方向：由后端在 HTTP 错误体里给出客户端所需字段（如 details.current_revision），');
console.log('    或由产品明确"409 不自动刷新、由人重读"的语义。修好后把 C2 的桩换成真实形状再评估。');
console.log('');
console.log('未验收（本脚本不覆盖，勿据本脚本通过推断）：');
console.log('  - 真实 HTTP 服务端验收：全部 /v1/** 由 page.route 契约桩应答，非服务端事实');
console.log('  - 真实鉴权/权限：会话与 CSRF 均为桩内固定值');
console.log('  - C2（409→reload 竞态）默认未运行，属预测中的产品缺陷，不计入 A/B/C1 结论');
console.log('');

if (vFailures.length === 0) {
  // 措辞限定本次实际运行的范围，避免被读成"生命周期/后端全验收"。
  console.log(bEnableFutureCasRace
    ? '通过：A / B / C1 + C2（C2 为模拟未来套件，非端到端事实）'
    : '通过：A / B / C1（真实 Chromium + HTTP 契约桩）；C2 未运行，真实 HTTP/鉴权未验收');
  process.exit(0);
} else {
  console.error(`失败 ${vFailures.length} 项`);
  for (const strItem of vFailures) console.error(`  - ${strItem}`);
  process.exit(1);
}
