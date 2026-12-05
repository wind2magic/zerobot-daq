// 像素级视觉回归：真实 Chromium 截图 → Python/Pillow 逐像素比较。
//
// 矩阵：包列表 / 包详情（含标注入口面板）/ 标注入口 / 审核台
//       × 390 / 720 / 1024 / 1440 × light / dark = 32 个状态。
//
// 与 smoke_visual_layout.mjs 的分工：那个测的是"几何与列集"（1px 容差、矩形断言），
// 这个测的是"看起来有没有变"（配色、边距、圆角、阴影、主题适配等像素级回归）。
//
// 关键设计：
//   - 截图只取首屏视口（不 fullPage）：尺寸有界，基线可复现，也避免长列表把基线撑大；
//   - 动效全部关闭、等字体加载、滚动归零，再截图；
//   - 动态内容遮罩：32 位 ID、ISO 时间、实时计数、浏览器能力标签、状态提示文字等，
//     用洋红方块盖住（基线/当前都盖，位置由元素几何算出，并裁剪到滚动容器内）；
//   - 基线与当前图都缩放到最大宽度 720 后再比：既控制基线体积，也避免把
//     "字体亚像素抖动"当成回归（几何 1px 回归交给 smoke_visual_layout.mjs）；
//   - 基线存 PNG（Pillow optimize），但先缩放到宽 ≤720、再按固定档位 posterize
//     （每通道 16 档）：固定映射对同一输入永远给出同一输出，基线体积也从 ~3.1 MiB
//     （无损 RGB）压到 ~1.1 MiB；比较容差 16 足以吸收半个档位（≈8.5）的量化误差；
//   - 阈值两道：全局差异像素占比 > 0.2%，或"局部强变化"（单通道 > 48 且占比 > 0.02%）。
//
// 用法（在 web/ 下）：
//   node smoke_visual_pixels.mjs --update    生成/更新基线（web/test_fixtures/visual_pixels/）
//   node smoke_visual_pixels.mjs             与基线比较；缺基线 exit 2，像素超阈值 exit 1
// 选项：--scenario=<packages|package-detail|annotation-entry|review-queue>
//       --width=<390|720|1024|1440> --theme=<light|dark>
//       --threshold-ratio=<0.002> --threshold-channel=<16> --verbose --json=<path>
//
// 环境要求：Chromium（playwright-core 自带的 chromium-headless-shell 即可）、
//           python3 + Pillow（本机 10.2.0）。缺 Pillow 时 exit 2 并给出安装提示。

import { existsSync, mkdirSync, mkdtempSync, rmSync, writeFileSync } from 'node:fs';
import { tmpdir } from 'node:os';
import { join } from 'node:path';
import { fileURLToPath } from 'node:url';
import { spawnSync } from 'node:child_process';
import { chromium } from 'playwright-core';
import { createServer } from 'vite';

const kWebRoot = fileURLToPath(new URL('.', import.meta.url));
const kBaselineDir = fileURLToPath(new URL('./test_fixtures/visual_pixels/', import.meta.url));
const kMaxWidth = 720;              // 基线存储/比较宽度上限（体积 vs. 灵敏度）
// 每通道固定量化到 16 档（步长 17）。用"固定映射"而不是自适应调色板：
// 自适应调色板由图像内容决定，同一张图重算时个别像素会落到不同调色板项（实测可达
// 100/255 的差），既会让"没变化的页面"误报，也会让比较噪声不可控。固定档位对同一
// 输入永远得到同一输出，格式带来的误差上限是半个步长（≈8.5），因此比较容差可取 12。
const kPosterizeLevels = 16;

const kArgUpdate = process.argv.includes('--update');
const kArgScenario = process.argv.find((s) => s.startsWith('--scenario='))?.slice('--scenario='.length);
const kArgWidth = Number(process.argv.find((s) => s.startsWith('--width='))?.slice('--width='.length));
const kArgTheme = process.argv.find((s) => s.startsWith('--theme='))?.slice('--theme='.length);
const kArgRatio = Number(process.argv.find((s) => s.startsWith('--threshold-ratio='))?.slice('--threshold-ratio='.length));
const kArgChannel = Number(process.argv.find((s) => s.startsWith('--threshold-channel='))?.slice('--threshold-channel='.length));
const kArgJson = process.argv.find((s) => s.startsWith('--json='))?.slice('--json='.length);
const kArgKeepRaw = process.argv.find((s) => s.startsWith('--keep-raw='))?.slice('--keep-raw='.length);
const kVerbose = process.argv.includes('--verbose');

