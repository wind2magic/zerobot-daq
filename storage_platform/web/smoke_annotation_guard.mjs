async function waitInlineConfirmation(page) {
  const bar = page.getByRole('alertdialog');
  await bar.waitFor({ state: 'visible', timeout: 10000 });
  const text = await bar.locator('p').innerText();
  return { message: () => text,
    dismiss: () => bar.getByRole('button', { name: '保留草稿', exact: true }).click(),
    accept: () => bar.getByRole('button', { name: '放弃修改并继续', exact: true }).click() };
}

// 真实无头 Chromium + 契约桩：标注工作台三处前端修复的行为契约
// （释放租约的请求循环、页面内导航的保存守卫、盲审名单读取失败的三态）。
//
// 与 smoke_transfers.mjs 同一套做法：vite dev server（port 0）→ chromium-headless-shell
// → page.route('**/v1/**') 打桩 → 断言 → 退出码。
//
// 桩只实现服务端**契约**（CSRF 校验、包/版本/Blob/标注接口的形状），不照抄前端实现；
// 断言只看外部可观察行为：请求序列、地址栏 hash、window.confirm、DOM 文本。
//
// 运行：cd web && node smoke_annotation_guard.mjs
import { strict as assert } from 'node:assert';
import { chromium } from 'playwright-core';
import { createServer } from 'vite';

// ---- 固定标识（与 smoke_transfers.mjs 同样的 32 位十六进制形状）----
const kProject = '1'.repeat(32);
const kUser = '2'.repeat(32);
const kSource = '3'.repeat(32);
const kQc = '4'.repeat(32);
const kBlobPreviewIndex = 'a'.repeat(32);
const kBlobQcIndex = 'b'.repeat(32);
const kBlobQcReport = 'c'.repeat(32);
const kBlobSampling = 'd'.repeat(32);
// QC 问题条目的可识别文案（"证据"探针）。
const kIssueRule = 'R-TIME-01';
const kIssueReason = '证据可见性探针：动作结束时间与事件边界相差 820ms 超过阈值';
const kQcRuleVersion = 'qc-rules-1.0.0';
const kQcProfileVersion = 'arm-profile-r1';
// 请求总数上界：证明没有自激循环。
const kMaxRequestsPerSection = 60;
const kReleaseWindowMs = 2000;

const strAnnotationHash = (nEpisode) => `#/annotation/${kSource}/1/${nEpisode}`;

// ---- 断言计数与失败现场 ----
let nPass = 0, nFail = 0;
const vFailures = [];
const vErrors = [];             // 页面未捕获异常
const vUnexpected = [];         // 桩没预料到的路由（含"前置接口缺失"）
const vHeaderViolations = [];    // 缺 X-Project-ID / X-User-ID
const vCsrfViolations = [];      // 写请求的 X-CSRF-Token 不是轮换后的新 token
const mapSectionRequests = new Map(); // section tag → 请求记录（失败现场打印用）
let jsCurrent = null;            // 当前场景的调试上下文

function ok(strName) {
  nPass += 1;
  console.log(`ok ${strName}`);
}

async function runCheck(strName, fnRun) {
  try {
    await fnRun();
    ok(strName);
  } catch (err) {
    nFail += 1;
    vFailures.push(strName);
    console.error(`FAIL ${strName}`);
    console.error(`  ${err && err.stack ? String(err.stack).split('\n').slice(0, 16).join('\n  ') : String(err)}`);
    await dumpScene();
  }
}

async function dumpScene() {
  if (jsCurrent === null) return;
  const vReqs = mapSectionRequests.get(jsCurrent.strTag) ?? [];
  console.error(`  --- 观察到的 /v1 请求序列（${jsCurrent.strTag}，共 ${vReqs.length} 条）---`);
  for (const jsReq of vReqs) {
    console.error(
      `  #${String(jsReq.nSeq).padStart(3, '0')} ${jsReq.method.padEnd(6)} ${jsReq.path}` +
      ` → ${jsReq.status ?? '(未响应)'} csrf=${jsReq.csrf ?? '-'}`,
    );
  }
  const vReleases = vReqs.filter((r) => r.method === 'DELETE' && r.path.includes('/claim'));
  console.error(`  --- DELETE …/claim（释放）共 ${vReleases.length} 次 ---`);
  const page = jsCurrent.page;
  if (page !== undefined) {
    try {
      console.error(`  地址栏：${page.url()}`);
      console.error(`  hash：${await page.evaluate(() => window.location.hash)}`);
      console.error(`  页面文本：${(await page.locator('body').innerText()).slice(0, 1200)}`);
    } catch (e) {
      console.error(`  （页面不可读：${String(e)}）`);
    }
  }
}

// Node 侧轮询（不依赖页面 JS）。
async function waitUntil(fnPred, nTimeoutMs, strWhat) {
  const nEnd = Date.now() + nTimeoutMs;
  while (Date.now() < nEnd) {
    if (fnPred()) return;
    await new Promise((fnResolve) => setTimeout(fnResolve, 25));
  }
  throw new Error(`等待超时（${nTimeoutMs}ms）：${strWhat}`);
}

// 任意长度 nWindowMs 滑窗内的最大事件数。
function maxInWindow(vTimes, nWindowMs) {
  let nMax = 0;
  for (let i = 0; i < vTimes.length; i += 1) {
    let nCount = 0;
    for (let j = i; j < vTimes.length; j += 1) {
      if (vTimes[j] - vTimes[i] <= nWindowMs) nCount += 1;
      else break;
    }
    nMax = Math.max(nMax, nCount);
  }
  return nMax;
}

