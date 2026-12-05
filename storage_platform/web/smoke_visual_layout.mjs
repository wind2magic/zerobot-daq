// 视觉/布局基线回归（390 / 720 / 1024 / 1440）：真实 Vite + Chromium + HTTP 契约桩。
//
// 对包列表、数据包详情（含标注入口）、标注入口、审核台四条页面，在四档宽度下：
//   1. 记录关键元素的 getBoundingClientRect 到 JSON 基线（默认容差 1px）；
//   2. 检查元素不重叠、不溢出视口、表格列集正确、操作列可见；
//   3. 截图保存到系统临时目录（不提交任何二进制）。
//
// 基线文件：web/test_fixtures/layout_baseline.json（脚本所在目录下的相对路径）
//   node smoke_visual_layout.mjs --update   生成/更新基线
//   node smoke_visual_layout.mjs            与基线比较（缺基线时 exit 2）
// 选项：--scenario=<id>、--width=<390|720|1024|1440>、--json=<path>、--verbose
//
// 基线里是像素坐标，天然与字体渲染绑定：换机器/换字体族或有意调整布局后，用 --update 重录，
// 并在评审里说明差异来源。退出码：0 通过、1 基线漂移或布局检查失败、2 缺基线/环境不可用。

import { existsSync, mkdirSync, mkdtempSync, readFileSync, writeFileSync } from 'node:fs';
import { tmpdir } from 'node:os';
import { dirname, join, resolve } from 'node:path';
import { fileURLToPath } from 'node:url';
import { chromium } from 'playwright-core';
import { createServer } from 'vite';
import { mergeLayoutBaselineStates } from './visual_baseline.mjs';

const kWebRoot = fileURLToPath(new URL('.', import.meta.url));
const kBaselinePath = fileURLToPath(new URL('./test_fixtures/layout_baseline.json', import.meta.url));
const kTolerance = 1;

const kArgUpdate = process.argv.includes('--update');
const kArgScenario = process.argv.find((s) => s.startsWith('--scenario='))?.slice('--scenario='.length);
const kArgWidth = Number(process.argv.find((s) => s.startsWith('--width='))?.slice('--width='.length));
const kArgJson = process.argv.find((s) => s.startsWith('--json='))?.slice('--json='.length);
const kVerbose = process.argv.includes('--verbose');

const kProject = '1'.repeat(32);
const kUser = '2'.repeat(32);
const kPkgRaw = '3'.repeat(32);
const kPkgDerived = '4'.repeat(32);
const kQcPkg = '6'.repeat(32);
const kBlob = 'a'.repeat(32);
const kDigest = 'b'.repeat(64);

const vErrors = [];
const vUnexpected = [];
const vDiffs = [];      // 基线差异
const vChecks = [];     // 结构性检查失败

// 四档宽度：390 为触屏手机（coarse pointer），其余为桌面。高度取常见设备比例。
const kViewports = [
  { key: '390x844', width: 390, height: 844, mobile: true },
  { key: '720x900', width: 720, height: 900, mobile: false },
  { key: '1024x800', width: 1024, height: 800, mobile: false },
  { key: '1440x900', width: 1440, height: 900, mobile: false },
];

const vPackages = [
  { package_id: kPkgRaw, name: '仓库采集 0921', kind: 'raw', version: 3, latest_version: 3,
    entry_count: 128, device: 'ur5e-01', task: 'pick-and-place',
    captured_at: '2026-09-21T08:15:00Z', published_at: '2026-09-21T09:00:00Z',
    state: 'PUBLISHED', tags: { scene: 'warehouse', operator: 'li' } },
  { package_id: kPkgDerived, name: 'LeRobot v3 转换集', kind: 'derived', version: 2, latest_version: 2,
    entry_count: 64, device: 'ur5e-02', task: 'fold',
    captured_at: '2026-09-22T10:05:00Z', published_at: '2026-09-22T11:30:00Z',
    state: 'PUBLISHED', tags: { converted_by: 'hdf5-to-lerobot-v3' } },
  // 质检派生包：抽样入口的唯一数据源（kind=derived + converted_by 以 lerobot-event-qc 开头）。
  { package_id: kQcPkg, name: '质检包 QC 0921', kind: 'derived', version: 1, latest_version: 1,
    entry_count: 120, device: 'ur5e-01', task: 'pick-and-place',
    captured_at: '2026-09-21T08:15:00Z', published_at: '2026-09-21T12:00:00Z',
    state: 'PUBLISHED', tags: { converted_by: 'lerobot-event-qc-v1' } },
];

