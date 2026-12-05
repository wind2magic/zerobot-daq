// 首屏性能与内存增长的浏览器门禁（Vite + Chromium，真实渲染）。
//
// 与 smoke_large_lists.mjs 的分工：那个脚本证明"万条清单不会一次挂满 DOM"（结构/窗口化），
// 本脚本测的是**成本与泄漏**——首屏到首个表格行、DOM 节点数、JS heap，以及 50 次
// 切页 / 切集之后的 heap 增长。数据只有服务端桩（列表 1000 个包、工作台 120 集），
// 内存数字全部来自浏览器运行时（CDP HeapProfiler.collectGarbage + Runtime.getHeapUsage，
// 并用 Performance.getMetrics 的 JSHeapUsedSize / Nodes 交叉核对），**没有任何桩会
// 伪造内存**：桩只回答 HTTP。
//
// 场景：
//   1. 包列表 #/packages：1000 个包的桩，默认每页 50 → 记首行时间；切到每页 200 →
//      记 200 行渲染时间与 DOM；再做 50 次翻页（5 页往返），看 heap 是否单调上涨。
//   2. 标注工作台 #/annotation/<pkg>/1/0：120 集的桩，50 次切集（每次整页重挂载，
//      含租约领取、episode 读取、帧索引与事件轨道），看 heap 是否随切集累积。
//
// 运行：cd web && node smoke_perf_memory.mjs             # 门禁（超阈值退出码 1）
//       cd web && node smoke_perf_memory.mjs --record-only # 只输出原始值，不因阈值失败
//
// 阈值是**宽松常量**（实测值见末尾 kLimits 注释与运行输出的 raw 段），只用来抓
// "数量级退化"（例如一次渲染出全部 1000 行、切页后 DOM 不释放、heap 线性泄漏），
// 不做微基准比较：共享 CI 机器/虚拟网卡的抖动远大于这里的差异。

import { strict as assert } from 'node:assert';
import os from 'node:os';
import { chromium } from 'playwright-core';
import { createServer } from 'vite';

const kRecordOnly = process.argv.includes('--record-only');
// --only=list|workbench：只跑一个场景（调试/单独取证用）。
const strOnlyArg = process.argv.find((item) => item.startsWith('--only='));
const strOnly = strOnlyArg === undefined ? '' : strOnlyArg.slice('--only='.length);
const bRunList = strOnly === '' || strOnly === 'list';
const bRunWorkbench = strOnly === '' || strOnly === 'workbench';

const kProject = '1'.repeat(32);
const kUser = '2'.repeat(32);
const kListPackage = '3'.repeat(32);
const kWorkPackage = '6'.repeat(32);
const kIndexBlob = 'a'.repeat(32);

const kPackageCount = 1000;
const kPageSize = 100;          // 重渲染快照用的每页行数（页面可选项）
const kTurnPageSize = 50;       // 50 次翻页用页面默认每页行数（真实默认值）
const kTurnPageCount = kPackageCount / kTurnPageSize;   // 20 页
// 切页 / 切集次数；SP_PERF_TURNS 仅用于调试时缩短（验收要求默认 50）。
const kTurns = Number(process.env.SP_PERF_TURNS ?? 50);
const kEpisodeCount = 120;
const kFramesPerEpisode = 12;

// 宽松门禁：只要不出现"整表渲染/不释放"的量级退化就会通过。括号里是本机实测区间
// （WSL2 / chromium-headless-shell 153；测量期间这台 12 核机器被其它任务压到
// load avg 25–105，所以绝对时间只有"量级"意义——安静机器会快 3–10 倍）。
const kLimits = {
  list_first_row_ms: 15_000,    // 实测 1.4–5.2s（含 Vite dev server 的模块加载）
  list_dom_nodes: 12_000,       // 每页 200 行实测 5.5k；若一次渲染 1000 行会 >20k
  list_rect_ms: 12_000,         // 切到每页 200 的重渲染，实测 1.8–5.7s
  wb_first_ms: 15_000,          // 工作台首屏（懒加载 chunk + 状态/集/帧/事件），实测 1.7–7.4s
  wb_dom_nodes: 8_000,          // 实测 418
  heap_growth_bytes: 24 * 1024 * 1024,  // 50 次切页/切集后相对基线的净增长（实测 <2.7MiB）
  heap_growth_ratio: 2.0,              // 净增长 / 基线（实测 1.12 / 1.37）
  heap_post_warmup_bytes: 12 * 1024 * 1024,  // 前 10 轮之后到第 50 轮的净增长（实测 <1.6MiB）
};

const vPageErrors = [];
const vUnexpected = [];
// 模块请求的网络级失败（WSL 虚拟网卡抖动）会立刻唤醒等待方，避免白等超时。
let fnFlakeSignal = null;
const reNetFlake = /ERR_NETWORK_CHANGED|ERR_CONNECTION_RESET|ERR_CONNECTION_CLOSED|ERR_NETWORK_ACCESS_DENIED/;

function json(route, jsBody, nStatus = 200) {
  return route.fulfill({
    status: nStatus,
    contentType: 'application/json',
    body: JSON.stringify(jsBody),
  });
}

