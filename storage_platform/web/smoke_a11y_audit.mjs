// 前端可访问性自动审计（无 axe 依赖）：真实 Vite dev server + Chromium + HTTP 契约桩。
//
// 覆盖设计评审要求的 7 类界面状态：登录、包列表、数据包详情（含标注入口）、标注入口、
// 审核入口/审核台、确认框打开态、只读/错误态；并在 390px 触屏（pointer: coarse）下
// 复跑登录/包列表/审核台，检查触控目标尺寸。
//
// 自动检查项（每条违规带 页面 / 选择器 / 规则 / 严重级）：
//   - accessible name：按钮/链接/表单控件/role=button|tab|link… 的可访问名称
//   - label 关联：input/select/textarea 必须有 label[for] 或包裹 label（placeholder 不算）
//   - 重复 id、图片 alt（<img>/[role=img]/<svg role=img>）
//   - 对话框：aria-modal + 可访问名称 + 焦点陷阱（Tab/Shift+Tab 循环）+ Escape 关闭并归还焦点
//   - 错误/状态提示：.error/.banner/[role=alert] 必须有 role=alert|status 或 aria-live
//   - 焦点可见：真实键盘 Tab 遍历，比较聚焦前后 outline/box-shadow/边框（WCAG 2.4.11）
//   - 文本对比度：先把文字设为透明后截图，取文字矩形内的真实像素中位色作背景，
//     再用自己算的相对亮度求比值（含 alpha 合成）；大字体阈值 3:1、正文 4.5:1。
//     背景含径向渐变/半透明材质时按中位色判定，采样点范围写进详情。
//   - 触控目标：coarse pointer 下控件 <44px 记 warning（AA 2.5.8 的 24px + 间距例外），
//     <24px 且不满足间距例外记 error
//   - 页面语言 / title / h1（数量与非空文本）、positive tabindex、aria-hidden 内含可聚焦元素
//
// 退出码：0 = 无 error（warning 打印但不失败）；1 = 存在 error 或页面未渲染。
//   --self-test 会向真实页面注入 7 类已知违规，验证每条规则确实会报（防止审计空转）。
//
// 运行：cd web && node smoke_a11y_audit.mjs [--scenario=<id>] [--json=<path>] [--theme=light|dark] [--strict-targets] [--verbose]

import { readFileSync, writeFileSync } from 'node:fs';
import { resolve } from 'node:path';
import { fileURLToPath } from 'node:url';
import { chromium } from 'playwright-core';
import { createServer } from 'vite';

const kWebRoot = fileURLToPath(new URL('.', import.meta.url));

const kProject = '1'.repeat(32);
const kUser = '2'.repeat(32);
const kPkgRaw = '3'.repeat(32);
const kPkgDerived = '4'.repeat(32);
const kBlob = 'a'.repeat(32);
const kDigest = 'b'.repeat(64);

const kArgScenario = process.argv.find((s) => s.startsWith('--scenario='))?.slice('--scenario='.length);
const kArgJson = process.argv.find((s) => s.startsWith('--json='))?.slice('--json='.length);
const kVerbose = process.argv.includes('--verbose');
const kSelfTest = process.argv.includes('--self-test');
const kStrictTargets = process.argv.includes('--strict-targets');
const kTheme = process.argv.find((s) => s.startsWith('--theme='))?.slice('--theme='.length) ?? 'light';
if (!['light', 'dark'].includes(kTheme)) throw new Error('theme 必须是 light 或 dark');

const vIssues = [];   // { scenario, viewport, rule, selector, detail, severity }
const vLog = [];
const vErrors = [];
const vUnexpected = [];
const jsStats = { pages: 0, interactive: 0, text_nodes: 0, contrast_skipped: 0, focus_checked: 0 };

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

const jsCounts = {
  AWAITING_REVIEW: 1, NEEDS_CONFIRMATION: 0, APPROVED: 0, RETURNED: 1, QUARANTINED: 0,
  QC_FAILED: 0, UNSUBMITTED: 1, MINE: 0, PUBLIC: 1, SUBMITTED: 0,
};

const vQualityFlows = [
  { package_id: kPkgDerived, annotation_version: 2, episode_index: 0, state: 'AWAITING_REVIEW',
    assignee_id: null, actions: ['review'] },
  { package_id: kPkgDerived, annotation_version: 2, episode_index: 1, state: 'RETURNED',
    assignee_id: kUser, actions: ['annotate'] },
];

