// P0-4 判据 4：标注工作台播放期间的**主线程长任务**采集（PerformanceObserver longtask）。
//
// 用途与口径：
//   - 打开真实标注工作台（vite dev server + chromium-headless-shell + page.route 契约桩），
//     加载 9 路 camera 的 episode，点播放后连续采 10s 的主线程长任务。
//   - 口径：PerformanceObserver({ entryTypes: ['longtask'] }) 只报**主线程**上 >50ms 的
//     任务。同时统计 AnnotationPage 每次提交，验证播放头独立 store 后整页提交 <150/10s。
//     媒体解码在别的线程，不计入长任务；视频与播放头均须推进，避免空转通过。
//   - 阈值 ≤5 个/10s 来自整改文档 P0-4 验收判据 4。文档同时写明**先做本地基线记录，
//     CI 门禁待 P1-9**（CI browser 作业落地后再按基线修订阈值），所以本脚本默认
//     「记录并打印，超阈值时非零退出」；无头环境波动大时可加 --record-only 只记录不门禁。
//   - 媒体：page.route 以 Range 分片提供一段 12s、64×64、10fps 的纯色 H.264（约 3KB，
//     内嵌 base64，不依赖本机 ffmpeg）。本机/CI 没有真实 episode 视频，但 <video> 解码、
//     rAF 主时钟、按 ~15Hz 回报与播放头子组件提交都是真实浏览器行为；采集窗口 10s < 视频
//     12s，不会因播放完毕提前退出循环。分辨率刻意取小，让测量聚焦 JS 主线程开销
//     （评审报告里的 9~11 路相机场景，瓶颈是每帧重渲染而非解码）。
//   - 判别力：若播放没有真正开始（按钮仍是「播放」或 video.currentTime 不前进），脚本以
//     退出码 2 失败，不允许「没播也算 0 个长任务」的空转通过。
//
// 运行：cd web && node smoke_annotation_longtask.mjs [--record-only]
// 退出码：0＝记录完成且在阈值内；1＝超阈值；2＝环境/桩未能让播放真正开始（用例无效）。

import { chromium } from 'playwright-core';
import { createServer } from 'vite';

const kRecordOnly = process.argv.includes('--record-only');
const kMaxLongTasks = 5;      // P0-4 判据 4：10s 窗口内主线程 longtask 预算
const kMaxShellCommits = 150; // 严格小于；只统计工作台根组件，叶子订阅更新不计入
const kPlayWindowMs = 10_000; // 采集窗口（文档口径：播放 10s）
const kCameraCount = 9;       // 多路相机（评审报告实测 9~11 路）

const kProject = '1'.repeat(32);
const kUser = '2'.repeat(32);
const kSource = '3'.repeat(32);
const kPreview = '4'.repeat(32);
const kBlobPreviewIndex = 'a'.repeat(32);