function sessionJson() {
  return {
    user: { id: kUser, username: 'perf', display_name: '性能取证' },
    projects: [{
      project_id: kProject, name: '取证项目', can_write: true,
      permissions: ['data.read', 'data.manage', 'data.convert', 'annotation.edit',
        'quality.review', 'training.deliver'],
    }],
    current_project_id: kProject,
    csrf_token: 'csrf-perf',
    expires_at: new Date(Date.now() + 900_000).toISOString(),
  };
}

// ——— 列表桩：1000 个包，limit/cursor 语义与 api.md 一致（cursor 是不透明串，这里用偏移）———
function listPackage(nIndex) {
  return {
    package_id: `${String(nIndex).padStart(8, '0')}${'0'.repeat(24)}`,
    name: `pkg-${String(nIndex).padStart(4, '0')}`,
    entry_count: 12,
    kind: 'raw',
    version: 1,
    latest_version: 1,
    device: `robot-${nIndex % 8}`,
    task: `task-${nIndex % 5}`,
    captured_at: '2026-10-20T00:00:00Z',
    tags: { scene: nIndex % 2 === 0 ? 'warehouse' : 'lab' },
    published_at: '2026-10-21T00:00:00Z',
  };
}

// 页面体按 (limit,offset) 预编码：桩只应测量被测页面，不应把 Node 侧临时拼 200 个
// 对象 + JSON.stringify 的耗时算进翻页里（共享机器上实测能占到单次翻页的一半以上）。
const mapListBodies = new Map();
function listPageBody(nLimit, nOffset) {
  const strKey = `${nLimit}:${nOffset}`;
  if (!mapListBodies.has(strKey)) {
    const nEnd = Math.min(nOffset + nLimit, kPackageCount);
    mapListBodies.set(strKey, JSON.stringify({
      items: Array.from({ length: Math.max(0, nEnd - nOffset) },
        (_, nIndex) => listPackage(nOffset + nIndex)),
      next_cursor: nEnd < kPackageCount ? String(nEnd) : null,
    }));
  }
  return mapListBodies.get(strKey);
}

async function attachListStub(page) {
  page.route('**/v1/**', async (route) => {
    const request = route.request();
    const url = new URL(request.url());
    const strPath = url.pathname;
    if (strPath.startsWith('/v1/auth/')) return json(route, sessionJson());
    if (strPath === '/v1/packages' && request.method() === 'GET') {
      const nLimit = Number(url.searchParams.get('limit') ?? 50);
      const nOffset = Number(url.searchParams.get('cursor') ?? 0);
      assert.ok(Number.isInteger(nLimit) && nLimit > 0 && nLimit <= 200,
        `列表必须按有界页请求，收到 limit=${nLimit}`);
      return route.fulfill({
        status: 200, contentType: 'application/json', body: listPageBody(nLimit, nOffset),
      });
    }
    if (strPath === '/v1/quality/capability') return json(route, { enabled: false, command_version: 7 });
    vUnexpected.push(`${request.method()} ${strPath}`);
    return json(route, { error: { code: 'unexpected_route', message: strPath } }, 404);
  });
}

// ——— 工作台桩：120 集、每集 12 帧、不声明相机（见 episodeSummary 注释）———
function episodeSummary(nEpisode) {
  return {
    episode_index: nEpisode,
    frame_count: kFramesPerEpisode,
    duration_us: 3_000_000,
    // 不声明相机：本脚本只测列表/工作台的渲染与切集，不解码视频；声明相机会让每次
    // 切集额外产生 2 个 <video> 流请求（经 page.route 每次约 50–80ms），把测量变成
    // "桩的传输开销"。视频链路另有 smoke_annotation_* 覆盖。
    cameras: {},
    camera_durations_us: {},
  };
}

function episodeFrames(nEpisode) {
  return Array.from({ length: kFramesPerEpisode },
    (_, nFrame) => nFrame * 100_000);
}

const mapWbBodies = new Map();
function wbBody(strKey, fnBuild) {
  if (!mapWbBodies.has(strKey)) mapWbBodies.set(strKey, JSON.stringify(fnBuild()));
  return mapWbBodies.get(strKey);
}