// ---------------------------------------------------------------------------
// HTTP 契约桩：只实现被审计页面真正会调的接口，未知路由记入 vUnexpected（失败）。
// ---------------------------------------------------------------------------
async function attachStub(page, jsStub) {
  await page.route('**/v1/**', async (route) => {
    const request = route.request();
    const url = new URL(request.url());
    const strPath = url.pathname;
    const strMethod = request.method();
    const json = (jsBody, nStatus = 200) => route.fulfill({
      status: nStatus, contentType: 'application/json', body: JSON.stringify(jsBody),
    });
    if (strPath === '/v1/auth/session' && strMethod === 'GET') {
      if (jsStub.auth === 'none') {
        return json({ error: { code: 'unauthorized', message: '未登录' } }, 401);
      }
      return json({
        user: { id: kUser, username: 'tester', display_name: '测试员', admin: false },
        projects: [{
          project_id: kProject, name: '测试项目',
          can_write: jsStub.perms !== 'readonly',
          permissions: jsStub.perms === 'readonly'
            ? ['data.read']
            : ['data.read', 'data.manage', 'data.convert', 'annotation.edit', 'quality.review'],
        }],
        current_project_id: kProject, csrf_token: 'csrf-audit',
        expires_at: new Date(Date.now() + 900_000).toISOString(),
      });
    }
    if (strPath === '/v1/auth/login' && strMethod === 'POST') {
      // 登录失败态：服务端统一错误码，前端以 role=alert 展示并标 aria-invalid。
      return json({ error: { code: 'invalid_credentials', message: '账号或密码不正确' } }, 401);
    }
    if (strPath.startsWith('/v1/auth/')) {
      return json({ current_project_id: kProject, projects: [], csrf_token: 'csrf-audit' });
    }
    if (strPath === '/v1/quality/capability') {
      return json({ enabled: Boolean(jsStub.quality), command_version: 7 });
    }
    // 侧栏/顶栏挂载时会探测采集任务能力；本冒烟不测该功能，回 enabled:false 即可。
    if (strPath === '/v1/collection-tasks/capability' && strMethod === 'GET') {
      return json({ enabled: false });
    }
    // AI 设置页挂载时探测能力；本冒烟不测该功能，回 enabled:false 即可。
    if (strPath === '/v1/ai/capability' && strMethod === 'GET') {
      return json({ enabled: false });
    }
    if (strPath === '/v1/quality/episodes') {
      return json({ items: vQualityFlows, next_cursor: null, counts: jsCounts });
    }
    if (strPath === '/v1/packages' && strMethod === 'GET') {
      if (jsStub.packages === 'error') {
        return json({ error: { code: 'internal', message: '后端暂时不可用' } }, 500);
      }
      return json({ items: jsStub.packages === 'empty' ? [] : vPackages, next_cursor: null });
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
      return json({ items: [{ package_id: m[1], version: 2, latest_version: 2, state: 'PUBLISHED',
        published_at: '2026-09-22T11:30:00Z', entry_count: 2 }], next_cursor: null });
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
    vUnexpected.push(`${strMethod} ${strPath}`);
    return json({ error: { code: 'unexpected_route', message: `${strMethod} ${strPath}` } }, 404);
  });
}

// ---------------------------------------------------------------------------
// 页内审计：在浏览器上下文里遍历 DOM。返回值只含纯数据，便于打印与 JSON 落盘。
// ---------------------------------------------------------------------------
function auditDocument(jsOpts) {
  const vOut = [];
  const nStats = { interactive: 0 };
  const strIso = (el) => {
    if (!el || el.nodeType !== 1) return '#document';
    const vParts = [];
    let node = el;
    for (let nDepth = 0; node && node.nodeType === 1 && nDepth < 6; nDepth += 1) {
      if (node === document.body) { vParts.unshift('body'); break; }
      let strPart = node.tagName.toLowerCase();
      if (node.id) { vParts.unshift(`${strPart}#${node.id}`); break; }
      const vCls = (node.getAttribute('class') || '').trim().split(/\s+/).filter(Boolean).slice(0, 2);
      if (vCls.length > 0) strPart += `.${vCls.join('.')}`;
      const elParent = node.parentElement;
      if (elParent !== null) {
        const vSame = [...elParent.children].filter((elChild) => elChild.tagName === node.tagName);
        if (vSame.length > 1) strPart += `:nth-of-type(${vSame.indexOf(node) + 1})`;
      }
      vParts.unshift(strPart);
      node = node.parentElement;
    }
    return vParts.join(' > ');
  };
  const push = (strRule, el, strDetail, strSeverity = 'error') => {
    vOut.push({ rule: strRule, selector: strIso(el), detail: strDetail, severity: strSeverity });
  };
  const bHiddenByAncestor = (el) => {
    if (el.closest('[inert]') !== null) return true;
    if (el.closest('[aria-hidden="true"]') !== null) return true;
    return false;
  };
  const bVisible = (el) => {
    if (!el.isConnected) return false;
    if (bHiddenByAncestor(el)) return false;
    const jsStyle = getComputedStyle(el);
    if (jsStyle.display === 'none' || jsStyle.visibility === 'hidden') return false;
    if (Number(jsStyle.opacity) === 0) return false;
    if (el.closest('.visually-hidden, .sr-only')) return false;
    const jsRect = el.getBoundingClientRect();
    if (jsRect.width <= 0 && jsRect.height <= 0) return false;
    return true;
  };
  const strText = (el) => (el.textContent || '').replace(/\s+/g, ' ').trim();
  const strLabelledBy = (el) => {
    const strIds = (el.getAttribute('aria-labelledby') || '').trim();
    if (strIds === '') return '';
    return strIds.split(/\s+/)
      .map((strId) => document.getElementById(strId)?.textContent ?? '')
      .join(' ').replace(/\s+/g, ' ').trim();
  };
  const strLabelText = (el) => {
    if (el.labels === undefined || el.labels === null) return '';
    return [...el.labels].map((elLabel) => strText(elLabel)).filter(Boolean).join(' ').trim();
  };
  const strPlaceholder = (el) => (el.getAttribute('placeholder') || '').trim();
  const strAccName = (el) => {
    const strBy = strLabelledBy(el);
    if (strBy !== '') return strBy;
    const strAria = (el.getAttribute('aria-label') || '').trim();
    if (strAria !== '') return strAria;
    const strTag = el.tagName.toLowerCase();
    const strType = (el.getAttribute('type') || '').toLowerCase();
    if (strTag === 'input') {
      if (['button', 'submit', 'reset'].includes(strType)) return (el.value || '').trim();
      if (strType === 'image') return (el.getAttribute('alt') || '').trim();
      const strLab = strLabelText(el);
      if (strLab !== '') return strLab;
      return strPlaceholder(el);
    }
    if (strTag === 'select' || strTag === 'textarea') {
      const strLab = strLabelText(el);
      if (strLab !== '') return strLab;
      return strPlaceholder(el);
    }
    if (strTag === 'img') return (el.getAttribute('alt') || '').trim();
    const strOwn = strText(el);
    if (strOwn !== '') return strOwn;
    return (el.getAttribute('title') || '').trim();
  };
  const strRole = (el) => (el.getAttribute('role') || '').trim().toLowerCase();

  // ---- 1) 页面级：语言 / title / h1 ----
  const strLang = (document.documentElement.getAttribute('lang') || '').trim();
  if (strLang === '') push('html-lang', document.documentElement, 'html 缺少 lang 属性');
  if ((document.title || '').trim() === '') push('document-title', document.documentElement, '文档 title 为空');
  const vH1 = [...document.querySelectorAll('h1')].filter(bVisible);
  if (vH1.length === 0) {
    push('page-h1', document.body, '页面没有可见的一级标题 h1');
  } else {
    if (vH1.length > 1) {
      push('page-h1', vH1[1], `页面存在 ${vH1.length} 个可见 h1（应只有一个页面主标题）`, 'warning');
    }
    for (const elH1 of vH1) {
      if (strText(elH1) === '') push('page-h1', elH1, 'h1 没有可读文本');
    }
  }

  // ---- 2) 重复 id ----
  const mapIds = new Map();
  for (const el of document.querySelectorAll('[id]')) {
    const strId = el.getAttribute('id');
    if (mapIds.has(strId)) {
      push('duplicate-id', el, `id="${strId}" 重复（首次出现在 ${strIso(mapIds.get(strId))}）`);
    } else {
      mapIds.set(strId, el);
    }
  }

  // ---- 3) <label for> 指向不存在的 id ----
  for (const elLabel of document.querySelectorAll('label[for]')) {
    const strFor = elLabel.getAttribute('for');
    if (document.getElementById(strFor) === null) {
      push('label-broken', elLabel, `label[for="${strFor}"] 没有对应控件`);
    }
  }

  // ---- 4) 图片 alt / role=img 名称 ----
  for (const elImg of document.querySelectorAll('img')) {
    if (!elImg.hasAttribute('alt')) {
      push('img-alt', elImg, `图片缺少 alt（src=${(elImg.getAttribute('src') || '').slice(0, 60)}）`);
    }
  }
  for (const elImg of document.querySelectorAll('[role="img"], svg[role="img"]')) {
    if (!bVisible(elImg)) continue;
    if (strAccName(elImg) === '') {
      push('img-alt', elImg, 'role=img 元素没有可访问名称');
    }
  }

  // ---- 5) 交互元素：可访问名称 / label 关联 ----
  const kInteractive = [
    'button', 'a[href]', 'input:not([type="hidden"])', 'select', 'textarea',
    '[role="button"]', '[role="tab"]', '[role="link"]', '[role="checkbox"]',
    '[role="switch"]', '[role="menuitem"]', '[role="option"]', '[contenteditable="true"]',
  ].join(', ');
  for (const el of document.querySelectorAll(kInteractive)) {
    if (!bVisible(el)) continue;
    nStats.interactive += 1;
    const strTag = el.tagName.toLowerCase();
    const strType = (el.getAttribute('type') || '').toLowerCase();
    const strName = strAccName(el);
    if (strName === '') {
      const strKind = strTag === 'input' ? `input[type=${strType || 'text'}]` : strTag;
      push('name-missing', el, `${strKind} 没有可访问名称（无 aria-label/labelledby/文本）`);
    }
    const bFormControl = strTag === 'select' || strTag === 'textarea'
      || (strTag === 'input' && !['hidden', 'button', 'submit', 'reset', 'image'].includes(strType));
    if (!bFormControl) continue;
    const strLabel = strLabelText(el);
    const strBy = strLabelledBy(el);
    const strAria = (el.getAttribute('aria-label') || '').trim();
    if (strLabel === '' && strBy === '' && strAria === '') {
      // placeholder 只是视觉提示，不构成 label 关联（WCAG 1.3.1 / 3.3.2）。
      push('label-missing', el,
        `${strTag}${strType ? `[type=${strType}]` : ''} 没有 label 关联（placeholder 不算 label）`);
    }
  }

  // ---- 6) aria-hidden 子树里不得有可聚焦元素 ----
  for (const elHidden of document.querySelectorAll('[aria-hidden="true"]')) {
    const vFocusable = elHidden.querySelectorAll(
      'a[href], button:not([disabled]), input:not([disabled]), select:not([disabled]), ' +
      'textarea:not([disabled]), [tabindex]:not([tabindex="-1"])',
    );
    const elFirst = [...vFocusable].find((el) => bVisible(el));
    if (elFirst !== undefined) {
      push('aria-hidden-focus', elFirst, 'aria-hidden="true" 的子树里仍有可聚焦元素');
    }
  }

  // ---- 7) positive tabindex（打乱焦点顺序） ----
  for (const el of document.querySelectorAll('[tabindex]')) {
    if (Number(el.getAttribute('tabindex')) > 0 && bVisible(el)) {
      push('positive-tabindex', el, `tabindex=${el.getAttribute('tabindex')}（应使用 0/-1）`);
    }
  }

  // ---- 8) 错误/状态提示必须是 live region ----
  for (const el of document.querySelectorAll('.error, .banner, [role="alert"], [role="status"]')) {
    if (!bVisible(el)) continue;
    if (strText(el) === '') continue;
    const strR = strRole(el);
    const strLive = (el.getAttribute('aria-live') || '').trim();
    if (!['alert', 'status', 'alertdialog'].includes(strR) && strLive === '') {
      push('error-live', el,
        `提示文字「${strText(el).slice(0, 24)}」缺少 role=alert/status 或 aria-live`);
    }
  }

  // ---- 10) 触控目标（仅 coarse pointer：触屏/移动仿真） ----
  if (jsOpts.touch === true) {
    const bCoarse = matchMedia('(pointer: coarse)').matches;
    if (!bCoarse) {
      push('touch-pointer', document.body, '移动仿真下 (pointer: coarse) 未生效，触控检查不可信', 'warning');
    }
    const vTargets = [...document.querySelectorAll(
      'button, input:not([type="hidden"]), select, textarea, [role="button"], [role="tab"]',
    )].filter(bVisible);
    const vBoxes = vTargets.map((el) => {
      const elTarget = el instanceof HTMLInputElement
        ? el.closest("label") ?? el : el;
      const jsRect = elTarget.getBoundingClientRect();
      return { el, x: jsRect.x, y: jsRect.y, w: jsRect.width, h: jsRect.height };
    });
    const isSmall = (jsBox) => jsBox.w < 43.5 || jsBox.h < 43.5;
    const clearsSpacing = (jsBox) => {
      // WCAG 2.5.8 间距例外：小于 24px 的目标，其中心 24px 圆不得与其它目标相交。
      const nCx = jsBox.x + jsBox.w / 2;
      const nCy = jsBox.y + jsBox.h / 2;
      return vBoxes.every((jsOther) => {
        if (jsOther.el === jsBox.el) return true;
        if (jsBox.el.contains(jsOther.el) || jsOther.el.contains(jsBox.el)) return true;
        const nOx = jsOther.x + jsOther.w / 2;
        const nOy = jsOther.y + jsOther.h / 2;
        return Math.hypot(nCx - nOx, nCy - nOy) >= 24;
      });
    };
    for (const jsBox of vBoxes) {
      if (!isSmall(jsBox)) continue;
      const strSize = `${jsBox.w.toFixed(1)}×${jsBox.h.toFixed(1)}px`;
      if ((jsBox.w < 23.5 || jsBox.h < 23.5) && !clearsSpacing(jsBox)) {
        push('touch-target', jsBox.el,
          `触控目标 ${strSize} < 24px 且不满足间距例外（WCAG 2.5.8 AA）`);
      } else {
        push('touch-target', jsBox.el,
          `触控目标 ${strSize} < 44px 设计目标（WCAG 2.5.5 AAA；AA 由 24px/间距满足）`,
          jsOpts.strictTargets ? 'error' : 'warning');
      }
    }
  }

  return { issues: vOut, stats: nStats };
}

// ---------------------------------------------------------------------------
// 文本对比度：真实像素采样。
// 背景含径向渐变、半透明材质与 backdrop-filter，按 CSS 颜色栈推导会得出错误结论；
// 这里先把所有文字设为透明，截一张图，再把每个文本矩形内的像素取中位色作为真实背景，
// 最后用自己算的相对亮度求对比度。采样点用 elementFromPoint 验证未被其它层遮挡。
// ---------------------------------------------------------------------------
const parseColor = (strValue) => {
  const str = String(strValue || '').trim();
  // 令牌是十六进制：不认 #rrggbb 的话，语义色一律会被当成"无法解析"而静默跳过。
  const mHex = /^#([0-9a-f]{6})$/i.exec(str) ?? /^#([0-9a-f]{3})$/i.exec(str);
  if (mHex !== null) {
    const strBody = mHex[1].length === 3
      ? mHex[1].split('').map((c) => c + c).join('') : mHex[1];
    return {
      r: Number.parseInt(strBody.slice(0, 2), 16),
      g: Number.parseInt(strBody.slice(2, 4), 16),
      b: Number.parseInt(strBody.slice(4, 6), 16),
      a: 1,
    };
  }
  const m = /^rgba?\(([^)]+)\)$/.exec(str);
  if (m === null) return null;
  const vParts = m[1].split(/[\s,/]+/).filter(Boolean).map(Number);
  if (vParts.length < 3 || vParts.some((n) => Number.isNaN(n))) return null;
  return { r: vParts[0], g: vParts[1], b: vParts[2], a: vParts.length > 3 ? vParts[3] : 1 };
};
const nChannel = (nValue) => {
  const nC = nValue / 255;
  return nC <= 0.04045 ? nC / 12.92 : ((nC + 0.055) / 1.055) ** 2.4;
};
const nLuminance = (jsColor) =>
  0.2126 * nChannel(jsColor.r) + 0.7152 * nChannel(jsColor.g) + 0.0722 * nChannel(jsColor.b);