// ---- 契约桩 ----
// 桩状态（每个页面一份）：CSRF 逐次轮换、写请求校验当前 token、按场景切换失败模式。
function newStubState(strTag, jsOpt = {}) {
  return {
    strTag,
    strLatestCsrf: '',
    nCsrfSeq: 0,
    nForcedCsrfFailures: jsOpt.nForcedCsrfFailures ?? 0, // 模拟"服务端已轮换 CSRF"
    bFailDraft: jsOpt.bFailDraft ?? false,               // 草稿保存恒 500
    bConflictDraft: jsOpt.bConflictDraft ?? false,       // 草稿保存恒 409 draft_conflict
    nDraftDelayMs: jsOpt.nDraftDelayMs ?? 0,             // 草稿保存响应延迟（观察顺序）
    bSamplingFail: jsOpt.bSamplingFail ?? false,         // qc/sampling.json 读不到（503）
    nReviewFailures: jsOpt.nReviewFailures ?? 0,         // 审核 POST 前 n 次返回 503（可重试失败）
    vDraftPuts: [],   // {t, csrf, tag}
    vReleases: [],    // {t, csrf, tag}：所有 DELETE …/claim 请求（含被 403 拒绝的）
    vReviews: [],     // {t, key, decision, csrf}：所有 POST …/reviews 请求
    vSessions: [],    // {t, csrf}：GET /v1/auth/session
    vRequests: [],    // 全部 /v1 请求
  };
}

const jsQcVersion = {
  package_id: kQc, version: 1, latest_version: 1, expected_parent_version: 0,
  state: 'PUBLISHED',
  source: { package_id: kSource, version: 1 },
  manifest: {
    metadata: { tags: { converted_by: 'lerobot-event-qc@1.0.0' } },
    entries: [
      { path: 'qc/index.json', role: 'qc_index', blob_id: kBlobQcIndex, size: 64 },
      { path: 'qc/episodes/000000.json', role: 'qc_episode', blob_id: kBlobQcReport, size: 64 },
      // 条目**存在**但读取失败（503）——这必须是"未确定"，不是"非盲审"。
      { path: 'qc/sampling.json', role: 'qc_sampling', blob_id: kBlobSampling, size: 64 },
    ],
  },
};

const jsSourceVersion = {
  package_id: kSource, version: 1, latest_version: 1, expected_parent_version: 0,
  state: 'PUBLISHED',
  manifest: {
    metadata: { tags: {} },
    entries: [{ path: 'raw/data.mcap', role: 'raw', blob_id: kBlobPreviewIndex, size: 8 }],
  },
};

const jsAnnotationStatus = {
  enabled: true,
  package_id: kSource,
  version: 1,
  source_version: 1,
  latest_version: 1,
  can_edit: true,
  // READY 且给出索引 Blob：QcPanel 与时间轴都据此渲染。
  // 不给 preview_package_id/preview_version：本用例不验证媒体流，避免 <video src> 这种
  // 浏览器**无法携带自定义头**的请求混进逐请求头断言（媒体请求不受 ApiClient 控制）。
  preparation: {
    state: 'READY',
    progress: 100,
    preview_package_id: null,
    preview_version: 0,
    index_blob_id: kBlobPreviewIndex,
  },
};

const jsPreviewIndex = {
  schema_version: 1,
  cameras: [],
  episodes: [
    { episode_index: 0, frame_count: 3, duration_us: 3000000,
      frame_timestamps_us: [0, 1000000, 2000000], cameras: {}, camera_durations_us: {} },
    { episode_index: 1, frame_count: 3, duration_us: 3000000,
      frame_timestamps_us: [0, 1000000, 2000000], cameras: {}, camera_durations_us: {} },
  ],
};

const jsQcIndex = {
  schema_version: 1,
  source: { package_id: kSource, version: 1 },
  qc_rule_version: kQcRuleVersion,
  robot_profile_version: kQcProfileVersion,
  episodes: [{ episode_index: 0, decision: 'REVIEW', score: 42,
               annotation_digest: 'e'.repeat(64), priority: 'P1' }],
};

// QC 单 episode 报告：含 1 条**可见**的问题条目（"自动证据"）。
function jsQcReport(nEpisode) {
  return {
    schema_version: 1,
    episode_index: nEpisode,
    annotation_digest: 'e'.repeat(64),
    decision: 'REVIEW',
    priority: 'P1',
    scores: { temporal: 0.42 },
    events: [],
    issues: [{
      rule: kIssueRule, severity: 'high', reason: kIssueReason,
      event_type: 'pick', arm: 'left', s_event: 0.42,
      window_us: [1000000, 2000000], jump_to_us: 1000000,
    }],
  };
}

const jsSamplingOk = {
  schema_version: 1, stage: 's1',
  ratios: { pass: 0.8, reject: 0.2, blind: 0 },
  pools: { pass: 2, reject: 0, review: 0 },
  audited: { pass: 0, reject: 0 },
  errors: { pass: 0, reject: 0 },
  miss_rate_upper_95: null, false_kill_rate_upper_95: null,
  acceptance: { target_upper: 0.1, miss_rate_ok: null, false_kill_rate_ok: null },
  selected: { pass: [], reject: [] },
  blind: [],          // 名单权威且为空 → 非盲审 → 证据可见
  adjust_basis: {}, layers: {}, episodes: [],
};