async function attachWorkbenchStub(page) {
  page.route('**/v1/**', async (route) => {
    const request = route.request();
    const url = new URL(request.url());
    const strPath = url.pathname;
    const strMethod = request.method();
    // 媒体流：<video src> 直接取流，给空 200 即可（本脚本不测解码）。
    if (strPath.startsWith('/v1/annotation-previews/')) {
      return route.fulfill({ status: 200, contentType: 'video/mp4', body: '' });
    }
    if (strPath.startsWith('/v1/auth/')) return json(route, sessionJson());
    if (strPath === '/v1/packages' && strMethod === 'GET') {
      return json(route, {
        items: [{ ...listPackage(0), package_id: kWorkPackage, name: 'perf-dataset' }],
        next_cursor: null,
      });
    }
    if (strPath === `/v1/packages/${kWorkPackage}/versions/1/annotation` && strMethod === 'GET') {
      return json(route, {
        enabled: true, package_id: kWorkPackage, version: 1, source_version: 1, latest_version: 1,
        can_edit: true,
        preparation: { state: 'READY', progress: 100, preview_package_id: null,
          preview_version: 0, index_blob_id: kIndexBlob },
      });
    }
    if (strPath === `/v1/packages/${kWorkPackage}/versions/1/annotation/preview` && strMethod === 'GET') {
      return route.fulfill({ status: 200, contentType: 'application/json', body: wbBody('summary', () => ({
        schema_version: 1, package_id: kWorkPackage, version: 1, source_version: 1,
        cameras: [], fps: 10,
        episodes: Array.from({ length: kEpisodeCount }, (_, nIndex) => episodeSummary(nIndex)),
      })) });
    }
    const mPreviewEpisode =
      new RegExp(`^/v1/packages/${kWorkPackage}/versions/1/annotation/episodes/(\\d+)/preview$`).exec(strPath);
    if (mPreviewEpisode !== null && strMethod === 'GET') {
      const nEpisode = Number(mPreviewEpisode[1]);
      return route.fulfill({ status: 200, contentType: 'application/json',
        body: wbBody(`preview:${nEpisode}`, () => ({
          package_id: kWorkPackage, version: 1, source_version: 1,
          episode: { ...episodeSummary(nEpisode), frame_timestamps_us: episodeFrames(nEpisode) },
        })) });
    }
    if (strPath === `/v1/packages/${kWorkPackage}/annotation/episodes` && strMethod === 'GET') {
      const nLimit = Number(url.searchParams.get('limit') ?? 200);
      const nOffset = Number(url.searchParams.get('cursor') ?? 0);
      return route.fulfill({ status: 200, contentType: 'application/json',
        body: wbBody(`episodes:${nLimit}:${nOffset}`, () => {
          const nEnd = Math.min(nOffset + nLimit, kEpisodeCount);
          return {
            items: Array.from({ length: Math.max(0, nEnd - nOffset) }, (_, nIndex) => ({
              episode_index: nOffset + nIndex, episode_published_version: 0, has_draft: false,
              draft_revision: 0, draft_saved_at: null, review_seq: 0, lease: {},
            })),
            next_cursor: nEnd < kEpisodeCount ? String(nEnd) : null,
          };
        }) });
    }
    const mView = new RegExp(`^/v1/packages/${kWorkPackage}/versions/1/annotation/episodes/(\\d+)$`)
      .exec(strPath);
    if (mView !== null && strMethod === 'GET') {
      const nEpisode = Number(mView[1]);
      return route.fulfill({ status: 200, contentType: 'application/json',
        body: wbBody(`view:${nEpisode}`, () => ({
          package_id: kWorkPackage, version: 1, episode_index: nEpisode,
          published_version: 0, lease: {}, episode: null, events: [],
        })) });
    }
    const mClaim = new RegExp(`^/v1/packages/${kWorkPackage}/annotation/episodes/(\\d+)/claim$`).exec(strPath);
    if (mClaim !== null && strMethod === 'POST') {
      const nEpisode = Number(mClaim[1]);
      return route.fulfill({ status: 200, contentType: 'application/json',
        body: wbBody(`claim:${nEpisode}`, () => ({
          lease_token: `lease-${nEpisode}`,
          expires_at: new Date(Date.now() + 900_000).toISOString(),
          lease_remaining_ms: 900_000, draft_revision: 0, episode_published_version: 0,
          episode: null, draft: [],
        })) });
    }
    if (strPath.endsWith('/claim') && strMethod === 'DELETE') return route.fulfill({ status: 204, body: '' });
    if (strPath.endsWith('/claim/renew') && strMethod === 'POST') {
      return json(route, {
        expires_at: new Date(Date.now() + 900_000).toISOString(), lease_remaining_ms: 900_000,
      });
    }
    if (/\/draft$/.test(strPath) && strMethod === 'PUT') {
      return json(route, { draft_revision: 1, saved_at: new Date().toISOString() });
    }
    if (strPath === `/v1/packages/${kWorkPackage}/versions/1` && strMethod === 'GET') {
      return route.fulfill({ status: 200, contentType: 'application/json', body: wbBody('version', () => ({
        package_id: kWorkPackage, version: 1, latest_version: 1, state: 'PUBLISHED',
        manifest: { entries: [] }, manifest_digest: 'd'.repeat(64),
        published_at: '2026-10-21T00:00:00Z',
      })) });
    }
    if (/\/annotation\/episodes\/\d+\/reviews$/.test(strPath) && strMethod === 'GET') {
      return json(route, { items: [], next_cursor: null });
    }
    if (strPath === '/v1/annotation-labels' && strMethod === 'GET') {
      return json(route, { revision: 1, labels: [
        { label_id: 'L1', name: '抓起', color: '#0069d9', active: true },
        { label_id: 'L2', name: '放下', color: '#c0392b', active: true },
      ] });
    }
    if (strPath === '/v1/quality/capability') return json(route, { enabled: false, command_version: 7 });
    vUnexpected.push(`${strMethod} ${strPath}`);
    return json(route, { error: { code: 'unexpected_route', message: strPath } }, 404);
  });
}

// 在文档开始处记录 t0，并用 MutationObserver 抓住"首个表格行/工作台就绪"出现的时刻：
// 这比 waitForFunction 的轮询粒度更接近真实首屏，也把网络与解析都算进去。
async function installFirstPaintProbe(page) {
  await page.addInitScript(() => {
    const jsPerf = { t0: performance.now(), firstRowAt: null, workbenchAt: null };
    window.__spPerf = jsPerf;
    const fnCheck = () => {
      if (jsPerf.firstRowAt === null && document.querySelector('.package-table tbody tr') !== null) {
        jsPerf.firstRowAt = performance.now();
      }
      if (jsPerf.workbenchAt === null && document.querySelector('.wb-grid') !== null) {
        jsPerf.workbenchAt = performance.now();
      }
      return jsPerf.firstRowAt !== null && jsPerf.workbenchAt !== null;
    };
    // 文档开始时 documentElement 可能还不存在：观察 document 本身（subtree 覆盖后续
    // 插入的 html/body），并用 rAF 兜底补查，两者都只记录"第一次看见"的时刻。
    try {
      new MutationObserver(() => { fnCheck(); })
        .observe(document, { childList: true, subtree: true });
    } catch {
      // 极端环境下 MutationObserver 不可用：由下面的 rAF 轮询兜底。
    }
    const fnTick = () => {
      if (fnCheck()) return;
      requestAnimationFrame(fnTick);
    };
    requestAnimationFrame(fnTick);
  });
}

