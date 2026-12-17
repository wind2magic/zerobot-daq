// 真实无头 Chromium：EventTimeline 拖拽的定位方式与提交合并（P1-10 判据）。
//
// 判据（与 docs/2026-10-21-multi-role-review-remediation-plan.md P1-10 同口径）：
//   1) 事件块/预览/刻度/网格线不再靠 left 定位：计算样式 left=0px、transform 非 none
//      （拖动时只改合成属性，不触发布局）；
//   2) pointermove 高频到达时，每帧最多一次 React 置位：60 次独立宏任务的 pointermove
//      只产生 ≤ 帧数的提交与 style 写入（改前逐事件提交 → 接近 60 次）；
//   3) 拖拽期间不读 getBoundingClientRect（无强制同步布局）：计数必须为 0。
//
// 做法：不启动整个应用，只把 EventTimeline 挂到一个夹具页（test_fixtures/
// timeline_harness.html）——断言的是真实组件 + 真实 styles.css 的计算样式，不需要后端桩。
// 用 MessageChannel 制造"同一帧内的多个独立宏任务 pointermove"，这是 rAF 合并在浏览器里
// 可判别的地方（同一任务内同步派发会被 React 自身批处理，测不出差别）。
//
// 运行：cd web && node smoke_timeline_transform.mjs
import { strict as assert } from 'node:assert';
import { chromium } from 'playwright-core';
import { createServer } from 'vite';

let nPass = 0;
let nFail = 0;
const vFailures = [];
const vPageErrors = [];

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
    console.error(`  ${err && err.stack ? String(err.stack).split('\n').slice(0, 12).join('\n  ') : String(err)}`);
  }
}

// 在页面里安装三个计数器：rAF 帧数、getBoundingClientRect 调用数、事件块 style 写入数。
// 计数器挂在 window 上，跨 evaluate 保留。
async function installCounters(page) {
  await page.evaluate(() => {
    window.__sp = {
      frames: 0,
      rectReads: 0,
      styleWrites: 0,
      renders: 0,
      eventChanges: 0,
      observer: null,
    };
    const fnOrig = Element.prototype.getBoundingClientRect;
    Element.prototype.getBoundingClientRect = function patched() {
      window.__sp.rectReads += 1;
      return fnOrig.call(this);
    };
  });
}

// 拖动期间同步计数：重置计数器 → 用 MessageChannel 逐宏任务派发 pointermove →
// 等到合帧回调执行完。返回拖拽窗口内的计数与拖拽前后的事件块几何。
async function dragWithHighFrequencyMoves(page, { nSteps, dx, strSelector, nStartX, nStartY }) {
  return await page.evaluate(async (jsOpt) => {
    const el = document.querySelector(jsOpt.strSelector);
    const track = document.querySelector('.timeline-track');
    const n = window.__sp;
    n.frames = 0;
    n.rectReads = 0;
    n.styleWrites = 0;
    window.__spTimeline.renders = 0;
    window.__spTimeline.eventChanges = 0;
    const fnBefore = getComputedStyle(el).transform;

    // 只统计拖拽会写的事件块/预览带 style（属性 → DOM 写次数）；刻度/网格线不在拖拽路径上。
    // 观察子树而非固定节点：预览带是拖拽开始后才插入的，插入时无法预先 observe。
    const observer = new MutationObserver((vRecords) => {
      for (const jsRecord of vRecords) {
        if (jsRecord.type !== 'attributes' || jsRecord.attributeName !== 'style') continue;
        const elTarget = jsRecord.target;
        if (elTarget.classList?.contains('event') || elTarget.classList?.contains('event-preview')) {
          n.styleWrites += 1;
        }
      }
    });
    observer.observe(track, { attributes: true, attributeFilter: ['style'], subtree: true });

    // 从拖拽开始到合并提交完成期间的 rAF 帧数。停止标记在"再等两帧"之后才置位，
    // 计帧器因此覆盖合并回调执行的那一帧与随后的提交帧（不会漏计为 0）。
    let bStop = false;
    let fnResolveFrames;
    const pFrames = new Promise((fnResolve) => { fnResolveFrames = fnResolve; });
    const tick = () => {
      if (bStop) { fnResolveFrames(); return; }
      n.frames += 1;
      requestAnimationFrame(tick);
    };
    requestAnimationFrame(tick);

    // 逐个宏任务派发（MessageChannel 不经过 timer 的 4ms 嵌套钳制，一帧内能跑完多步；
    // 若逐条同步派发会被 React 自动批处理成 1 次提交，测不出合并效果）。
    await new Promise((fnResolve) => {
      const ch = new MessageChannel();
      let i = 0;
      ch.port1.onmessage = () => {
        if (i >= jsOpt.nSteps) {
          // 不在这里停止计帧：合并回调与 React 提交发生在随后的帧里。
          ch.port1.close();
          fnResolve();
          return;
        }
        i += 1;
        el.dispatchEvent(new PointerEvent('pointermove', {
          bubbles: true, cancelable: true,
          clientX: jsOpt.nStartX + i * jsOpt.dx,
          clientY: jsOpt.nStartY,
          pointerId: 1, pointerType: 'mouse', isPrimary: true,
        }));
        ch.port2.postMessage(0);
      };
      ch.port2.postMessage(0);
    });
    // 等两帧：合并后的置位 → React 提交 → MutationObserver 回调；之后才停计帧。
    await new Promise((fnResolve) => requestAnimationFrame(() => requestAnimationFrame(fnResolve)));
    bStop = true;
    await pFrames;
    observer.disconnect();

    const jsStyle = getComputedStyle(el);
    return {
      nRenders: window.__spTimeline.renders,
      nEventChanges: window.__spTimeline.eventChanges,
      nFrames: n.frames,
      nRectReads: n.rectReads,
      nStyleWrites: n.styleWrites,
      strTransformBefore: fnBefore,
      strTransformAfter: jsStyle.transform,
      strLeft: jsStyle.left,
      strWidth: jsStyle.width,
    };
  }, { nSteps, dx, strSelector, nStartX, nStartY });
}