const kChannelTolerance = Number.isFinite(kArgChannel) ? kArgChannel : 16;
const kMaxDiffRatio = Number.isFinite(kArgRatio) ? kArgRatio : 0.002;
// 局部强变化：小面积但色差极大（如按钮从蓝变红），占比 0.02% 以上即算回归。
const kLocalDiffRatio = Math.min(kMaxDiffRatio, 0.0002);
const kLocalChannel = 48;

const kProject = '1'.repeat(32);
const kUser = '2'.repeat(32);
const kPkgRaw = '3'.repeat(32);
const kPkgDerived = '4'.repeat(32);
const kBlob = 'a'.repeat(32);
const kDigest = 'b'.repeat(64);

// ---------------------------------------------------------------------------
// 契约桩：固定 fixture，保证除"被遮罩的动态值"外页面内容完全确定。
// ---------------------------------------------------------------------------
const vPackages = [
  { package_id: kPkgRaw, name: '仓库采集 0921', kind: 'raw', version: 3, latest_version: 3,
    entry_count: 128, device: 'ur5e-01', task: 'pick-and-place',
    captured_at: '2026-09-21T08:15:00Z', published_at: '2026-09-21T09:00:00Z',
    state: 'PUBLISHED', tags: { scene: 'warehouse', operator: 'li' } },
  { package_id: kPkgDerived, name: 'LeRobot v3 转换集', kind: 'derived', version: 2, latest_version: 2,
    entry_count: 64, device: 'ur5e-02', task: 'fold',
    captured_at: '2026-09-22T10:05:00Z', published_at: '2026-09-22T11:30:00Z',
    state: 'PUBLISHED', tags: { converted_by: 'hdf5-to-lerobot-v3' } },
];

async function attachStub(page) {
  await page.route('**/v1/**', async (route) => {
    const request = route.request();
    const url = new URL(request.url());
    const strPath = url.pathname;
    const strMethod = request.method();
    const json = (jsBody, nStatus = 200) => route.fulfill({
      status: nStatus, contentType: 'application/json', body: JSON.stringify(jsBody),
    });
    if (strPath.startsWith('/v1/auth/')) {
      return json({
        user: { id: kUser, username: 'tester', display_name: '测试员', admin: false },
        projects: [{
          project_id: kProject, name: '测试项目', can_write: true,
          permissions: ['data.read', 'data.manage', 'data.convert', 'annotation.edit',
            'quality.review'],
        }],
        current_project_id: kProject, csrf_token: 'csrf-pixels',
        expires_at: new Date(Date.now() + 900_000).toISOString(),
      });
    }
    if (strPath === '/v1/quality/capability') return json({ enabled: false, command_version: 7 });
    // 侧栏/顶栏挂载时会探测采集任务能力；本冒烟不测该功能，回 enabled:false 即可。
    if (strPath === '/v1/collection-tasks/capability' && strMethod === 'GET') {
      return json({ enabled: false });
    }
    if (strPath === '/v1/packages' && strMethod === 'GET') {
      return json({ items: vPackages, next_cursor: null });
    }
    let m = /^\/v1\/packages\/([^/]+)\/versions\/(\d+)$/.exec(strPath);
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
      return json({ revision: 1, labels: [{ label_id: 'L1', name: '抓起', color: '#0069d8', active: true }] });
    }
    if (strPath === '/v1/summary') {
      return json({ packages: 2, versions: 4, bytes: 1024, conversions: 0, uploads: 0 });
    }
    if (strPath.startsWith('/v1/blobs/')) {
      return json({ schema_version: 1, cameras: [], episodes: [{ episode_index: 0 }] });
    }
    return json({ error: { code: 'unexpected_route', message: `${strMethod} ${strPath}` } }, 404);
  });
}