// 一次"整页加载 + 等待目标元素"；模块请求报网络级失败时立刻重试而不是等超时。
async function loadWithRetry(page, strSelector, fnLoad) {
  let optError = null;
  for (let nTry = 0; nTry < 3; nTry += 1) {
    let fnSignal = null;
    const hFlake = new Promise((fnResolve) => { fnSignal = fnResolve; });
    fnFlakeSignal = fnSignal;
    try {
      await fnLoad();
      await Promise.race([
        page.waitForSelector(strSelector, { timeout: 45_000, state: 'attached' }),
        hFlake.then(() => { throw new Error('模块请求网络级失败（net::ERR_NETWORK_CHANGED）'); }),
      ]);
      return;
    } catch (err) {
      optError = err;
      console.log(`  重试加载（第 ${nTry + 1} 次失败）：${String(err.message).split('\n')[0]}`);
    } finally {
      fnFlakeSignal = null;
    }
  }
  throw optError;
}

async function openRoute(page, strUrl, strSelector) {
  return loadWithRetry(page, strSelector,
    () => page.goto(strUrl, { waitUntil: 'domcontentloaded', timeout: 45_000 }));
}

async function reloadAndWait(page, strSelector) {
  return loadWithRetry(page, strSelector,
    () => page.reload({ waitUntil: 'domcontentloaded', timeout: 45_000 }));
}

async function newInstrumentedPage(browser) {
  const page = await browser.newPage({ viewport: { width: 1440, height: 900 } });
  page.on('pageerror', (errPage) => vPageErrors.push(String(errPage)));
  page.on('requestfailed', (req) => {
    if (reNetFlake.test(req.failure()?.errorText ?? '')) fnFlakeSignal?.();
  });
  const cdp = await page.context().newCDPSession(page);
  await cdp.send('Performance.enable');
  await installFirstPaintProbe(page);
  return { page, cdp };
}

// 强制 GC 两次后取 heap 与 DOM 计数：不清垃圾就量 heap 只能量到"还没回收的垃圾"。
async function sampleMemory(page, cdp) {
  await cdp.send('HeapProfiler.collectGarbage');
  await cdp.send('HeapProfiler.collectGarbage');
  const jsHeap = await cdp.send('Runtime.getHeapUsage');
  const { metrics } = await cdp.send('Performance.getMetrics');
  const mapMetrics = Object.fromEntries(metrics.map((item) => [item.name, item.value]));
  const jsDom = await page.evaluate(() => ({
    elements: document.getElementsByTagName('*').length,
    perfMemory: performance.memory
      ? { used: performance.memory.usedJSHeapSize, total: performance.memory.totalJSHeapSize }
      : null,
  }));
  return {
    heap_used: jsHeap.usedSize,
    heap_total: jsHeap.totalSize,
    nodes_cdp: mapMetrics.Nodes ?? null,
    documents: mapMetrics.Documents ?? null,
    js_heap_metric: mapMetrics.JSHeapUsedSize ?? null,
    dom_elements: jsDom.elements,
    perf_memory_used: jsDom.perfMemory?.used ?? null,
  };
}

function mb(nBytes) {
  return Math.round((nBytes / (1024 * 1024)) * 100) / 100;
}

function makeSeries(strLabel) {
  const vSamples = [];
  return {
    vSamples,
    push(nTurn, jsSample) {
      const jsRow = {
        turn: nTurn,
        heap_mb: mb(jsSample.heap_used),
        nodes: jsSample.dom_elements,
        cdp_nodes: jsSample.nodes_cdp,
      };
      vSamples.push(jsRow);
      console.log(`  ${strLabel} turn ${String(nTurn).padStart(2)}: heap ${jsRow.heap_mb} MiB · `
        + `元素 ${jsRow.nodes} · CDP Nodes ${jsRow.cdp_nodes}`);
    },
  };
}

function growthOf(vSamples) {
  const nBase = vSamples[0].heap_mb;
  const nLast = vSamples[vSamples.length - 1].heap_mb;
  const nNodesBase = vSamples[0].nodes;
  const nNodesLast = vSamples[vSamples.length - 1].nodes;
  // 首轮之后（第 10 轮起）的增长更能代表"每轮是否留垃圾"：首轮包含一次性分配
  // （lazy chunk、缓存、V8 代码），把它算进泄漏率会系统性高估。
  const nWarm = vSamples.length > 1 ? vSamples[1].heap_mb : nBase;
  return {
    baseline_mb: nBase,
    warm_mb: nWarm,
    final_mb: nLast,
    growth_mb: Math.round((nLast - nBase) * 100) / 100,
    post_warmup_mb: Math.round((nLast - nWarm) * 100) / 100,
    ratio: nBase > 0 ? Math.round((nLast / nBase) * 100) / 100 : null,
    nodes_baseline: nNodesBase,
    nodes_final: nNodesLast,
    bytes_growth: Math.round((nLast - nBase) * 1024 * 1024),
    bytes_post_warmup: Math.round((nLast - nWarm) * 1024 * 1024),
  };
}

