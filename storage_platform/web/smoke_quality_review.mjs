// Real review-workstation smoke for the fixed B3 fixture. Trusted args, no API stubs.
// Usage: node smoke_quality_review.mjs '<json>' with the contract keys from the lane brief.
//
// Optional `curves` input (B3 lane; omit for the default no-curves review flow):
//   {qc_package_id, qc_version, blob_id, path, sha256, size, schema_version,
//    t_us, gaps_us, series:[{stream,kind,dims}]}
// It waits for the exact QC version manifest GET and the exact curve blob GET, checks
// the fetched bytes (length + SHA-256) plus t_us/gaps evidence, then asserts the visible
// review-curve groups and both recorded/command SVG paths.
import assert from 'node:assert/strict';
import { createHash } from 'node:crypto';
import { readFile, writeFile } from 'node:fs/promises';
import path from 'node:path';
import { fileURLToPath } from 'node:url';
import { chromium } from 'playwright-core';
import { createServer } from 'vite';
const root = path.dirname(fileURLToPath(import.meta.url));
const input = JSON.parse(process.argv[2]);
const password = (await readFile(input.password_file, 'utf8')).trim();
const redact = (value) => {
  let strText = String(value);
  if (password !== '') strText = strText.split(password).join('[redacted]');
  strText = strText.replace(
    /((?:"?(?:lease_token|token|csrf_token|password|authorization)"?)\s*[:=]\s*["']?)[^\s"',}]+/gi,
    '$1[redacted]',
  );
  return strText.replace(/Bearer\s+[^\s"',}]+/gi, 'Bearer [redacted]');
};
const kReview = `/v1/quality/packages/${input.package_id}/episodes/${input.episode_index}/actions/review`;
const kFlow = `/v1/quality/packages/${input.package_id}/episodes/${input.episode_index}`;
const base = `http://127.0.0.1:${input.ui_port}`;
const report = {
  complete: false, review_status: null, review_requests: 0, canceled_review_requests: 0,
  approved_visible: false, approved_visible_after_reload: false, training: null,
  curves: null, errors: [], request_failures: [], v1_status_trail: [],
};
const pathOf = (target) => { try { return new URL(target.url()).pathname; } catch { return ''; } };
const isReview = (request) => request.method() === 'POST' && pathOf(request) === kReview;
let vite;
let browser;
let page;
try {
  vite = await createServer({
    root, configFile: path.join(root, 'vite.config.ts'), logLevel: 'error',
    server: { host: '127.0.0.1', port: input.ui_port, strictPort: true,
      proxy: { '/v1': { target: input.endpoint, changeOrigin: false },
               '/health': { target: input.endpoint, changeOrigin: false } } },
  });
  await vite.listen();
  browser = await chromium.launch({ channel: 'chromium-headless-shell', headless: true,
    args: ['--no-sandbox', '--disable-dev-shm-usage'] });
  page = await browser.newPage({ viewport: { width: 1440, height: 1000 } });
  page.setDefaultTimeout(45_000);
  page.on('pageerror', (error) => report.errors.push(redact(error?.stack ?? error)));
  page.on('request', (request) => { if (isReview(request)) report.review_requests += 1; });
  page.on('requestfailed', (request) => {
    if (isReview(request)) { report.canceled_review_requests += 1; return; }
    // Preview codec/media failures are evidence only; they are not application errors.
    if (!pathOf(request).startsWith('/v1/') && report.request_failures.length < 20)
      report.request_failures.push({ path: pathOf(request), error: redact(request.failure()?.errorText ?? '') });
  });
  page.on('response', (response) => {
    const strPath = pathOf(response);
    if (!strPath.startsWith('/v1/')) return;
    if (report.v1_status_trail.length < 200)
      report.v1_status_trail.push({ method: response.request().method(), path: strPath, status: response.status() });
    if (isReview(response.request())) report.review_status = response.status();
  });
  // Login; a fresh session shows the picker, a restored one must already be on the fixture project.
  await page.goto(`${base}/`);
  await page.getByLabel('用户名').fill(input.username);
  await page.getByLabel('密码').fill(password);
  await page.getByRole('button', { name: '登录', exact: true }).click();
  const picker = page.getByRole('heading', { name: '选择项目' });
  const current = page.locator('.project-switcher button').filter({ hasNotText: '未选择' });
  await picker.or(current).first().waitFor();
  if (await picker.isVisible().catch(() => false)) {
    await page.locator('.picker-card .project-list button', { hasText: input.project_name }).first().click();
    await page.locator('.picker-card').waitFor({ state: 'detached' });
  } else assert.ok(((await current.first().innerText()) ?? '').includes(input.project_name),
    `already selected project is not ${input.project_name}`);
  // Exact-path waits must be installed before navigation triggers the report/curves reads.
  const curvesBlobPath = input.curves === undefined
    ? null : `/v1/blobs/${input.curves.blob_id}`;
  const curvesManifestPath = input.curves === undefined
    ? null : `/v1/packages/${input.curves.qc_package_id}/versions/${input.curves.qc_version}`;
  const curvesBlobWait = curvesBlobPath === null ? null
    : page.waitForResponse((response) => response.request().method() === 'GET'
        && pathOf(response) === curvesBlobPath && response.status() === 200);
  const curvesManifestWait = curvesManifestPath === null ? null
    : page.waitForResponse((response) => response.request().method() === 'GET'
        && pathOf(response) === curvesManifestPath && response.status() === 200);
  curvesBlobWait?.catch(() => {});
  curvesManifestWait?.catch(() => {});

  await page.goto(`${base}/#/review/${input.package_id}/${input.annotation_version}/${input.episode_index}`,
    { waitUntil: 'domcontentloaded' });
  const panel = page.locator('section[aria-label="标注质检流转"]');
  await panel.waitFor({ state: 'visible' });
  if (input.curves !== undefined) {
    // Same fixed QC version: the manifest GET returns the entry the page later reads.
    await curvesManifestWait;
    const curveResponse = await curvesBlobWait;
    const buffer = await curveResponse.body();
    assert.equal(buffer.length, input.curves.size,
      'sidecar HTTP byte length must equal curves_ref.size');
    assert.equal(createHash('sha256').update(buffer).digest('hex'),
      input.curves.sha256, 'sidecar HTTP bytes must match curves_ref.sha256');
    // Exact SHA covers body identity; keep t_us/gaps as the curve-specific evidence.
    const body = JSON.parse(buffer.toString('utf8'));
    assert.deepEqual(body.t_us, input.curves.t_us, 'sidecar t_us must be the fixture times');
    assert.deepEqual(body.gaps_us, input.curves.gaps_us, 'sidecar gaps_us must be known gaps');

    // Locators come from ReviewCurvesPanel.tsx's exported kCurvesTestIds. No copy-based
    // assumptions: the panel is `review-curves`, rows/paths are stable data-testid values.
    const curvesPanel = page.locator('[data-testid="review-curves"]').first();
    await curvesPanel.waitFor({ state: 'visible' });
    assert.equal(await curvesPanel.getAttribute('aria-label'), '本集运动曲线');
    const vStreams = Array.from(new Set((input.curves.series ?? []).map((jsSeries) => jsSeries.stream)));
    for (const strStream of vStreams) {
      await curvesPanel.locator(`[data-testid="review-curves-row-${strStream.replace('/', '-')}"]`)
        .waitFor({ state: 'visible' });
    }
    // Directly prove both recorded and command lines are rendered for every channel.
    const vSvgPaths = [];
    for (const jsSeries of input.curves.series ?? []) {
      for (let nDim = 0; nDim < jsSeries.dims.length; nDim += 1) {
        const strPathId = `review-curves-path-${jsSeries.stream.replace('/', '-')}-${jsSeries.kind}-${nDim}`;
        await curvesPanel.locator(`[data-testid="${strPathId}"]`).waitFor({ state: 'visible' });
        vSvgPaths.push(strPathId);
      }
    }
    assert.equal(await curvesPanel.locator('[data-testid="review-curves-unaligned"]').count(), 0,
      'exact fixture alignment must not show the unverified-video notice');
    report.curves = {
      request_seen: true, manifest_seen: true, blob_id: input.curves.blob_id,
      path: curvesBlobPath, sha256: input.curves.sha256, size: input.curves.size,
      t_us_count: body.t_us.length, gaps_us: body.gaps_us, svg_paths: vSvgPaths,
      video_alignment: 'fixture-exact',
    };
  }
  assert.equal(await panel.locator('select[aria-label$="处理结论"]').count(), 0,
    'fixture must have no issue/rule resolution controls');
  await panel.getByLabel(/空事件集依据/).fill(input.empty_basis);
  // Clicking actionability waits for the auto-claimed review lease to enable the button.
  await panel.getByRole('button', { name: '确认合格', exact: true }).click();
  const dialog = page.getByRole('alertdialog', { name: '确认本集质量合格？' });
  await dialog.waitFor({ state: 'visible' });
  const reviewWait = page.waitForResponse((response) =>
    isReview(response.request()) && response.status() === 200);
  reviewWait.catch(() => {});
  await dialog.getByRole('button', { name: '确认合格', exact: true }).click();
  const reviewResponse = await reviewWait;
  assert.equal(report.review_requests, 1,
    `expected exactly one review POST (including canceled attempts), saw ${report.review_requests}`);
  report.review_status = reviewResponse.status();
  assert.equal(report.review_status, 200);
  const body = reviewResponse.request().postDataJSON();
  assert.equal(body.decision, 'ACCEPT');
  assert.equal(body.expected_revision, input.expected.revision);
  assert.equal(body.round, input.expected.round);
  assert.ok(Object.prototype.hasOwnProperty.call(body, 'generation'), 'generation must be explicit');
  assert.equal(body.generation, input.expected.generation);
  assert.deepEqual(body.qc_ref, input.expected.qc_ref);
  assert.ok(typeof body.lease_token === 'string' && body.lease_token.length > 0, 'lease_token must be non-empty');
  assert.equal(body.empty_event_basis, input.empty_basis.trim());
  assert.deepEqual(body.event_confirmations, []);
  report.review = {
    decision: body.decision, expected_revision: body.expected_revision, round: body.round,
    generation: body.generation, qc_ref: body.qc_ref, lease_token_present: true,
    empty_event_basis: body.empty_event_basis, event_confirmations: 0,
  };

  const badge = panel.locator('span.badge', { hasText: '质检合格' }).first();
  await badge.waitFor({ state: 'visible' });
  report.approved_visible = true;
  // Reload must show the persisted flow. Read the evidence with a **fresh-page**
  // independent GET (not a waitForResponse registered before reload): an old page's
  // in-flight GET can otherwise match and its body becomes unreadable after navigation.
  await page.reload({ waitUntil: 'domcontentloaded' });
  await panel.locator('span.badge', { hasText: '质检合格' }).first().waitFor({ state: 'visible' });
  report.approved_visible_after_reload = true;
  const flow = await page.evaluate(async (strPath) => {
    const res = await fetch(strPath, { credentials: 'include' });
    if (!res.ok) throw new Error(`flow GET ${res.status}`);
    return res.json();
  }, kFlow);
  const training = flow.training ?? {};
  assert.equal(training.eligible, false, 'training must remain ineligible after approval');
  const blockers = Array.isArray(training.blockers) ? training.blockers : [];
  const camera = blockers.find((jsBlocker) =>
    jsBlocker?.category === 'camera_incomplete' || /camera|no_frames/.test(jsBlocker?.code ?? ''));
  assert.ok(camera, 'flow must carry a camera training blocker');
  const details = panel.locator('details', { hasText: '训练信息与准入证据' }).first();
  await details.locator('summary').click();
  const strTraining = await details.locator('p').first().innerText();
  assert.ok(!strTraining.includes('符合首版成功示范训练条件'), 'ineligible training must not render eligible copy');
  assert.ok(strTraining.includes(camera.message ?? ''), 'rendered training reasons must include the camera blocker');
  report.training = { eligible: false, camera_blocker: camera.code, rendered: true };
  assert.deepEqual(report.errors, [], 'unexpected page errors');
  assert.deepEqual(report.v1_status_trail.filter((jsEntry) => jsEntry.status >= 500), [], 'unexpected 5xx');
  await page.screenshot({ path: input.screenshot_path, fullPage: true });
  report.complete = true;
  report.review_status = 200;
  console.log(JSON.stringify({ complete: true, review_status: 200, review_requests: 1 }));
} catch (error) {
  report.complete = false;
  const strWhy = `${error?.name === 'TimeoutError' ? 'timeout: ' : ''}${redact(error?.stack ?? error)}`;
  const strCurvesText = page === undefined ? null
    : await page.locator('[data-testid="review-curves"]').first().innerText().catch(() => null);
  report.error = [
    strWhy,
    `url=${page ? redact(page.url()) : 'n/a'}`,
    `review_requests=${report.review_requests}`,
    `canceled=${report.canceled_review_requests}`,
    `review_status=${report.review_status}`,
    `curves=${strCurvesText ? redact(strCurvesText).replace(/\s+/g, ' ').slice(0, 600) : 'n/a'}`,
    `last=${JSON.stringify(report.v1_status_trail.slice(-6))}`,
    `pageerrors=${report.errors.length}`,
  ].join(' | ');
  if (page) await page.screenshot({ path: input.screenshot_path, fullPage: true }).catch(() => {});
  console.error(report.error);
  throw error;
} finally {
  await browser?.close().catch(() => {});
  await vite?.close().catch(() => {});
  await writeFile(input.report_path, JSON.stringify(report, null, 2) + '\n');
}