// ---------------------------------------------------------------------------
// 页面矩阵：prepare 负责等到"数据已渲染、面板已展开"的稳定状态。
// ---------------------------------------------------------------------------
const kPages = [
  {
    id: 'packages',
    hash: '/packages',
    prepare: async (page) => {
      await page.locator('table.package-table tbody tr').first().waitFor({ timeout: 25_000 });
    },
  },
  {
    id: 'package-detail',
    hash: `/package/${kPkgRaw}`,
    prepare: async (page) => {
      await page.locator('.timeline').waitFor({ timeout: 25_000 });
      // 展开版本的标注入口面板（真实点击路径，不是伪造 DOM）
      await page.locator('.timeline-head')
        .getByRole('button', { name: '标注', exact: true }).first().click();
      await page.locator('.annotation-entry').waitFor({ timeout: 10_000 });
      await page.locator('.annotation-entry').getByRole('button', { name: '进入标注工作台' })
        .first().waitFor({ timeout: 10_000 });
    },
  },
  {
    id: 'annotation-entry',
    hash: '/annotation',
    prepare: async (page) => {
      await page.locator('table.queue-table tbody tr').first().waitFor({ timeout: 25_000 });
    },
  },
  {
    id: 'review-queue',
    hash: `/review/${kPkgRaw}/1`,
    prepare: async (page) => {
      await page.locator('.review-row').first().waitFor({ timeout: 25_000 });
    },
  },
];

// 390 用手机高度，其余统一 900；宽高固定才能让像素基线可复现。
const kViewports = [
  { width: 390, height: 844, mobile: true },
  { width: 720, height: 900, mobile: false },
  { width: 1024, height: 800, mobile: false },
  { width: 1440, height: 900, mobile: false },
];

// 动态内容遮罩：ID/SHA、时间、实时计数、浏览器能力标签、会话用户名、状态提示正文。
// 遮罩是"洋红实心块"，基线/当前都盖同样的位置（由元素几何算出）。
const kMaskSelectors = [
  '.mono', '.sha', 'time', '.col-time', '.col-published', '.quality-tab-count',
  '.transfer-chip', '.user-chip', '.package-sub', '[role="status"] p', '.banner .muted',
];

// 最后一道保险：整段文本就是 32 位 ID / ISO 时间时也遮住（不依赖 class 是否换了）。
const kDynamicTextPattern =
  '^(?:[0-9a-f]{32}|[0-9]{4}-[0-9]{2}-[0-9]{2}T[0-9:.]+Z?|[0-9a-f]{64})$';

async function preparePage(page, jsPage) {
  await jsPage.prepare(page);
  // 归零滚动 + 关动效 + 等字体：三者都影响像素，必须在截图前固定下来。
  await page.evaluate(() => window.scrollTo(0, 0));
  await page.addStyleTag({
    content: '*,*::before,*::after{animation:none!important;transition:none!important;'
      + 'caret-color:transparent!important;}html{scroll-behavior:auto!important;}',
  });
  await page.evaluate(() => document.fonts?.ready ?? null);
  // 入场动画被关掉后，等两帧让布局稳定（卡片原 240ms 入场不再影响像素）。
  await page.waitForTimeout(260);
  await page.evaluate(() => window.scrollTo(0, 0));

  // 像素基线只能证明“与基线相同”，不能证明基线本身没有裁切缺陷。
  // 审核台的关键操作按钮必须完整落在操作单元格内，尤其是 390px 窄屏。
  if (jsPage.id === 'review-queue') {
    const jsAction = await page.locator('.review-row td.col-actions').first().evaluate((elCell) => {
      const elButton = elCell.querySelector('button');
      if (elButton === null) return null;
      const rCell = elCell.getBoundingClientRect();
      const rButton = elButton.getBoundingClientRect();
      return {
        cellWidth: elCell.clientWidth,
        buttonWidth: rButton.width,
        clippedRight: rButton.right > rCell.right + 0.5,
        clippedLeft: rButton.left < rCell.left - 0.5,
      };
    });
    if (jsAction === null) throw new Error('审核队列缺少“打开复核”按钮');
    if (jsAction.clippedLeft || jsAction.clippedRight) {
      throw new Error(`审核队列操作按钮被单元格裁切：${JSON.stringify(jsAction)}`);
    }
  }
}