async function attachStub(page, jsScenario = {}) {
  // 健康探针不在 /v1 下（系统状态页直接请求 /health/*）；不桩会让页面卡在"探测中"。
  await page.route('**/health/**', (route) => route.fulfill({
    status: 200, contentType: 'application/json',
    body: JSON.stringify({ status: 'ok', database: true, storage: true }),
  }));
  await page.route('**/v1/**', async (route) => {
    const request = route.request();
    const url = new URL(request.url());
    const strPath = url.pathname;
    const strMethod = request.method();
    const json = (jsBody, nStatus = 200) => route.fulfill({
      status: nStatus, contentType: 'application/json', body: JSON.stringify(jsBody),
    });
    if (jsScenario.login === true && strPath.startsWith('/v1/auth/')) {
      return json({ error: { code: 'unauthenticated', message: 'login 场景：未登录' } }, 401);
    }
    if (strPath.startsWith('/v1/auth/')) {
      return json({
        user: { id: kUser, username: 'tester', display_name: '测试员', admin: false },
        projects: [{
          project_id: kProject, name: '测试项目', can_write: true,
          permissions: ['data.read', 'data.manage', 'data.convert', 'annotation.edit',
            'quality.review'],
        }],
        current_project_id: kProject, csrf_token: 'csrf-visual',
        expires_at: new Date(Date.now() + 900_000).toISOString(),
      });
    }
    if (strPath === '/v1/quality/capability') return json({ enabled: false, command_version: 7 });
    // 侧栏/顶栏挂载时会探测采集任务能力；本冒烟不测该功能，回 enabled:false 即可。
    if (strPath === '/v1/collection-tasks/capability' && strMethod === 'GET') {
      return json({ enabled: false });
    }
    // AI 设置页挂载时探测能力；本冒烟不测该功能，回 enabled:false 即可。
    if (strPath === '/v1/ai/capability' && strMethod === 'GET') {
      return json({ enabled: false });
    }
    if (strPath === '/v1/packages' && strMethod === 'GET') {
      return json({ items: vPackages, next_cursor: null });
    }
    let m = /^\/v1\/packages\/([^/]+)\/versions\/(\d+)$/.exec(strPath);
    if (m !== null && strMethod === 'GET' && m[1] === kQcPkg) {
      return json({
        package_id: m[1], version: Number(m[2]), latest_version: Number(m[2]), state: 'PUBLISHED',
        published_at: '2026-09-21T12:00:00Z',
        manifest: {
          metadata: { device: 'ur5e-01', task: 'pick-and-place',
            captured_at: '2026-09-21T08:15:00Z', tags: { converted_by: 'lerobot-event-qc-v1' } },
          entries: [
            { path: 'qc/index.json', role: 'qc', size: 4096, blob_id: kBlob, sha256: kDigest },
            { path: 'qc/sampling.json', role: 'auxiliary', size: 2048, blob_id: kBlob,
              sha256: 'c'.repeat(64) },
          ],
        },
      });
    }
    if (m !== null && strMethod === 'GET') {
      return json({
        package_id: m[1], version: Number(m[2]), latest_version: Number(m[2]), state: 'PUBLISHED',
        published_at: '2026-09-22T11:30:00Z',
        manifest: {
          metadata: { device: 'ur5e-01', task: 'pick-and-place',
            captured_at: '2026-09-21T08:15:00Z', tags: { scene: 'warehouse' } },
          entries: [
            { path: 'data/chunk-000/file-000.mcap', role: 'raw', size: 1_048_576,
              blob_id: kBlob, sha256: kDigest },
            { path: 'meta/annotations.jsonl', role: 'annotation', size: 2048,
              blob_id: kBlob, sha256: 'c'.repeat(64) },
          ],
        },
      });
    }
    m = /^\/v1\/packages\/([^/]+)\/versions$/.exec(strPath);
    if (m !== null && strMethod === 'GET') {
      return json({ items: [
        { package_id: m[1], version: 3, latest_version: 3, state: 'PUBLISHED',
          published_at: '2026-09-21T09:00:00Z', entry_count: 2 },
        { package_id: m[1], version: 2, latest_version: 3, state: 'PUBLISHED',
          published_at: '2026-09-20T09:00:00Z', entry_count: 2 },
      ], next_cursor: null });
    }
    m = /^\/v1\/packages\/([^/]+)\/versions\/(\d+)\/annotation$/.exec(strPath);
    if (m !== null && strMethod === 'GET') {
      return json({ enabled: true, package_id: m[1], version: Number(m[2]),
        source_version: Number(m[2]), latest_version: Number(m[2]), can_edit: true,
        preparation: { state: 'READY', progress: 100, index_blob_id: kBlob } });
    }
    m = /^\/v1\/packages\/([^/]+)\/annotation\/episodes$/.exec(strPath);
    if (m !== null && strMethod === 'GET') {
      return json({ items: [
        { episode_index: 0, episode_published_version: 2, review_seq: 3, has_draft: false,
          lease: {}, s_event: '{"decision":"REVIEW","score":0.82}', priority: 'P1',
          decision: 'REVIEW', lease_holder: 'li', sampled: false },
        { episode_index: 1, episode_published_version: 2, review_seq: 4, has_draft: false,
          lease: {}, s_event: '{"decision":"REVIEW","score":0.91}', priority: 'P0',
          decision: 'REVIEW', lease_holder: 'wang', sampled: true },
      ], next_cursor: null });
    }
    if (strPath === '/v1/annotation-labels') {
      return json({ revision: 1, labels: [{ label_id: 'L1', name: '抓起', color: '#D97757', active: true }] });
    }
    if (strPath === '/v1/summary') {
      return json({ packages: 2, versions: 4, bytes: 1024, conversions: 0, uploads: 0 });
    }
    if (strPath.startsWith('/v1/blobs/')) {
      return json({ schema_version: 1, cameras: [], episodes: [{ episode_index: 0 }] });
    }
    if (strPath === '/v1/conversions' && strMethod === 'GET') {
      return json({ items: [
        { task_id: 'c1', source_package_id: kPkgRaw, source_version: 3, converter: 'hdf5-to-lerobot',
          converter_version: 'v3', state: 'SUCCEEDED', progress: 100, attempts: 1,
          result_package_id: kPkgDerived, result_version: 2,
          created_at: '2026-09-22T10:00:00Z', completed_at: '2026-09-22T10:04:00Z' },
        { task_id: 'c2', source_package_id: kPkgRaw, source_version: 3, converter: 'mcap-to-mp4',
          state: 'RUNNING', progress: 42, attempts: 1,
          created_at: '2026-09-22T11:00:00Z' },
      ], next_cursor: null });
    }
    if (strPath === '/v1/uploads' && strMethod === 'GET') {
      return json({ items: [
        { upload_id: 'u1', blob_id: kBlob, filename: 'episode_386.hdf5', size: 4_194_304,
          sha256: kDigest, state: 'COMPLETE', created_at: '2026-09-21T07:00:00Z',
          completed_at: '2026-09-21T07:02:00Z', duration_seconds: 120,
          uploaded_by_id: kUser, uploaded_by_name: '测试员', package_id: kPkgRaw,
          package_version: 3, expires_at: '2026-09-22T07:00:00Z' },
        { upload_id: 'u2', blob_id: kBlob, filename: 'scene_0921.mcap', size: 1_048_576,
          sha256: kDigest, state: 'OPEN', created_at: '2026-09-22T09:00:00Z',
          completed_at: '', duration_seconds: null, uploaded_by_id: kUser,
          uploaded_by_name: '测试员', package_id: null, package_version: null,
          expires_at: '2026-09-23T09:00:00Z' },
      ], next_cursor: null });
    }
    if (strPath === '/v1/admin/users' && strMethod === 'GET') {
      return json({ items: [
        { user_id: kUser, username: 'tester', display_name: '测试员', admin: true, disabled: false },
        { user_id: '5'.repeat(32), username: 'annotator', display_name: '标注员', admin: false, disabled: false },
      ], next_cursor: null });
    }
    m = /^\/v1\/admin\/users\/([^/]+)\/projects$/.exec(strPath);
    if (m !== null && strMethod === 'GET') {
      return json({ items: [{ project_id: kProject, permissions: ['data.read', 'annotation.edit'] }] });
    }
    if (strPath === '/v1/training/snapshots' && strMethod === 'GET') {
      return json({ items: [
        { snapshot_id: 's1', project_id: kProject, state: 'FROZEN', revision: 3,
          name: '交付 r4', members: [{ package_id: kPkgRaw, episode_index: 0 },
            { package_id: kPkgDerived, episode_index: 1 }],
          selection: { packages: [kPkgRaw, kPkgDerived] }, delivery_status: 'ACTIVE',
          manifest_digest: kDigest, created_by: kUser, created_at: '2026-09-22T12:00:00Z' },
        { snapshot_id: 's2', project_id: kProject, state: 'DRAFT', revision: 1,
          name: '下一批候选', members: [], created_by: kUser, created_at: '2026-09-23T08:00:00Z' },
      ] });
    }
    if ((strPath === '/v1/training/episodes' || strPath === '/v1/quality/episodes')
        && strMethod === 'GET') {
      return json({ enabled: true, items: [
        { project_id: kProject, package_id: kPkgRaw, episode_index: 0, state: 'AWAITING_REVIEW',
          round: 1, revision: 2, annotation_version: 3, machine_decision: 'REVIEW',
          training: { eligible: false, reasons: ['尚未人工确认'] },
          training_evidence: { outcome: 'success', control_mode: 'teleop', robot_id: 'ur5e-01',
            task_id: 'pick-and-place', collection_batch_id: 'b-0921' },
          created_at: '2026-09-21T09:10:00Z', updated_at: '2026-09-21T09:12:00Z' },
        { project_id: kProject, package_id: kPkgDerived, episode_index: 1, state: 'APPROVED',
          round: 2, revision: 3, annotation_version: 2, machine_decision: 'APPROVE',
          training: { eligible: true, reasons: [] },
          training_evidence: { outcome: 'partial_success', control_mode: 'teleop',
            robot_id: 'ur5e-02', task_id: 'fold' },
          created_at: '2026-09-22T10:10:00Z', updated_at: '2026-09-22T10:20:00Z' },
      ], counts: { AWAITING_REVIEW: 1, APPROVED: 1 }, next_cursor: null });
    }
    if (strPath === '/v1/summary' && strMethod === 'GET') {
      return json({ packages: 2, versions: 4, bytes: 5_242_880, conversions: 1, uploads: 1 });
    }
    m = /^\/v1\/packages\/([^/]+)\/versions\/(\d+)\/annotation\/preview$/.exec(strPath);
    if (m !== null && strMethod === 'GET') {
      return json({ schema_version: 1, package_id: m[1], version: Number(m[2]),
        source_version: Number(m[2]), cameras: ['cam_head'], fps: 30,
        episodes: [{ episode_index: 0, frame_count: 120, duration_us: 4_000_000,
          cameras: { cam_head: kBlob }, fps: 30, task: 'pick-and-place' }] });
    }
    m = /^\/v1\/packages\/([^/]+)\/versions\/(\d+)\/annotation\/episodes\/(\d+)\/preview$/.exec(strPath);
    if (m !== null && strMethod === 'GET') {
      const nFrames = 120;
      const vStamps = Array.from({ length: nFrames }, (_, i) => i * 33333);
      return json({ package_id: m[1], version: Number(m[2]), source_version: Number(m[2]),
        episode: { episode_index: Number(m[3]), frame_count: nFrames, duration_us: 4_000_000,
          frame_timestamps_us: vStamps, cameras: { cam_head: kBlob },
          camera_durations_us: { cam_head: 4_000_000 }, fps: 30, task: 'pick-and-place' } });
    }
    m = /^\/v1\/packages\/([^/]+)\/annotation\/episodes\/(\d+)\/claim$/.exec(strPath);
    if (m !== null && strMethod === 'POST') {
      return json({ lease_token: 'lease-visual',
        expires_at: new Date(Date.now() + 600_000).toISOString(), lease_remaining_ms: 600_000,
        draft_revision: 0, episode_published_version: 3,
        episode: { instruction: { text: '把零件放进盒子', lang: 'zh', source: 'annotator' },
          outcome: 'success', failures: [], ontology_version: 'v2' },
        draft: [
          { event_id: 'e1', kind: 'interval', label_id: 'L1', label_name: '抓起',
            start_us: 500_000, end_us: 1_400_000 },
        ] });
    }
    m = /^\/v1\/packages\/([^/]+)\/annotation\/episodes\/(\d+)\/reviews$/.exec(strPath);
    if (m !== null && strMethod === 'GET') {
      return json({ items: [], next_cursor: null });
    }
    m = /^\/v1\/quality\/packages\/([^/]+)\/episodes\/(\d+)$/.exec(strPath);
    if (m !== null && strMethod === 'GET') {
      return json({ project_id: kProject, package_id: m[1], episode_index: Number(m[2]),
        state: 'AWAITING_REVIEW', round: 1, revision: 2, annotation_version: 3,
        machine_decision: 'REVIEW', has_draft: false, actions: ['approve', 'return'],
        issues: [{ issue_id: 'i1', reason: 'timeline_gap', message: '事件间隔异常',
          rule_id: 'R-12', start_us: 1_400_000, jump_to_us: 1_600_000 }],
        training: { eligible: false, reasons: ['尚未人工确认'] },
        created_at: '2026-09-21T09:10:00Z', updated_at: '2026-09-21T09:12:00Z' });
    }
    m = /^\/v1\/quality\/packages\/([^/]+)\/episodes\/(\d+)\/history$/.exec(strPath);
    if (m !== null && strMethod === 'GET') {
      return json({ items: [], actions: [] });
    }
    m = /^\/v1\/packages\/([^/]+)\/versions\/(\d+)\/annotation\/episodes\/(\d+)$/.exec(strPath);
    if (m !== null && strMethod === 'GET') {
      return json({ package_id: m[1], version: Number(m[2]), episode_index: Number(m[3]),
        published_version: Number(m[2]),
        episode: { instruction: { text: '把零件放进盒子', lang: 'zh', source: 'annotator' },
          outcome: 'success', failures: [], ontology_version: 'v2' },
        events: [
          { event_id: 'e1', kind: 'interval', label_id: 'L1', label_name: '抓起',
            start_us: 500_000, end_us: 1_400_000 },
          { event_id: 'e2', kind: 'interval', label_id: 'L1', label_name: '搬运',
            start_us: 1_600_000, end_us: 2_600_000 },
        ] });
    }
    vUnexpected.push(`${strMethod} ${strPath}`);
    return json({ error: { code: 'unexpected_route', message: `${strMethod} ${strPath}` } }, 404);
  });
}