// ————————————————————————— 场景 1：包列表（1000 个包） —————————————————————————
async function runListScenario(browser, strOrigin) {
  const nScenarioStart = Date.now();
  const { page, cdp } = await newInstrumentedPage(browser);
  try {
    await attachListStub(page);
    // 预热：首次导航要让 Vite 编译并加载入口模块，不计入首屏。
    await openRoute(page, `${strOrigin}/#/packages`, '.package-table tbody tr');
    const jsWarm = await page.evaluate(() => ({
      rows: document.querySelectorAll('.package-table tbody tr').length,
    }));
    assert.equal(jsWarm.rows, 50, `预热页应为默认每页 50 行，实际 ${jsWarm.rows}`);

    // 正式测量：整页重载（模块已编译），t0 由 init script 在文档开始处记录。
    await reloadAndWait(page, '.package-table tbody tr');
    const jsFirst = await page.evaluate(() => ({
      t0: window.__spPerf.t0,
      firstRowAt: window.__spPerf.firstRowAt,
      rows: document.querySelectorAll('.package-table tbody tr').length,
    }));
    assert.notEqual(jsFirst.firstRowAt, null, '首屏探针没有捕捉到首个表格行');
    const nFirstRowMs = Math.round(jsFirst.firstRowAt - jsFirst.t0);
    const jsAfterFirst = await sampleMemory(page, cdp);
    console.log(`  list: 首行 ${nFirstRowMs}ms · 50 行 · 元素 ${jsAfterFirst.dom_elements} · `
      + `heap ${mb(jsAfterFirst.heap_used)} MiB`);

    // 切到每页 100（真实控件：更多筛选 → 每页）：取一次"多行重渲染 + DOM/heap 快照"。
    await page.locator('summary', { hasText: '更多筛选' }).click();
    const nBefore = Date.now();
    await page.locator('.more-filters select').selectOption(String(kPageSize));
    await page.waitForFunction((nWant) => document.querySelectorAll('.package-table tbody tr').length === nWant,
      kPageSize, { timeout: 60_000, polling: 200 });
    const nResizeMs = Date.now() - nBefore;
    const jsAt200 = await sampleMemory(page, cdp);
    assert.equal(await page.locator('.package-table tbody tr').count(), kPageSize);
    console.log(`  list: 每页 ${kPageSize} 行渲染 ${nResizeMs}ms · 元素 ${jsAt200.dom_elements} · `
      + `heap ${mb(jsAt200.heap_used)} MiB`);

    // 50 次翻页用**页面默认**每页 50 行（20 页，50 次足以走完 2.5 趟，覆盖全部页码）。
    // 多行 DOM/heap 已在上面的 100 行快照里量过；翻页若也压在 100 行，单次重渲染在
    // 共享 CI 机器上会到 0.5–1s，50 次就把两个场景的 180s 预算耗光。
    await page.locator('.more-filters select').selectOption(String(kTurnPageSize));
    await page.waitForFunction((nWant) => document.querySelectorAll('.package-table tbody tr').length === nWant,
      kTurnPageSize, { timeout: 60_000, polling: 100 });
    const jsBase = await sampleMemory(page, cdp);
    console.log(`  list: 回到每页 ${kTurnPageSize} 行（翻页基线）· 元素 ${jsBase.dom_elements} · `
      + `heap ${mb(jsBase.heap_used)} MiB`);

    // 第一次翻页用 Playwright 的真实点击（可信事件）；其余 49 次在同一页面上下文里用
    // 元素 click() + 单帧轮询推进，每 10 次回 Node 采样 heap——否则每次翻页的 CDP
    // 往返在共享 CI 机器上会成为测量主体（本机 load avg 25–100 时实测单次 Playwright
    // 点击 1.5–16s）。
    const series = makeSeries('list');
    series.push(0, jsBase);
    const vTurnMs = [];
    let nPage = 1;
    await page.locator('.pager button').nth(1).click();
    await page.waitForFunction((nWant) => {
      const elRow = document.querySelector('.package-table tbody tr');
      return elRow !== null && elRow.textContent.includes(`pkg-${String(nWant).padStart(4, '0')}`);
    }, kTurnPageSize, { timeout: 60_000, polling: 100 });
    vTurnMs.push(1);
    nPage = 2;
    let nDone = 1;
    while (nDone < kTurns) {
      const nChunk = Math.min(10, kTurns - nDone);
      const jsChunk = await page.evaluate(async (jsArg) => {
        const elPager = () => document.querySelectorAll('.pager button');
        const fnWait = (strWant, nDeadline) => new Promise((fnResolve, fnReject) => {
          const fnTick = () => {
            const vRows = document.querySelectorAll('.package-table tbody tr');
            if (vRows.length === jsArg.kPageSize
                && vRows[0].textContent.includes(strWant)) {
              fnResolve(performance.now());
              return;
            }
            if (performance.now() > nDeadline) {
              fnReject(new Error(`翻页超时：等待 ${strWant}`));
              return;
            }
            requestAnimationFrame(fnTick);
          };
          fnTick();
        });
        const vMs = [];
        let nLocalPage = jsArg.nStartPage;
        for (let nTurn = 0; nTurn < jsArg.nTurns; nTurn += 1) {
          const bForward = nLocalPage < jsArg.kPageCount;
          nLocalPage = bForward ? nLocalPage + 1 : nLocalPage - 1;
          const nT0 = performance.now();
          elPager()[bForward ? 1 : 0].click();
          const strWant = `pkg-${String((nLocalPage - 1) * jsArg.kPageSize).padStart(4, '0')}`;
          await fnWait(strWant, nT0 + 30_000);
          vMs.push(Math.round(performance.now() - nT0));
        }
        return { vMs, nPage: nLocalPage };
      }, { nStartPage: nPage, nTurns: nChunk, kPageSize: kTurnPageSize, kPageCount: kTurnPageCount });
      nPage = jsChunk.nPage;
      vTurnMs.push(...jsChunk.vMs);
      nDone += nChunk;
      if (process.env.SP_PERF_VERBOSE === '1') {
        console.log(`  list turns ${nDone - nChunk + 1}-${nDone}: ${jsChunk.vMs.join(', ')}ms`);
      }
      assert.equal(await page.locator('.package-table tbody tr').count(), kTurnPageSize,
        `翻页后仍应是 ${kTurnPageSize} 行`);
      series.push(nDone, await sampleMemory(page, cdp));
    }
    const jsGrowth = growthOf(series.vSamples);
    vTurnMs.sort((a, b) => a - b);
    const nMedianTurn = vTurnMs[Math.floor(vTurnMs.length / 2)];
    console.log(`  list: 50 次翻页 heap ${jsGrowth.baseline_mb} → ${jsGrowth.final_mb} MiB `
      + `(+${jsGrowth.growth_mb}) · 元素 ${jsGrowth.nodes_baseline} → ${jsGrowth.nodes_final} · `
      + `翻页中位 ${nMedianTurn}ms`);

    return {
      scenario: 'package_list',
      fixture_packages: kPackageCount,
      snapshot_page_size: kPageSize,
      turn_page_size: kTurnPageSize,
      first_row_ms: nFirstRowMs,
      resize_snapshot_ms: nResizeMs,
      dom_elements_first: jsAfterFirst.dom_elements,
      dom_elements_snapshot: jsAt200.dom_elements,
      cdp_nodes_snapshot: jsAt200.nodes_cdp,
      heap_after_first_mb: mb(jsAfterFirst.heap_used),
      heap_snapshot_mb: mb(jsAt200.heap_used),
      perf_memory_snapshot_mb: jsAt200.perf_memory_used === null ? null : mb(jsAt200.perf_memory_used),
      turns: kTurns,
      scenario_ms: Date.now() - nScenarioStart,
      turn_median_ms: nMedianTurn,
      heap_samples: series.vSamples,
      growth: jsGrowth,
      limits: {
        first_row_ms: kLimits.list_first_row_ms,
        dom_nodes: kLimits.list_dom_nodes,
        resize_snapshot_ms: kLimits.list_rect_ms,
      },
    };
  } finally {
    await page.close();
  }
}

