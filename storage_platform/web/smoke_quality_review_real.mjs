// Real-server review-curve smoke for one real HDF5-derived episode.
//
// This is intentionally narrower than the fixture smoke: no API stubs, no route mocks.
// It logs in against the live server, opens the real review workbench, waits for the
// exact QC version manifest and exact curve-blob GET, checks the fetched bytes, then
// exercises ReviewCurvesPanel's click/Arrow-key seek against the shared playhead and
// the timeline's `.time-readout`.
//
// Usage: node smoke_quality_review_real.mjs '<json>'
// Input keys: endpoint, ui_port, username, password_file, project_name, package_id,
//             annotation_version, episode_index, qc_package_id, qc_version,
//             curves_blob_id, curves_sha256, curves_size, t_us_count,
//             series:[{stream,kind,dims}], screenshot_path, report_path.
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
const base = `http://127.0.0.1:${input.ui_port}`;
const report = {
  complete: false, curves: null, errors: [], request_failures: [], v1_status_trail: [],
};

const redact = (value) => {
  let text = String(value);
  if (password !== '') text = text.split(password).join('[redacted]');
  text = text.replace(
    /((?:"?(?:lease_token|token|csrf_token|password|authorization)"?)\s*[:=]\s*["']?)[^\s"',}]+/gi,
    '$1[redacted]',
  );
  return text.replace(/Bearer\s+[^\s"',}]+/gi, 'Bearer [redacted]');
};
const pathOf = (target) => {
  try { return new URL(target.url()).pathname; } catch { return ''; }
};
const timeRe = /\b(\d{2}:\d{2}\.\d{3})\b/;
const frameRe = /第\s*(\d+)\s*帧/;
let vite;
let browser;
let page;
try {
  vite = await createServer({
    root, configFile: path.join(root, 'vite.config.ts'), logLevel: 'error',
    server: {
      host: '127.0.0.1', port: input.ui_port, strictPort: true,
      proxy: { '/v1': { target: input.endpoint, changeOrigin: false },
               '/health': { target: input.endpoint, changeOrigin: false } },
    },
  });
  await vite.listen();
  browser = await chromium.launch({
    channel: 'chromium-headless-shell', headless: true,
    args: ['--no-sandbox', '--disable-dev-shm-usage'],
  });
  page = await browser.newPage({ viewport: { width: 1440, height: 1000 } });
  page.setDefaultTimeout(60_000);
  page.on('pageerror', (error) => report.errors.push(redact(error?.stack ?? error)));
  page.on('requestfailed', (request) => {
    if (!pathOf(request).startsWith('/v1/') && report.request_failures.length < 20) {
      report.request_failures.push({
        path: pathOf(request), error: redact(request.failure()?.errorText ?? ''),
      });
    }
  });
  page.on('response', (response) => {
    const strPath = pathOf(response);
    if (!strPath.startsWith('/v1/')) return;
    if (report.v1_status_trail.length < 300) {
      report.v1_status_trail.push({
        method: response.request().method(), path: strPath, status: response.status(),
      });
    }
  });

  // Exact resource identity: the curve must be read from this QC version's blob id.
  const curvesBlobPath = `/v1/blobs/${input.curves_blob_id}`;
  const qcManifestPath = `/v1/packages/${input.qc_package_id}/versions/${input.qc_version}`;
  const curvesWait = page.waitForResponse((response) =>
    response.request().method() === 'GET'
    && pathOf(response) === curvesBlobPath && response.status() === 200);
  const manifestWait = page.waitForResponse((response) =>
    response.request().method() === 'GET'
    && pathOf(response) === qcManifestPath && response.status() === 200);
  curvesWait.catch(() => {});
  manifestWait.catch(() => {});

  await page.goto(`${base}/`);
  await page.getByLabel('用户名').fill(input.username);
  await page.getByLabel('密码').fill(password);
  await page.getByRole('button', { name: '登录', exact: true }).click();
  const picker = page.getByRole('heading', { name: '选择项目' });
  const current = page.locator('.project-switcher button').filter({ hasNotText: '未选择' });
  await picker.or(current).first().waitFor();
  if (await picker.isVisible().catch(() => false)) {
    await page.locator('.picker-card .project-list button', { hasText: input.project_name })
      .first().click();
    await page.locator('.picker-card').waitFor({ state: 'detached' });
  } else {
    assert.ok(((await current.first().innerText()) ?? '').includes(input.project_name),
      `already selected project is not ${input.project_name}`);
  }
  await page.goto(
    `${base}/#/review/${input.package_id}/${input.annotation_version}/${input.episode_index}`,
    { waitUntil: 'domcontentloaded' });

  const curvesPanel = page.locator('[data-testid="review-curves"]').first();
  await curvesPanel.waitFor({ state: 'visible' });
  assert.equal(await curvesPanel.getAttribute('aria-label'), '本集运动曲线');

  await manifestWait;
  const curveResponse = await curvesWait;
  const buffer = await curveResponse.body();
  assert.equal(buffer.length, input.curves_size,
    'curve HTTP byte length must equal the manifest/ref size');
  assert.equal(createHash('sha256').update(buffer).digest('hex'), input.curves_sha256,
    'curve HTTP bytes must match the manifest/ref sha256');
  const sidecar = JSON.parse(buffer.toString('utf8'));
  assert.equal(sidecar.t_us.length, input.t_us_count);

  const rowStreams = Array.from(new Set(input.series.map((series) => series.stream))).sort();
  for (const stream of rowStreams) {
    const rowId = `review-curves-row-${stream.replace('/', '-')}`;
    await curvesPanel.locator(`[data-testid="${rowId}"]`).waitFor({ state: 'visible' });
  }
  const svgPaths = [];
  for (const series of input.series) {
    for (let dim = 0; dim < series.dims.length; dim += 1) {
      const testId = `review-curves-path-${series.stream.replace('/', '-')}-${series.kind}-${dim}`;
      await curvesPanel.locator(`[data-testid="${testId}"]`).waitFor({ state: 'visible' });
      svgPaths.push(testId);
    }
  }
  const alignmentNotice = (await curvesPanel.locator(
    '[data-testid="review-curves-unaligned"], [data-testid="review-curves-misaligned"]').count()) > 0;
  assert.equal(alignmentNotice, false,
    'real preview frames and curve t_us must allow video alignment');

  // Real DOM: click a non-trivial position on the hit strip, then ArrowRight/ArrowLeft.
  const selected = page.locator('[data-testid="review-curves-selected"]').first();
  const readout = page.locator('.time-readout').first();
  const hit = curvesPanel.locator('[data-testid="review-curves-hit"]').first();
  await hit.waitFor({ state: 'visible' });
  const box = await hit.boundingBox();
  assert.ok(box && box.width > 100 && box.height > 0, 'curve hit strip must have a real box');
  await hit.click({
    position: { x: Math.round(box.width * 0.62), y: Math.max(1, Math.floor(box.height / 2)) },
  });
  await page.waitForFunction((selector) => {
    const node = document.querySelector(selector);
    return (node?.textContent ?? '').includes('当前帧');
  }, '[data-testid="review-curves-selected"]');

  const readPosition = async () => {
    const selectedText = (await selected.innerText()).trim();
    const readoutText = (await readout.innerText()).trim();
    const selectedTime = selectedText.match(timeRe);
    const selectedFrame = selectedText.match(frameRe);
    const readoutTime = readoutText.match(timeRe);
    assert.ok(selectedTime && selectedFrame && readoutTime,
      `missing selected/time readout: ${selectedText} / ${readoutText}`);
    assert.equal(selectedTime[1], readoutTime[1],
      'curve selected time and timeline .time-readout must match');
    return {
      selected: selectedText, readout: readoutText,
      frame: Number(selectedFrame[1]), time: selectedTime[1],
      readout_matches_selected: true,
    };
  };
  const click = await readPosition();
  assert.ok(click.frame > 0 && click.frame < input.t_us_count - 1,
    `click must select a non-trivial frame, got ${click.frame}`);

  await hit.focus();
  await page.keyboard.press('ArrowRight');
  await page.waitForFunction(({ selector, previous }) => {
    const node = document.querySelector(selector);
    return node !== null && (node.textContent ?? '').trim() !== previous;
  }, { selector: '[data-testid="review-curves-selected"]', previous: click.selected });
  const arrowRight = await readPosition();
  assert.ok(arrowRight.frame > click.frame,
    `ArrowRight must advance the shared playhead (${click.frame} -> ${arrowRight.frame})`);

  await page.keyboard.press('ArrowLeft');
  await page.waitForFunction(({ selector, previous }) => {
    const node = document.querySelector(selector);
    return node !== null && (node.textContent ?? '').trim() !== previous;
  }, { selector: '[data-testid="review-curves-selected"]', previous: arrowRight.selected });
  const arrowLeft = await readPosition();
  assert.ok(arrowLeft.frame < arrowRight.frame,
    `ArrowLeft must move the shared playhead back (${arrowRight.frame} -> ${arrowLeft.frame})`);

  report.curves = {
    request_seen: true, manifest_seen: true, blob_id: input.curves_blob_id,
    path: curvesBlobPath, sha256: input.curves_sha256, size: input.curves_size,
    t_us_count: sidecar.t_us.length, row_streams: rowStreams, svg_paths: svgPaths,
    alignment_notice: alignmentNotice, click, arrow_right: arrowRight, arrow_left: arrowLeft,
  };
  assert.deepEqual(report.errors, [], 'unexpected page errors');
  assert.deepEqual(report.v1_status_trail.filter((entry) => entry.status >= 500), [],
    'unexpected 5xx');
  await page.screenshot({ path: input.screenshot_path, fullPage: true });
  report.complete = true;
  console.log(JSON.stringify({
    complete: true, curves: svgPaths.length, click: click.frame, right: arrowRight.frame,
  }));
} catch (error) {
  report.complete = false;
  const why = `${error?.name === 'TimeoutError' ? 'timeout: ' : ''}${redact(error?.stack ?? error)}`;
  let curvesText = 'n/a';
  let selectedText = 'n/a';
  let readoutText = 'n/a';
  if (page) {
    curvesText = await page.locator('[data-testid="review-curves"]').first().innerText()
      .then((text) => redact(text).replace(/\s+/g, ' ').slice(0, 1600)).catch(() => 'n/a');
    selectedText = await page.locator('[data-testid="review-curves-selected"]').first().innerText()
      .then((text) => redact(text).replace(/\s+/g, ' ')).catch(() => 'n/a');
    readoutText = await page.locator('.time-readout').first().innerText()
      .then((text) => redact(text).replace(/\s+/g, ' ')).catch(() => 'n/a');
  }
  report.error = [
    why,
    `url=${page ? redact(page.url()) : 'n/a'}`,
    `selected=${selectedText}`,
    `time_readout=${readoutText}`,
    `curves=${curvesText}`,
    `last=${JSON.stringify(report.v1_status_trail.slice(-8))}`,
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