// 12s 纯色 H.264（无音轨）：ffmpeg -f lavfi -i color=... -c:v libx264 -profile:v baseline
// -level 3.0 -movflags +faststart -an。无音轨 + muted 让无头浏览器无需手势策略豁免。
const kMediaMp4Base64 = `
AAAAIGZ0eXBpc29tAAACAGlzb21pc28yYXZjMW1wNDEAAAUEbW9vdgAAAGxtdmhkAAAAAAAAAAAAAAAAAAAD6AAALuAAAQAA
AQAAAAAAAAAAAAAAAAEAAAAAAAAAAAAAAAAAAAABAAAAAAAAAAAAAAAAAABAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAA
AAAAAgAABC50cmFrAAAAXHRraGQAAAADAAAAAAAAAAAAAAABAAAAAAAALuAAAAAAAAAAAAAAAAAAAAAAAAEAAAAAAAAAAAAA
AAAAAAABAAAAAAAAAAAAAAAAAABAAAAAAEAAAABAAAAAAAAkZWR0cwAAABxlbHN0AAAAAAAAAAEAAC7gAAAAAAABAAAAAAOm
bWRpYQAAACBtZGhkAAAAAAAAAAAAAAAAAAAoAAAB4ABVxAAAAAAALWhkbHIAAAAAAAAAAHZpZGUAAAAAAAAAAAAAAABWaWRl
b0hhbmRsZXIAAAADUW1pbmYAAAAUdm1oZAAAAAEAAAAAAAAAAAAAACRkaW5mAAAAHGRyZWYAAAAAAAAAAQAAAAx1cmwgAAAA
AQAAAxFzdGJsAAAAuXN0c2QAAAAAAAAAAQAAAKlhdmMxAAAAAAAAAAEAAAAAAAAAAAAAAAAAAAAAAEAAQABIAAAASAAAAAAA
AAABFUxhdmM2MC4zMS4xMDIgbGlieDI2NAAAAAAAAAAAAAAAGP//AAAAL2F2Y0MBQsAe/+EAF2dCwB7ZBCbARAAAAwAEAAAD
AFA8WLkgAQAFaMuDyyAAAAAQcGFzcAAAAAEAAAABAAAAFGJ0cnQAAAAAAAAE1AAABNQAAAAYc3R0cwAAAAAAAAABAAAAeAAA
BAAAAAAUc3RzcwAAAAAAAAABAAAAAQAAABxzdHNjAAAAAAAAAAEAAAABAAAAeAAAAAEAAAH0c3RzegAAAAAAAAAAAAAAeAAA
ApgAAAAKAAAACgAAAAoAAAAKAAAACgAAAAoAAAAKAAAACgAAAAoAAAAKAAAACgAAAAoAAAAKAAAACgAAAAoAAAAKAAAACgAA
AAoAAAAKAAAACgAAAAoAAAAKAAAACgAAAAoAAAAKAAAACgAAAAoAAAAKAAAACgAAAAoAAAAKAAAACgAAAAoAAAAKAAAACgAA
AAoAAAAKAAAACgAAAAoAAAAKAAAACgAAAAoAAAAKAAAACgAAAAoAAAAKAAAACgAAAAoAAAAKAAAACgAAAAoAAAAKAAAACgAA
AAoAAAAKAAAACgAAAAoAAAAKAAAACgAAAAoAAAAKAAAACgAAAAoAAAAKAAAACgAAAAoAAAAKAAAACgAAAAoAAAAKAAAACgAA
AAoAAAAKAAAACgAAAAoAAAAKAAAACgAAAAoAAAAKAAAACgAAAAoAAAAKAAAACgAAAAoAAAAKAAAACgAAAAoAAAAKAAAACgAA
AAoAAAAKAAAACgAAAAoAAAAKAAAACgAAAAoAAAAKAAAACgAAAAoAAAAKAAAACgAAAAoAAAAKAAAACgAAAAoAAAAKAAAACgAA
AAoAAAAKAAAACgAAAAoAAAAKAAAACgAAAAoAAAAKAAAACgAAAAoAAAAKAAAACgAAABRzdGNvAAAAAAAAAAEAAAU0AAAAYnVk
dGEAAABabWV0YQAAAAAAAAAhaGRscgAAAAAAAAAAbWRpcmFwcGwAAAAAAAAAAAAAAAAtaWxzdAAAACWpdG9vAAAAHWRhdGEA
AAABAAAAAExhdmY2MC4xNi4xMDAAAAAIZnJlZQAAB0ZtZGF0AAACcQYF//9t3EXpvebZSLeWLNgg2SPu73gyNjQgLSBjb3Jl
IDE2NCByMzEwOCAzMWUxOWY5IC0gSC4yNjQvTVBFRy00IEFWQyBjb2RlYyAtIENvcHlsZWZ0IDIwMDMtMjAyMyAtIGh0dHA6
Ly93d3cudmlkZW9sYW4ub3JnL3gyNjQuaHRtbCAtIG9wdGlvbnM6IGNhYmFjPTAgcmVmPTMgZGVibG9jaz0xOjA6MCBhbmFs
eXNlPTB4MToweDExMSBtZT1oZXggc3VibWU9NyBwc3k9MSBwc3lfcmQ9MS4wMDowLjAwIG1peGVkX3JlZj0xIG1lX3Jhbmdl
PTE2IGNocm9tYV9tZT0xIHRyZWxsaXM9MSA4eDhkY3Q9MCBjcW09MCBkZWFkem9uZT0yMSwxMSBmYXN0X3Bza2lwPTEgY2hy
b21hX3FwX29mZnNldD0tMiB0aHJlYWRzPTIgbG9va2FoZWFkX3RocmVhZHM9MSBzbGljZWRfdGhyZWFkcz0wIG5yPTAgZGVj
aW1hdGU9MSBpbnRlcmxhY2VkPTAgYmx1cmF5X2NvbXBhdD0wIGNvbnN0cmFpbmVkX2ludHJhPTAgYmZyYW1lcz0wIHdlaWdo
dHA9MCBrZXlpbnQ9MjUwIGtleWludF9taW49MTAgc2NlbmVjdXQ9NDAgaW50cmFfcmVmcmVzaD0wIHJjX2xvb2thaGVhZD00
MCByYz1jcmYgbWJ0cmVlPTEgY3JmPTIzLjAgcWNvbXA9MC42MCBxcG1pbj0wIHFwbWF4PTY5IHFwc3RlcD00IGlwX3JhdGlv
PTEuNDAgYXE9MToxLjAwAIAAAAAfZYiED/EYoAAq+xwABBMjgACCDJycnXXXXXXXXXXXXgAAAAZBmjgf4RgAAAAGQZpUB/hG
AAAABkGaYD/CMAAAAAZBmoA/wjAAAAAGQZqgP8IwAAAABkGawD/CMAAAAAZBmuA/wjAAAAAGQZsAP8IwAAAABkGbID/CMAAA
AAZBm0A/wjAAAAAGQZtgP8IwAAAABkGbgD/CMAAAAAZBm6A/wjAAAAAGQZvAP8IwAAAABkGb4D/CMAAAAAZBmgA/wjAAAAAG
QZogP8IwAAAABkGaQD/CMAAAAAZBmmA/wjAAAAAGQZqAP8IwAAAABkGaoD/CMAAAAAZBmsA/wjAAAAAGQZrgP8IwAAAABkGb
AD/CMAAAAAZBmyA/wjAAAAAGQZtAP8IwAAAABkGbYD/CMAAAAAZBm4A/wjAAAAAGQZugP8IwAAAABkGbwD/CMAAAAAZBm+A/
wjAAAAAGQZoAP8IwAAAABkGaID/CMAAAAAZBmkA/wjAAAAAGQZpgP8IwAAAABkGagD/CMAAAAAZBmqA/wjAAAAAGQZrAP8Iw
AAAABkGa4D/CMAAAAAZBmwA/wjAAAAAGQZsgP8IwAAAABkGbQD/CMAAAAAZBm2A/wjAAAAAGQZuAP8IwAAAABkGboD/CMAAA
AAZBm8A/wjAAAAAGQZvgP8IwAAAABkGaAD/CMAAAAAZBmiA/wjAAAAAGQZpAP8IwAAAABkGaYD/CMAAAAAZBmoA/wjAAAAAG
QZqgP8IwAAAABkGawD/CMAAAAAZBmuA/wjAAAAAGQZsAP8IwAAAABkGbID/CMAAAAAZBm0A/wjAAAAAGQZtgP8IwAAAABkGb
gD/CMAAAAAZBm6A/wjAAAAAGQZvAP8IwAAAABkGb4D/CMAAAAAZBmgA/wjAAAAAGQZogP8IwAAAABkGaQD/CMAAAAAZBmmA/
wjAAAAAGQZqAP8IwAAAABkGaoD/CMAAAAAZBmsA/wjAAAAAGQZrgP8IwAAAABkGbAD/CMAAAAAZBmyA/wjAAAAAGQZtAP8Iw
AAAABkGbYD/CMAAAAAZBm4A/wjAAAAAGQZugP8IwAAAABkGbwD/CMAAAAAZBm+A/wjAAAAAGQZoAP8IwAAAABkGaID/CMAAA
AAZBmkA/wjAAAAAGQZpgP8IwAAAABkGagD/CMAAAAAZBmqA/wjAAAAAGQZrAP8IwAAAABkGa4D/CMAAAAAZBmwA/wjAAAAAG
QZsgP8IwAAAABkGbQD/CMAAAAAZBm2A/wjAAAAAGQZuAP8IwAAAABkGboD/CMAAAAAZBm8A/wjAAAAAGQZvgP8IwAAAABkGa
AD/CMAAAAAZBmiA/wjAAAAAGQZpAP8IwAAAABkGaYD/CMAAAAAZBmoA/wjAAAAAGQZqgP8IwAAAABkGawD/CMAAAAAZBmuA/
wjAAAAAGQZsAP8IwAAAABkGbID/CMAAAAAZBm0A/wjAAAAAGQZtgP8IwAAAABkGbgD/CMAAAAAZBm6A/wjAAAAAGQZvAP8Iw
AAAABkGb4D/CMAAAAAZBmgA/wjAAAAAGQZogP8IwAAAABkGaQD/CMAAAAAZBmmA/wjAAAAAGQZqAP8IwAAAABkGaoD/CMAAA
AAZBmsA7wjAAAAAGQZrgN8Iw
`.replace(/\s+/g, '');