async function applyMasks(page) {
  const vBoxes = await page.evaluate(({ selectors, pattern }) => {
    const vOut = [];
    const fnClip = (jsRect) => {
      let nLeft = jsRect.left;
      let nTop = jsRect.top;
      let nRight = jsRect.right;
      let nBottom = jsRect.bottom;
      for (let elNode = jsRect.el; elNode !== null; elNode = elNode.parentElement) {
        const jsStyle = getComputedStyle(elNode);
        const bScrollX = /auto|scroll|hidden/.test(jsStyle.overflowX);
        const bScrollY = /auto|scroll|hidden/.test(jsStyle.overflowY);
        if (!bScrollX && !bScrollY) continue;
        const jsBox = elNode.getBoundingClientRect();
        nLeft = Math.max(nLeft, jsBox.left);
        nRight = Math.min(nRight, jsBox.right);
        nTop = Math.max(nTop, jsBox.top);
        nBottom = Math.min(nBottom, jsBox.bottom);
      }
      nLeft = Math.max(nLeft, 0);
      nTop = Math.max(nTop, 0);
      nRight = Math.min(nRight, innerWidth);
      nBottom = Math.min(nBottom, innerHeight);
      if (nRight - nLeft <= 0 || nBottom - nTop <= 0) return null;
      return { x: nLeft, y: nTop, w: nRight - nLeft, h: nBottom - nTop };
    };
    for (const el of document.querySelectorAll(selectors.join(','))) {
      const jsRect = el.getBoundingClientRect();
      if (jsRect.width <= 0 || jsRect.height <= 0) continue;
      if (jsRect.bottom <= 0 || jsRect.top >= innerHeight) continue;
      const jsClip = fnClip({
        el, left: jsRect.left, top: jsRect.top, right: jsRect.right, bottom: jsRect.bottom,
      });
      if (jsClip !== null) vOut.push(jsClip);
    }
    // 文本模式兜底
    const reDynamic = new RegExp(pattern);
    const elWalker = document.createTreeWalker(document.body, NodeFilter.SHOW_TEXT);
    for (let node = elWalker.nextNode(); node !== null; node = elWalker.nextNode()) {
      const strText = (node.nodeValue || '').trim();
      if (strText === '' || !reDynamic.test(strText)) continue;
      const elParent = node.parentElement;
      if (elParent === null) continue;
      const elRange = document.createRange();
      elRange.selectNodeContents(node);
      const jsRect = elRange.getBoundingClientRect();
      if (jsRect.width <= 0 || jsRect.height <= 0) continue;
      const jsClip = fnClip({
        el: elParent,
        left: jsRect.left - 1, top: jsRect.top - 1,
        right: jsRect.right + 1, bottom: jsRect.bottom + 1,
      });
      if (jsClip !== null) vOut.push(jsClip);
    }
    return vOut;
  }, { selectors: kMaskSelectors, pattern: kDynamicTextPattern });
  await page.evaluate((vRects) => {
    const elHost = document.createElement('div');
    elHost.setAttribute('data-pixel-mask', '1');
    elHost.style.cssText = 'position:fixed;left:0;top:0;right:0;bottom:0;'
      + 'pointer-events:none;z-index:2147483647;';
    for (const jsRect of vRects) {
      const elMask = document.createElement('div');
      elMask.style.cssText = `position:absolute;left:${jsRect.x}px;top:${jsRect.y}px;`
        + `width:${jsRect.w}px;height:${jsRect.h}px;background:#ff00ff;`;
      elHost.appendChild(elMask);
    }
    document.body.appendChild(elHost);
  }, vBoxes);
  return vBoxes.length;
}

async function clearMasks(page) {
  await page.evaluate(() => document.querySelector('[data-pixel-mask]')?.remove());
}