// 每条场景：入口、准备动作、要记录的元素、期望表头列、非重叠块对。
const kScenarios = [
  {
    id: 'packages',
    hash: '/packages',
    prepare: async (page) => {
      await page.locator('table.package-table tbody tr').first().waitFor();
    },
    table: 'table.package-table',
    columns: ['col-check', 'col-name', 'col-type', 'col-ver-match', 'col-ver-latest',
      'col-device', 'col-task', 'col-time', 'col-tags', 'col-published', 'col-actions'],
    selectors: {
      'h1': '.page-head h1',
      'lede': '.page-head .lede',
      'filters': '.filters',
      'seg': '.seg',
      'table-scroll': '.table-scroll',
      'table': 'table.package-table',
      'row1': 'table.package-table tbody tr',
      'cell-ver-match': 'table.package-table tbody tr td.col-ver-match',
      'cell-actions': 'table.package-table tbody tr td.col-actions',
      'pager': '.pager',
    },
    noOverlap: [['lede', 'filters'], ['filters', 'seg'], ['seg', 'table-scroll'],
      ['table-scroll', 'pager'], ['cell-ver-match', 'cell-actions']],
    actionsTable: 'table.package-table',
  },
  {
    id: 'package-detail',
    hash: `/package/${kPkgRaw}`,
    prepare: async (page) => {
      await page.locator('.timeline').waitFor();
      await page.locator('.timeline-head')
        .getByRole('button', { name: '标注', exact: true }).first().click();
      await page.locator('.annotation-entry').waitFor();
    },
    table: '.version-body table',
    columns: [],
    selectors: {
      'h1': '.page-head h1',
      'timeline': '.timeline',
      'timeline-head': '.timeline-head',
      'version-button': '.timeline-head .link',
      'annotation-entry': '.annotation-entry',
      'version-body': '.version-body',
      'manifest-table': '.version-body table',
    },
    noOverlap: [['h1', 'timeline'], ['timeline-head', 'annotation-entry'],
      ['annotation-entry', 'version-body']],
    actionsTable: null,
  },
  {
    id: 'annotation-entry',
    hash: '/annotation',
    prepare: async (page) => {
      await page.locator('table.queue-table tbody tr').first().waitFor();
    },
    table: 'table.queue-table',
    columns: ['col-name', 'col-version', 'col-device', 'col-task', 'col-capability', 'col-actions'],
    selectors: {
      'h1': '.page-head h1',
      'lede': '.page-head .lede',
      'card': '.card',
      'table': 'table.queue-table',
      'row1': 'table.queue-table tbody tr',
      'cell-actions': 'table.queue-table tbody tr td.col-actions',
    },
    noOverlap: [['h1', 'card'], ['lede', 'card']],
    actionsTable: 'table.queue-table',
  },
  {
    id: 'review-queue',
    hash: `/review/${kPkgRaw}/1`,
    prepare: async (page) => {
      await page.locator('.review-row').first().waitFor();
    },
    table: 'table.review-table',
    columns: ['col-priority', 'col-decision', 'col-episode', 'col-score', 'col-published',
      'col-review-seq', 'col-holder', 'col-actions'],
    selectors: {
      'wb-bar': '.wb-bar',
      'h1': '.wb-bar h1',
      'viewport': '.review-viewport',
      'table': 'table.review-table',
      'row1': '.review-row',
      'cell-actions': '.review-row td.col-actions',
      'pager': '.row[aria-label="审核队列分页"]',
    },
    noOverlap: [['wb-bar', 'viewport'], ['viewport', 'pager']],
    actionsTable: 'table.review-table',
  },
,
  // ---- 2026-11 视觉基线扩容：把其余全部路由纳入同一套基线 ----
  {
    id: 'home',
    hash: '/',
    prepare: async (page) => { await page.locator('.stat-grid').first().waitFor(); },
    table: null, columns: [],
    selectors: {
      'h1': 'h1',
      'lede': '.lede',
      'stats': '.stat-grid',
      'stat1': '.stat-grid .stat',
      'entries': '.entry-grid',
    },
    noOverlap: [['h1', 'lede'], ['lede', 'stats'], ['stats', 'entries']],
    actionsTable: null,
  },
  {
    id: 'login',
    hash: '/',
    login: true,
    prepare: async (page) => { await page.locator('.login-card').waitFor(); },
    table: null, columns: [],
    selectors: {
      'card': '.login-card',
      'form': '.login-form',
      'title': '.login-form h1',
      'submit': '.login-form button.primary',
    },
    noOverlap: [['title', 'submit']],
    actionsTable: null,
  },
  {
    id: 'new-package',
    hash: '/packages/new',
    prepare: async (page) => { await page.locator('h1').first().waitFor(); },
    table: null, columns: [],
    selectors: { 'h1': 'h1', 'card': '.card' },
    noOverlap: [['h1', 'card']],
    actionsTable: null,
  },
  {
    id: 'transfers',
    hash: '/transfers',
    prepare: async (page) => { await page.locator('h1').first().waitFor(); },
    table: null, columns: [],
    selectors: { 'h1': 'h1', 'card': '.card' },
    noOverlap: [['h1', 'card']],
    actionsTable: null,
  },
  {
    id: 'conversions',
    hash: '/conversions',
    prepare: async (page) => { await page.locator('h1').first().waitFor(); },
    table: 'table.list', columns: [],
    selectors: { 'h1': 'h1', 'card': '.card', 'table-scroll': '.table-scroll' },
    noOverlap: [['h1', 'card']],
    actionsTable: null,
  },
  {
    id: 'training',
    hash: '/training',
    prepare: async (page) => { await page.locator('h1').first().waitFor(); },
    table: null, columns: [],
    selectors: { 'h1': 'h1', 'card': '.card' },
    noOverlap: [],
    actionsTable: null,
  },
  {
    id: 'users',
    hash: '/users',
    prepare: async (page) => { await page.locator('h1').first().waitFor(); },
    table: null, columns: [],
    selectors: { 'h1': 'h1', 'card': '.card' },
    noOverlap: [],
    actionsTable: null,
  },
  {
    id: 'status',
    hash: '/status',
    prepare: async (page) => { await page.locator('h1').first().waitFor(); },
    table: null, columns: [],
    selectors: { 'h1': 'h1', 'card': '.card' },
    noOverlap: [],
    actionsTable: null,
  },
  {
    id: 'annotation-workbench',
    hash: `/annotation/${kPkgRaw}/3/0`,
    prepare: async (page) => { await page.locator('.workbench').waitFor(); },
    table: null, columns: [],
    selectors: { 'workbench': '.workbench', 'grid': '.wb-grid', 'left': '.wb-left' },
    noOverlap: [],
    actionsTable: null,
  },
  {
    id: 'review-entry',
    hash: '/review',
    prepare: async (page) => { await page.locator('h1').first().waitFor(); },
    table: null, columns: [],
    selectors: { 'h1': 'h1', 'card': '.card' },
    noOverlap: [['h1', 'card']],
    actionsTable: null,
  },
  {
    id: 'review-workbench',
    hash: `/review/${kPkgRaw}/3/0`,
    prepare: async (page) => { await page.locator('.rw-console').waitFor(); },
    table: null, columns: [],
    selectors: { 'console': '.rw-console', 'bar': '.rwc-bar', 'side': '.rwc-side' },
    noOverlap: [],
    actionsTable: null,
  },
  {
    id: 'sampling-entry',
    hash: '/sampling',
    prepare: async (page) => { await page.locator('table.queue-table tbody tr').first().waitFor(); },
    table: 'table.queue-table',
    columns: ['col-name', 'col-version', 'col-device', 'col-task', 'col-count', 'col-actions'],
    selectors: {
      'h1': 'h1',
      'lede': '.lede',
      'card': '.card',
      'table': 'table.queue-table',
      'row1': 'table.queue-table tbody tr',
      'cell-actions': 'table.queue-table tbody tr td.col-actions',
    },
    noOverlap: [['h1', 'lede'], ['lede', 'card']],
    actionsTable: null,
  },
  {
    id: 'sampling-report',
    hash: `/sampling/${kPkgRaw}/3`,
    prepare: async (page) => { await page.locator('h1').first().waitFor(); },
    table: null, columns: [],
    selectors: { 'h1': 'h1', 'page': '.page' },
    noOverlap: [],
    actionsTable: null,
  },
  {
    id: 'invalid-route',
    hash: '/annotation/not-a-valid-id',
    prepare: async (page) => { await page.locator('.card h2').waitFor(); },
    table: null, columns: [],
    selectors: { 'card': '.card', 'title': '.card h2', 'hint': '.card .muted' },
    noOverlap: [['title', 'hint']],
    actionsTable: null,
  },
];
// ---------------------------------------------------------------------------
async function openPage(browser, strOrigin, jsScenario, jsViewport) {
  const jsCtx = jsViewport.mobile
    ? { viewport: { width: jsViewport.width, height: jsViewport.height },
        isMobile: true, hasTouch: true, deviceScaleFactor: 2 }
    : { viewport: { width: jsViewport.width, height: jsViewport.height } };
  const context = await browser.newContext(jsCtx);
  const page = await context.newPage();
  page.on('pageerror', (errPage) => {
    vErrors.push(`${jsScenario.id}@${jsViewport.key}: ${String(errPage)}`);
  });
  if (jsScenario.login !== true) {
    await page.context().addCookies([{
      name: 'sp_web_session', value: 'visual-session', url: strOrigin,
      httpOnly: true, sameSite: 'Strict',
    }]);
  }
  await attachStub(page, jsScenario);
  for (let nTry = 0; nTry < 2; nTry += 1) {
    await page.goto(`${strOrigin}/#${jsScenario.hash}`);
    try {
      await page.waitForFunction(() => {
        const elRoot = document.getElementById('root');
        if (elRoot === null || elRoot.childElementCount === 0) return false;
        return !document.body.textContent.includes('正在恢复会话');
      }, null, { timeout: 25_000 });
      break;
    } catch (errMount) {
      if (nTry === 1) throw errMount;
    }
  }
  await jsScenario.prepare(page);
  // 归零滚动：prepare 里的 Playwright 点击/勾选会把目标滚进视口（窄屏下尤甚），
  // 基线必须锚定在"页面顶部"这一确定位置上，否则 y 坐标随点击时序漂移。
  await page.evaluate(() => window.scrollTo(0, 0));
  // 等入场动画（卡片 240ms + 40ms 步进）与字体加载结束：基线必须在稳定布局上测量。
  await page.evaluate(() => document.fonts?.ready ?? null);
  await page.waitForTimeout(700);
  await page.evaluate(() => window.scrollTo(0, 0));
  await page.waitForTimeout(120);
  return { page, context };
}