// ————————————————————————— 场景 2：标注工作台（120 集，切 50 次） —————————————————————————
async function runWorkbenchScenario(browser, strOrigin) {
  const nScenarioStart = Date.now();
  const { page, cdp } = await newInstrumentedPage(browser);
  try {
    await attachWorkbenchStub(page);
    // 预热：懒加载的 Annotation chunk 在首次进入时编译，不计入首屏。
    await openRoute(page, `${strOrigin}/#/annotation/${kWorkPackage}/1/0`, '.wb-grid');
    // 整页重载后再测：hash 变更不会新建文档，t0 必须由 reload 重新记录。
    await reloadAndWait(page, '.wb-grid');
    const jsFirst = await page.evaluate(() => ({
      t0: window.__spPerf.t0, workbenchAt: window.__spPerf.workbenchAt,
    }));
    assert.notEqual(jsFirst.workbenchAt, null, '工作台首屏探针没有捕捉到 .wb-grid');
    const nFirstMs = Math.round(jsFirst.workbenchAt - jsFirst.t0);
    const jsAfterFirst = await sampleMemory(page, cdp);
    const nEpisodes = await page.locator('.wb-field select option').count();
    assert.equal(nEpisodes, kEpisodeCount, `工作台应列出 ${kEpisodeCount} 集，实际 ${nEpisodes}`);
    console.log(`  workbench: 首屏 ${nFirstMs}ms · ${nEpisodes} 集 · 元素 ${jsAfterFirst.dom_elements} · `
      + `heap ${mb(jsAfterFirst.heap_used)} MiB`);

    // 50 次切集：每次都是真实路由切换 → 整页重挂载（租约/事件/帧全部重建）。
    const series = makeSeries('workbench');
    series.push(0, jsAfterFirst);
    const vSwitchMs = [];
    // 第一次切集用 Playwright 的 selectOption（真实键盘/指针路径）；其余 49 次在页面内
    // 用原生 value setter + change 事件推进（React 的 onChange 完全一致），每 10 次采样。
    await page.locator('.wb-field select').selectOption(String(1 % kEpisodeCount));
    await page.waitForFunction((nFrames) => {
      const elTitle = document.querySelector('h1.visually-hidden');
      return elTitle !== null && elTitle.textContent.includes('Episode #1')
        && elTitle.textContent.includes(`${nFrames} 帧`)
        && document.querySelector('.wb-grid') !== null;
    }, kFramesPerEpisode, { timeout: 60_000, polling: 100 });
    vSwitchMs.push(1);
    let nDoneSwitch = 1;
    while (nDoneSwitch < kTurns) {
      const nChunk = Math.min(10, kTurns - nDoneSwitch);
      const jsChunk = await page.evaluate(async (jsArg) => {
        const fnWait = (nWant, nDeadline) => new Promise((fnResolve, fnReject) => {
          const fnTick = () => {
            const elTitle = document.querySelector('h1.visually-hidden');
            const elSelect = document.querySelector('.wb-field select');
            if (elTitle !== null && elTitle.textContent.includes(`Episode #${nWant}`)
                && elTitle.textContent.includes(`${jsArg.kFrames} 帧`)
                && elSelect !== null && elSelect.value === String(nWant)
                && document.querySelector('.wb-grid') !== null) {
              fnResolve(performance.now());
              return;
            }
            if (performance.now() > nDeadline) {
              const elNow = document.querySelector('.wb-field select');
              fnReject(new Error(`切集超时：等待 Episode #${nWant}；hash=${
                location.hash}；select=${elNow === null ? 'null' : elNow.value}；`
                + `wbGrid=${document.querySelector('.wb-grid') !== null}；`
                + `title=${document.querySelector('h1.visually-hidden')?.textContent?.slice(0, 60)}`));
              return;
            }
            requestAnimationFrame(fnTick);
          };
          fnTick();
        });
        const fnSetEpisode = (nWant) => {
          const elSelect = document.querySelector('.wb-field select');
          const fnSetter = Object.getOwnPropertyDescriptor(
            HTMLSelectElement.prototype, 'value').set;
          fnSetter.call(elSelect, String(nWant));
          elSelect.dispatchEvent(new Event('change', { bubbles: true }));
        };
        const vMs = [];
        for (let nTurn = 0; nTurn < jsArg.nTurns; nTurn += 1) {
          const nEpisode = (jsArg.nStart + nTurn) % jsArg.kEpisodeCount;
          const nT0 = performance.now();
          fnSetEpisode(nEpisode);
          await fnWait(nEpisode, nT0 + 30_000);
          vMs.push(Math.round(performance.now() - nT0));
        }
        return vMs;
      }, { nStart: nDoneSwitch, nTurns: nChunk, kEpisodeCount, kFrames: kFramesPerEpisode });
      vSwitchMs.push(...jsChunk);
      nDoneSwitch += nChunk;
      if (process.env.SP_PERF_VERBOSE === '1') {
        console.log(`  workbench switches ${nDoneSwitch - nChunk + 1}-${nDoneSwitch}: `
          + `${jsChunk.join(', ')}ms`);
      }
      series.push(nDoneSwitch, await sampleMemory(page, cdp));
    }
    const jsGrowth = growthOf(series.vSamples);
    vSwitchMs.sort((a, b) => a - b);
    const nMedianSwitch = vSwitchMs[Math.floor(vSwitchMs.length / 2)];
    console.log(`  workbench: 50 次切集 heap ${jsGrowth.baseline_mb} → ${jsGrowth.final_mb} MiB `
      + `(+${jsGrowth.growth_mb}) · 元素 ${jsGrowth.nodes_baseline} → ${jsGrowth.nodes_final} · `
      + `切集中位 ${nMedianSwitch}ms`);
    assert.deepEqual(vUnexpected, [], `出现未桩接的请求：${vUnexpected.join(', ')}`);

    return {
      scenario: 'annotation_workbench',
      fixture_episodes: kEpisodeCount,
      frames_per_episode: kFramesPerEpisode,
      first_ms: nFirstMs,
      dom_elements: jsAfterFirst.dom_elements,
      cdp_nodes: jsAfterFirst.nodes_cdp,
      heap_first_mb: mb(jsAfterFirst.heap_used),
      perf_memory_mb: jsAfterFirst.perf_memory_used === null ? null : mb(jsAfterFirst.perf_memory_used),
      switches: kTurns,
      scenario_ms: Date.now() - nScenarioStart,
      switch_median_ms: nMedianSwitch,
      heap_samples: series.vSamples,
      growth: jsGrowth,
      limits: { first_ms: kLimits.wb_first_ms, dom_nodes: kLimits.wb_dom_nodes },
    };
  } finally {
    await page.close();
  }
}