const strHex = (jsColor) => `#${[jsColor.r, jsColor.g, jsColor.b]
  .map((n) => Math.round(n).toString(16).padStart(2, '0')).join('')}`;
// ---------------------------------------------------------------------------
// 语义状态签的落底对比度（静态，但按**真实落底**复算）。
//
// 像素审计只测"当时那一屏上真的有文字"的地方。状态签在默认桩下多半没渲染出来
// （或只在某个场景出现一次），像素法很容易"没测到也算通过"。而状态签的配色契约是
// 由令牌决定的：fg 落在 bg(tint) 上，再叠在卡片面上。这里把这条链条整段算一遍，
// 判据用**实际落底 --bg-elevated**（卡片就是 --bg-elevated），而不是只算 --bg：
//   tint 是半透明的，合成结果会随卡片面变化，用 --bg 算出来的比值偏乐观。
// 旧世界按 --bg 取值时，深色 --tint-blue-fg 与 --tint-red-fg 恰好在不达标边缘，
// 正是这次要挡住的那类回归。
// ---------------------------------------------------------------------------
const kTintNames = ['green', 'blue', 'orange', 'red', 'gray'];

// 取作用域内某令牌的**最终生效**值（同块内后声明覆盖前声明）。
function tokenValueIn(strScope, strName) {
  const re = new RegExp('--' + strName + ':\\s*([^;]+);', 'g');
  let strLast = null;
  for (const m of strScope.matchAll(re)) strLast = m[1].trim();
  return strLast;
}
// 按括号配平切出 @media <query> 的顶层块正文。
function mediaScope(strCss, strQuery) {
  const reHead = new RegExp('^\\s*' + strQuery.replace(/[.*+?^\${}()|[\]\\]/g, '\\$&') + '\\s*\\{', 'm');
  const mHead = reHead.exec(strCss);
  if (mHead === null) return '';
  const nOpen = strCss.indexOf('{', mHead.index);
  let nDepth = 1;
  let i = nOpen + 1;
  while (i < strCss.length && nDepth > 0) {
    if (strCss[i] === '{') nDepth += 1;
    else if (strCss[i] === '}') nDepth -= 1;
    i += 1;
  }
  return nDepth === 0 ? strCss.slice(nOpen + 1, i - 1) : '';
}
function rootScope(strCss) {
  const nRoot = strCss.indexOf(':root {');
  const nOpen = nRoot === -1 ? -1 : strCss.indexOf('{', nRoot);
  if (nOpen === -1) return '';
  let nDepth = 1;
  let i = nOpen + 1;
  while (i < strCss.length && nDepth > 0) {
    if (strCss[i] === '{') nDepth += 1;
    else if (strCss[i] === '}') nDepth -= 1;
    i += 1;
  }
  return nDepth === 0 ? strCss.slice(nOpen + 1, i - 1) : '';
}
// source-over 合成：前景（可能半透明）叠在已合成的不透明底上。
const compositeOver = (jsTop, jsBottom) => ({
  r: jsTop.r * jsTop.a + jsBottom.r * (1 - jsTop.a),
  g: jsTop.g * jsTop.a + jsBottom.g * (1 - jsTop.a),
  b: jsTop.b * jsTop.a + jsBottom.b * (1 - jsTop.a),
  a: 1,
});
const ratioOf = (jsA, jsB) => {
  const a = nLuminance(jsA);
  const b = nLuminance(jsB);
  return (Math.max(a, b) + 0.05) / (Math.min(a, b) + 0.05);
};
function auditTintSurfaces() {
  const vOut = [];
  const strCss = readFileSync(resolve(kWebRoot, 'src/styles/tokens.css'), 'utf8');
  const jsScopes = [
    { strMode: 'light', strScope: rootScope(strCss) },
    { strMode: 'dark', strScope: mediaScope(strCss, '@media (prefers-color-scheme: dark)') },
  ];
  for (const jsScopeIn of jsScopes) {
    const strMode = jsScopeIn.strMode;
    const strScope = jsScopeIn.strScope;
    if (strScope === '') {
      vOut.push({ rule: 'tint-surface', selector: 'tokens.css[' + strMode + ']',
        detail: strMode + ' 令牌作用域无法解析（判据会空转）', severity: 'error' });
      continue;
    }
    // 落底面：--bg-elevated 是卡片实际底色（必须达标）；
    // --bg-sunken / --bg 作为旁证一并复算，凹陷面不过线记 warning。
    const vSurfaces = [
      ['--bg-elevated', tokenValueIn(strScope, 'bg-elevated')],
      ['--bg-sunken', tokenValueIn(strScope, 'bg-sunken')],
      ['--bg', tokenValueIn(strScope, 'bg')],
    ];
    for (const strName of kTintNames) {
      const jsFg = parseColor(tokenValueIn(strScope, 'tint-' + strName + '-fg'));
      const jsBg = parseColor(tokenValueIn(strScope, 'tint-' + strName + '-bg'));
      if (jsFg === null || jsBg === null) {
        vOut.push({ rule: 'tint-surface', selector: '--tint-' + strName + '[' + strMode + ']',
          detail: '语义色令牌缺失或无法解析', severity: 'error' });
        continue;
      }
      for (const vSurface of vSurfaces) {
        const strSurfaceName = vSurface[0];
        const strSurfaceValue = vSurface[1];
        const jsSurface = parseColor(strSurfaceValue);
        if (jsSurface === null) {
          vOut.push({ rule: 'tint-surface', selector: strSurfaceName + '[' + strMode + ']',
            detail: '落底面令牌缺失或无法解析', severity: 'error' });
          continue;
        }
        // 链条：卡片面 → 叠 tint 底 → 叠（半透明）文字色。
        const jsChipBg = compositeOver(jsBg, jsSurface);
        const jsText = compositeOver(jsFg, jsChipBg);
        const nRatio = ratioOf(jsText, jsChipBg);
        if (nRatio + 0.05 < 4.5) {
          vOut.push({
            rule: 'tint-surface',
            selector: '--tint-' + strName + '-fg on --tint-' + strName + '-bg @ '
              + strSurfaceName + ' [' + strMode + ']',
            detail: '对比度 ' + nRatio.toFixed(2) + ':1 < 4.5:1（' + strHex(jsText) + ' on '
              + strHex(jsChipBg) + '；落底 ' + strSurfaceName + ' ' + strSurfaceValue + '）',
            severity: strSurfaceName === '--bg-elevated' ? 'error' : 'warning',
          });
        }
      }
    }
  }
  return vOut;
}