// 记录元素矩形（视口坐标系，整数）。
async function measureRects(page, jsSelectors) {
  return page.evaluate((jsMap) => {
    const jsOut = {};
    for (const [strKey, strSelector] of Object.entries(jsMap)) {
      const el = document.querySelector(strSelector);
      if (el === null) { jsOut[strKey] = null; continue; }
      const jsRect = el.getBoundingClientRect();
      jsOut[strKey] = {
        x: Math.round(jsRect.x), y: Math.round(jsRect.y),
        w: Math.round(jsRect.width), h: Math.round(jsRect.height),
      };
    }
    return jsOut;
  }, jsSelectors);
}

// 表头列集与可见性；同时检查操作列在横向滚动到底后仍可见。
async function measureTable(page, strTable, strActionsTable) {
  const jsTable = await page.evaluate((strSel) => {
    const elTable = document.querySelector(strSel);
    if (elTable === null) return null;
    const vCols = [...elTable.querySelectorAll('thead th')].map((el) => ({
      cls: (el.getAttribute('class') || '').split(/\s+/).filter(Boolean)[0] ?? '',
      visible: getComputedStyle(el).display !== 'none',
      width: Math.round(el.getBoundingClientRect().width),
    }));
    const elScroll = elTable.closest('.table-scroll, .review-viewport')
      ?? elTable.parentElement;
    const jsScroll = {
      clientWidth: elScroll.clientWidth,
      scrollWidth: elScroll.scrollWidth,
      rect: (() => {
        const r = elScroll.getBoundingClientRect();
        return { x: Math.round(r.x), y: Math.round(r.y), w: Math.round(r.width), h: Math.round(r.height) };
      })(),
    };
    return { cols: vCols, scroll: jsScroll };
  }, strTable);
  if (jsTable === null) return null;
  let jsActions = null;
  if (strActionsTable !== null) {
    jsActions = await page.evaluate((strSel) => {
      const elTable = document.querySelector(strSel);
      if (elTable === null) return { visible: false, reason: 'table-missing' };
      const elScroll = elTable.closest('.table-scroll, .review-viewport') ?? elTable.parentElement;
      const elCell = elTable.querySelector('tbody tr td.col-actions');
      if (elCell === null) return { visible: false, reason: 'actions-cell-missing' };
      elScroll.scrollLeft = elScroll.scrollWidth; // 横向滚到底，确认操作列仍可达
      const jsRect = elCell.getBoundingClientRect();
      const jsBox = elScroll.getBoundingClientRect();
      const bVisible = jsRect.width > 0 && jsRect.height > 0
        && jsRect.right > jsBox.left + 1 && jsRect.left < jsBox.right - 1;
      elScroll.scrollLeft = 0;
      return {
        visible: bVisible,
        width: Math.round(jsRect.width),
        height: Math.round(jsRect.height),
        reason: bVisible ? '' : 'actions-cell-clipped',
      };
    }, strActionsTable);
  }
  return { columns: jsTable.cols, scroll: jsTable.scroll, actions: jsActions };
}