const vCameraNames = Array.from({ length: kCameraCount }, (_unused, nIndex) => `cam_${nIndex}`);
const nDurationUs = 12_000_000;
const vFrameTimestampsUs = Array.from({ length: 120 }, (_unused, nIndex) => nIndex * 100_000);
const vCamerasMap = Object.fromEntries(vCameraNames.map((strName) => [strName, `${strName}.mp4`]));
const vCameraDurationsUs = Object.fromEntries(vCameraNames.map((strName) => [strName, nDurationUs]));

// 事件密度：60 个区间事件铺满 12s（3 个标签 → 多条轨道），覆盖播放时的时间轴载荷。
const vDraftEvents = Array.from({ length: 60 }, (_unused, nIndex) => {
  const nStartUs = nIndex * 180_000;
  return {
    event_id: `ev-${String(nIndex).padStart(3, '0')}`,
    kind: 'interval',
    label_id: `L${(nIndex % 3) + 1}`,
    start_us: nStartUs,
    end_us: nStartUs + 120_000,
  };
});

const vUnexpectedRoutes = [];
const vPageErrors = [];

async function attachStub(page) {
  await page.route('**/v1/**', async (route) => {
    const request = route.request();
    const url = new URL(request.url());
    const strPath = url.pathname;
    const strMethod = request.method();
    const json = (jsBody, nStatus = 200) =>
      route.fulfill({ status: nStatus, contentType: 'application/json', body: JSON.stringify(jsBody) });

    if (strPath.startsWith('/v1/auth/')) {
      return json({
        user: { id: kUser, username: 'bench', display_name: '基准测试' },
        projects: [{ project_id: kProject, name: '基准项目', can_write: true }],
        current_project_id: kProject, csrf_token: 'csrf-bench',
        expires_at: new Date(Date.now() + 900_000).toISOString(),
      });
    }
    if (strPath === '/v1/packages' && strMethod === 'GET') return json({ items: [], next_cursor: null });
    if (strPath === '/v1/quality/capability') return json({ enabled: false, command_version: 7 });
    if (strPath === `/v1/packages/${kSource}/versions/1/annotation/preview`) {
      return json({ schema_version: 1, package_id: kSource, version: 1, source_version: 1,
        cameras: vCameraNames, episodes: [{ episode_index: 0, frame_count: vFrameTimestampsUs.length,
          duration_us: nDurationUs, cameras: vCamerasMap, camera_durations_us: vCameraDurationsUs }] });
    }
    if (strPath === `/v1/packages/${kSource}/versions/1/annotation/episodes/0/preview`) {
      return json({ package_id: kSource, version: 1, source_version: 1,
        episode: { episode_index: 0, frame_timestamps_us: vFrameTimestampsUs } });
    }
    if (/^\/v1\/packages\/[^/]+\/versions\/(\d+)\/annotation$/.test(strPath) && strMethod === 'GET') {
      return json({
        enabled: true, package_id: kSource, version: 1, source_version: 1, latest_version: 1,
        can_edit: true,
        preparation: { state: 'READY', progress: 100, preview_package_id: kPreview,
                       preview_version: 1, index_blob_id: kBlobPreviewIndex },
      });
    }
    if (/^\/v1\/packages\/[^/]+\/versions\/(\d+)\/annotation\/episodes\/\d+$/.test(strPath) &&
        strMethod === 'GET') {
      return json({ package_id: kSource, version: 1, episode_index: 0, published_version: 0,
                    lease: {}, episode: null, events: [] });
    }
    if (strPath === '/v1/annotation-labels' && strMethod === 'GET') {
      return json({ revision: 1, labels: [
        { label_id: 'L1', name: '抓起', color: '#0069d8', active: true },
        { label_id: 'L2', name: '放下', color: '#c0392b', active: true },
        { label_id: 'L3', name: '移动', color: '#0f8a5f', active: true },
      ] });
    }
    if (strPath === `/v1/packages/${kSource}/annotation/episodes/0/reviews` && strMethod === 'GET') {
      return json({ items: [], next_cursor: null });
    }
    if (strPath.endsWith('/claim') && strMethod === 'POST') {
      return json({
        lease_token: 'lease-bench', expires_at: new Date(Date.now() + 900_000).toISOString(),
        lease_remaining_ms: 900_000, draft_revision: 0, episode_published_version: 0,
        episode: null, draft: vDraftEvents,
      });
    }
    if (strPath.endsWith('/claim') && strMethod === 'DELETE') return route.fulfill({ status: 204, body: '' });
    if (strPath.endsWith('/claim/renew') && strMethod === 'POST') {
      return json({ expires_at: new Date(Date.now() + 900_000).toISOString(), lease_remaining_ms: 900_000 });
    }
    if (/\/draft$/.test(strPath) && strMethod === 'PUT') {
      return json({ draft_revision: 1, saved_at: new Date().toISOString() });
    }
    const mBlob = /^\/v1\/blobs\/([^/]+)$/.exec(strPath);
    if (mBlob !== null && strMethod === 'GET') {
      if (mBlob[1] === kBlobPreviewIndex) {
        return json({
          schema_version: 1,
          cameras: vCameraNames,
          episodes: [{
            episode_index: 0, frame_count: vFrameTimestampsUs.length, duration_us: nDurationUs,
            frame_timestamps_us: vFrameTimestampsUs, cameras: vCamerasMap,
            camera_durations_us: vCameraDurationsUs,
          }],
        });
      }
      return json({});
    }
    // 媒体流：<video src> 直接取流，浏览器会带 Range 头；按片返回 206，解码是真实行为。
    if (/^\/v1\/annotation-previews\//.test(strPath) && strMethod === 'GET') {
      const bufMedia = Buffer.from(kMediaMp4Base64, 'base64');
      const strRange = request.headers()['range'] ?? '';
      const mRange = /bytes=(\d*)-(\d*)/.exec(strRange);
      let nStart = mRange !== null && mRange[1] !== '' ? Number(mRange[1]) : 0;
      let nEnd = mRange !== null && mRange[2] !== '' ? Number(mRange[2]) : bufMedia.length - 1;
      nStart = Math.max(0, Math.min(nStart, bufMedia.length - 1));
      nEnd = Math.max(nStart, Math.min(nEnd, bufMedia.length - 1));
      const bRange = mRange !== null;
      return route.fulfill({
        status: bRange ? 206 : 200,
        headers: {
          'Content-Type': 'video/mp4',
          'Accept-Ranges': 'bytes',
          ...(bRange ? { 'Content-Range': `bytes ${nStart}-${nEnd}/${bufMedia.length}` } : {}),
        },
        body: bufMedia.subarray(nStart, nEnd + 1),
      });
    }
    vUnexpectedRoutes.push(`${strMethod} ${strPath}`);
    return json({ error: { code: 'unexpected_route', message: strPath } }, 404);
  });
}