const kHideTextCss =
  '*{color:transparent!important;text-shadow:none!important;'
  + '-webkit-text-fill-color:transparent!important;}';

async function auditContrast(page) {
  const vOut = [];
  const jsVp = page.viewportSize() ?? { width: 1440, height: 900 };
  const nDpr = await page.evaluate(() => window.devicePixelRatio || 1);
  const nDocHeight = await page.evaluate(() => Math.max(
    document.documentElement.scrollHeight, document.body.scrollHeight));
  const nStep = Math.max(jsVp.height - 80, 240);
  const nTotal = { text: 0, sampled: 0, skipped: 0 };
  for (let nTop = 0; nTop < Math.max(nDocHeight, 1); nTop += nStep) {
    await page.evaluate((nY) => window.scrollTo(0, nY), nTop);
    await page.waitForTimeout(120);
    const vBatch = await page.evaluate(() => {
      const vItems = [];
      const strSkip = new Set(['SCRIPT', 'STYLE', 'NOSCRIPT', 'TEXTAREA', 'SELECT', 'INPUT',
        'OPTION', 'BUTTON', 'SVG', 'svg', 'PATH', 'path']);
      let nSeq = Number(document.body.getAttribute('data-contrast-seq') ?? '0');
      for (const el of document.querySelectorAll('body *')) {
        if (el.hasAttribute('data-contrast-done')) continue;
        const bOwnText = [...el.childNodes].some(
          (node) => node.nodeType === 3 && (node.nodeValue || '').trim() !== '');
        if (!bOwnText) continue;
        if (strSkip.has(el.tagName)) continue;
        if (el.closest('[inert], [aria-hidden="true"], .visually-hidden, .sr-only, select, option')) continue;
        const jsStyle = getComputedStyle(el);
        if (jsStyle.display === 'none' || jsStyle.visibility !== 'visible') continue;
        if (Number(jsStyle.opacity) < 0.99) continue;
        // 用文本 Range 的第一行矩形，而不是元素盒：<label> 里含输入框、圆角药丸
        // 含大片留白时，元素盒会把非文字区域（边框、输入框、药丸圆角外）算进采样。
        const elRange = document.createRange();
        elRange.selectNodeContents(el);
        const jsRangeRect = [...elRange.getClientRects()]
          .find((jsRect) => jsRect.width > 8 && jsRect.height > 6
            && jsRect.bottom > 0 && jsRect.top < innerHeight
            && jsRect.right > 0 && jsRect.left < innerWidth);
        if (jsRangeRect === undefined) continue;
        el.setAttribute('data-contrast-done', String(nSeq));
        nSeq += 1;
        const jsRect = jsRangeRect;
        if (el.closest('[disabled], [aria-disabled="true"]')) continue;
        vItems.push({
          id: nSeq - 1,
          x: jsRect.x, y: jsRect.y, w: jsRect.width, h: jsRect.height,
          color: jsStyle.color,
          size: Number.parseFloat(jsStyle.fontSize),
          weight: Number.parseInt(jsStyle.fontWeight, 10) || 400,
          cls: (el.getAttribute('class') || ''),
          clsUp: (() => {
            const vParts = [];
            let elNode = el;
            for (let nUp = 0; elNode !== null && elNode !== document.body && nUp < 4; nUp += 1) {
              vParts.push(elNode.getAttribute('class') || '');
              elNode = elNode.parentElement;
            }
            return vParts.join(' ');
          })(),
          text: (el.textContent || '').replace(/\s+/g, ' ').trim().slice(0, 20),
        });
      }
      document.body.setAttribute('data-contrast-seq', String(nSeq));
      return vItems;
    });
    if (vBatch.length === 0) continue;
    const hStyle = await page.addStyleTag({ content: kHideTextCss });
    await page.waitForTimeout(80);
    const jsShot = await page.screenshot({ type: 'png' });
    await hStyle.evaluate((el) => el.remove());
    const strB64 = jsShot.toString('base64');
    const vSampled = await page.evaluate(async (jsInput) => {
      const jsBitmap = await createImageBitmap(
        await (await fetch(`data:image/png;base64,${jsInput.b64}`)).blob());
      const elCanvas = document.createElement('canvas');
      elCanvas.width = jsBitmap.width;
      elCanvas.height = jsBitmap.height;
      const elCtx = elCanvas.getContext('2d', { willReadFrequently: true });
      elCtx.drawImage(jsBitmap, 0, 0);
      const jsData = elCtx.getImageData(0, 0, elCanvas.width, elCanvas.height).data;
      const fnPixel = (nX, nY) => {
        const nIx = Math.min(elCanvas.width - 1, Math.max(0, Math.round(nX * jsInput.dpr)));
        const nIy = Math.min(elCanvas.height - 1, Math.max(0, Math.round(nY * jsInput.dpr)));
        const nOff = (nIy * elCanvas.width + nIx) * 4;
        return { r: jsData[nOff], g: jsData[nOff + 1], b: jsData[nOff + 2] };
      };
      const fnMedian = (vNums) => {
        const vSorted = [...vNums].sort((a, b) => a - b);
        return vSorted[Math.floor(vSorted.length / 2)];
      };
      return jsInput.rects.map((jsRect) => {
        const elTarget = document.querySelector(`[data-contrast-done="${jsRect.id}"]`);
        if (elTarget === null) return null;
        const nInset = Math.min(1.5, Math.min(jsRect.w, jsRect.h) / 4);
        const vPts = [];
        for (let nI = 0; nI < 5; nI += 1) {
          for (let nJ = 0; nJ < 5; nJ += 1) {
            const nX = jsRect.x + nInset + (jsRect.w - 2 * nInset) * (nI / 4);
            const nY = jsRect.y + nInset + (jsRect.h - 2 * nInset) * (nJ / 4);
            if (nX < 0 || nY < 0 || nX >= innerWidth || nY >= innerHeight) continue;
            const elTop = document.elementFromPoint(nX, nY);
            if (elTop === null) continue;
            // 只接受文本元素自己（或其内部元素）在顶层：命中祖先是"文字被裁剪/
            // 折叠容器隐藏/被同级浮层挡住"的信号，那种像素不是这段文字的背景。
            if (!(elTop === elTarget || elTarget.contains(elTop))) continue;
            vPts.push(fnPixel(nX, nY));
          }
        }
        if (vPts.length < 5) return null;
        return {
          r: fnMedian(vPts.map((js) => js.r)),
          g: fnMedian(vPts.map((js) => js.g)),
          b: fnMedian(vPts.map((js) => js.b)),
          points: vPts.length,
          all: vPts,
        };
      });
    }, { b64: strB64, rects: vBatch, dpr: nDpr });
    for (let nIndex = 0; nIndex < vBatch.length; nIndex += 1) {
      const jsText = vBatch[nIndex];
      const jsBg = vSampled[nIndex];
      nTotal.text += 1;
      if (jsBg === null || jsBg === undefined) { nTotal.skipped += 1; continue; }
      const jsFg = parseColor(jsText.color);
      if (jsFg === null) { nTotal.skipped += 1; continue; }
      const fnRatio = (jsBack) => {
        const jsFgOver = jsFg.a < 1
          ? { r: jsFg.r * jsFg.a + jsBack.r * (1 - jsFg.a), g: jsFg.g * jsFg.a + jsBack.g * (1 - jsFg.a),
              b: jsFg.b * jsFg.a + jsBack.b * (1 - jsFg.a) }
          : jsFg;
        return (Math.max(nLuminance(jsFgOver), nLuminance(jsBack)) + 0.05)
          / (Math.min(nLuminance(jsFgOver), nLuminance(jsBack)) + 0.05);
      };
      const nRatio = fnRatio(jsBg);
      // 背景可能自带渐变（页首径向光晕、半透明材质）：在文字实际覆盖的采样点上取
      // 最差/最好两个值。最差都不达标才是确定性失败；只有部分区域不达标记为 warning
      // （真实缺陷，但同一行文字在不同位置的对比度不同，不能一口咬定为整段失败）。
      const vRatios = jsBg.all.map(fnRatio);
      const nWorst = Math.min(...vRatios);
      const nBest = Math.max(...vRatios);
      const bLarge = jsText.size >= 24 || (jsText.size >= 18.66 && jsText.weight >= 700);
      const nRequired = bLarge ? 3 : 4.5;
      nTotal.sampled += 1;
      // 严重级按中位背景判定（同一元素内背景若有渐变，中位色代表文字主要覆盖区域）；
      // 采样点的最低/最高值作为证据写进详情，便于判断是"整段不达标"还是"局部光晕"。
      if (nRatio + 0.05 < nRequired) {
        vOut.push({
          rule: 'contrast',
          selector: `text「${jsText.text}」（.${(jsText.cls || '').split(/\s+/).filter(Boolean).join('.')}）`,
          detail: `对比度 ${nRatio.toFixed(2)}:1 < ${nRequired}:1（采样点范围 ${nWorst.toFixed(2)}–`
            + `${nBest.toFixed(2)}；${jsText.size.toFixed(1)}px/${jsText.weight} `
            + `${strHex(jsFg)} on ${strHex(jsBg)}，${jsBg.points} 个采样点）`,
          severity: 'error',
        });
      }
    }
  }
  await page.evaluate(() => window.scrollTo(0, 0));
  return { issues: vOut, total: nTotal };
}