function checkLayout(jsScenario, jsViewport, jsState) {
  const strWhere = `${jsScenario.id}@${jsViewport.key}`;
  const pushCheck = (strWhat) => vChecks.push(`${strWhere}: ${strWhat}`);
  // 1) 关键元素都必须存在且可见
  for (const [strKey, jsRect] of Object.entries(jsState.elements)) {
    if (jsRect === null) { pushCheck(`关键元素缺失：${strKey}（${jsScenario.selectors[strKey]}）`); continue; }
    if (jsRect.w <= 0 || jsRect.h <= 0) pushCheck(`关键元素尺寸为 0：${strKey}`);
  }
  // 2) 页面不得横向溢出视口
  if (jsState.document.scrollWidth > jsViewport.width + 1) {
    pushCheck(`页面横向溢出：scrollWidth=${jsState.document.scrollWidth} > 视口 ${jsViewport.width}`);
  }
  // 3) 记录的元素不得溢出视口左右边界
  for (const [strKey, jsRect] of Object.entries(jsState.elements)) {
    if (jsRect === null) continue;
    if (jsRect.x < -1) pushCheck(`元素越出视口左侧：${strKey}（x=${jsRect.x}）`);
    if (jsRect.x + jsRect.w > jsViewport.width + 1) {
      pushCheck(`元素越出视口右侧：${strKey}（right=${jsRect.x + jsRect.w} > ${jsViewport.width}）`);
    }
  }
  // 4) 互不重叠（只检查定义为兄弟块的组合）
  for (const [strA, strB] of jsScenario.noOverlap) {
    const jsA = jsState.elements[strA];
    const jsB = jsState.elements[strB];
    if (jsA === null || jsA === undefined || jsB === null || jsB === undefined) continue;
    const nOverlapX = Math.min(jsA.x + jsA.w, jsB.x + jsB.w) - Math.max(jsA.x, jsB.x);
    const nOverlapY = Math.min(jsA.y + jsA.h, jsB.y + jsB.h) - Math.max(jsA.y, jsB.y);
    if (nOverlapX > 1 && nOverlapY > 1) {
      pushCheck(`${strA} 与 ${strB} 重叠 ${nOverlapX}×${nOverlapY}px`);
    }
  }
  // 5) 表头列集（结构）与操作列可见性
  if (jsState.table !== null) {
    const vCls = jsState.table.columns.map((js) => js.cls);
    if (jsScenario.columns.length > 0 && vCls.join(',') !== jsScenario.columns.join(',')) {
      pushCheck(`表头列集不符：实际 [${vCls.join(',')}] 期望 [${jsScenario.columns.join(',')}]`);
    }
    if (jsScenario.actionsTable !== null
        && !jsState.table.columns.some((js) => js.cls === 'col-actions')) {
      pushCheck('表格缺少操作列 col-actions');
    }
    if (jsState.table.actions !== null) {
      if (!jsState.table.actions.visible) {
        pushCheck(`操作列不可见（${jsState.table.actions.reason}）`);
      }
      if ((jsState.table.actions.width ?? 0) < 24) {
        pushCheck(`操作列过窄：${jsState.table.actions.width}px`);
      }
    }
  }
}