async function attachStub(page, jsState) {
  const strTag = jsState.strTag;
  const arrRequests = [];
  mapSectionRequests.set(strTag, arrRequests);

  await page.route('**/v1/**', async (route) => {
    const request = route.request();
    const urlRequest = new URL(request.url());
    const strPath = urlRequest.pathname;
    const strMethod = request.method();
    const mapHeaders = request.headers();
    const jsRecord = {
      nSeq: arrRequests.length + 1,
      t: Date.now(),
      method: strMethod,
      path: strPath + (urlRequest.search || ''),
      csrf: mapHeaders['x-csrf-token'] ?? null,
      status: null,
    };
    arrRequests.push(jsRecord);
    jsState.vRequests.push(jsRecord);

    const json = (jsBody, nStatus = 200) => {
      jsRecord.status = nStatus;
      return route.fulfill({ status: nStatus, contentType: 'application/json',
                             body: JSON.stringify(jsBody) });
    };
    const noContent = () => {
      jsRecord.status = 204;
      return route.fulfill({ status: 204, body: '' });
    };
    const missing = (strWhat) => {
      vUnexpected.push(`[${strTag}] ${strMethod} ${strPath}（${strWhat}）`);
      return json({ error: { code: 'unexpected_route', message: strPath } }, 404);
    };
    if (strPath === `/v1/packages/${kSource}/versions/1/annotation/preview`) {
      return json({ ...jsPreviewIndex, package_id: kSource, version: 1, source_version: 1,
        episodes: jsPreviewIndex.episodes.map(({ frame_timestamps_us, ...rest }) => rest) });
    }
    const mPreviewEpisode = /^\/v1\/packages\/[^/]+\/versions\/\d+\/annotation\/episodes\/(\d+)\/preview$/.exec(strPath);
    if (mPreviewEpisode !== null) {
      const nEpisode = Number(mPreviewEpisode[1]);
      return json({ package_id: kSource, version: 1, source_version: 1,
        episode: jsPreviewIndex.episodes.find((jsItem) => jsItem.episode_index === nEpisode) ?? null });
    }
    // 质量能力：本套用例验证旧标注/审核路径，显式返回未启用。
    if (strPath === '/v1/quality/capability') {
      return json({ enabled: false, command_version: 7 });
    }

    // ---- 会话端点：不参与项目/用户头断言，也不会带 X-Project-ID ----
    if (strPath.startsWith('/v1/auth/')) {
      if (strPath === '/v1/auth/session' && strMethod === 'GET') {
        // 每次会话读取都轮换 CSRF：真实服务端在轮换/重新登录后正是这样。
        jsState.nCsrfSeq += 1;
        jsState.strLatestCsrf = `csrf-${jsState.nCsrfSeq}`;
        jsState.vSessions.push({ t: Date.now(), csrf: jsState.strLatestCsrf });
        return json({
          user: { id: kUser, username: 'tester', display_name: '测试员' },
          projects: [{ project_id: kProject, name: '测试项目', can_write: true }],
          current_project_id: kProject,
          csrf_token: jsState.strLatestCsrf,
          expires_at: new Date(Date.now() + 900000).toISOString(),
        });
      }
      if (strPath === '/v1/auth/logout' && strMethod === 'POST') return noContent();
      if (strPath === '/v1/auth/project' && strMethod === 'POST') return json({});
      return missing('未预期的认证端点');
    }

    // ---- 横切断言 1/2：每个业务请求都必须绑定本页项目与登录用户 ----
    if (mapHeaders['x-project-id'] !== kProject || mapHeaders['x-user-id'] !== kUser) {
      vHeaderViolations.push(
        `[${strTag}] ${strMethod} ${strPath} project=${mapHeaders['x-project-id'] ?? '(缺失)'}` +
        ` user=${mapHeaders['x-user-id'] ?? '(缺失)'}`,
      );
    }
    const bMutating = strMethod !== 'GET' && strMethod !== 'HEAD';
    // ---- 横切断言 3：写请求必须带**当前** CSRF（轮换后必须是新 token）----
    if (bMutating && mapHeaders['x-csrf-token'] !== jsState.strLatestCsrf) {
      vCsrfViolations.push(
        `[${strTag}] ${strMethod} ${strPath} token=${mapHeaders['x-csrf-token'] ?? '(缺失)'}` +
        ` 当前=${jsState.strLatestCsrf || '(尚未签发)'}`,
      );
    }
    const bStaleCsrf = bMutating && mapHeaders['x-csrf-token'] !== jsState.strLatestCsrf;
    const rejectStaleCsrf = () =>
      json({ error: { code: 'csrf_failed', message: 'CSRF 已轮换，请刷新会话' } }, 403);

    // ---- 包列表（findQcPackage 用 tags 过滤检索 QC 派生包）----
    // listPackages 摘要必须带 published_at：§8.2 的 QC 发现按发布时间选最新，无效/缺失时间
    // 是发现错误（不是"用旧包"）。契约中列表项本就有该字段（api.md）。
    if (strPath === '/v1/packages' && strMethod === 'GET') {
      const bQcQuery = urlRequest.search.includes('converted_by');
      return json({
        items: bQcQuery
          ? [{ package_id: kQc, version: 1, latest_version: 1, tags: {}, captured_at: null,
               published_at: new Date(Date.now() - 60000).toISOString() }]
          : [{ package_id: kSource, version: 1, latest_version: 1, tags: {}, captured_at: null,
               published_at: new Date(Date.now() - 60000).toISOString() }],
        next_cursor: null,
      });
    }

    // ---- 版本列表 / 版本详情 ----
    if (/^\/v1\/packages\/[^/]+\/versions$/.test(strPath) && strMethod === 'GET') {
      return json({ items: [jsSourceVersion], next_cursor: null, latest_version: 1 });
    }
    const mVersion = /^\/v1\/packages\/([^/]+)\/versions\/(\d+)$/.exec(strPath);
    if (mVersion !== null && strMethod === 'GET') {
      if (mVersion[1] === kQc) return json(jsQcVersion);
      if (mVersion[1] === kSource) return json(jsSourceVersion);
      return missing('未知包版本');
    }

    // ---- 标注能力 / 预览索引 / 只读 episode ----
    const mStatus = /^\/v1\/packages\/([^/]+)\/versions\/(\d+)\/annotation$/.exec(strPath);
    if (mStatus !== null && strMethod === 'GET') return json(jsAnnotationStatus);

    const mEpisodeView = /^\/v1\/packages\/([^/]+)\/versions\/(\d+)\/annotation\/episodes\/(\d+)$/
      .exec(strPath);
    if (mEpisodeView !== null && strMethod === 'GET') {
      const nEpisode = Number(mEpisodeView[3]);
      return json({
        package_id: kSource, version: 1, episode_index: nEpisode, published_version: 0,
        lease: {},
        episode: { instruction: { text: '原始任务指令', lang: 'zh', source: 'dataset' },
                   outcome: null, failures: [], ontology_version: 'v1' },
        events: [],
      });
    }

    // ---- 领取 / 续租 / 释放 / 草稿 ----
    const mClaim = /^\/v1\/packages\/([^/]+)\/annotation\/episodes\/(\d+)\/claim$/.exec(strPath);
    if (mClaim !== null) {
      const nEpisode = Number(mClaim[2]);
      if (strMethod === 'DELETE') {
        // 先记账再校验：被 403 拒绝的释放请求同样是"释放请求次数"（旧实现正是这样循环的）。
        jsState.vReleases.push({ t: Date.now(), csrf: mapHeaders['x-csrf-token'] ?? null,
                                 tag: strTag });
        if (bStaleCsrf) return rejectStaleCsrf();
        return noContent();
      }
      if (strMethod === 'POST') {
        if (bStaleCsrf) return rejectStaleCsrf();
        return json({
          lease_token: `lease-${nEpisode}`,
          expires_at: new Date(Date.now() + 900000).toISOString(),
          draft_revision: 0,
          episode_published_version: 0,
          episode: { instruction: { text: '原始任务指令', lang: 'zh', source: 'dataset' },
                     outcome: null, failures: [], ontology_version: 'v1' },
          draft: [],
        });
      }
    }
    if (/^\/v1\/packages\/[^/]+\/annotation\/episodes\/\d+\/claim\/renew$/.test(strPath) &&
        strMethod === 'POST') {
      if (bStaleCsrf) return rejectStaleCsrf();
      return json({ expires_at: new Date(Date.now() + 900000).toISOString() });
    }
    const mDraft = /^\/v1\/packages\/([^/]+)\/annotation\/episodes\/(\d+)\/draft$/.exec(strPath);
    if (mDraft !== null && strMethod === 'PUT') {
      jsState.vDraftPuts.push({ t: Date.now(), csrf: mapHeaders['x-csrf-token'] ?? null,
                                tag: strTag });
      if (jsState.bFailDraft) {
        return json({ error: { code: 'internal_error', message: '桩：草稿保存失败（500）' } }, 500);
      }
      if (jsState.bConflictDraft) {
        // 服务端原子比较 expected_revision 失败：草稿修订号被别人推进（§4.2）。
        return json({ error: { code: 'draft_conflict',
                               message: '桩：草稿修订号冲突（409 draft_conflict）' } }, 409);
      }
      if (jsState.nForcedCsrfFailures > 0) {
        // 模拟"服务端已轮换 CSRF、本页仍持旧 token"：客户端应刷新会话且不重放原请求。
        jsState.nForcedCsrfFailures -= 1;
        return json({ error: { code: 'csrf_failed', message: '桩：服务端已轮换 CSRF' } }, 403);
      }
      if (bStaleCsrf) return rejectStaleCsrf();
      if (jsState.nDraftDelayMs > 0) {
        await new Promise((fnResolve) => setTimeout(fnResolve, jsState.nDraftDelayMs));
      }
      const jsBody = request.postDataJSON();
      return json({
        draft_revision: (jsBody.expected_revision ?? 0) + 1,
        saved_at: new Date().toISOString(),
      });
    }
    if (/^\/v1\/packages\/[^/]+\/annotation\/episodes\/\d+\/reviews$/.test(strPath)) {
      if (bStaleCsrf) return rejectStaleCsrf();
      if (strMethod === 'GET') {
        return json({ items: [], next_cursor: null });
      }
      const jsBody = request.postDataJSON() ?? {};
      jsState.vReviews.push({ t: Date.now(), key: mapHeaders['idempotency-key'] ?? null,
                              decision: jsBody.decision, csrf: mapHeaders['x-csrf-token'] ?? null,
                              tag: strTag });
      if (jsState.nReviewFailures > 0) {
        // 前 n 次返回 503（可重试失败）：客户端保留同一意图的键，重试时复用。
        jsState.nReviewFailures -= 1;
        return json({ error: { code: 'unavailable', message: '桩：审核服务暂不可用' } }, 503);
      }
      return json({ review_id: 'review-1', review_seq: 1, recorded_at: new Date().toISOString() });
    }

    if (strPath === '/v1/uploads' && strMethod === 'GET') return json({ items: [], next_cursor: null });

    // ---- 标注标签 ----
    if (strPath === '/v1/annotation-labels' && strMethod === 'GET') {
      return json({ revision: 1,
                    labels: [{ label_id: 'L1', name: '抓起', color: '#0069d8', active: true }] });
    }
    if (strPath === '/v1/annotation-labels' && strMethod === 'PUT') {
      if (bStaleCsrf) return rejectStaleCsrf();
      return json({ revision: 2, labels: request.postDataJSON().labels });
    }

    // ---- Blob 读取（预览索引 / QC 索引 / QC 报告 / 抽样报表）----
    const mBlob = /^\/v1\/blobs\/([^/]+)$/.exec(strPath);
    if (mBlob !== null && strMethod === 'GET') {
      const strBlob = mBlob[1];
      if (strBlob === kBlobPreviewIndex) return json(jsPreviewIndex);
      if (strBlob === kBlobQcIndex) return json(jsQcIndex);
      if (strBlob === kBlobQcReport) return json(jsQcReport(0));
      if (strBlob === kBlobSampling) {
        if (jsState.bSamplingFail) {
          return json({ error: { code: 'unavailable', message: '桩：采样报表暂不可读' } }, 503);
        }
        return json(jsSamplingOk);
      }
      return missing('未知 Blob');
    }

    return missing('桩未覆盖的 /v1 路由');
  });
  return jsState;
}