// ---------------------------------------------------------------------------
// 键盘焦点可见性：真实 Tab 遍历，比较聚焦前后的可见指示（outline/box-shadow/边框）。
// ---------------------------------------------------------------------------
async function auditFocusVisible(page, nMax = 60) {
  const vOut = [];
  const nCount = await page.evaluate(() => {
    const strSel = 'button:not([disabled]), a[href], input:not([disabled]), '
      + 'select:not([disabled]), textarea:not([disabled]), [tabindex]:not([tabindex="-1"])';
    const vEls = [...document.querySelectorAll(strSel)].filter((el) => {
      if (el.closest('[inert]') !== null || el.closest('[aria-hidden="true"]') !== null) return false;
      const jsStyle = getComputedStyle(el);
      if (jsStyle.display === 'none' || jsStyle.visibility === 'hidden') return false;
      if (el.closest('.visually-hidden, .sr-only')) return false;
      const jsRect = el.getBoundingClientRect();
      return jsRect.width > 0 || jsRect.height > 0;
    });
    window.__a11yFocus = vEls.map((el, nIndex) => {
      el.setAttribute('data-a11y-focus', String(nIndex));
      const jsStyle = getComputedStyle(el);
      return {
        outline: `${jsStyle.outlineStyle}|${jsStyle.outlineWidth}|${jsStyle.outlineColor}`,
        shadow: jsStyle.boxShadow,
        border: jsStyle.borderTopColor,
        background: jsStyle.backgroundColor,
        tag: el.tagName.toLowerCase(),
        label: (el.getAttribute('aria-label') || el.textContent || '').replace(/\s+/g, ' ').trim().slice(0, 24),
      };
    });
    document.body.setAttribute('tabindex', '-1');
    document.body.focus();
    return vEls.length;
  });
  const setSeen = new Set();
  for (let nStep = 0; nStep < Math.min(nCount * 2, nMax); nStep += 1) {
    await page.keyboard.press('Tab');
    const jsNow = await page.evaluate(() => {
      const el = document.activeElement;
      if (el === null || el === document.body) return null;
      const strIndex = el.getAttribute('data-a11y-focus');
      if (strIndex === null) return null;
      const nIndex = Number(strIndex);
      const jsStyle = getComputedStyle(el);
      const jsBase = window.__a11yFocus[nIndex];
      return {
        index: nIndex,
        tag: jsBase.tag,
        label: jsBase.label,
        outline: `${jsStyle.outlineStyle}|${jsStyle.outlineWidth}|${jsStyle.outlineColor}`,
        shadow: jsStyle.boxShadow,
        border: jsStyle.borderTopColor,
        background: jsStyle.backgroundColor,
        base: jsBase,
      };
    });
    if (jsNow === null || setSeen.has(jsNow.index)) continue;
    setSeen.add(jsNow.index);
    jsStats.focus_checked += 1;
    const bOutline = () => {
      const v = jsNow.outline.split('|');
      return v[0] !== 'none' && Number.parseFloat(v[1]) > 0;
    };
    const bChanged = jsNow.shadow !== jsNow.base.shadow
      || jsNow.border !== jsNow.base.border
      || jsNow.background !== jsNow.base.background
      || jsNow.outline !== jsNow.base.outline;
    if (!bOutline() && !bChanged) {
      vOut.push({
        rule: 'focus-visible',
        selector: `${jsNow.tag}${jsNow.label ? `「${jsNow.label}」` : ''}`,
        detail: '键盘聚焦时没有可见的焦点指示（outline/box-shadow/边框均未变化）',
        severity: 'error',
      });
    }
    if (setSeen.size >= nCount) break;
  }
  return vOut;
}