// ---------------------------------------------------------------------------
// 基线比较（容差 1px）
// ---------------------------------------------------------------------------
function compareState(strStateKey, jsBaseline, jsActual) {
  const jsBaseEls = jsBaseline.elements ?? {};
  const jsActEls = jsActual.elements ?? {};
  for (const strKey of Object.keys(jsBaseEls)) {
    if (jsActEls[strKey] === undefined) {
      vDiffs.push(`${strStateKey}: 元素消失 ${strKey}`);
      continue;
    }
    if (jsActEls[strKey] === null) continue; // 缺失已在结构检查里报过
    if (jsBaseEls[strKey] === null) {
      vDiffs.push(`${strStateKey}: 元素出现 ${strKey}（基线里没有）`);
      continue;
    }
    for (const strDim of ['x', 'y', 'w', 'h']) {
      const nDelta = jsActEls[strKey][strDim] - jsBaseEls[strKey][strDim];
      if (Math.abs(nDelta) > kTolerance) {
        vDiffs.push(`${strStateKey}: ${strKey}.${strDim} 漂移 ${nDelta > 0 ? '+' : ''}${nDelta}px `
          + `(${jsBaseEls[strKey][strDim]} → ${jsActEls[strKey][strDim]})`);
      }
    }
  }
  for (const strKey of Object.keys(jsActEls)) {
    if (jsBaseEls[strKey] === undefined) vDiffs.push(`${strStateKey}: 新增元素 ${strKey}`);
  }
  const vBaseCols = (jsBaseline.table?.columns ?? []).map((js) => `${js.cls}:${js.visible ? 1 : 0}`);
  const vActCols = (jsActual.table?.columns ?? []).map((js) => `${js.cls}:${js.visible ? 1 : 0}`);
  if (vBaseCols.join(',') !== vActCols.join(',')) {
    vDiffs.push(`${strStateKey}: 表头列集/可见性漂移 基线[${vBaseCols.join(',')}] `
      + `实际[${vActCols.join(',')}]`);
  }
  const vBaseWidths = (jsBaseline.table?.columns ?? []).map((js) => js.width);
  const vActWidths = (jsActual.table?.columns ?? []).map((js) => js.width);
  if (vBaseWidths.length === vActWidths.length) {
    for (let nIndex = 0; nIndex < vBaseWidths.length; nIndex += 1) {
      const nDelta = vActWidths[nIndex] - vBaseWidths[nIndex];
      if (Math.abs(nDelta) > kTolerance) {
        vDiffs.push(`${strStateKey}: 列宽漂移 ${(jsActual.table?.columns ?? [])[nIndex]?.cls ?? nIndex} `
          + `${nDelta > 0 ? '+' : ''}${nDelta}px`);
      }
    }
  }
}