// ---------------------------------------------------------------------------
// Python/Pillow：量化基线 + 逐像素比较。脚本随运行时临时落盘（不新增仓库文件）。
// ---------------------------------------------------------------------------
const kPythonScript = String.raw`
import json
import os
import sys

from PIL import Image, ImageChops

try:
    import numpy as np
except Exception:  # pragma: no cover - 没有 numpy 时走纯 Pillow 回退
    np = None


def normalize(path, max_width, levels):
    im = Image.open(path).convert("RGB")
    w, h = im.size
    if w > max_width:
        im = im.resize((max_width, max(1, round(h * max_width / w))), Image.LANCZOS)
    step = 256 // levels
    if step > 1:
        im = im.point(lambda v: min(255, int(round(v / step)) * step))
    return im


def diff_stats(base_rgb, cur_rgb, channel_tolerance):
    if np is not None:
        a = np.asarray(base_rgb, dtype=np.int16)
        b = np.asarray(cur_rgb, dtype=np.int16)
        d = np.abs(a - b)
        per_pixel = d.max(axis=2)
        mask = per_pixel > channel_tolerance
        count = int(mask.sum())
        total = int(mask.size)
        bbox = None
        if count:
            ys, xs = np.where(mask)
            bbox = [int(xs.min()), int(ys.min()), int(xs.max()) + 1, int(ys.max()) + 1]
        return {
            "diff_pixels": count,
            "total_pixels": total,
            "ratio": (count / total) if total else 0.0,
            "max_channel": int(d.max()),
            "mean_abs": float(d.mean()),
            "bbox": bbox,
        }
    d = ImageChops.difference(base_rgb, cur_rgb)
    vPx = list(d.getdata())
    vNums = [max(p) for p in vPx]
    count = sum(1 for n in vNums if n > channel_tolerance)
    total = len(vNums)
    return {
        "diff_pixels": count,
        "total_pixels": total,
        "ratio": (count / total) if total else 0.0,
        "max_channel": max(vNums) if vNums else 0,
        "mean_abs": (sum(sum(p) for p in vPx) / (total * 3.0)) if total else 0.0,
        "bbox": None,
    }


def write_diff(base_rgb, cur_rgb, channel_tolerance, path):
    if np is not None:
        a = np.asarray(base_rgb, dtype=np.int16)
        b = np.asarray(cur_rgb, dtype=np.int16)
        mask = np.abs(a - b).max(axis=2) > channel_tolerance
        out = (np.asarray(cur_rgb, dtype=np.float32) * 0.35).astype(np.uint8)
        out[mask] = (255, 0, 0)
        Image.fromarray(out, "RGB").save(path, optimize=True)
        return
    dim = Image.blend(base_rgb, Image.new("RGB", base_rgb.size, (0, 0, 0)), 0.6)
    d = ImageChops.difference(base_rgb, cur_rgb).convert("L").point(
        lambda v: 255 if v > channel_tolerance else 0)
    dim.paste(Image.new("RGB", dim.size, (255, 0, 0)), mask=d.point(lambda v: 255 if v else 0))
    dim.save(path, optimize=True)


def run_update(job):
    results = []
    total = 0
    for state in job["states"]:
        im = normalize(state["raw"], job["max_width"], job["posterize_levels"])
        im.save(state["baseline"], optimize=True, compress_level=9)
        size = os.path.getsize(state["baseline"])
        total += size
        results.append({
            "id": state["id"], "width": im.size[0], "height": im.size[1], "bytes": size,
        })
    expected = {os.path.basename(state["baseline"]) for state in job["states"]}
    removed = []
    # 只有整批 --update 才清理过期基线；带 --scenario/--width/--theme 的局部更新
    # 绝不能删掉这次没跑到的状态。
    if job.get("prune", True) and os.path.isdir(job["baseline_dir"]):
        for name in sorted(os.listdir(job["baseline_dir"])):
            if not name.endswith(".png") or name in expected:
                continue
            os.remove(os.path.join(job["baseline_dir"], name))
            removed.append(name)
    return {"results": results, "total_bytes": total, "removed": removed, "missing": []}


def run_compare(job):
    results = []
    missing = []
    for state in job["states"]:
        if not os.path.exists(state["baseline"]):
            missing.append(os.path.basename(state["baseline"]))
            continue
        cur = normalize(state["raw"], job["max_width"], job["posterize_levels"])
        base = Image.open(state["baseline"]).convert("RGB")
        if base.size != cur.size:
            results.append({
                "id": state["id"], "error": "dimension",
                "expected": list(base.size), "actual": list(cur.size),
            })
            continue
        stats = diff_stats(base, cur, job["channel_tolerance"])
        stats["id"] = state["id"]
        stats["width"] = cur.size[0]
        stats["height"] = cur.size[1]
        stats["baseline_bytes"] = os.path.getsize(state["baseline"])
        if stats["diff_pixels"] > 0 and job.get("diff_dir"):
            write_diff(base, cur, job["channel_tolerance"],
                       os.path.join(job["diff_dir"], state["id"] + ".png"))
        results.append(stats)
    return {"results": results, "missing": missing}


def main():
    with open(sys.argv[1], "r", encoding="utf-8") as fh:
        job = json.load(fh)
    if job["mode"] == "update":
        out = run_update(job)
    else:
        out = run_compare(job)
    out["mode"] = job["mode"]
    print(json.dumps(out))
    return 0


if __name__ == "__main__":
    try:
        sys.exit(main())
    except Exception as exc:  # 让 Node 侧拿到可读原因
        print(json.dumps({"error": str(exc)}))
        sys.exit(3)
`;