// ---- 页面工具 ----
async function openPage(browser, nPort, strTag, jsOpt) {
  const page = await browser.newPage();
  const jsState = await attachStub(page, newStubState(strTag, jsOpt));
  const vDialogs = [];
  page.on('dialog', (dialog) => { vDialogs.push(dialog); });
  page.on('pageerror', (errPage) => vErrors.push(`[${strTag}] ${String(errPage)}`));
  await page.context().addCookies([{ name: 'sp_web_session', value: 'browser-session',
    url: `http://127.0.0.1:${nPort}`, httpOnly: true, sameSite: 'Strict' }]);
  return { page, jsState, vDialogs };
}

async function gotoWorkbench(page, nPort, nEpisode = 0) {
  await page.goto(`http://127.0.0.1:${nPort}/${strAnnotationHash(nEpisode)}`);
  // 能力 READY 才渲染工作台主体；自动领取可能已经完成，也可能仍在等手动点击。
  await page.waitForFunction(() => !!document.querySelector('[role="listbox"]') ||
    [...document.querySelectorAll('button')].some((el) => (el.textContent || '').trim() === '领取编辑权'),
    null, { timeout: 20000 });
}

async function claim(page) {
  const locClaim = page.getByRole('button', { name: '领取编辑权' });
  if (await locClaim.isVisible().catch(() => false)) {
    await locClaim.click({ timeout: 5000 }).catch(() => {});
  }
  await page.getByRole('button', { name: '提交质检' }).waitFor({ timeout: 15000 });
}