async function main() {
  // 计数钩子只存在于本脚本的 Vite transform 中，不进入产品代码与生产 bundle。
  let bInstrumented = false;
  const server = await createServer({
    plugins: [{
      name: 'annotation-shell-commit-probe', enforce: 'pre',
      transform(strCode, strId) {
        if (!strId.replaceAll('\\', '/').endsWith('/src/pages/Annotation.tsx')) return null;
        const strAnchor = '  const {\n    quality, leaseToken, clearLease,';
        if (strCode.split(strAnchor).length !== 2) throw new Error('工作台计数注入锚点已变化');
        bInstrumented = true;
        return 'import { useLayoutEffect as useShellCommitProbe } from "react";\n' +
          strCode.replace(strAnchor, '  useShellCommitProbe(() => {\n' +
            '    const probe = window as unknown as { __shellCommits?: number };\n' +
            '    probe.__shellCommits = (probe.__shellCommits ?? 0) + 1;\n' +
            '  });\n' + strAnchor);
      },
    }],
    server: { host: '127.0.0.1', port: 0 }, logLevel: 'error',
  });
  await server.listen();
  const nPort = server.httpServer.address().port;
  const browser = await chromium.launch({ channel: 'chromium-headless-shell', args: ['--no-sandbox'] });
  try {
    const page = await browser.newPage({ viewport: { width: 1440, height: 900 } });
    await attachStub(page);
    page.on('pageerror', (errPage) => vPageErrors.push(String(errPage)));
    await page.context().addCookies([{ name: 'sp_web_session', value: 'bench-session',
      url: `http://127.0.0.1:${nPort}`, httpOnly: true, sameSite: 'Strict' }]);

    await page.goto(`http://127.0.0.1:${nPort}/#/annotation/${kSource}/1/0`);
    // 工作台自动领取编辑权；草稿事件出现才证明时间轴有真实渲染载荷。
    await page.locator('[role="listbox"][aria-label="事件列表"] [role="option"]').first()
      .waitFor({ timeout: 15_000 });

    // 9 路视频全部解码到有当前帧（readyState ≥ 2）才开播，避免把加载等待算进采集窗口。
    await page.waitForFunction((nExpect) => {
      const vVideos = [...document.querySelectorAll('.cam video')];
      return vVideos.length === nExpect && vVideos.every((el) => el.readyState >= 2);
    }, kCameraCount, { timeout: 30_000 });

    const jsStart = await page.evaluate(() => {
      const vVideos = [...document.querySelectorAll('.cam video')];
      const elPlayhead = document.querySelector('.timeline-ruler .playhead');
      return {
        nStartSec: vVideos.length === 0 ? -1 : Math.max(...vVideos.map((el) => el.currentTime)),
        strPlayhead: elPlayhead?.style.transform ?? '',
        nShellCommits: window.__shellCommits ?? 0,
      };
    });
    const nStartSec = jsStart.nStartSec;
    if (nStartSec < 0) throw new Error('工作台没有渲染任何 <video>（相机路数为 0，桩可能未生效）');
    if (!bInstrumented || jsStart.nShellCommits < 1) throw new Error('工作台提交计数探针未生效');

    // 采集器：只统计**主线程** longtask（>50ms）。注册在开播之前，窗口内的事件全部计入。
    await page.evaluate(() => {
      window.__longTasks = [];
      const observer = new PerformanceObserver((list) => {
        for (const entry of list.getEntries()) {
          window.__longTasks.push({ nMs: Math.round(entry.duration), nStart: Math.round(entry.startTime) });
        }
      });
      observer.observe({ entryTypes: ['longtask'] });
      window.__longTaskObserver = observer;
    });

    const locPlay = page.getByRole('button', { name: '播放', exact: true });
    await locPlay.click();
    await page.waitForFunction(() => {
      const el = document.querySelector('.cam-controls button.primary');
      return el !== null && el.textContent.trim() === '暂停';
    }, null, { timeout: 10_000 });

    await page.waitForTimeout(kPlayWindowMs);

    const jsResult = await page.evaluate(() => {
      const vVideos = [...document.querySelectorAll('.cam video')];
      return {
        longTasks: window.__longTasks ?? [],
        nVideos: vVideos.length,
        nMaxCurrentSec: vVideos.length === 0 ? 0 : Math.max(...vVideos.map((el) => el.currentTime)),
        bPlaying: (document.querySelector('.cam-controls button.primary')?.textContent ?? '').trim() === '暂停',
        strPlayhead: document.querySelector('.timeline-ruler .playhead')?.style.transform ?? '',
        nShellCommits: window.__shellCommits ?? 0,
      };
    });

    // ---- 判别力前置：播放必须真的发生过，否则 longtask 数没有意义 ----
    const nAdvancedSec = jsResult.nMaxCurrentSec - nStartSec;
    if (!jsResult.bPlaying || jsResult.nVideos !== kCameraCount || nAdvancedSec < 3) {
      throw new Error(
        `播放未真正开始，判据无效：nVideos=${jsResult.nVideos}（期望 ${kCameraCount}）` +
        `、按钮=${jsResult.bPlaying ? '暂停' : '播放'}、` +
        `video.currentTime 前进 ${nAdvancedSec.toFixed(2)}s（期望 ≥3s）`);
    }
    // 只解码而没有播放头更新，不构成本判据的有效负载。
    if (jsResult.strPlayhead === jsStart.strPlayhead || jsResult.strPlayhead === '') {
      throw new Error(
        `播放期间播放头未更新，未覆盖主时钟与叶子订阅路径：` +
        `开始「${jsStart.strPlayhead}」结束「${jsResult.strPlayhead}」`);
    }

    const nLongTasks = jsResult.longTasks.length;
    const vDurations = jsResult.longTasks.map((lt) => lt.nMs);
    const nWorstMs = vDurations.length === 0 ? 0 : Math.max(...vDurations);
    const nShellCommits = jsResult.nShellCommits - jsStart.nShellCommits;
    const bOver = nLongTasks > kMaxLongTasks || nShellCommits >= kMaxShellCommits;

    console.log(`P0-4 判据 4 长任务基线：${kCameraCount} 路相机，播放 ${kPlayWindowMs / 1000}s 窗口`);
    console.log(`  video.currentTime：${nStartSec.toFixed(2)}s → ${jsResult.nMaxCurrentSec.toFixed(2)}s（播放真实发生）`);
    console.log(`  播放头：${jsStart.strPlayhead} → ${jsResult.strPlayhead}（播放头订阅更新真实发生）`);
    console.log(`  工作台根组件提交：${nShellCommits}（阈值 <${kMaxShellCommits}/10s）`);
    console.log(`  longtask 数量：${nLongTasks}（阈值 ≤${kMaxLongTasks}，主线程 >50ms）`);
    console.log(`  各条时长(ms)：${vDurations.length === 0 ? '无' : vDurations.join(', ')}`);
    if (vDurations.length > 0) console.log(`  最长一条：${nWorstMs}ms`);
    console.log(`  未覆盖的请求：${vUnexpectedRoutes.length === 0 ? '无' : vUnexpectedRoutes.slice(0, 6).join(' | ')}`);

    if (vUnexpectedRoutes.length > 0) throw new Error(`桩未覆盖的请求：${vUnexpectedRoutes.slice(0, 6).join(' | ')}`);
    if (vPageErrors.length > 0) throw new Error(`页面未捕获异常：${vPageErrors.slice(0, 4).join(' | ')}`);

    if (bOver) {
      console.error(`FAIL 长任务 ${nLongTasks}/${kMaxLongTasks}、根组件提交 ${nShellCommits}/<${kMaxShellCommits}（10s 窗口）；` +
        '如判定为无头环境噪声，请附基线数据后按整改文档把判据降级为「记录不门禁」');
      if (!kRecordOnly) process.exitCode = 1;
      else console.log('（--record-only：只记录，不过门禁）');
    } else {
      console.log(`PASS 长任务 ${nLongTasks} 个 ≤${kMaxLongTasks}、根组件提交 ${nShellCommits} <${kMaxShellCommits}`);
    }
  } finally {
    await browser.close();
    await server.close();
  }
}

await main();