function runPython(jsJob) {
  const strScript = join(jsJob.tmp_dir, 'visual_pixels_compare.py');
  writeFileSync(strScript, kPythonScript);
  const jsRun = spawnSync('python3', [strScript, jsJob.job_path], {
    encoding: 'utf8', maxBuffer: 32 * 1024 * 1024,
  });
  if (jsRun.error !== undefined && jsRun.error !== null) {
    throw new Error(`无法启动 python3：${jsRun.error.message}`);
  }
  const strOut = (jsRun.stdout ?? '').trim();
  let jsParsed = null;
  try {
    jsParsed = JSON.parse(strOut.split('\n').filter(Boolean).pop() ?? '');
  } catch {
    jsParsed = null;
  }
  if (jsParsed === null || jsParsed.error !== undefined) {
    const strDetail = jsParsed?.error ?? (jsRun.stderr ?? '').split('\n').slice(0, 4).join(' | ');
    throw new Error(`Pillow 处理失败（exit ${jsRun.status}）：${strDetail || '无输出'}`);
  }
  return jsParsed;
}

// ---------------------------------------------------------------------------
// 主流程
// ---------------------------------------------------------------------------
function parsePythonVersion() {
  const jsRun = spawnSync('python3', ['-c', 'import PIL; print(PIL.__version__)'], {
    encoding: 'utf8',
  });
  if (jsRun.status !== 0) return null;
  return (jsRun.stdout ?? '').trim();
}