// 用界面把 episode 记录改脏：结果与失败原因区块的 outcome 下拉。
async function openResultForm(page) {
  // 结果表单默认折叠（右栏首屏让给逐事件操作）：直接置 open，避免受点击时序影响。
  await page.locator('details.wb-precheck').evaluate((el) => { el.open = true; });
}

async function setOutcomeDirty(page, strValue = 'success') {
  await openResultForm(page);
  await page.locator('.wb-result select').first().selectOption(strValue);
}

async function readHash(page) {
  return await page.evaluate(() => window.location.hash);
}

// ---- 场景 ----
const server = await createServer({ server: { host: '127.0.0.1', port: 0 }, logLevel: 'error' });
await server.listen();
const nPort = server.httpServer.address().port;
let browser;
try {
  browser = await chromium.launch({ channel: 'chromium-headless-shell', args: ['--no-sandbox'] });

  // ============ 释放租约不得形成请求循环 ============
  await runCheck(
    'CSRF 轮换后不产生释放请求循环（2s 窗口内 DELETE …/claim ≤ 1，总请求数有界）',
    async () => {
      const jsCtx = await openPage(browser, nPort, 'p13', { nForcedCsrfFailures: 1 });
      jsCurrent = { strTag: 'p13', page: jsCtx.page };
      const { page, jsState } = jsCtx;
      await gotoWorkbench(page, nPort, 0);
      await claim(page);
      const nSessionsAtClaim = jsState.vSessions.length;

      // 第 1 次编辑：草稿保存被桩判为 403 csrf_failed（模拟服务端已轮换 CSRF）。
      await setOutcomeDirty(page);
      await page.locator('.chip.save-failed').waitFor({ timeout: 15000 });
      assert.equal(jsState.vDraftPuts.length, 1, '第一次草稿保存应已发出');
      // onCsrfFailed → refreshSession → 重新 GET /v1/auth/session 并拿到新 csrf_token。
      await waitUntil(() => jsState.vSessions.length > nSessionsAtClaim, 8000,
                      'CSRF 轮换后的会话刷新');
      const nRotateT = Date.now();
      assert.notEqual(jsState.vSessions[jsState.vSessions.length - 1].csrf, 'csrf-1',
                      '会话刷新必须给出新的 csrf_token');

      // 第 2 次编辑：800ms 防抖后用**新** token 保存成功。
      await openResultForm(page);
      await page.locator('.wb-result input').fill('把红色杯子放到盒子里。');
      await page.locator('.chip.save-saved').waitFor({ timeout: 15000 });
      await waitUntil(() => jsState.vDraftPuts.length >= 2, 5000, '轮换后的重试保存');

      const jsLast = jsState.vDraftPuts[jsState.vDraftPuts.length - 1];
      assert.equal(jsLast.csrf, jsState.strLatestCsrf,
                   `轮换后的草稿保存必须带新 CSRF（实际 ${jsLast.csrf}）`);

      // 释放计数：整体与轮换后 2s 窗口。
      const vReleaseTimes = jsState.vReleases.map((js) => js.t);
      const nInWindow = vReleaseTimes.filter(
        (t) => t >= nRotateT && t <= nRotateT + kReleaseWindowMs).length;
      const nSliding = maxInWindow(vReleaseTimes, kReleaseWindowMs);
      console.log(`   释放请求：累计 ${vReleaseTimes.length} 次；轮换后 ${kReleaseWindowMs}ms 窗口 ${nInWindow} 次；` +
                  `任意 ${kReleaseWindowMs}ms 滑窗最大 ${nSliding} 次；` +
                  `/v1 请求总数 ${jsState.vRequests.length}；会话刷新 ${jsState.vSessions.length} 次`);
      assert.ok(nInWindow <= 1,
                `轮换后 ${kReleaseWindowMs}ms 内释放请求应 ≤1，实际 ${nInWindow} 次（请求循环）`);
      assert.ok(nSliding <= 1,
                `任意 ${kReleaseWindowMs}ms 滑窗内释放请求应 ≤1，实际最大 ${nSliding} 次（请求循环）`);
      assert.ok(jsState.vRequests.length < kMaxRequestsPerSection,
                `/v1 请求总数应 < ${kMaxRequestsPerSection}，实际 ${jsState.vRequests.length}`);

      // 释放只应发生在编辑会话真正结束：离开页面时恰好一次，且带当前 CSRF。
      await page.getByRole('button', { name: /返回标注列表/ }).click();
      await waitUntil(() => jsState.vReleases.length >= 1, 8000, '离开页面时的一次释放');
      assert.equal(jsState.vReleases.length, 1,
                   `离开工作台应恰好释放一次，实际 ${jsState.vReleases.length} 次`);
      assert.equal(jsState.vReleases[0].csrf, jsState.strLatestCsrf,
                   '释放请求必须带当前 CSRF');
      await page.close();
    },
  );

  // ============ 场景 A：保存成功 → 先保存再导航，不弹确认 ============
  await runCheck(
    '保存成功时先发 PUT …/draft 再改地址，且不调用 window.confirm',
    async () => {
      const jsCtx = await openPage(browser, nPort, 'p14a', { nDraftDelayMs: 700 });
      jsCurrent = { strTag: 'p14a', page: jsCtx.page };
      const { page, jsState, vDialogs } = jsCtx;
      await gotoWorkbench(page, nPort, 0);
      await claim(page);
      await setOutcomeDirty(page);

      // 返回按钮：守卫必须先 flush（保存）才允许改地址。桩把草稿保存拖慢 700ms，
      // 让"保存请求已在途、地址**还没**变"这个中间态可观察。
      const pPut = page.waitForRequest(
        (request) => request.method() === 'PUT' && request.url().includes('/draft'),
        { timeout: 10000 });
      await page.getByRole('button', { name: /返回标注列表/ }).click();
      await pPut;
      // waitForRequest 由 request 事件触发，可能早于路由处理器执行：以桩侧记录为准等待，
      // 否则这条断言会间歇性失败（竞态，不是源码行为）。
      await waitUntil(() => jsState.vDraftPuts.length >= 1, 5000, '返回触发的草稿保存请求');
      assert.ok(jsState.vDraftPuts.length >= 1, '返回前必须先发出草稿保存请求');
      const strHashDuringSave = await readHash(page);
      assert.equal(strHashDuringSave, strAnnotationHash(0),
                   `草稿保存完成前不得改变路由，实际停在 ${strHashDuringSave}`);

      await page.waitForFunction((strWant) => window.location.hash === strWant,
                                `#/annotation`, { timeout: 10000 });
      assert.equal(vDialogs.length, 0,
                   `保存成功时不得调用 window.confirm，实际 ${vDialogs.length} 次`);
      await page.locator('.workbench').waitFor({ state: 'detached', timeout: 10000 });
      console.log(`   草稿保存 ${jsState.vDraftPuts.length} 次，confirm 0 次，hash ${await readHash(page)}`);
      await page.close();
    },
  );

  // ============ 场景 B：保存失败 → 必须先确认，取消则留在原地 ============
  await runCheck(
    '保存失败时弹确认且消息非空；未决期间 hash 不变；取消留在工作台；确认后才导航',
    async () => {
      const jsCtx = await openPage(browser, nPort, 'p14b', { bFailDraft: true });
      jsCurrent = { strTag: 'p14b', page: jsCtx.page };
      const { page, jsState, vDialogs } = jsCtx;
      await gotoWorkbench(page, nPort, 0);
      await claim(page);
      await setOutcomeDirty(page);

      // 第一次返回：让 dialog 保持未决（不 accept/dismiss），检查地址栏。
      const pDialog1 = waitInlineConfirmation(page);
      const pClick1 = page.getByRole('button', { name: /返回标注列表/ }).click().catch(() => undefined);
      const jsDialog1 = await pDialog1;
      const strMessage1 = jsDialog1.message();
      assert.ok(strMessage1.length > 0, '丢弃草稿的确认消息不得为空');
      // 内联确认未决时路由保持原地，页面仍响应。
      assert.ok(page.url().endsWith(strAnnotationHash(0)),
                `确认未决时不得改变路由，实际地址 ${page.url()}`);

      // 取消：留在工作台并给出提示。
      await jsDialog1.dismiss();
      await pClick1;
      await page.getByText(/已取消离开/).waitFor({ timeout: 8000 });
      assert.ok(await page.locator('.workbench').isVisible(), '取消后应仍在标注工作台');
      assert.equal(await readHash(page), strAnnotationHash(0),
                   '取消后 hash 必须仍是标注工作台');

      // 第二次返回：确认丢弃 → 导航完成。
      const pDialog2 = waitInlineConfirmation(page);
      const pClick2 = page.getByRole('button', { name: /返回标注列表/ }).click().catch(() => undefined);
      const jsDialog2 = await pDialog2;
      assert.ok(jsDialog2.message().length > 0, '第二次确认消息不得为空');
      await jsDialog2.accept();
      await pClick2;
      await page.waitForFunction((strWant) => window.location.hash === strWant,
                                `#/annotation`, { timeout: 10000 });
      assert.equal(vDialogs.length, 0, `保存失败时每次返回都应确认一次，实际 ${vDialogs.length} 次`);
      assert.ok(jsState.vDraftPuts.length >= 1, '返回前应先尝试保存草稿（PUT …/draft）');
      console.log(`   草稿保存尝试 ${jsState.vDraftPuts.length} 次，confirm ${vDialogs.length} 次，` +
                  `最终 hash ${await readHash(page)}`);
      await page.close();
    },
  );

  // ============ 场景 B2：草稿冲突（409 draft_conflict）→ 必须先确认且失败态可见 ============
  await runCheck(
    '草稿冲突（409 draft_conflict）时弹确认且失败态可见；取消留在工作台；确认后才导航',
    async () => {
      const jsCtx = await openPage(browser, nPort, 'p14b2', { bConflictDraft: true });
      jsCurrent = { strTag: 'p14b2', page: jsCtx.page };
      const { page, jsState, vDialogs } = jsCtx;
      await gotoWorkbench(page, nPort, 0);
      await claim(page);
      await setOutcomeDirty(page);

      // 第一次返回：草稿 PUT 被桩判 draft_conflict → flush 抛错 → 必须弹确认（保持未决）。
      const pDialog1 = waitInlineConfirmation(page);
      const pClick1 = page.getByRole('button', { name: /返回标注列表/ }).click().catch(() => undefined);
      const jsDialog1 = await pDialog1;
      const strMessage1 = jsDialog1.message();
      assert.ok(strMessage1.length > 0, '冲突丢弃草稿的确认消息不得为空');
      // 内联确认未决时路由保持原地，页面仍响应。
      assert.ok(page.url().endsWith(strAnnotationHash(0)),
                `确认未决时不得改变路由，实际地址 ${page.url()}`);

      // 取消：留在工作台，且冲突失败态必须可见（不能静默丢弃未保存内容）。
      await jsDialog1.dismiss();
      await pClick1;
      await page.getByText(/已取消离开/).waitFor({ timeout: 8000 });
      await page.getByText(/草稿修订号冲突/).waitFor({ timeout: 8000 });
      assert.ok(await page.locator('.workbench').isVisible(), '取消后应仍在标注工作台');
      assert.equal(await readHash(page), strAnnotationHash(0),
                   '取消后 hash 必须仍是标注工作台');

      // 第二次返回：确认丢弃 → 导航完成（失败态仍未确认，仍须再确认一次）。
      const pDialog2 = waitInlineConfirmation(page);
      const pClick2 = page.getByRole('button', { name: /返回标注列表/ }).click().catch(() => undefined);
      const jsDialog2 = await pDialog2;
      assert.ok(jsDialog2.message().length > 0, '第二次确认消息不得为空');
      await jsDialog2.accept();
      await pClick2;
      await page.waitForFunction((strWant) => window.location.hash === strWant,
                                `#/annotation`, { timeout: 10000 });
      assert.equal(vDialogs.length, 0, `草稿冲突时每次返回都应确认一次，实际 ${vDialogs.length} 次`);
      assert.ok(jsState.vDraftPuts.length >= 1, '返回前应先尝试保存草稿（PUT …/draft）');
      console.log(`   草稿冲突 PUT 尝试 ${jsState.vDraftPuts.length} 次，confirm ${vDialogs.length} 次，` +
                  `最终 hash ${await readHash(page)}`);
      await page.close();
    },
  );

  // ============ 场景 C：切换 episode 同样被守卫 ============
  await runCheck(
    '切换 episode 下拉时先发 PUT …/draft 再改 hash，且不调用 window.confirm',
    async () => {
      const jsCtx = await openPage(browser, nPort, 'p14c', { nDraftDelayMs: 700 });
      jsCurrent = { strTag: 'p14c', page: jsCtx.page };
      const { page, jsState, vDialogs } = jsCtx;
      await gotoWorkbench(page, nPort, 0);
      // <option> 在 select 内不参与可见性判定，按 attached 等待。
      await page.locator('.wb-actions select option[value="1"]').waitFor({ state: 'attached',
                                                                     timeout: 15000 });
      await claim(page);
      await setOutcomeDirty(page);

      const pPut = page.waitForRequest(
        (request) => request.method() === 'PUT' && request.url().includes('/draft'),
        { timeout: 10000 });
      await page.locator('.wb-actions select').selectOption('1');
      await pPut;
      // 同上：以桩侧记录为准（waitForRequest 可能早于路由处理器）。
      await waitUntil(() => jsState.vDraftPuts.length >= 1, 5000, '切换 episode 触发的草稿保存');
      assert.ok(jsState.vDraftPuts.length >= 1, '切换 episode 前必须先发出草稿保存请求');
      const strHashDuringSave = await readHash(page);
      assert.equal(strHashDuringSave, strAnnotationHash(0),
                   `草稿保存完成前不得换 episode，实际 ${strHashDuringSave}`);
      assert.equal(vDialogs.length, 0, '保存成功时切换 episode 不得弹确认');

      await page.waitForFunction((strWant) => window.location.hash === strWant,
                                strAnnotationHash(1), { timeout: 10000 });
      await page.waitForFunction(() => !!document.querySelector('[role="listbox"]') ||
        [...document.querySelectorAll('button')].some((el) => (el.textContent || '').trim() === '领取编辑权'),
        null, { timeout: 15000 });
      console.log(`   草稿保存 ${jsState.vDraftPuts.length} 次，confirm 0 次，hash ${await readHash(page)}`);
      await page.close();
    },
  );

  // ============ 只读标注读取失败：明确报错，不伪装成"没有标注" ============
  await runCheck(
    '只读已发布标注读取失败时显示错误，恢复后重载可见事件',
    async () => {
      const jsCtx = await openPage(browser, nPort, 'p26read');
      jsCurrent = { strTag: 'p26read', page: jsCtx.page };
      const { page } = jsCtx;
      let bFail = true;
      await page.route('**/v1/packages/**/annotation', (route) => route.fulfill({
        status: 200, contentType: 'application/json', body: JSON.stringify({
          ...jsAnnotationStatus, can_edit: false }) }));
      await page.route(/\/annotation\/episodes\/\d+$/, (route) => {
        if (bFail) {
          return route.fulfill({ status: 503, contentType: 'application/json', body: JSON.stringify({
            error: { code: 'blob_unavailable', message: 'published annotation blob unavailable' } }) });
        }
        return route.fulfill({ status: 200, contentType: 'application/json', body: JSON.stringify({
          package_id: kSource, version: 1, episode_index: 0, published_version: 1,
          lease: {}, episode: null,
          events: [{ event_id: 'e1', kind: 'interval', label_id: 'L1',
                     start_us: 0, end_us: 1000000 }] }) });
      });
      await page.goto(`http://127.0.0.1:${nPort}/${strAnnotationHash(0)}`);
      await page.getByText(/读取已发布标注失败/).waitFor({ timeout: 20000 });
      assert.equal(await page.locator('[role="listbox"] [role="option"]').count(), 0,
        '读取失败时不得渲染"没有标注"的空事件列表结论');
      bFail = false;
      await page.reload();
      await page.locator('[role="listbox"] [role="option"]').first().waitFor({ timeout: 20000 });
      assert.equal(await page.locator('[role="listbox"] [role="option"]').count(), 1,
        '恢复后应显示已发布事件');
      await page.close();
    },
  );

  // ============ hash 导航事务一致性（含真实 Back/Forward） ============
  await runCheck(
    '连续导航（packages→transfers）地址/DOM/已接受地址一致；Back/Forward 同样过守卫',
    async () => {
      const jsCtx = await openPage(browser, nPort, 'p25');
      jsCurrent = { strTag: 'p25', page: jsCtx.page };
      const { page, jsState } = jsCtx;
      // 从数据包列表出发（无守卫页面），依次请求 transfers、packages。
      await page.goto(`http://127.0.0.1:${nPort}/#/packages`);
      await page.waitForFunction(() => window.location.hash === '#/packages', null,
                                 { timeout: 10000 });
      const nReqBefore = jsState.vRequests.length;

      // 依次点击侧栏（或直接改 hash 走外部事件）→ 每次都过导航事务。
      await page.evaluate(() => { window.location.hash = '#/transfers'; });
      await page.waitForFunction(() => window.location.hash === '#/transfers', null,
                                 { timeout: 10000 });
      await page.evaluate(() => { window.location.hash = '#/packages'; });
      await page.waitForFunction(() => window.location.hash === '#/packages', null,
                                 { timeout: 10000 });

      // 真实 Back/Forward：地址栏与 DOM 必须一致，且不得出现未覆盖的 /v1 路由。
      await page.goBack();
      await page.waitForFunction(() => window.location.hash === '#/transfers', null,
                                 { timeout: 10000 });
      await page.goForward();
      await page.waitForFunction(() => window.location.hash === '#/packages', null,
                                 { timeout: 10000 });
      const strHash = await page.evaluate(() => window.location.hash);
      assert.equal(strHash, '#/packages', `Back/Forward 后地址应为 #/packages，实际 ${strHash}`);
      // 选包列表页可见（DOM 与地址一致）。
      await page.locator('.page-packages, .package-list, main').first().waitFor({ timeout: 8000 });
      assert.ok(jsState.vRequests.length >= nReqBefore, '导航过程应产生请求但不崩');
      console.log(`   连续导航与 Back/Forward 通过，最终 hash ${strHash}`);
      await page.close();
    },
  );

  // ============ 审核决策幂等键 ============
  await runCheck(
    '§4.3.2 审核幂等键：固定前缀随机键、长度 ≤128、不含业务字段；可重试失败复用同一键，成功/换 reason 换新键',
    async () => {
      const jsCtx = await openPage(browser, nPort, 'p432', { nReviewFailures: 1 });
      jsCurrent = { strTag: 'p432', page: jsCtx.page };
      const { page, jsState } = jsCtx;
      await gotoWorkbench(page, nPort, 0);
      await claim(page);

      // 第一次 ACCEPT：桩返回 503（可重试失败）→ 面板提示失败，但键已记录。
      await page.getByRole('button', { name: '接受（Accept）' }).click();
      await waitUntil(() => jsState.vReviews.length >= 1, 8000, '首次审核请求');
      const jsFirst = jsState.vReviews[0];
      assert.ok(jsFirst.key !== null && jsFirst.key.length > 0, '审核请求必须带 Idempotency-Key');
      assert.ok(jsFirst.key.startsWith('web-annot-review-'), `键带固定前缀（实际 ${jsFirst.key}）`);
      assert.ok(jsFirst.key.length <= 128, `键长度 ≤128（实际 ${jsFirst.key.length}）`);
      assert.ok(/^[\x20-\x7e]+$/.test(jsFirst.key), '键仅可打印 ASCII');
      // 不含业务字段：包 ID / 决策 / QC 摘要都不得进入键（旧默认键把这些都拼进去）。
      assert.ok(!jsFirst.key.includes('ACCEPT') && !jsFirst.key.includes(kSource) &&
                !jsFirst.key.includes('e'.repeat(64)),
                `键不得拼接决策/包 ID/摘要等业务字段（实际 ${jsFirst.key}）`);

      // 重试同一意图（再次点 ACCEPT，输入未变）：必须复用同一键（服务端才会返回原结果）。
      await page.getByRole('button', { name: '接受（Accept）' }).click();
      await waitUntil(() => jsState.vReviews.length >= 2, 8000, '重试审核请求');
      const jsRetry = jsState.vReviews[1];
      assert.equal(jsRetry.key, jsFirst.key,
                   `同一意图的可重试失败重试必须复用同一键（首次 ${jsFirst.key}，重试 ${jsRetry.key}）`);
      // 成功确认（这次桩返回 200）。
      await page.getByText(/已记录：接受/).waitFor({ timeout: 8000 });

      // 成功后再点同一决策 → 新的审核意图，必须换新键（旧实现会被判回放而被吞）。
      await page.getByRole('button', { name: '接受（Accept）' }).click();
      await waitUntil(() => jsState.vReviews.length >= 3, 8000, '成功后的第二次审核请求');
      const jsNext = jsState.vReviews[2];
      assert.notEqual(jsNext.key, jsFirst.key,
                      '成功后再做同决策属新意图，必须用新键（不得被判为回放）');
      // 换 reason 也是新意图，换新键。
      await page.locator('.qc-decide input').fill('换一个原因');
      await page.getByRole('button', { name: '接受（Accept）' }).click();
      await waitUntil(() => jsState.vReviews.length >= 4, 8000, '换 reason 的审核请求');
      const jsChanged = jsState.vReviews[3];
      assert.notEqual(jsChanged.key, jsNext.key, '输入变化（reason）必须换新键');
      console.log(`   审核键：首次 ${jsFirst.key}（len=${jsFirst.key.length}）；重试复用=${jsRetry.key === jsFirst.key}；` +
                  `新意图换键=${jsNext.key !== jsFirst.key}；换 reason 换键=${jsChanged.key !== jsNext.key}`);
      await page.close();
    },
  );

  // ============ 减弱动态下表格行可见 ============
  await runCheck(
    '§4.3.1 模拟 prefers-reduced-motion 后，数据包列表表格行仍可见（opacity=1）',
    async () => {
      const jsCtx = await openPage(browser, nPort, 'p431');
      jsCurrent = { strTag: 'p431', page: jsCtx.page };
      const { page } = jsCtx;
      // 先以减弱动态打开包列表（桩对 /v1/packages 返回 1 行）。
      await page.emulateMedia({ reducedMotion: 'reduce' });
      await page.goto(`http://127.0.0.1:${nPort}/#/packages`);
      await page.waitForFunction(() => window.location.hash === '#/packages', null,
                                 { timeout: 10000 });
      const locRow = page.locator('table.list tbody tr').first();
      await locRow.waitFor({ state: 'attached', timeout: 10000 });
      // 关键：行的计算 opacity 必须为 1（旧实现停在 0 → 行永久不可见、列表空白）。
      await page.waitForFunction(() => {
        const elRow = document.querySelector('table.list tbody tr');
        return elRow !== null && Number(getComputedStyle(elRow).opacity) > 0.99;
      }, null, { timeout: 5000 });
      const fOpacity = await locRow.evaluate((elRow) => Number(getComputedStyle(elRow).opacity));
      assert.ok(fOpacity > 0.99, `减弱动态下表格行 opacity 应为 1，实际 ${fOpacity}`);
      // 行确实可读（含包 ID 文本）。
      assert.ok((await locRow.innerText()).includes(kSource),
                '减弱动态下表格行应渲染出数据包内容');
      console.log(`   减弱动态下表格行 opacity=${fOpacity}，内容可见`);
      await page.close();
    },
  );

  // ============ 横切断言 ============
  await runCheck(
    '横切：每个 /v1 业务请求都带 x-project-id/x-user-id，写请求带当前 x-csrf-token',
    () => {
      assert.deepEqual(vHeaderViolations, [],
                       `存在未绑定项目/用户头的请求：\n  ${vHeaderViolations.join('\n  ')}`);
      assert.deepEqual(vCsrfViolations, [],
                       `存在未使用当前 CSRF 的写请求（含轮换后的旧 token）：\n  ${vCsrfViolations.join('\n  ')}`);
      assert.deepEqual(vUnexpected, [],
                       `出现桩未覆盖的 /v1 路由（前置接口缺失或多余请求）：\n  ${vUnexpected.join('\n  ')}`);
      assert.deepEqual(vErrors, [],
                       `页面存在未捕获异常：\n  ${vErrors.join('\n  ')}`);
    },
  );
} finally {
  await browser?.close();
  await server.close();
  console.log(`PASS ${nPass} / FAIL ${nFail}`);
  if (nFail > 0) {
    for (const strName of vFailures) console.error(`  - FAIL ${strName}`);
  }
  process.exitCode = nFail > 0 ? 1 : 0;
}