const server = await createServer({ server: { host: '127.0.0.1', port: 0 }, logLevel: 'error' });
await server.listen();
const nPort = server.httpServer.address().port;
let browser;
try {
  browser = await chromium.launch({ channel: 'chromium-headless-shell', args: ['--no-sandbox'] });
  const page = await browser.newPage({ viewport: { width: 1000, height: 700 } });
  page.on('pageerror', (errPage) => vPageErrors.push(String(errPage)));
  await page.goto(`http://127.0.0.1:${nPort}/test_fixtures/timeline_harness.html`);
  await page.locator('.timeline-track .event').first().waitFor({ timeout: 20000 });
  assert.equal(await page.locator('.timeline-track .event').count(), 3, '夹具应渲染 3 个事件块');
  await installCounters(page);
  await runCheck('点击非右边界事件后播放头定位到事件起点', async () => {
    const locEvent = page.locator('.timeline-track .event').first();
    const box = await locEvent.boundingBox();
    assert.ok(box !== null, '应能取得首个事件边界');
    await page.mouse.click(box.x + box.width / 2, box.y + box.height / 2);
    const nCurrentUs = await page.evaluate(() => window.__spTimeline.currentUs);
    assert.equal(nCurrentUs, 500_000, '点击 0.5s 事件后播放头应在 0.5s，而非 duration/end');
  });

  // ============ 判据 1：定位只走 transform ============
  await runCheck('事件块/预览/刻度/网格线用 transform 定位（计算样式 left=0px，transform 非 none）', async () => {
    const jsGeom = await page.evaluate(() => {
      const fnRead = (strSel) => {
        const el = document.querySelector(strSel);
        if (el === null) return null;
        const jsCs = getComputedStyle(el);
        return { strLeft: jsCs.left, strTransform: jsCs.transform };
      };
      return {
        event: fnRead('.timeline-track .event'),
        gridLine: fnRead('.timeline-track .grid-line'),
        tick: fnRead('.timeline-ruler .tick'),
      };
    });
    for (const [strName, jsOne] of Object.entries(jsGeom)) {
      assert.ok(jsOne !== null, `应能定位到 ${strName}`);
      assert.equal(jsOne.strLeft, '0px', `${strName} 的 left 必须是 0px（位置交给 transform）`);
      assert.notEqual(jsOne.strTransform, 'none', `${strName} 的 transform 不得为 none`);
      assert.match(jsOne.strTransform, /^matrix\(/, `${strName} transform 应是矩阵形式（实际 ${jsOne.strTransform}）`);
    }
    // 刻度还必须保留 -50% 居中：transform 的平移量随刻度位置变化，而不是全部压在 0。
    const vTickX = await page.evaluate(() =>
      [...document.querySelectorAll('.timeline-ruler .tick')]
        .map((el) => new DOMMatrix(getComputedStyle(el).transform).e));
    assert.ok(vTickX.length >= 2, `刻度应有多个（实际 ${vTickX.length}）`);
    assert.ok(new Set(vTickX.map((x) => Math.round(x))).size > 1, '刻度 transform 的横向位移各不相同');
  });

  // ============ 判据 2：平移拖拽的提交合并 ============
  await runCheck('事件块平移拖动：60 次高频 pointermove 的提交/style 写入 ≤ 帧数（每帧最多一次）', async () => {
    const box = await page.locator('.timeline-track .event').first().boundingBox();
    assert.ok(box !== null, '应能拿到事件块边界');
    const nStartX = box.x + box.width / 2;
    const nStartY = box.y + box.height / 2;
    await page.mouse.move(nStartX, nStartY);
    await page.mouse.down();
    // 捕获必须挂在轨道容器上：拖动中事件块会被重排，挂在事件块上会因节点移动丢捕获。
    assert.ok(await page.evaluate(() => document.querySelector('.timeline-track').hasPointerCapture(1)),
              '指针捕获挂在轨道容器上（事件块重排不会丢捕获）');
    assert.ok(!(await page.evaluate(() => document.querySelector('.event.selected').hasPointerCapture(1))),
              '事件块自身不持有捕获（避免节点重排时被浏览器释放）');
    // 真实 pointerdown 已把左边界缓存进组件；从这里开始不应再读 rect。
    const jsRun = await dragWithHighFrequencyMoves(page, {
      nSteps: 60, dx: 2, strSelector: '.timeline-track .event', nStartX, nStartY,
    });
    await page.mouse.up();
    console.log(`   平移拖动：renders=${jsRun.nRenders} frames=${jsRun.nFrames} ` +
                `styleWrites=${jsRun.nStyleWrites} rectReads=${jsRun.nRectReads} ` +
                `eventChanges=${jsRun.nEventChanges}`);
    assert.ok(jsRun.nEventChanges >= 1, '拖拽应至少产生一次事件变更（不是空跑）');
    assert.equal(jsRun.nRectReads, 0, '拖拽期间不得调用 getBoundingClientRect（无强制同步布局）');
    assert.ok(jsRun.nFrames >= 2, `拖拽窗口应跨多帧（实际 ${jsRun.nFrames}）`);
    assert.ok(jsRun.nRenders <= jsRun.nFrames + 2,
              `每帧最多一次提交：renders=${jsRun.nRenders} 应 ≤ frames+2=${jsRun.nFrames + 2}`);
    assert.ok(jsRun.nRenders < 60 / 4,
              `60 次 pointermove 的提交数应远小于事件数（实际 ${jsRun.nRenders}）`);
    assert.ok(jsRun.nStyleWrites <= jsRun.nRenders * 3 + 2,
              `事件块 style 写入应随提交次数而非事件次数增长：${jsRun.nStyleWrites} 应 ≤ ${jsRun.nRenders * 3 + 2}`);
    assert.notEqual(jsRun.strTransformAfter, jsRun.strTransformBefore, '拖动后事件块位置应发生变化');
    assert.equal(jsRun.strLeft, '0px', '拖动后 left 仍是 0px（位置只由 transform 提供）');
  });

  // ============ 回归：拖动中事件块重排不得让手势"卡住" ============
  await runCheck('拖动中事件块重排后松开指针，移动鼠标不得继续平移（手势已结束）', async () => {
    // 上一次平移把事件拖过了另一个事件的起点 → React 按时间顺序重排了 keyed 子节点。
    // 若 pointer capture 仍挂在事件块上，节点移动会让浏览器释放捕获、pointerup 落到轨道，
    // 手势状态停在"拖动中"——之后仅移动鼠标就会继续平移事件（改前实测 transform 会变）。
    const locSelected = page.locator('.event.selected').first();
    const box = await locSelected.boundingBox();
    assert.ok(box !== null, '应能拿到选中事件边界');
    const strBefore = await locSelected.getAttribute('style');
    await page.mouse.move(box.x + box.width / 2 + 30, box.y + box.height / 2);
    await page.evaluate(() => new Promise((fnResolve) =>
      requestAnimationFrame(() => requestAnimationFrame(fnResolve))));
    const strAfter = await locSelected.getAttribute('style');
    assert.equal(strAfter, strBefore,
                 '松开后仅移动鼠标不得改变事件样式（手势必须已结束）');
  });

  // ============ 判据 2 续：调边界手柄也走同一合并路径 ============
  await runCheck('拖拽右端手柄：高频 pointermove 同样按帧合并，宽度变化生效', async () => {
    const locHandle = page.locator('.event.selected .handle.end').first();
    const locFallback = page.locator('.timeline-track .event .handle.end').first();
    const locUse = (await locHandle.count()) > 0 ? locHandle : locFallback;
    const box = await locUse.boundingBox();
    assert.ok(box !== null, '应能拿到手柄边界');
    const nStartX = box.x + box.width / 2;
    const nStartY = box.y + box.height / 2;
    const strWidthBefore = await page.locator('.event.selected').first()
      .evaluate((el) => getComputedStyle(el).width).catch(() => null);
    await page.mouse.move(nStartX, nStartY);
    await page.mouse.down();
    const jsRun = await dragWithHighFrequencyMoves(page, {
      nSteps: 40, dx: 2, strSelector: '.event.selected', nStartX, nStartY,
    });
    await page.mouse.up();
    // 手柄拖动后宽度应变大（从左端到右端被拉长）。
    const strWidthAfter = await page.locator('.event.selected').first()
      .evaluate((el) => getComputedStyle(el).width);
    console.log(`   调边界：renders=${jsRun.nRenders} frames=${jsRun.nFrames} ` +
                `styleWrites=${jsRun.nStyleWrites} rectReads=${jsRun.nRectReads} ` +
                `width ${strWidthBefore} → ${strWidthAfter}`);
    assert.ok(jsRun.nEventChanges >= 1, '调边界应至少产生一次事件变更');
    assert.equal(jsRun.nRectReads, 0, '调边界期间不得读 getBoundingClientRect');
    assert.ok(jsRun.nFrames >= 2, `调边界窗口应跨多帧（实际 ${jsRun.nFrames}）`);
    assert.ok(jsRun.nRenders <= jsRun.nFrames + 2,
              `调边界每帧最多一次提交：renders=${jsRun.nRenders} 应 ≤ frames+2=${jsRun.nFrames + 2}`);
    assert.ok(jsRun.nRenders < 40 / 4,
              `40 次 pointermove 的提交数应远小于事件数（实际 ${jsRun.nRenders}）`);
    assert.notEqual(strWidthAfter, strWidthBefore, '拉长右端手柄后宽度应变化');
  });

  // ============ 判据 2 续：标尺拖动定位播放头也按帧合并 ============
  await runCheck('标尺拖动定位：pointermove 按帧合并，拖拽期间不读 getBoundingClientRect', async () => {
    const box = await page.locator('.timeline-ruler').boundingBox();
    assert.ok(box !== null, '应能拿到标尺边界');
    const nStartX = box.x + box.width * 0.3;
    const nStartY = box.y + box.height / 2;
    await page.mouse.move(nStartX, nStartY);
    await page.mouse.down();
    const jsRun = await dragWithHighFrequencyMoves(page, {
      nSteps: 40, dx: 1.5, strSelector: '.timeline-ruler', nStartX, nStartY,
    });
    await page.mouse.up();
    // 播放头位置（transform）应随拖动改变，证明拖动真的产生了定位请求。
    const strPlayhead = await page.evaluate(() =>
      getComputedStyle(document.querySelector('.playhead')).transform);
    console.log(`   标尺拖动：renders=${jsRun.nRenders} frames=${jsRun.nFrames} ` +
                `rectReads=${jsRun.nRectReads} 播放头 ${strPlayhead}`);
    assert.equal(jsRun.nRectReads, 0, '标尺拖动期间不得读 getBoundingClientRect');
    assert.ok(jsRun.nFrames >= 2, `标尺拖动窗口应跨多帧（实际 ${jsRun.nFrames}）`);
    assert.ok(jsRun.nEventChanges === 0, '标尺拖动不应改动事件（只定位播放头）');
    assert.ok(jsRun.nRenders <= jsRun.nFrames + 2,
              `标尺拖动每帧最多一次提交：renders=${jsRun.nRenders} 应 ≤ frames+2=${jsRun.nFrames + 2}`);
    assert.ok(jsRun.nRenders < 40 / 4,
              `40 次 pointermove 的提交数应远小于事件数（实际 ${jsRun.nRenders}）`);
    assert.notEqual(strPlayhead, 'none', '播放头应有 transform 位置');
  });

  // ============ 判据 2 续：画布拖拽创建区间也按帧合并，预览带同样 transform 定位 ============
  await runCheck('画布拖拽创建：预览带 transform 定位，pointermove 按帧合并', async () => {
    const box = await page.locator('.timeline-track').boundingBox();
    assert.ok(box !== null, '应能拿到轨道边界');
    // 右侧空白处（最后一个事件结束于总时长的 80% 附近），确保 pointerdown 落在画布而不是事件块。
    const nStartX = box.x + box.width - 20;
    const nStartY = box.y + 20;
    const nEventsBefore = await page.locator('.timeline-track .event').count();
    await page.mouse.move(nStartX, nStartY);
    await page.mouse.down();
    const jsRun = await dragWithHighFrequencyMoves(page, {
      nSteps: 40, dx: -1, strSelector: '.timeline-track', nStartX, nStartY,
    });
    // 拖拽仍在进行：预览带应已可见且只用 transform 定位。
    const jsPreview = await page.evaluate(() => {
      const el = document.querySelector('.event-preview');
      if (el === null) return null;
      const jsCs = getComputedStyle(el);
      return { strLeft: jsCs.left, strTransform: jsCs.transform, strWidth: jsCs.width };
    });
    await page.mouse.up();
    const nEventsAfter = await page.locator('.timeline-track .event').count();
    console.log(`   画布拖拽：renders=${jsRun.nRenders} frames=${jsRun.nFrames} ` +
                `rectReads=${jsRun.nRectReads} 事件 ${nEventsBefore} → ${nEventsAfter}`);
    assert.ok(jsPreview !== null, '拖拽中应出现区间预览带');
    assert.equal(jsPreview.strLeft, '0px', '预览带 left 必须是 0px（位置交给 transform）');
    assert.notEqual(jsPreview.strTransform, 'none', '预览带 transform 不得为 none');
    assert.equal(jsRun.nRectReads, 0, '画布拖拽期间不得读 getBoundingClientRect');
    assert.ok(jsRun.nFrames >= 2, `画布拖拽窗口应跨多帧（实际 ${jsRun.nFrames}）`);
    // 画布路径的置位发生在 EventTimeline 内部（预览带），父组件不重渲染——用预览带的
    // style 写入次数衡量 DOM 写入是否按帧合并（改前逐 pointermove 写 40 次）。
    assert.ok(jsRun.nStyleWrites <= jsRun.nFrames + 2,
              `预览带 style 写入每帧最多一次：${jsRun.nStyleWrites} 应 ≤ frames+2=${jsRun.nFrames + 2}`);
    assert.ok(jsRun.nStyleWrites < 40 / 4,
              `40 次 pointermove 的 DOM 写入应远小于事件数（实际 ${jsRun.nStyleWrites}）`);
    // 松手后应创建一个新事件（拖拽距离超过阈值 → 区间事件）。
    assert.equal(nEventsAfter, nEventsBefore + 1, '画布拖拽超过阈值应创建一个区间事件');
  });

  // ============ 页面无未捕获异常 ============
  await runCheck('页面无未捕获异常', () => {
    assert.deepEqual(vPageErrors, [], `页面存在未捕获异常：\n  ${vPageErrors.join('\n  ')}`);
  });
} finally {
  await browser?.close();
  await server.close();
  console.log(`PASS ${nPass} / FAIL ${nFail}`);
  if (nFail > 0) {
    for (const strName of vFailures) console.error(`  - FAIL ${strName}`);
  }
  process.exitCode = nFail > 0 ? 1 : 0;
}