async function main() {
  const strPillow = parsePythonVersion();
  if (strPillow === null) {
    console.error('缺少 Python Pillow（python3 -c "import PIL" 失败）；'
      + '本脚本用 Pillow 生成/比较 PNG 基线，请先安装：python3 -m pip install Pillow');
    process.exitCode = 2;
    return;
  }
  const vPages = kPages.filter((js) => kArgScenario === undefined || js.id === kArgScenario);
  const vWidths = kViewports.filter(
    (js) => !Number.isFinite(kArgWidth) || js.width === kArgWidth);
  const vThemes = ['light', 'dark'].filter((str) => kArgTheme === undefined || str === kArgTheme);
  if (vPages.length === 0 || vWidths.length === 0 || vThemes.length === 0) {
    console.error('没有匹配的页面/宽度/主题；检查 --scenario / --width / --theme 取值');
    process.exitCode = 2;
    return;
  }

  const vStates = [];
  for (const jsWidth of vWidths) {
    for (const strTheme of vThemes) {
      for (const jsPage of vPages) {
        vStates.push({
          id: `${jsPage.id}-${jsWidth.width}-${strTheme}`,
          page: jsPage,
          viewport: jsWidth,
          theme: strTheme,
        });
      }
    }
  }

  const strTmpDir = mkdtempSync(join(tmpdir(), 'sp-visual-pixels-'));
  // --keep-raw=<dir>：把原始截图留到指定目录（排查像素差异用；不影响基线）。
  const strRawDir = kArgKeepRaw !== undefined
    ? (mkdirSync(kArgKeepRaw, { recursive: true }), kArgKeepRaw)
    : join(strTmpDir, 'raw');
  const strDiffDir = join(strTmpDir, 'diff');
  mkdirSync(strRawDir, { recursive: true });
  mkdirSync(strDiffDir, { recursive: true });
  const vBaselines = vStates.map((js) => join(kBaselineDir, `${js.id}.png`));
  if (!kArgUpdate) {
    const vMissing = vBaselines.filter((strPath) => !existsSync(strPath));
    if (vMissing.length > 0) {
      console.error(`缺少像素基线（${vMissing.length}/${vStates.length}）：`
        + `${vMissing.slice(0, 4).map((strPath) => strPath.split('/').pop()).join(', ')}`
        + `${vMissing.length > 4 ? ' …' : ''}`);
      console.error(`先运行：node smoke_visual_pixels.mjs --update  （输出目录 ${kBaselineDir}）`);
      process.exitCode = 2;
      return;
    }
  }

  const nStart = performance.now();
  const server = await createServer({
    root: kWebRoot, server: { host: '127.0.0.1', port: 0 }, logLevel: 'error',
  });
  await server.listen();
  const strOrigin = `http://127.0.0.1:${server.httpServer.address().port}`;
  // Chromium 优先用 headless shell（与仓库其它冒烟一致），缺失时退回完整 chromium；
  // 两者都没有时按"环境不可用"处理（exit 2），不要吐一个未捕获异常。
  let browser;
  try {
    try {
      browser = await chromium.launch({ channel: 'chromium-headless-shell', args: ['--no-sandbox'] });
    } catch {
      browser = await chromium.launch({ args: ['--no-sandbox'] });
    }
  } catch (err) {
    console.error(`Chromium 不可用：${String(err && err.message ? err.message : err).split('\n')[0]}`);
    console.error('像素截图必须真实跑 Chromium；安装：npx playwright install chromium');
    await server.close();
    process.exitCode = 2;
    return;
  }
  const vErrors = [];
  try {
    console.log(`像素视觉回归：${vStates.length} 个状态 = ${vPages.length} 页 × `
      + `${vWidths.length} 宽度 × ${vThemes.length} 主题`
      + `（比较宽度 ≤ ${kMaxWidth}px，每通道 ${kPosterizeLevels} 档，`
      + `通道容差 ${kChannelTolerance}，差异像素上限 ${(kMaxDiffRatio * 100).toFixed(2)}%）`);
    // 每个（宽度, 主题）复用一个 context：换页只走 hash 路由，避免 32 次冷启动。
    for (const jsWidth of vWidths) {
      for (const strTheme of vThemes) {
        const jsCtx = jsWidth.mobile
          ? { viewport: { width: jsWidth.width, height: jsWidth.height },
              colorScheme: strTheme, isMobile: true, hasTouch: true }
          : { viewport: { width: jsWidth.width, height: jsWidth.height }, colorScheme: strTheme };
        const context = await browser.newContext(jsCtx);
        const page = await context.newPage();
        page.on('pageerror', (errPage) => vErrors.push(`${jsWidth.width}/${strTheme}: ${String(errPage)}`));
        await page.context().addCookies([{
          name: 'sp_web_session', value: 'pixels-session', url: strOrigin,
          httpOnly: true, sameSite: 'Strict',
        }]);
        await attachStub(page);
        try {
          for (const jsPage of vPages) {
            const strStateId = `${jsPage.id}-${jsWidth.width}-${strTheme}`;
            const strRaw = join(strRawDir, `${strStateId}.png`);
            const nStateStart = performance.now();
            await page.goto(`${strOrigin}/#${jsPage.hash}`, { waitUntil: 'domcontentloaded' });
            await page.waitForFunction(() => {
              const elRoot = document.getElementById('root');
              return elRoot !== null && elRoot.childElementCount > 0
                && !document.body.textContent.includes('正在恢复会话');
            }, null, { timeout: 25_000 });
            await preparePage(page, jsPage);
            const nMasks = await applyMasks(page);
            await page.screenshot({
              path: strRaw, type: 'png', animations: 'disabled', caret: 'hide',
            });
            await clearMasks(page);
            if (kVerbose) {
              console.log(`  ${strStateId}: ${Math.round(performance.now() - nStateStart)}ms，`
                + `遮罩 ${nMasks} 处`);
            }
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
  const nCaptureMs = Math.round(performance.now() - nStart);

  const jsJob = {
    mode: kArgUpdate ? 'update' : 'compare',
    max_width: kMaxWidth,
    posterize_levels: kPosterizeLevels,
    channel_tolerance: kChannelTolerance,
    max_diff_ratio: kMaxDiffRatio,
    local_diff_ratio: kLocalDiffRatio,
    local_channel: kLocalChannel,
    baseline_dir: kBaselineDir,
    // 只有"全量更新"才允许清理过期基线（见 Python run_update）
    prune: kArgScenario === undefined && !Number.isFinite(kArgWidth) && kArgTheme === undefined,
    diff_dir: kArgUpdate ? null : strDiffDir,
    states: vStates.map((js, nIndex) => ({
      id: js.id,
      raw: join(strRawDir, `${js.id}.png`),
      baseline: vBaselines[nIndex],
    })),
  };
  const strJobPath = join(strTmpDir, 'job.json');
  writeFileSync(strJobPath, JSON.stringify(jsJob));
  let jsResult;
  try {
    mkdirSync(kBaselineDir, { recursive: true });
    jsResult = runPython({ ...jsJob, job_path: strJobPath, tmp_dir: strTmpDir });
  } catch (err) {
    console.error(`像素比较失败：${err && err.message ? err.message : err}`);
    console.error(`当前截图为保留在 ${strRawDir}，可人工比对`);
    process.exitCode = 2;
    return;
  }

  if (kArgUpdate) {
    const vSorted = [...jsResult.results].sort((a, b) => b.bytes - a.bytes);
    console.log(`已写入基线：${kBaselineDir}`);
    console.log(`  状态 ${jsResult.results.length} 个，合计 ${(jsResult.total_bytes / 1024).toFixed(0)} KiB`
      + `（最大 ${(vSorted[0]?.bytes ?? 0) / 1024 | 0} KiB：${vSorted[0]?.id ?? '-'}）`);
    if (jsResult.removed.length > 0) {
      console.log(`  清理过期基线 ${jsResult.removed.length} 个：${jsResult.removed.join(', ')}`);
    }
    if (vErrors.length > 0) {
      for (const strError of vErrors) console.error(`FAIL 页面异常：${strError}`);
      process.exitCode = 1;
      return;
    }
    console.log(`耗时：截图 ${(nCaptureMs / 1000).toFixed(1)}s（Pillow ${strPillow}）；原图 ${strRawDir}`);
    console.log(JSON.stringify({
      mode: 'update', states: jsResult.results.length,
      total_bytes: jsResult.total_bytes, capture_ms: nCaptureMs,
      max_width: kMaxWidth, posterize_levels: kPosterizeLevels,
    }));
    return;
  }

  // 比较模式：逐状态判定
  const vFailed = [];
  let nMaxRatio = 0;
  for (const jsState of jsResult.results) {
    if (jsState.error === 'dimension') {
      vFailed.push(`${jsState.id}: 尺寸变化 ${jsState.expected.join('×')} → ${jsState.actual.join('×')}`);
      continue;
    }
    nMaxRatio = Math.max(nMaxRatio, jsState.ratio);
    const nLocalChannel = jsState.max_channel;
    const bGlobal = jsState.ratio > kMaxDiffRatio;
    const bLocal = jsState.ratio > kLocalDiffRatio && nLocalChannel > kLocalChannel;
    const strLine = `${jsState.id}: 差异 ${jsState.diff_pixels}/${jsState.total_pixels} `
      + `(${(jsState.ratio * 100).toFixed(3)}%)，最大通道差 ${nLocalChannel}`;
    if (bGlobal || bLocal) {
      vFailed.push(`${strLine}${bGlobal ? '（超过全局上限）' : '（局部强变化）'}`
        + ` bbox=${JSON.stringify(jsState.bbox)}`);
    } else if (kVerbose || jsState.diff_pixels > 0) {
      console.log(`ok   ${strLine}`);
    }
  }
  for (const strError of vErrors) vFailed.push(`页面异常：${strError}`);
  const nTotalBytes = jsResult.results.reduce((n, js) => n + (js.baseline_bytes ?? 0), 0);
  const jsSummary = {
    mode: 'compare', states: jsResult.results.length,
    failed: vFailed.length, max_diff_ratio: Number(nMaxRatio.toFixed(6)),
    threshold_ratio: kMaxDiffRatio, channel_tolerance: kChannelTolerance,
    baseline_bytes: nTotalBytes, capture_ms: nCaptureMs,
  };
  console.log(JSON.stringify(jsSummary));
  if (kArgJson !== undefined) {
    writeFileSync(jsStatePath(kArgJson), JSON.stringify({
      summary: jsSummary, results: jsResult.results, failures: vFailed,
    }, null, 2));
  }
  if (vFailed.length > 0) {
    for (const strFail of vFailed) console.error(`FAIL ${strFail}`);
    console.error(`像素回归失败：${vFailed.length}/${jsResult.results.length} 个状态超阈值；`
      + `差异图与当前截图：${strDiffDir} / ${strRawDir}`);
    process.exitCode = 1;
    return;
  }
  console.log(`原图：${strRawDir}`);
  console.log(`像素回归通过：${jsResult.results.length} 个状态，最大差异 `
    + `${(nMaxRatio * 100).toFixed(3)}% ≤ ${(kMaxDiffRatio * 100).toFixed(2)}%`
    + `（通道容差 ${kChannelTolerance}）；基线合计 ${(nTotalBytes / 1024).toFixed(0)} KiB；`
    + `截图 ${(nCaptureMs / 1000).toFixed(1)}s`);
  rmSync(strDiffDir, { recursive: true, force: true });
}

function jsStatePath(strPath) {
  return strPath.startsWith('/') ? strPath : join(process.cwd(), strPath);
}

await main();