function gate(strName, bOk, strDetail) {
  if (bOk) {
    console.log(`ok ${strName}（${strDetail}）`);
    return true;
  }
  console.error(`FAIL ${strName}（${strDetail}）`);
  return false;
}

async function main() {
  // port 0 会被 Vite 当成"未配置"而落回 5173，与本机其它并行 dev server 撞车；
  // 这里自己挑一个高位端口，strictPort=false 保证占用时自动顺延。
  const nWantedPort = 5900 + Math.floor(Math.random() * 500);
  const server = await createServer({
    server: { host: '127.0.0.1', port: nWantedPort, strictPort: false }, logLevel: 'error',
  });
  let browser;
  let bGateOk = true;
  try {
    await server.listen();
    const strOrigin = `http://127.0.0.1:${server.httpServer.address().port}`;
    browser = await chromium.launch({
      channel: 'chromium-headless-shell',
      args: ['--no-sandbox', '--enable-precise-memory-info'],
    });
    const vLoad = os.loadavg().map((item) => Math.round(item * 10) / 10);
    console.log(`浏览器 ${browser.version()} · node ${process.version} · `
      + `平台 ${process.platform}/${process.arch} · ${os.cpus().length} 核 · `
      + `load ${vLoad.join('/')}`);
    if (kRecordOnly) console.log('（--record-only：只输出原始值，不因阈值失败）');

    const jsList = bRunList ? await runListScenario(browser, strOrigin) : null;
    const jsWorkbench = bRunWorkbench ? await runWorkbenchScenario(browser, strOrigin) : null;
    assert.deepEqual(vPageErrors, [], `页面运行期异常：${vPageErrors.join(' | ')}`);

    const jsLimits = {
      list_first_row_ms: kLimits.list_first_row_ms,
      list_dom_nodes: kLimits.list_dom_nodes,
      wb_first_ms: kLimits.wb_first_ms,
      wb_dom_nodes: kLimits.wb_dom_nodes,
      heap_growth_bytes: kLimits.heap_growth_bytes,
      heap_growth_ratio: kLimits.heap_growth_ratio,
      heap_post_warmup_bytes: kLimits.heap_post_warmup_bytes,
    };
    console.log(kRecordOnly ? '\n— 门禁（record-only：仅供参考，不影响退出码）—' : '\n— 门禁 —');
    const vCases = [];
    if (jsList !== null) {
      vCases.push(
        ['list 首行时间', jsList.first_row_ms < kLimits.list_first_row_ms,
          `${jsList.first_row_ms}ms < ${kLimits.list_first_row_ms}ms`],
        [`list ${jsList.snapshot_page_size} 行 DOM`, jsList.dom_elements_snapshot < kLimits.list_dom_nodes,
          `${jsList.dom_elements_snapshot} < ${kLimits.list_dom_nodes}`],
        [`list ${jsList.snapshot_page_size} 行重渲染`, jsList.resize_snapshot_ms < kLimits.list_rect_ms,
          `${jsList.resize_snapshot_ms}ms < ${kLimits.list_rect_ms}ms`],
        ['list 50 次翻页 heap 增长', jsList.growth.bytes_growth < kLimits.heap_growth_bytes,
          `+${jsList.growth.growth_mb} MiB < ${mb(kLimits.heap_growth_bytes)} MiB`],
        ['list 50 次翻页 heap 比值', jsList.growth.ratio < kLimits.heap_growth_ratio,
          `${jsList.growth.ratio} < ${kLimits.heap_growth_ratio}`],
        ['list 翻页稳态增长', jsList.growth.bytes_post_warmup < kLimits.heap_post_warmup_bytes,
          `+${jsList.growth.post_warmup_mb} MiB < ${mb(kLimits.heap_post_warmup_bytes)} MiB`],
        ['list 翻页后 DOM 未累积', jsList.growth.nodes_final <= jsList.growth.nodes_baseline * 1.5,
          `${jsList.growth.nodes_final} ≤ ${jsList.growth.nodes_baseline}×1.5`],
      );
    }
    if (jsWorkbench !== null) {
      vCases.push(
        ['workbench 首屏', jsWorkbench.first_ms < kLimits.wb_first_ms,
          `${jsWorkbench.first_ms}ms < ${kLimits.wb_first_ms}ms`],
        ['workbench DOM', jsWorkbench.dom_elements < kLimits.wb_dom_nodes,
          `${jsWorkbench.dom_elements} < ${kLimits.wb_dom_nodes}`],
        ['workbench 50 次切集 heap 增长', jsWorkbench.growth.bytes_growth < kLimits.heap_growth_bytes,
          `+${jsWorkbench.growth.growth_mb} MiB < ${mb(kLimits.heap_growth_bytes)} MiB`],
        ['workbench 50 次切集 heap 比值', jsWorkbench.growth.ratio < kLimits.heap_growth_ratio,
          `${jsWorkbench.growth.ratio} < ${kLimits.heap_growth_ratio}`],
        ['workbench 切集稳态增长',
          jsWorkbench.growth.bytes_post_warmup < kLimits.heap_post_warmup_bytes,
          `+${jsWorkbench.growth.post_warmup_mb} MiB < ${mb(kLimits.heap_post_warmup_bytes)} MiB`],
        ['workbench 切集后 DOM 未累积',
          jsWorkbench.growth.nodes_final <= jsWorkbench.growth.nodes_baseline * 1.5,
          `${jsWorkbench.growth.nodes_final} ≤ ${jsWorkbench.growth.nodes_baseline}×1.5`],
      );
    }
    for (const jsCase of vCases) {
      bGateOk = gate(...jsCase) && bGateOk;
    }

    const jsResult = {
      browser: browser.version(), node: process.version, cpus: os.cpus().length,
      loadavg_at_start: vLoad,
      limits: jsLimits,
      list: jsList,
      workbench: jsWorkbench,
    };
    console.log('\nRAW ' + JSON.stringify(jsResult));
    if (!bGateOk) {
      console.error('性能/内存超出门禁阈值；原始值见上一行 RAW JSON。');
      if (!kRecordOnly) process.exitCode = 1;
    }
  } finally {
    await browser?.close();
    await server.close();
  }
}

await main();