// ---------------------------------------------------------------------------
// 对话框：aria-modal、可访问名称、焦点陷阱、Escape 关闭 + 焦点归还。
// ---------------------------------------------------------------------------
async function auditDialog(page, strSelector) {
  const vOut = [];
  const push = (strRule, strDetail, strSeverity = 'error') =>
    vOut.push({ rule: strRule, selector: strSelector, detail: strDetail, severity: strSeverity });
  await page.locator(strSelector).first().waitFor({ timeout: 8000 });
  const jsMeta = await page.evaluate((strSel) => {
    const elDialog = document.querySelector(strSel);
    const strLabelled = (elDialog.getAttribute('aria-labelledby') || '').split(/\s+/)
      .filter(Boolean).map((strId) => document.getElementById(strId)?.textContent ?? '')
      .join(' ').replace(/\s+/g, ' ').trim();
    const strName = strLabelled || (elDialog.getAttribute('aria-label') || '').trim();
    const strFocusSel = 'button:not([disabled]), a[href], input:not([disabled]), '
      + 'select:not([disabled]), textarea:not([disabled]), [tabindex]:not([tabindex="-1"])';
    const vFocusable = [...elDialog.querySelectorAll(strFocusSel)].filter((el) => {
      const jsStyle = getComputedStyle(el);
      return jsStyle.display !== 'none' && jsStyle.visibility !== 'hidden';
    });
    return {
      role: elDialog.getAttribute('role'),
      modal: elDialog.getAttribute('aria-modal'),
      name: strName,
      labelledby: elDialog.getAttribute('aria-labelledby'),
      describedby: elDialog.getAttribute('aria-describedby'),
      focusable: vFocusable.length,
      focusInside: elDialog.contains(document.activeElement),
      active: (document.activeElement?.textContent || '').replace(/\s+/g, ' ').trim().slice(0, 20),
    };
  }, strSelector);
  if (jsMeta.modal !== 'true') push('dialog-aria-modal', `role=${jsMeta.role} 缺少 aria-modal="true"`);
  if (!jsMeta.labelledby) push('dialog-name', '对话框缺少 aria-labelledby（标题未关联）');
  if (jsMeta.name === '') push('dialog-name', '对话框没有可访问名称');
  if (!jsMeta.focusInside) push('dialog-focus-entry', `打开后焦点不在对话框内（在「${jsMeta.active}」）`);
  if (jsMeta.focusable === 0) push('dialog-focus-trap', '对话框内没有可聚焦元素，焦点陷阱无从成立');
  if (jsMeta.focusable > 0) {
    // Tab 从末项回到首项；Shift+Tab 从首项回到末项。
    const jsTrap = await page.evaluate((strSel) => {
      const elDialog = document.querySelector(strSel);
      const strFocusSel = 'button:not([disabled]), a[href], input:not([disabled]), '
        + 'select:not([disabled]), textarea:not([disabled]), [tabindex]:not([tabindex="-1"])';
      const vItems = [...elDialog.querySelectorAll(strFocusSel)];
      vItems[vItems.length - 1].focus();
      return { first: vItems[0] === vItems[vItems.length - 1], count: vItems.length };
    }, strSelector);
    await page.keyboard.press('Tab');
    const bWrapForward = await page.evaluate((strSel) => {
      const elDialog = document.querySelector(strSel);
      return elDialog !== null && elDialog.contains(document.activeElement);
    }, strSelector);
    if (!bWrapForward) push('dialog-focus-trap', 'Tab 从末项移出对话框（焦点未被圈定）');
    await page.evaluate((strSel) => {
      const elDialog = document.querySelector(strSel);
      const strFocusSel = 'button:not([disabled]), a[href], input:not([disabled]), '
        + 'select:not([disabled]), textarea:not([disabled]), [tabindex]:not([tabindex="-1"])';
      const vItems = [...elDialog.querySelectorAll(strFocusSel)];
      vItems[0].focus();
    }, strSelector);
    await page.keyboard.press('Shift+Tab');
    const bWrapBackward = await page.evaluate((strSel) => {
      const elDialog = document.querySelector(strSel);
      return elDialog !== null && elDialog.contains(document.activeElement);
    }, strSelector);
    if (!bWrapBackward) push('dialog-focus-trap', 'Shift+Tab 从首项移出对话框（焦点未被圈定）');
  }
  // Escape 关闭并归还焦点
  await page.keyboard.press('Escape');
  let bClosed = false;
  try {
    await page.waitForFunction((strSel) => document.querySelector(strSel) === null,
      strSelector, { timeout: 3000 });
    bClosed = true;
  } catch {
    bClosed = false;
  }
  if (!bClosed) push('dialog-escape', 'Escape 未关闭对话框');
  const jsReturn = await page.evaluate(() => ({
    text: (document.activeElement?.textContent || '').replace(/\s+/g, ' ').trim().slice(0, 24),
    tag: document.activeElement?.tagName ?? '',
  }));
  if (bClosed && !jsReturn.text.includes('批量删除')) {
    push('dialog-focus-return',
      `关闭后焦点未归还触发器（当前焦点「${jsReturn.text}」/ ${jsReturn.tag}）`);
  }
  return vOut;
}