async function main() {
  const vScenarios = kScenarios.filter(
    (js) => kArgScenario === undefined || js.id === kArgScenario);
  const vViewports = kViewports.filter(
    (js) => !Number.isFinite(kArgWidth) || js.width === kArgWidth);
  if (vScenarios.length === 0 || vViewports.length === 0) {
    console.error('没有匹配的场景/宽度；检查 --scenario / --width 取值');
    process.exitCode = 2;
    return;
  }
  const jsBaseline = kArgUpdate ? null : (() => {
    if (!existsSync(kBaselinePath)) return null;
    return JSON.parse(readFileSync(kBaselinePath, 'utf8'));
  })();
  if (!kArgUpdate && jsBaseline === null) {
    console.error(`缺少布局基线：${kBaselinePath}\n先运行：node smoke_visual_layout.mjs --update`);
    process.exitCode = 2;
    return;
  }

  const strShotDir = mkdtempSync(join(tmpdir(), 'sp-visual-layout-'));
  const server = await createServer({
    root: kWebRoot, server: { host: '127.0.0.1', port: 0 }, logLevel: 'error',
  });
  await server.listen();
  const strOrigin = `http://127.0.0.1:${server.httpServer.address().port}`;
  const browser = await chromium.launch({ channel: 'chromium-headless-shell', args: ['--no-sandbox'] });
  const jsResult = { version: 1, states: {} };
  try {
    console.log(`visual layout：${vScenarios.length} 条页面 × ${vViewports.length} 档宽度`
      + `（容差 ${kTolerance}px，${kArgUpdate ? '更新基线' : '比较基线'}）`);
    for (const jsScenario of vScenarios) {
      for (const jsViewport of vViewports) {
        const strStateKey = `${jsScenario.id}@${jsViewport.key}`;
        const { page, context } = await openPage(browser, strOrigin, jsScenario, jsViewport);
        try {
          const jsElements = await measureRects(page, jsScenario.selectors);
          const jsTable = await measureTable(page, jsScenario.table, jsScenario.actionsTable);
          const jsDocument = await page.evaluate(() => ({
            scrollWidth: document.scrollingElement.scrollWidth,
            innerWidth: window.innerWidth,
            scrollHeight: document.scrollingElement.scrollHeight,
          }));
          const jsState = { elements: jsElements, table: jsTable, document: jsDocument };
          jsResult.states[strStateKey] = jsState;
          checkLayout(jsScenario, jsViewport, jsState);
          if (!kArgUpdate) {
            const jsBaselineState = jsBaseline?.states?.[strStateKey];
            if (jsBaselineState === undefined) {
              vDiffs.push(`${strStateKey}: 基线里没有这个状态（用 --update 重录）`);
            } else {
              compareState(strStateKey, jsBaselineState, jsState);
            }
          }
          const strShot = join(strShotDir, `${jsScenario.id}-${jsViewport.key}.png`);
          await page.screenshot({ path: strShot, fullPage: true });
          if (kVerbose) {
            console.log(`  ${strStateKey}: 记录 ${Object.keys(jsElements).length} 个元素、`
              + `${jsTable?.columns.length ?? 0} 列；截图 ${strShot}`);
          }
        } finally {
          await context.close();
        }
      }
    }
  } finally {
    await browser.close();
    await server.close();
  }

  if (vUnexpected.length > 0) {
    vChecks.push(`页面请求了桩未覆盖的接口：${[...new Set(vUnexpected)].join(', ')}`);
  }
  for (const strError of vErrors) vChecks.push(`页面抛出未捕获异常：${strError}`);

  if (kArgUpdate && vChecks.length === 0) {
    mkdirSync(dirname(kBaselinePath), { recursive: true });
    const bScoped = kArgScenario !== undefined || Number.isFinite(kArgWidth);
    const previous = bScoped && existsSync(kBaselinePath)
      ? JSON.parse(readFileSync(kBaselinePath, 'utf8')).states ?? {} : {};
    const jsFile = {
      version: 1,
      generated_at: new Date().toISOString(),
      generated_by: 'web/smoke_visual_layout.mjs --update',
      tolerance_px: kTolerance,
      note: '像素坐标与字体渲染绑定；换机器/字体或有意的布局调整后用 --update 重录。',
      states: mergeLayoutBaselineStates(previous, jsResult.states, bScoped),
    };
    writeFileSync(kBaselinePath, `${JSON.stringify(jsFile, null, 2)}\n`);
    console.log(`已写入基线：${kBaselinePath}（${Object.keys(jsResult.states).length} 个状态）`);
  } else if (vDiffs.length === 0) {
    console.log(`基线与当前布局一致（${Object.keys(jsResult.states).length} 个状态）`);
  }

  for (const strCheck of vChecks) console.error(`FAIL 布局检查 ${strCheck}`);
  for (const strDiff of vDiffs) console.error(`FAIL 基线漂移 ${strDiff}`);
  if (kArgJson !== undefined) {
    writeFileSync(resolve(process.cwd(), kArgJson), JSON.stringify({
      update: kArgUpdate, checks: vChecks, diffs: vDiffs, states: jsResult.states,
    }, null, 2));
  }
  const jsSummary = {
    states: Object.keys(jsResult.states).length,
    check_failures: vChecks.length,
    baseline_diffs: vDiffs.length,
    screenshots: strShotDir,
  };
  console.log(JSON.stringify(jsSummary));
  if (vChecks.length > 0 || vDiffs.length > 0) {
    console.error(`布局回归失败：${vChecks.length} 条检查失败、${vDiffs.length} 条基线漂移`);
    process.exitCode = 1;
    return;
  }
  console.log(`布局回归通过：${Object.keys(jsResult.states).length} 个状态；截图在 ${strShotDir}`);
}

await main();