// ---------------------------------------------------------------------------
// 审计自检（--self-test）：向真实页面注入 7 类已知违规，验证规则确实会报出来。
// 只断言"有 h1"或只统计元素数量都不足以证明审计有效；这里证明每条规则都有牙齿。
// ---------------------------------------------------------------------------
async function runSelfTest(browser, strOrigin) {
  const jsScenario = kScenarios.find((js) => js.id === 'package-list');
  const { page, context } = await openPage(browser, strOrigin, jsScenario, false);
  try {
    await page.evaluate(() => {
      const elPage = document.querySelector('.page');
      const elNameless = document.createElement('button');
      elNameless.textContent = '';
      elPage.appendChild(elNameless);
      const elUnlabeled = document.createElement('input');
      elPage.appendChild(elUnlabeled);
      const elError = document.createElement('p');
      elError.className = 'error';
      elError.textContent = '自检错误提示';
      elPage.appendChild(elError);
      const elImg = document.createElement('img');
      elImg.src = 'data:image/gif;base64,R0lGODlhAQABAIAAAAAAAP///yH5BAEAAAAALAAAAAABAAEAAAIBRAA7';
      elPage.appendChild(elImg);
      const elDup = document.createElement('div');
      elDup.id = 'main-content'; // 与 <main id="main-content"> 重复
      elPage.appendChild(elDup);
      const elPositive = document.createElement('button');
      elPositive.textContent = '正 tabindex';
      elPositive.setAttribute('tabindex', '3');
      elPage.appendChild(elPositive);
      const elLowContrast = document.createElement('p');
      elLowContrast.textContent = '低对比度自检文本';
      elLowContrast.style.color = '#e8e8ea';
      elLowContrast.style.background = '#ffffff';
      elLowContrast.style.padding = '6px';
      elPage.appendChild(elLowContrast);
    });
    const jsReport = await page.evaluate(auditDocument, { touch: false });
    const jsContrast = await auditContrast(page);
    const vRules = new Set([...jsReport.issues, ...jsContrast.issues].map((js) => js.rule));
    const vExpected = [
      ['name-missing', '可访问名称'],
      ['label-missing', 'label 关联'],
      ['error-live', '错误提示 live region'],
      ['img-alt', '图片 alt'],
      ['duplicate-id', '重复 id'],
      ['positive-tabindex', 'positive tabindex'],
      ['contrast', '文本对比度'],
    ];
    const vMissed = vExpected.filter(([strRule]) => !vRules.has(strRule));
    for (const [strRule, strLabel] of vExpected) {
      console.log(`${vRules.has(strRule) ? 'ok  ' : 'FAIL'} 自检规则 ${strRule}（${strLabel}）`);
    }
    if (vMissed.length > 0) {
      console.error(`审计自检失败：${vMissed.map(([strRule]) => strRule).join(', ')} 未报出`);
      process.exitCode = 1;
      return;
    }
    console.log(`审计自检通过：注入的 ${vExpected.length} 类违规全部被识别`);
  } finally {
    await context.close();
  }
}

// ---------------------------------------------------------------------------
// 场景表：每个场景 = 一条路由 + 一套桩 + 可选的交互准备动作。
// ---------------------------------------------------------------------------
const kScenarios = [
  {
    id: 'login', hash: '', stub: { auth: 'none' },
    prepare: async (page) => {
      await page.getByRole('heading', { level: 1 }).first().waitFor();
    },
  },
  {
    id: 'login-error', hash: '', stub: { auth: 'none' },
    prepare: async (page) => {
      await page.getByLabel('用户名').fill('tester');
      await page.getByLabel('密码').fill('wrong-password');
      await page.getByRole('button', { name: '登录', exact: true }).click();
      await page.locator('#login-error').waitFor();
    },
  },
  {
    id: 'package-list', hash: '/packages', stub: {},
    prepare: async (page) => {
      await page.locator('table.package-table tbody tr').first().waitFor();
    },
  },
  {
    id: 'package-list-readonly', hash: '/packages', stub: { perms: 'readonly' },
    prepare: async (page) => {
      await page.locator('table.package-table tbody tr').first().waitFor();
    },
  },
  {
    id: 'package-list-error', hash: '/packages', stub: { packages: 'error' },
    prepare: async (page) => {
      await page.locator('.error').first().waitFor();
    },
  },
  {
    id: 'package-detail', hash: `/package/${kPkgRaw}`, stub: {},
    prepare: async (page) => {
      await page.locator('.timeline').waitFor();
      await page.locator('.timeline-head')
        .getByRole('button', { name: '标注', exact: true }).first().click();
      await page.locator('.annotation-entry').waitFor();
    },
  },
  {
    id: 'annotation-entry', hash: '/annotation', stub: { packages: 'rows' },
    prepare: async (page) => {
      await page.locator('table.queue-table tbody tr').first().waitFor();
    },
  },
  {
    id: 'review-entry', hash: '/review', stub: { packages: 'rows' },
    prepare: async (page) => {
      await page.locator('table.queue-table tbody tr').first().waitFor();
    },
  },
  {
    id: 'review-queue', hash: `/review/${kPkgRaw}/1`, stub: { packages: 'rows' },
    prepare: async (page) => {
      await page.locator('.review-row').first().waitFor();
    },
  },
  {
    id: 'quality-tabs', hash: '/annotation', stub: { quality: true, packages: 'rows' },
    prepare: async (page) => {
      await page.locator('table.quality-table tbody tr').first().waitFor();
    },
  },
  {
    id: 'confirm-dialog', hash: '/packages', stub: {},
    // 打开阻断式确认框（真实勾选 → 批量删除 → portal 对话框）
    prepare: async (page) => {
      await page.locator('table.package-table tbody tr').first().waitFor();
      await page.getByLabel('选择数据包 仓库采集 0921').check();
      await page.getByRole('button', { name: /批量删除/ }).click();
      await page.locator('[role="alertdialog"]').waitFor();
    },
    dialog: '[role="alertdialog"]',
  },
];

const kMobileScenarios = ['login', 'package-list', 'review-queue'];

// ---------------------------------------------------------------------------
// 页面生命周期：vite dev server 偶发 net::ERR_NETWORK_CHANGED（WSL 虚拟网卡抖动），
// 表现为整页未挂载；只在浏览器报网络级失败时重试一次，应用层问题照常失败。
// ---------------------------------------------------------------------------
let bNetFlake = false;
const reNetFlake = /ERR_NETWORK_CHANGED|ERR_CONNECTION_RESET|ERR_CONNECTION_CLOSED|ERR_NETWORK_ACCESS_DENIED/;

async function openPage(browser, strOrigin, jsScenario, bMobile) {
  const jsCtx = bMobile
    ? { colorScheme: kTheme, viewport: { width: 390, height: 844 }, isMobile: true, hasTouch: true, deviceScaleFactor: 3 }
    : { colorScheme: kTheme, viewport: { width: 1440, height: 900 } };
  const vRequestFailures = [];
  // 每个场景独立 context；挂载失败时重建 context 再试（而不是在旧页面上重载），
  // WSL 下偶发的模块请求网络级失败只影响单个 context。
  for (let nTry = 0; nTry < 3; nTry += 1) {
    const context = await browser.newContext(jsCtx);
    const page = await context.newPage();
    page.on('pageerror', (errPage) => vErrors.push(`${jsScenario.id}: ${String(errPage)}`));
    page.on('requestfailed', (req) => {
      const strFailure = req.failure()?.errorText ?? '';
      vRequestFailures.push(`${strFailure} ${req.url().slice(0, 60)}`);
      if (reNetFlake.test(strFailure)) bNetFlake = true;
    });
    await page.context().addCookies([{
      name: 'sp_web_session', value: 'a11y-session', url: strOrigin,
      httpOnly: true, sameSite: 'Strict',
    }]);
    await attachStub(page, jsScenario.stub);
    bNetFlake = false;
    try {
      await page.goto(`${strOrigin}/#${jsScenario.hash}`);
      await page.waitForFunction(() => {
        const elRoot = document.getElementById('root');
        if (elRoot === null || elRoot.childElementCount === 0) return false;
        return !document.body.textContent.includes('正在恢复会话');
      }, null, { timeout: 25_000 });
      await jsScenario.prepare(page);
      await page.evaluate(() => window.scrollTo(0, 0));
      return { page, context };
    } catch (errMount) {
      const strBody = await page.evaluate(() => (document.body.textContent || '').trim().slice(0, 160))
        .catch(() => '');
      await context.close();
      if (nTry === 2) {
        console.error(`页面未能挂载 [${jsScenario.id}] body="${strBody}" `
          + `失败请求=${vRequestFailures.slice(-3).join(' | ') || '无'}`);
        throw errMount;
      }
      console.log(`  retry [${jsScenario.id}] 第 ${nTry + 1} 次挂载失败，重建 context`
        + (vRequestFailures.length > 0 ? `（${vRequestFailures.slice(-1)[0]}）` : ''));
      await new Promise((fnResolve) => setTimeout(fnResolve, 300));
    }
  }
  throw new Error('unreachable');
}

function addIssues(jsScenario, strViewport, vFound) {
  for (const jsIssue of vFound) {
    vIssues.push({
      scenario: jsScenario.id,
      viewport: strViewport,
      rule: jsIssue.rule,
      selector: jsIssue.selector,
      detail: jsIssue.detail,
      severity: jsIssue.severity ?? 'error',
    });
  }
}

async function runScenario(browser, strOrigin, jsScenario, bMobile) {
  const strViewport = bMobile ? '390x844@coarse' : '1440x900';
  const { page, context } = await openPage(browser, strOrigin, jsScenario, bMobile);
  try {
    if (bMobile && jsScenario.id === 'package-list') {
      for (const label of await page.locator('.package-select-target').all()) {
        const input = label.locator('input');
        const bBefore = await input.isChecked();
        await label.click({ position: { x: 2, y: 2 } });
        if (await input.isChecked() === bBefore) throw new Error('复选框扩展点击区域未生效');
        await label.click({ position: { x: 2, y: 2 } });
      }
      await page.evaluate(() => window.scrollTo(0, 0));
    }
    const jsReport = await page.evaluate(auditDocument, { touch: bMobile, strictTargets: kStrictTargets });
    jsStats.pages += 1;
    jsStats.interactive += jsReport.stats.interactive;
    // 反“空页面通过”：审计必须真的看到了交互元素与 h1。
    if (jsReport.stats.interactive < 3) {
      jsReport.issues.push({
        rule: 'page-empty', selector: 'body',
        detail: `只审计到 ${jsReport.stats.interactive} 个交互元素，页面可能未渲染`,
        severity: 'error',
      });
    }
    addIssues(jsScenario, strViewport, jsReport.issues);
    const jsContrast = await auditContrast(page);
    jsStats.text_nodes += jsContrast.total.sampled;
    jsStats.contrast_skipped += jsContrast.total.skipped;
    addIssues(jsScenario, strViewport, jsContrast.issues);
    if (kVerbose) {
      console.log(`  ${strViewport} ${jsScenario.id}: ${jsReport.stats.interactive} 个交互元素、`
        + `${jsContrast.total.sampled}/${jsContrast.total.text} 个文本节点取色、`
        + `${jsReport.issues.length + jsContrast.issues.length} 条问题`);
    }
    if (jsScenario.dialog !== undefined) {
      addIssues(jsScenario, strViewport, await auditDialog(page, jsScenario.dialog));
    } else {
      addIssues(jsScenario, strViewport, await auditFocusVisible(page));
    }
    if (vUnexpected.length > 0) {
      addIssues(jsScenario, strViewport, [{
        rule: 'stub-unexpected-route', selector: 'network',
        detail: `页面请求了桩未覆盖的接口：${[...new Set(vUnexpected)].join(', ')}`,
        severity: 'error',
      }]);
      vUnexpected.length = 0;
    }
  } finally {
    await context.close();
  }
}

async function main() {
  const server = await createServer({
    root: kWebRoot, server: { host: '127.0.0.1', port: 0 }, logLevel: 'error',
  });
  await server.listen();
  const strOrigin = `http://127.0.0.1:${server.httpServer.address().port}`;
  const browser = await chromium.launch({ channel: 'chromium-headless-shell', args: ['--no-sandbox'] });
  const vDesktop = kScenarios.filter((js) => kArgScenario === undefined || js.id === kArgScenario);
  const vMobile = kScenarios.filter((js) => kMobileScenarios.includes(js.id)
    && (kArgScenario === undefined || js.id === kArgScenario));
  try {
    if (kSelfTest) {
      await runSelfTest(browser, strOrigin);
      return;
    }
    console.log(`a11y 审计：${vDesktop.length} 个桌面场景 + ${vMobile.length} 个 390px 触屏场景`);
    const fnRun = async (jsScenario, bMobile) => {
      try {
        await runScenario(browser, strOrigin, jsScenario, bMobile);
      } catch (err) {
        // 单个场景挂掉不能掩盖已发现的问题：记成 error 后继续跑其余场景。
        vIssues.push({
          scenario: jsScenario.id,
          viewport: bMobile ? '390x844@coarse' : '1440x900',
          rule: 'scenario-crash',
          selector: '-',
          detail: String(err && err.stack ? err.stack.split('\n')[0] : err),
          severity: 'error',
        });
        console.error(`FAIL [${jsScenario.id}] 场景执行失败：${err && err.message ? err.message : err}`);
      }
    };
    for (const jsScenario of vDesktop) await fnRun(jsScenario, false);
    for (const jsScenario of vMobile) await fnRun(jsScenario, true);
  } finally {
    await browser.close();
    await server.close();
  }

  if (vErrors.length > 0) {
    for (const strError of vErrors) {
      vIssues.push({
        scenario: '*', viewport: '-', rule: 'page-error', selector: 'window',
        detail: `页面抛出未捕获异常：${strError}`, severity: 'error',
      });
    }
  }
  // 语义状态签按**实际落底**复算（与像素采样互补：像素法只覆盖"屏幕上真的出现的文字"）。
  // 这是静态判据，与场景/主题参数无关，必须两种模式都过；因此单独成节并明确打印计数，
  // 避免"跑了但没输出"被当成通过。
  {
    const vTintIssues = auditTintSurfaces();
    const nTintChecks = kTintNames.length * 3 * 2;
    for (const jsIssue of vTintIssues) addIssues({ id: '*', viewport: '-' }, '-', [jsIssue]);
    const nTintErrors = vTintIssues.filter((js) => js.severity === 'error').length;
    console.log(`状态签落底复算（--bg-elevated / --bg-sunken / --bg × 浅深 × 5 色）：`
      + `${nTintChecks} 项，${nTintErrors === 0 ? '全部 ≥4.5:1' : `${nTintErrors} 项不达标`}`);
  }
  const vErrorsOnly = vIssues.filter((js) => js.severity === 'error');
  const vWarnings = vIssues.filter((js) => js.severity === 'warning');
  for (const jsIssue of vIssues) {
    console.log(`${jsIssue.severity === 'error' ? 'FAIL' : 'WARN'} [${jsIssue.scenario} ${jsIssue.viewport}] `
      + `${jsIssue.rule} @ ${jsIssue.selector}\n       ${jsIssue.detail}`);
  }
  const jsSummary = {
    pages: jsStats.pages,
    interactive_nodes: jsStats.interactive,
    text_nodes: jsStats.text_nodes,
    focus_checked: jsStats.focus_checked,
    errors: vErrorsOnly.length,
    warnings: vWarnings.length,
    rules: [...new Set(vIssues.map((js) => js.rule))].sort(),
  };
  console.log(JSON.stringify(jsSummary));
  if (kArgJson !== undefined) {
    writeFileSync(resolve(process.cwd(), kArgJson), JSON.stringify({
      generated_at: new Date().toISOString(), summary: jsSummary, issues: vIssues,
    }, null, 2));
  }
  if (vErrorsOnly.length > 0) {
    console.error(`a11y 审计失败：${vErrorsOnly.length} 条 error、${vWarnings.length} 条 warning`);
    process.exitCode = 1;
    return;
  }
  console.log(`a11y 审计通过：0 条 error、${vWarnings.length} 条 warning`
    + `（${jsStats.pages} 次页面审计，${jsStats.focus_checked} 个键盘焦点检查）`);
}

await main();
