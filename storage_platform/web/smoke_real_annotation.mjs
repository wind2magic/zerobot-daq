#!/usr/bin/env node
/**
 * 真实标注业务闭环浏览器 E2E（前端 P1）：**不桩任何业务 API**。
 *
 * 业务结果由真实后端产生；故障注入仅断开请求或丢弃上游已成功保存的响应。
 * 所有请求都打到真实启动的 build/storage-server（分布式引擎 + 真实 RocksDB/ChunkStore），
 * 标注工作台的租约领取、草稿自动保存、提交发布、审核决策全部走实际实现。
 *
 * 启动链路：
 *   1. 临时 STORAGE_ROOT；用 storage-server 的 bootstrap-* 子命令**离线**建项目、
 *      写令牌（造数据用）与两个账号（密码只经 stdin 传入，绝不出现在命令行）。
 *   2. 先起 Vite（拿到 UI 来源），再起真实后端：dev proxy 用字符串 target，Vite 会
 *      changeOrigin=true，登录接口的同源校验需要把 UI 来源列入 CORS_ALLOWED_ORIGIN。
 *   3. 用 web/test_fixtures/real_annotation_fixture.py 经**公开上传/发布接口**造一个最小
 *      LeRobot v3 派生数据集、一个预览包与一个质检报告包（只造数据，不做任何断言）。
 *   4. E2E 自己经公开 API 完成能力识别 → 标签 → prepare（幂等）→ 以公开 Worker 接口
 *      （conversions/claim + complete）把预览任务回报为 SUCCEEDED → 断言 READY。
 *      预览索引与 source 一致性由**服务端**真实校验（索引不合法会停在 QUEUED/FAILED）。
 *   5. chromium-headless-shell 真实登录 → 标注工作台 → 审核工作台。
 *
 * 覆盖流程（浏览器内真实交互，请求全部打到后端）：
 *   登录（含一次错误密码反向验证）→ 选择项目 → 标注工作台加载（READY / episode 下拉 /
 *   真实媒体 URL）→ 他人持锁时只读 → 释放后自动取得租约 → 拖拽时间轴创建事件 →
 *   改结果与任务指令 → 自动保存落盘 → 提交质检 → 发布为源包新版本 →
 *   审核工作台读取真实质检报告并自动领取 → 提交「通过」审核决策 → 刷新后读回。
 *
 * 反向断言（证明不是"空桩也能过"）：
 *   R1 另一账号持租约时：工作台只读、显示持有者，点「领取编辑权」被服务端 409 拒绝；
 *      随后服务端租约持有者仍是对方（未被静默抢占）。
 *   R2 准备未就绪（READY 之前）领取 → 409 invalid_state。
 *   R3 陈旧标签修订号 → 409 label_conflict。
 *   R4 陈旧草稿修订号（提交后再写一次同 expected_revision）→ 409 draft_conflict。
 *   R5 提交前源包只有 v1；提交后才有 v2 且 latest_version=2 —— 版本号由服务端分配。
 *
 * 运行：cd web && node smoke_real_annotation.mjs
 * 可选环境变量：
 *   SP_E2E_BROWSER           chromium（默认）/ firefox / webkit
 *   SP_E2E_KEEP_WORK         1 保留日志、JSON、截图与 trace.zip；默认清理
 *   SP_TEST_SERVER_BIN        后端二进制路径（默认 <repo>/build/storage-server）
 *   SP_PYTHON                 Python 解释器（默认 python3，用于夹具与依赖自检）
 *   SP_ANNOT_E2E_TIMEOUT_MS   总超时（默认 300000）
 *
 * 退出码：0 通过；1 断言/流程失败；2 环境缺失（后端二进制、浏览器、Python/夹具、Vite）；
 * 3 超时。**缺后端/浏览器/Python 依赖一律 exit 2，不会 skip 成 0。**
 *
 * 清理：浏览器、Vite、storage-server 子进程与临时目录在 finally/信号处理里统一回收。
 */
import { spawn, spawnSync } from 'node:child_process';
import { existsSync, accessSync, constants as fsConstants, openSync, closeSync } from 'node:fs';
import { mkdtemp, mkdir, rm, readFile, writeFile } from 'node:fs/promises';
import net from 'node:net';
import { get as getHttps } from 'node:https';
import os from 'node:os';
import path from 'node:path';
import { fileURLToPath } from 'node:url';

// ---- 固定标识 ----
const kRepoRoot = path.resolve(path.dirname(fileURLToPath(import.meta.url)), '..');
const kWebDir = path.join(kRepoRoot, 'web');
const kFixturePath = path.join(kWebDir, 'test_fixtures', 'real_annotation_fixture.py');
const kProjectName = '真实标注项目';
const kUsername = 'annot.e2e';
const kUsernameOther = 'annot.e2e.other';
const kDisplayNameOther = '标注员B';
// 密码只经 stdin 传给 bootstrap-user；不出现命令行、不写日志、不进 URL。
const kPassword = process.env.SP_ANNOT_E2E_PASSWORD || 'real-annotation-e2e-pw-01';
const kPasswordOther = process.env.SP_ANNOT_E2E_PASSWORD_OTHER || 'real-annotation-e2e-pw-02';
const kPasswordWrong = 'wrong-password-reverse-check';
const kLabelName = '抓取';
const kInstructionText = '把红色杯子放到盒子里。';
const kTotalTimeoutMs = Number(process.env.SP_ANNOT_E2E_TIMEOUT_MS ?? 300_000);

// ---- 运行状态 ----
const strTmpRoot = await mkdtemp(path.join(os.tmpdir(), 'sp-real-annotation-'));
let hBackend = null;
let hVite = null;
let hBrowser = null;
let jsPage = null;
let nBackendLogFd = null;
let bCleaned = false;
let bTimedOut = false;
const vChildren = new Set();
let nPass = 0;
const vFailures = [];
const jsStats = {
  nV1Requests: 0,
  vV1Recent: [],
  nV1ServerErrors: [],
  vFailedRequests: [],
  vPageErrors: [],
  vConsoleErrors: [],
  nApiCalls: 0,
  vExpectedNetworkFailures: [],
  nStartMs: Date.now(),
  nReadyMs: 0,
  nFixtureMs: 0,
  nLabelRevision: 0,
  nDraftRevision: 0,
  nPublishedVersion: 0,
  nReviewSeq: 0,
  nCameraFeeds: 0,
  nTimelineEvents: 0,
  vStages: [],
};

// ---- 输出与退出码 ----
function log(strMessage) {
  console.log(strMessage);
}
function check(bCondition, strMessage) {
  if (!bCondition) throw new Error(strMessage);
}
function ok(strName, strDetail) {
  nPass += 1;
  console.log(`ok ${strName}${strDetail ? `（${strDetail}）` : ''}`);
}
function sleep(nMs) {
  return new Promise((fnResolve) => setTimeout(fnResolve, nMs));
}
function escapeRegExp(strText) {
  return strText.replace(/[.*+?^${}()|[\]\\]/g, '\\$&');
}
function seconds(nFromMs) {
  return `${((Date.now() - nFromMs) / 1000).toFixed(1)}s`;
}

/** 打印失败现场：最后若干 /v1 请求、页面地址与文本。 */
async function dumpScene() {
  if (jsPage === null) return;
  const vTail = jsStats.vV1Recent.slice(-25);
  console.error(`  --- 最近 /v1 请求（共 ${jsStats.nV1Requests} 条）---`);
  for (const jsReq of vTail) {
    console.error(`  ${jsReq.strMethod.padEnd(6)} ${jsReq.strPath} → ${jsReq.nStatus ?? '(未完成)'}`);
  }
  try {
    console.error(`  地址栏：${jsPage.url()}`);
    console.error(`  hash：${await jsPage.evaluate(() => window.location.hash)}`);
    const strBody = await jsPage.locator('body').innerText();
    console.error(`  页面文本（截断）：${strBody.slice(0, 1600)}`);
    if (jsStats.vPageErrors.length > 0) {
      console.error(`  页面异常：${jsStats.vPageErrors.join('；').slice(0, 800)}`);
    }
    if (jsStats.vConsoleErrors.length > 0) {
      console.error(`  控制台错误：${jsStats.vConsoleErrors.slice(-5).join('；').slice(0, 800)}`);
    }
    if (jsStats.vFailedRequests.length > 0) {
      console.error(`  失败请求：${jsStats.vFailedRequests.slice(-5).join('；')}`);
    }
  } catch (err) {
    console.error(`  （页面不可读：${String(err)}）`);
  }
}

async function stage(strName, fnRun) {
  const nStart = Date.now();
  log(`\n▶ ${strName}`);
  try {
    const jsValue = await fnRun();
    const strDuration = seconds(nStart);
    jsStats.vStages.push({ strName, strDuration });
    ok(strName, strDuration);
    return jsValue;
  } catch (err) {
    vFailures.push(strName);
    console.error(`FAIL ${strName}`);
    console.error(`  ${err && err.stack ? String(err.stack).split('\n').slice(0, 12).join('\n  ') : String(err)}`);
    await dumpScene();
    throw err;
  }
}

// ---- 环境解析（缺失一律 exit 2，不静默跳过）----
function dieEnvironment(strMessage) {
  console.error(`\n错误：${strMessage}`);
  console.error('真实标注 E2E 需要已编译的后端、本地 chromium-headless-shell 与 Python 依赖，缺失时不会跳过。');
  process.exitCode = 2;
  throw new Error(`ENV: ${strMessage}`);
}

function resolveServerBin() {
  const strExplicit = (process.env.SP_TEST_SERVER_BIN ?? '').trim();
  const strBin = strExplicit
    ? path.resolve(strExplicit)
    : path.join(kRepoRoot, 'build', 'storage-server');
  const strReason = !existsSync(strBin)
    ? '路径不存在'
    : (() => {
        try {
          accessSync(strBin, fsConstants.X_OK);
          return null;
        } catch {
          return '没有可执行权限';
        }
      })();
  if (strReason !== null) {
    const strPrefix = strExplicit ? 'SP_TEST_SERVER_BIN 指定的后端二进制不可用' : '缺少后端二进制';
    dieEnvironment(`${strPrefix}：${strBin}（${strReason}）。先 cmake --build build，或用 SP_TEST_SERVER_BIN 指定。`);
  }
  return strBin;
}

/** Python 解释器 + 夹具依赖（sp_client/requests）自检；缺一个即 exit 2。 */
function resolvePython() {
  const strPython = (process.env.SP_PYTHON ?? 'python3').trim() || 'python3';
  const resProbe = spawnSync(
    strPython,
    [
      '-c',
      [
        'import sys',
        `sys.path.insert(0, ${JSON.stringify(path.join(kRepoRoot, 'python'))})`,
        'import sp_client, requests',
        'sys.stdout.write(sys.version.split()[0])',
      ].join('\n'),
    ],
    { encoding: 'utf8' },
  );
  if (resProbe.error || resProbe.status !== 0) {
    dieEnvironment(
      `Python（${strPython}）不可用或缺少夹具依赖（sp_client/requests）：` +
        `${resProbe.error?.message ?? (resProbe.stderr || '').trim() ?? '未知原因'}`,
    );
  }
  if (!existsSync(kFixturePath)) dieEnvironment(`缺少数据夹具：${kFixturePath}`);
  return strPython;
}

async function launchBrowser() {
  let jsPlaywright;
  try {
    jsPlaywright = await import('playwright-core');
  } catch (err) {
    dieEnvironment(`无法加载 playwright-core（先在 web/ 执行 npm ci）：${String(err)}`);
  }
  try {
    const strBrowser = process.env.SP_E2E_BROWSER || 'chromium';
    if (!['chromium', 'firefox', 'webkit'].includes(strBrowser)) dieEnvironment('SP_E2E_BROWSER 必须是 chromium/firefox/webkit');
    log('  浏览器引擎：' + strBrowser);
    if (strBrowser !== 'chromium') return await jsPlaywright[strBrowser].launch();
    return await jsPlaywright.chromium.launch({
      channel: 'chromium-headless-shell',
      args: [
        '--no-sandbox',
        '--no-proxy-server',
        '--disable-background-networking',
        '--disable-component-update',
        '--disable-sync',
        '--no-first-run',
        '--disable-default-apps',
        // 预览视频是夹具构造的占位字节（不依赖本机编解码环境）：静音 + 放开自动播放
        // 让 <video> 在无头环境里也真实发起 /v1/annotation-previews 媒体请求。
        '--mute-audio',
        '--autoplay-policy=no-user-gesture-required',
      ],
    });
  } catch (err) {
    const vLines = String(err && err.message ? err.message : err)
      .split('\n')
      .map((strLine) => strLine.replace(/[║╔╗╚╝═]/g, ' ').trim())
      .filter((strLine) => strLine.length > 0);
    dieEnvironment(
      `无法启动 chromium-headless-shell：${vLines.slice(0, 2).join(' ').slice(0, 300)}。` +
        '请先安装浏览器（npx playwright install chromium-headless-shell）。',
    );
  }
}

async function startVite(strApiOrigin) {
  process.env.SP_API_ORIGIN = strApiOrigin;
  if (kUiScheme === 'https') {
    // WebKit 不接受 HTTP 回环地址的 Secure Cookie；使用真实 TLS，不改 Cookie 属性。
    const strKey = path.join(strTmpRoot, 'ui-test.key');
    const strCert = path.join(strTmpRoot, 'ui-test.crt');
    const resTls = spawnSync('openssl', ['req', '-x509', '-newkey', 'rsa:2048', '-nodes',
      '-days', '1', '-subj', '/CN=127.0.0.1', '-addext', 'subjectAltName=IP:127.0.0.1',
      '-keyout', strKey, '-out', strCert], { encoding: 'utf8' });
    if (resTls.error || resTls.status !== 0) dieEnvironment('无法生成本地 HTTPS 测试证书：需要 openssl');
    jsUiTls = { key: await readFile(strKey), cert: await readFile(strCert) };
  }
  let jsVite;
  try {
    jsVite = await import('vite');
  } catch (err) {
    dieEnvironment(`无法加载 vite（先在 web/ 执行 npm ci）：${String(err)}`);
  }
  let strLastError = '';
  for (let nAttempt = 0; nAttempt < 3; nAttempt += 1) {
    if (bCleaned) throw new Error('清理已开始，放弃 Vite 实例');
    const nPort = await freePort();
    try {
      const hServer = await jsVite.createServer({
        root: kWebDir,
        configFile: path.join(kWebDir, 'vite.config.ts'),
        logLevel: 'error',
        server: { host: '127.0.0.1', port: nPort, strictPort: true, https: jsUiTls },
      });
      await hServer.listen();
      if (bCleaned) {
        await hServer.close();
        throw new Error('清理已开始，放弃 Vite 实例');
      }
      const hAddr = hServer.httpServer?.address();
      if (hAddr !== null && typeof hAddr === 'object') {
        jsStats.hWarmupPromise = warmUpVite(`${kUiScheme}://127.0.0.1:${hAddr.port}`).catch(() => false);
      }
      return hServer;
    } catch (err) {
      strLastError = String(err && err.message ? err.message : err);
      await sleep(200);
    }
  }
  dieEnvironment(`Vite dev server 启动失败：${strLastError}`);
}

/**
 * 预转换首屏与懒加载路由模块：Vite 首次遇到新依赖会重新预构建并强制整页刷新，
 * 若撞上 React.lazy 的动态 import，浏览器会拿到 "Failed to fetch dynamically
 * imported module"。失败不致命（真出问题会在流程里以真实失败暴露）。
 */
async function warmUpStatus(strUrl, nTimeout) {
  if (!jsUiTls) {
    const response = await fetch(strUrl, { signal: AbortSignal.timeout(nTimeout) });
    await response.text();
    return response.status;
  }
  return await new Promise((resolve, reject) => {
    const request = getHttps(strUrl, { ca: jsUiTls.cert }, (response) => {
      response.on('error', reject);
      response.on('end', () => resolve(response.statusCode));
      response.resume();
    });
    request.setTimeout(nTimeout, () => request.destroy(new Error('Vite warmup timed out')));
    request.on('error', reject);
  });
}

async function warmUpVite(strBase) {
  const vModules = [
    '/src/main.tsx',
    '/src/pages/Annotation.tsx',
    '/src/pages/ReviewWorkbench.tsx',
    '/src/pages/annotation/useAnnotationWorkspace.ts',
  ];
  const nEnd = Date.now() + 20_000;
  for (let nRound = 0; nRound < 3; nRound += 1) {
    let bAllOk = true;
    for (const strModule of vModules) {
      if (Date.now() > nEnd) return false;
      try {
        const nStatus = await warmUpStatus(`${strBase}${strModule}`, 15_000);
        if (nStatus !== 200) bAllOk = false;
      } catch {
        bAllOk = false;
      }
    }
    if (bAllOk) {
      try {
        const nStatus = await warmUpStatus(`${strBase}/node_modules/.vite/deps/react.js`, 10_000);
        if (nStatus === 200) return true;
      } catch {
        /* 下一轮再试 */
      }
    }
    await sleep(300);
  }
  return false;
}

// ---- 进程与就绪等待 ----
function freePort() {
  return new Promise((fnResolve, fnReject) => {
    const hSock = net.createServer();
    hSock.unref();
    hSock.on('error', fnReject);
    hSock.listen(0, '127.0.0.1', () => {
      const nPort = hSock.address().port;
      hSock.close(() => fnResolve(nPort));
    });
  });
}

function runBootstrap(vArgs, optInput) {
  const res = spawnSync(strServerBin, vArgs, {
    env: { ...process.env, STORAGE_ROOT: strStorageRoot },
    input: optInput,
    encoding: 'utf8',
    maxBuffer: 8 << 20,
  });
  if (res.error) throw new Error(`执行 storage-server ${vArgs[0]} 失败：${res.error.message}`);
  if (res.status !== 0) {
    throw new Error(
      `storage-server ${vArgs[0]} 退出码 ${res.status}：` +
        `${(res.stderr || '').trim() || (res.stdout || '').trim() || '(无输出)'}`,
    );
  }
  return res.stdout ?? '';
}

/** 从 `field: value` 行里取字段（与 python/tests/sp_server.py 的 _extract 同口径）。 */
function bootstrapField(strStdout, strField) {
  const strLine = strStdout.split('\n').find((strItem) => strItem.startsWith(`${strField}: `));
  if (strLine === undefined) {
    throw new Error(`引导输出缺少字段 ${strField}：${strStdout.trim().slice(0, 400)}`);
  }
  return strLine.slice(strField.length + 2).trim();
}

async function waitServerReady(strEndpoint, nTimeoutMs) {
  const nDeadline = Date.now() + nTimeoutMs;
  let strLast = '(尚未发起)';
  while (Date.now() < nDeadline) {
    if (hBackend.exitCode !== null) {
      throw new Error(
        `storage-server 提前退出（code=${hBackend.exitCode}），日志末尾：\n${await tailBackendLog()}`,
      );
    }
    try {
      const resHttp = await fetch(`${strEndpoint}/health/ready`, { signal: AbortSignal.timeout(1000) });
      if (resHttp.status === 200) return;
      strLast = `HTTP ${resHttp.status}`;
    } catch (err) {
      strLast = String(err);
    }
    await sleep(150);
  }
  throw new Error(`storage-server ${nTimeoutMs}ms 内未就绪（最后错误：${strLast}）\n${await tailBackendLog()}`);
}

async function tailBackendLog() {
  const strLog = path.join(strTmpRoot, 'backend.out.log');
  try {
    const strText = await readFile(strLog, 'utf8');
    return strText.split('\n').slice(-20).join('\n');
  } catch {
    return '(日志不可读)';
  }
}

async function startBackend(nPort, strUiOrigin) {
  const strEndpoint = `http://127.0.0.1:${nPort}`;
  const strLogPath = path.join(strTmpRoot, 'backend.out.log');
  nBackendLogFd = openSync(strLogPath, 'w');
  hBackend = trackChild(spawn(strServerBin, [], {
    env: {
      ...process.env,
      STORAGE_ROOT: strStorageRoot,
      NODE_ID: 'node-1',
      CLUSTER_NODES: 'node-1',
      LISTEN_ADDRESS: '127.0.0.1',
      PORT: String(nPort),
      LOG_PATH: strLogPath,
      // 造数据用项目写令牌：令牌在 shadow 模式下仍可用（与服务端集成用例一致）。
      AUTH_LEGACY_TOKEN_MODE: 'shadow',
      // 登录限流默认 10/min：本脚本会做错误密码 + 正确登录 + 两个程序会话登录，
      // 放宽到 600/min（限流本身由后端专项用例覆盖）。
      WEB_LOGIN_RATE_LIMIT: '600/min',
      CORS_ALLOWED_ORIGIN: strUiOrigin,
    },
    stdio: ['ignore', nBackendLogFd, nBackendLogFd],
  }));
  if (bCleaned) return strEndpoint;
  hBackend.once('exit', (nCode) => {
    if (!bCleaned) console.error(`storage-server 退出 code=${nCode}`);
  });
  await waitServerReady(strEndpoint, 30_000);
  log(`  storage-server 已就绪（${seconds(jsStats.nStartMs)}）：${strEndpoint}`);
  return strEndpoint;
}

function waitExit(hChild, nTimeoutMs) {
  return new Promise((fnResolve) => {
    if (hChild.exitCode !== null || hChild.signalCode !== null) {
      fnResolve(true);
      return;
    }
    const hTimer = setTimeout(() => {
      hChild.removeListener('exit', onExit);
      fnResolve(false);
    }, nTimeoutMs);
    function onExit() {
      clearTimeout(hTimer);
      fnResolve(true);
    }
    hChild.once('exit', onExit);
  });
}

/** 登记子进程；若清理已开始（超时/信号），spawn 完成后立即杀掉，避免留下孤儿。 */
function trackChild(hChild) {
  vChildren.add(hChild);
  hChild.once('exit', () => vChildren.delete(hChild));
  if (bCleaned) hChild.kill('SIGKILL');
  return hChild;
}

// 并发清理共用同一个 Promise：超时看门狗和主流程的 catch 都会调用 cleanup，
// 若后者只看 bCleaned 就直接返回，process.exit 会在前一次清理进行到一半时把进程杀掉，
// 留下 storage-server 子进程与临时目录。
let hCleanupPromise = null;
function cleanup() {
  if (hCleanupPromise === null) hCleanupPromise = runCleanup();
  return hCleanupPromise;
}

/** 幂等清理：浏览器 → Vite → 后端 → 临时目录。 */
async function runCleanup() {
  if (bCleaned) return;
  bCleaned = true;
  if (hBrowser !== null) {
    try {
      if (process.env.SP_E2E_KEEP_WORK === '1' && jsPage !== null) {
        await jsPage.screenshot({ path: path.join(strTmpRoot, 'final.png'), fullPage: true }).catch(() => undefined);
        await jsPage.context().tracing.stop({ path: path.join(strTmpRoot, 'trace.zip') }).catch(() => undefined);
      }
      await hBrowser.close();
    } catch (err) {
      console.error(`（关闭浏览器失败：${String(err)}）`);
    }
    hBrowser = null;
  }
  if (hVite !== null) {
    try {
      await hVite.close();
    } catch (err) {
      console.error(`（关闭 Vite 失败：${String(err)}）`);
    }
    hVite = null;
  }
  if (hBackend !== null) {
    try {
      hBackend.kill('SIGTERM');
      if (!(await waitExit(hBackend, 5000))) hBackend.kill('SIGKILL');
    } catch (err) {
      console.error(`（停止 storage-server 失败：${String(err)}）`);
    }
    hBackend = null;
  }
  for (const hChild of vChildren) {
    try {
      hChild.kill('SIGKILL');
    } catch {
      /* 已退出 */
    }
  }
  vChildren.clear();
  if (nBackendLogFd !== null) {
    try {
      closeSync(nBackendLogFd);
    } catch {
      /* 已关闭 */
    }
    nBackendLogFd = null;
  }
  if (process.env.SP_E2E_KEEP_WORK === '1') {
    console.log('保留测试现场：' + strTmpRoot);
    await writeFile(path.join(strTmpRoot, 'result.json'), JSON.stringify({ passed: nPass, failures: vFailures, stats: jsStats }, null, 2));
    return;
  }
  try {
    await rm(strTmpRoot, { recursive: true, force: true });
  } catch (err) {
    console.error(`（清理临时目录失败：${String(err)}）`);
  }
}

// ---- 程序会话（用于夹具之后的数据核对与浏览器之外的断言）----
let strProgramSession = null;

async function apiCall(strMethod, strPath, optBody, optHeaders) {
  jsStats.nApiCalls += 1;
  const hdr = { Accept: 'application/json', ...(optHeaders ?? {}) };
  if (strProgramSession !== null) hdr.Authorization = `Bearer ${strProgramSession}`;
  if (optBody !== undefined) hdr['Content-Type'] = 'application/json';
  const res = await fetch(`${strEndpoint}${strPath}`, {
    method: strMethod,
    headers: hdr,
    body: optBody === undefined ? undefined : JSON.stringify(optBody),
    signal: AbortSignal.timeout(30_000),
  });
  const strText = await res.text();
  let jsJson = null;
  try {
    jsJson = strText === '' ? null : JSON.parse(strText);
  } catch {
    jsJson = null;
  }
  return { status: res.status, json: jsJson, text: strText };
}

/** 以指定账号建立程序会话并切到本项目；返回 {session, userId}。 */
async function apiLoginProgram(strUser, strPass) {
  const resLogin = await fetch(`${strEndpoint}/v1/auth/login`, {
    method: 'POST',
    headers: { 'Content-Type': 'application/json', Accept: 'application/json' },
    body: JSON.stringify({ username: strUser, password: strPass, client: 'program' }),
    signal: AbortSignal.timeout(30_000),
  });
  const strBody = await resLogin.text();
  check(resLogin.status === 200, `程序会话登录失败（${strUser}）：HTTP ${resLogin.status} ${strBody.slice(0, 200)}`);
  const jsLogin = JSON.parse(strBody);
  strProgramSession = jsLogin.session_token;
  const resProject = await apiCall('POST', '/v1/auth/project', { project_id: strProject });
  check(resProject.status === 200, `程序会话选择项目失败：HTTP ${resProject.status} ${resProject.text.slice(0, 200)}`);
  return { session: strProgramSession, userId: jsLogin.user?.id ?? '' };
}

/** 从服务端读该 episode 的审核记录。 */
async function readReviews() {
  const resReviews = await apiCall(
    'GET',
    `/v1/packages/${strPackage}/annotation/episodes/0/reviews?limit=50`,
  );
  check(resReviews.status === 200, `读审核记录失败：HTTP ${resReviews.status} ${resReviews.text.slice(0, 200)}`);
  return resReviews.json.items ?? [];
}

/** 从服务端读该 episode 的标注状态（含租约、草稿修订号、审核序号）。 */
async function readEpisodeStatus() {
  const resEpisodes = await apiCall('GET', `/v1/packages/${strPackage}/annotation/episodes?limit=50`);
  check(resEpisodes.status === 200, `读 episode 列表失败：HTTP ${resEpisodes.status} ${resEpisodes.text.slice(0, 200)}`);
  const vItems = resEpisodes.json.items ?? [];
  check(vItems.length === 1, `预览索引只声明 1 集，服务端应返回 1 条：${vItems.length}`);
  return vItems[0];
}

/** 从服务端读指定版本的 episode 标注视图。 */
async function readEpisodeView(nVersion) {
  const resView = await apiCall(
    'GET',
    `/v1/packages/${strPackage}/versions/${nVersion}/annotation/episodes/0`,
  );
  check(resView.status === 200, `读 v${nVersion} 标注失败：HTTP ${resView.status} ${resView.text.slice(0, 200)}`);
  return resView.json;
}

// ---- 页面辅助 ----
/** 打开首页并等到可交互外壳渲染完成；瞬时网络错误重试一次（仍失败即失败）。 */
async function gotoAppHome(strUrl) {
  let strLast = '';
  for (let nAttempt = 1; nAttempt <= 2; nAttempt += 1) {
    try {
      await jsPage.goto(`${strUrl}/`, { waitUntil: 'domcontentloaded', timeout: 20_000 });
      // 未登录是「登录」标题；Cookie 仍在时重载可能直接到项目选择或主界面侧栏。
      await jsPage
        .getByRole('heading', { name: '登录', exact: true })
        .or(jsPage.getByRole('heading', { name: '选择项目', exact: true }))
        .or(jsPage.locator('nav.side-nav'))
        .first()
        .waitFor({ timeout: 20_000 });
      if (nAttempt > 1) log('  页面加载在第 2 次尝试成功');
      return;
    } catch (err) {
      strLast = String(err).split('\n')[0];
      log(`  页面加载失败（第 ${nAttempt} 次）：${strLast}`);
      await sleep(500);
    }
  }
  throw new Error(`首页加载失败：${strLast}`);
}

/** 直达 hash 路由（真实页面导航，不是前端内存跳转）。 */
async function gotoHash(strHash) {
  await jsPage.goto(`${strBaseUrl}/#${strHash}`, { waitUntil: 'domcontentloaded', timeout: 25_000 });
}

// ---- 主流程 ----
let strServerBin = '';
let strStorageRoot = '';
let strEndpoint = '';
let strProject = '';
let strWriteToken = '';
let strOperatorId = '';
let strOtherId = '';
let strPackage = '';
let nSourceVersion = 0;
let strLabelId = '';
let strPreviewPackage = '';
let strQcPackage = '';
let nUiPort = 0;
let strBaseUrl = '';
const kUiScheme = process.env.SP_E2E_BROWSER === 'webkit' ? 'https' : 'http';
let jsUiTls;
let jsFixture = null;
let strOtherLeaseToken = '';

async function main() {
  jsStats.nStartMs = Date.now();
  log('=== 真实标注业务闭环 E2E（storage-server + Vite + chromium-headless-shell，无业务桩）===');

  // 1) 环境解析：缺二进制/Python/夹具 → exit 2。
  strServerBin = resolveServerBin();
  log(`  后端二进制：${strServerBin}`);
  const strPython = resolvePython();
  log(`  Python：${strPython}`);

  // 2) 临时根目录与离线引导：项目、写令牌（造数据）、两个账号（密码 stdin）。
  strStorageRoot = path.join(strTmpRoot, 'storage');
  await mkdir(strStorageRoot, { recursive: true });
  strProject = bootstrapField(runBootstrap(['bootstrap-project', kProjectName]), 'project_id');
  check(/^[0-9a-f]{32}$/.test(strProject), `项目 ID 形状非法：${strProject}`);
  strWriteToken = bootstrapField(runBootstrap(['bootstrap-token', strProject, '--write']), 'token');
  check(/^[0-9a-f]{64}$/.test(strWriteToken), `写令牌形状非法：${strWriteToken.slice(0, 8)}…`);
  strOperatorId = bootstrapField(
    runBootstrap(
      ['bootstrap-user', kUsername, '--display-name', '标注员E2E', '--project', strProject, '--write'],
      `${kPassword}\n`,
    ),
    'user_id',
  );
  strOtherId = bootstrapField(
    runBootstrap(
      [
        'bootstrap-user', kUsernameOther, '--display-name', kDisplayNameOther,
        '--project', strProject, '--write',
      ],
      `${kPasswordOther}\n`,
    ),
    'user_id',
  );
  check(/^[0-9a-f]{32}$/.test(strOperatorId), `用户 ID 形状非法：${strOperatorId}`);
  check(/^[0-9a-f]{32}$/.test(strOtherId), `用户 ID 形状非法：${strOtherId}`);
  check(strOperatorId !== strOtherId, '两个账号不应相同（租约冲突断言需要不同用户）');
  log(`  引导完成（${seconds(jsStats.nStartMs)}）：项目=${strProject}、操作员=${strOperatorId}、他人=${strOtherId}`);

  // 3) 先起 Vite（拿到 UI 来源），再起真实后端。
  const nBackendPort = await freePort();
  strEndpoint = `http://127.0.0.1:${nBackendPort}`;
  hVite = await startVite(strEndpoint);
  const hAddress = hVite.httpServer?.address();
  check(hAddress !== null && typeof hAddress === 'object', 'Vite 未监听端口');
  nUiPort = hAddress.port;
  check(nUiPort !== nBackendPort, `Vite 端口与后端端口冲突：${nUiPort}`);
  strBaseUrl = `${kUiScheme}://127.0.0.1:${nUiPort}`;
  log(`  Vite：${strBaseUrl}（/v1 → ${strEndpoint}，${seconds(jsStats.nStartMs)}）`);
  await startBackend(nBackendPort, strBaseUrl);

  // 4) 夹具：只造数据（最小 LeRobot v3 派生包 + 预览包 + 质检报告包）。
  await stage('夹具发布最小 LeRobot v3 数据集、预览包与质检报告包', async () => {
    const nStart = Date.now();
    const resFixture = spawnSync(
      strPython,
      [
        kFixturePath,
        '--endpoint', strEndpoint,
        '--project', strProject,
        '--work-dir', path.join(strTmpRoot, 'fixture'),
      ],
      // 写令牌只经环境变量交给夹具：命令行会出现在进程列表里（仓库规范）。
      { encoding: 'utf8', maxBuffer: 8 << 20, env: { ...process.env, SP_FIXTURE_TOKEN: strWriteToken } },
    );
    if (resFixture.error) throw new Error(`夹具执行失败：${resFixture.error.message}`);
    if (resFixture.status !== 0) {
      throw new Error(
        `夹具失败（exit=${resFixture.status}）：` +
          `${(resFixture.stderr || resFixture.stdout || '').trim().slice(0, 1200)}`,
      );
    }
    const vLines = (resFixture.stdout || '').trim().split('\n').filter((strItem) => strItem.trim() !== '');
    check(vLines.length > 0, `夹具没有输出：${(resFixture.stderr || '').slice(0, 400)}`);
    jsFixture = JSON.parse(vLines[vLines.length - 1]);
    strPackage = jsFixture.package_id;
    nSourceVersion = jsFixture.version;
    strPreviewPackage = jsFixture.preview_package_id;
    strQcPackage = jsFixture.qc_package_id;
    check(/^[0-9a-f]{32}$/.test(strPackage), `源包 ID 形状非法：${strPackage}`);
    check(/^[0-9a-f]{32}$/.test(strPreviewPackage), `预览包 ID 形状非法：${strPreviewPackage}`);
    check(/^[0-9a-f]{32}$/.test(strQcPackage), `质检包 ID 形状非法：${strQcPackage}`);
    jsStats.nFixtureMs = Date.now() - nStart;
    log(
      `  源包=${strPackage} v${nSourceVersion} · 预览包=${strPreviewPackage} v${jsFixture.preview_version}` +
        ` · 质检包=${strQcPackage} v${jsFixture.qc_version}`,
    );
  });

  // 5) 公开 API：能力识别 → 标签 → prepare → 未就绪领取被拒（R2）→ Worker 回报 → READY。
  await stage('annotation 能力识别、标签 CAS 与 prepare 幂等（真实服务端）', async () => {
    await apiLoginProgram(kUsername, kPassword);

    const resCap = await apiCall(
      'GET',
      `/v1/packages/${strPackage}/versions/${nSourceVersion}/annotation`,
    );
    check(resCap.status === 200, `能力查询失败：HTTP ${resCap.status} ${resCap.text.slice(0, 300)}`);
    const jsCap = resCap.json;
    if (jsCap.enabled !== true) {
      // 真实后端不提供标注能力（旧版本/非 v3 派生集）：环境不满足，exit 2 而不是失败或跳过。
      dieEnvironment(
        `服务端未启用标注能力：enabled=${jsCap.enabled} reason=${jsCap.reason ?? '(无)'}。` +
          '需要支持 annotation 能力的 storage-server 与由 HDF5 内转产生的 LeRobot v3 派生包。',
      );
    }
    check(jsCap.preparation?.state === 'UNPREPARED', `初始准备状态应为 UNPREPARED：${jsCap.preparation?.state}`);
    check(jsCap.can_edit === true, '账号应具备编辑权限（can_edit=true）');
    log(`  能力：enabled=true · preparation=${jsCap.preparation.state}`);

    const resLabels = await apiCall('GET', '/v1/annotation-labels');
    check(resLabels.status === 200, `读标签失败：HTTP ${resLabels.status} ${resLabels.text.slice(0, 200)}`);
    check(resLabels.json.revision === 0, `初始标签修订号应为 0：${resLabels.json.revision}`);
    const resPut = await apiCall('PUT', '/v1/annotation-labels', {
      expected_revision: 0,
      labels: [{ name: kLabelName, color: '#ff0000', active: true }],
    });
    check(resPut.status === 200, `写标签失败：HTTP ${resPut.status} ${resPut.text.slice(0, 300)}`);
    check(resPut.json.revision === 1, `标签修订号应推进到 1：${resPut.json.revision}`);
    const jsLabel = (resPut.json.labels ?? []).find((item) => item.name === kLabelName);
    check(
      jsLabel !== undefined && /^[0-9a-f]{32}$/.test(jsLabel.label_id),
      `标签缺少合法 label_id：${JSON.stringify(jsLabel)}`,
    );
    strLabelId = jsLabel.label_id;
    jsStats.nLabelRevision = resPut.json.revision;
    // R3：标签修订号 CAS —— 陈旧 expected_revision → 409 label_conflict。
    const resLabelConflict = await apiCall('PUT', '/v1/annotation-labels', {
      expected_revision: 0,
      labels: [{ name: '陈旧', color: '#123456', active: true }],
    });
    check(resLabelConflict.status === 409, `陈旧标签修订号应 409，实际 ${resLabelConflict.status}`);
    check(
      resLabelConflict.json?.error?.code === 'label_conflict',
      `错误码应为 label_conflict：${resLabelConflict.text.slice(0, 200)}`,
    );
    log(`  标签：revision=${resPut.json.revision} · label_id=${strLabelId}（R3 陈旧修订号 409 已验证）`);

    const jsPrepHeaders = { 'Idempotency-Key': 'e2e-annot-prepare-1' };
    const resPrep = await apiCall(
      'POST',
      `/v1/packages/${strPackage}/versions/${nSourceVersion}/annotation/prepare`,
      {},
      jsPrepHeaders,
    );
    check(resPrep.status === 202, `prepare 应 202，实际 ${resPrep.status} ${resPrep.text.slice(0, 300)}`);
    check(
      resPrep.json.state === 'QUEUED' && resPrep.json.task_id,
      `prepare 应排队并给出 task_id：${resPrep.text.slice(0, 300)}`,
    );
    const strTaskId = resPrep.json.task_id;
    // 幂等重放：同幂等键返回同一任务（服务端幂等缓存）。
    const resPrep2 = await apiCall(
      'POST',
      `/v1/packages/${strPackage}/versions/${nSourceVersion}/annotation/prepare`,
      {},
      jsPrepHeaders,
    );
    check(resPrep2.json?.task_id === strTaskId, `prepare 重放应返回同一 task_id：${resPrep2.text.slice(0, 200)}`);

    // R2：准备未就绪时领取必须被拒绝（真实 409 invalid_state）。
    const resEarlyClaim = await apiCall('POST', `/v1/packages/${strPackage}/annotation/episodes/0/claim`, {});
    check(resEarlyClaim.status === 409, `准备未就绪时领取应 409，实际 ${resEarlyClaim.status}`);
    check(
      resEarlyClaim.json?.error?.code === 'invalid_state',
      `准备未就绪的错误码应为 invalid_state：${resEarlyClaim.text.slice(0, 200)}`,
    );
    log(`  prepare：task=${strTaskId}（重放同任务；R2 未就绪领取 409 invalid_state 已验证）`);
  });

  await stage('以公开 Worker 接口回报预览任务 → 服务端校验索引后 READY', async () => {
    const resBefore = await apiCall(
      'GET',
      `/v1/packages/${strPackage}/versions/${nSourceVersion}/annotation`,
    );
    const strTaskId = resBefore.json.preparation?.task_id;
    check(typeof strTaskId === 'string' && strTaskId.length > 0, '准备任务 ID 丢失');

    const resClaimTask = await apiCall('POST', '/v1/conversions/claim', { worker_id: 'e2e-annot-worker' });
    check(
      resClaimTask.status === 200,
      `Worker 领取转换任务失败：HTTP ${resClaimTask.status} ${resClaimTask.text.slice(0, 300)}`,
    );
    check(
      resClaimTask.json.task_id === strTaskId,
      `Worker 领取到的任务不是本次 prepare 的任务：${resClaimTask.json.task_id} != ${strTaskId}`,
    );
    const resComplete = await apiCall(
      'POST',
      `/v1/conversions/${strTaskId}/complete`,
      {
        worker_id: 'e2e-annot-worker',
        result_package_id: strPreviewPackage,
        result_version: jsFixture.preview_version,
        converter_version: 'e2e-1.0.0',
      },
    );
    check(resComplete.status === 200, `转换回报失败：HTTP ${resComplete.status} ${resComplete.text.slice(0, 400)}`);

    // 懒状态机在这里校验预览包 + 索引 + source 一致性；索引不合法会停在 QUEUED/FAILED。
    const resAfter = await apiCall(
      'GET',
      `/v1/packages/${strPackage}/versions/${nSourceVersion}/annotation`,
    );
    check(
      resAfter.json.preparation?.state === 'READY',
      `准备状态应为 READY：${JSON.stringify(resAfter.json.preparation)}`,
    );
    check(
      resAfter.json.preparation.preview_package_id === strPreviewPackage,
      `READY 的预览包应为夹具发布的预览包：${resAfter.json.preparation.preview_package_id}`,
    );
    jsStats.nReadyMs = Date.now() - jsStats.nStartMs;

    const jsEpisode = await readEpisodeStatus();
    check(jsEpisode.episode_index === 0, `episode 序号应为 0：${jsEpisode.episode_index}`);
    check(jsEpisode.draft_revision === 0 && jsEpisode.has_draft === false, `新 episode 不应有草稿：${JSON.stringify(jsEpisode)}`);
    check(jsEpisode.episode_published_version === 0, `新 episode 不应有已发布标注：${jsEpisode.episode_published_version}`);
    log(`  READY（${seconds(jsStats.nStartMs)}）· preview_package=${strPreviewPackage} · episode=#0`);
  });

  // 6) 浏览器：登录（含错误密码反向验证）→ 选择项目。
  hBrowser = await launchBrowser();
  log('  浏览器已启动');
  const hContext = await hBrowser.newContext({ ignoreHTTPSErrors: kUiScheme === 'https', viewport: { width: 1536, height: 1200 } });
  if (process.env.SP_E2E_KEEP_WORK === '1') await hContext.tracing.start({ screenshots: true, snapshots: true });
  const page = await hContext.newPage();
  jsPage = page;
  page.setDefaultTimeout(20_000);
  page.setDefaultNavigationTimeout(45_000);
  page.on('response', (resHttp) => {
    let url;
    try {
      url = new URL(resHttp.url());
    } catch {
      return;
    }
    if (!url.pathname.startsWith('/v1/')) return;
    resHttp.request().__spResponseStatus = resHttp.status();
    jsStats.nV1Requests += 1;
    jsStats.vV1Recent.push({ strMethod: resHttp.request().method(), strPath: url.pathname, nStatus: resHttp.status() });
    if (jsStats.vV1Recent.length > 300) jsStats.vV1Recent.shift();
    if (resHttp.status() >= 500) jsStats.nV1ServerErrors.push(`${url.pathname} → ${resHttp.status()}`);
  });
  page.on('requestfailed', (req) => {
    if (req.__spExpectedFailure) return;
    // ApiClient 的 204、HEAD 及上传分片的成功响应不消费正文（分片显式 body.cancel）。
    // Chromium 可能将这种响应流取消记作 requestfailed，必须先有真实成功状态才豁免。
    const strResponsePath = new URL(req.url()).pathname;
    const bDiscardedSuccess = req.__spResponseStatus === 204
      || (req.method() === 'HEAD' && req.__spResponseStatus >= 200 && req.__spResponseStatus < 300)
      || (req.method() === 'PUT' && req.__spResponseStatus === 200 && /^\/v1\/uploads\/[^/]+\/parts\/\d+$/.test(strResponsePath));
    if (bDiscardedSuccess && /^(net::ERR_ABORTED|NS_BINDING_ABORTED|Load request cancelled)$/.test(req.failure()?.errorText ?? '')) {
      (jsStats.vAcknowledgedResponseCancellations ??= []).push(req.method() + ' ' + strResponsePath);
      return;
    }
    let url;
    try {
      url = new URL(req.url());
    } catch {
      return;
    }
    if (!url.pathname.startsWith('/v1/')) return;
    jsStats.vFailedRequests.push(`${req.method()} ${url.pathname}：${req.failure()?.errorText ?? '失败'}`);
  });
  page.on('pageerror', (err) => jsStats.vPageErrors.push(String(err)));
  page.on('console', (msg) => {
    if (msg.type() === 'error') jsStats.vConsoleErrors.push(msg.text().slice(0, 300));
  });

  await stage('登录页可访问、错误密码被真实服务端拒绝', async () => {
    await gotoAppHome(strBaseUrl);
    let strError = '';
    for (let nAttempt = 1; nAttempt <= 2; nAttempt += 1) {
      try {
        await page.getByLabel('用户名').fill(kUsername);
        await page.getByLabel('密码').fill(kPasswordWrong);
        await page.getByRole('button', { name: '登录', exact: true }).click();
        const hError = page.locator('#login-error');
        await hError.waitFor({ timeout: 20_000 });
        strError = await hError.innerText();
        break;
      } catch (err) {
        if (nAttempt === 2) throw err;
        log(`  登录请求未返回（${String(err).split('\n')[0]}），重载页面后重试`);
        await gotoAppHome(strBaseUrl);
      }
    }
    check(/登录失败/.test(strError), `错误密码未给出统一登录失败提示：${strError}`);
    log(`  错误密码提示：${strError.replace(/\s+/g, ' ').slice(0, 60)}`);
  });

  await stage('真实账号登录并进入项目选择', async () => {
    for (let nAttempt = 1; nAttempt <= 2; nAttempt += 1) {
      if (await page.getByRole('heading', { name: '选择项目' }).isVisible().catch(() => false)) break;
      try {
        await page.getByLabel('密码').fill(kPassword);
        await page.getByRole('button', { name: '登录', exact: true }).click();
        await page.getByRole('heading', { name: '选择项目' }).waitFor({ timeout: 25_000 });
        break;
      } catch (err) {
        if (nAttempt === 2) throw err;
        log(`  登录未完成（${String(err).split('\n')[0]}），重载页面后重试`);
        await gotoAppHome(strBaseUrl);
      }
    }
    check(
      (await page.locator('.project-list button').count()) === 1,
      '项目选择器应展示服务端会话里的唯一项目',
    );
    const vCookies = await hContext.cookies();
    const optSession = vCookies.find((item) => item.name === 'sp_web_session');
    check(optSession !== undefined && optSession.httpOnly === true, '登录成功后应有 HttpOnly 会话 Cookie');
  });

  await stage(`选择项目「${kProjectName}」进入主界面`, async () => {
    await page.locator('.project-list').getByRole('button', { name: new RegExp(escapeRegExp(kProjectName)) }).click();
    await page
      .getByRole('button', { name: new RegExp(`^项目：${escapeRegExp(kProjectName)}$`) })
      .waitFor({ timeout: 20_000 });
    await page.getByRole('heading', { name: '功能入口' }).waitFor({ timeout: 20_000 });
  });

  // 7) 他人持锁 → 工作台只读（R1，浏览器内真实 409）。
  const hOutcome = () => page.getByLabel('结果（必填）');
  const hInstruction = () => page.getByLabel('任务指令（可选；留空沿用数据集自带的任务）');

  /**
   * 每集只填一次的结果表单在右栏是折叠区（<details class="wb-precheck">，摘要行常显）：
   * 真实用户要先展开才能改「结果 / 任务指令」，这里同样先展开，不做 DOM 直写。
   */
  async function openPrecheck() {
    const hDetails = page.locator('details.wb-precheck');
    await hDetails.waitFor({ timeout: 25_000 });
    if (!(await hDetails.evaluate((el) => el.open))) await hDetails.locator('summary').click();
    await hOutcome().waitFor({ state: 'visible', timeout: 15_000 });
  }

  await stage('反向断言 R1：他人持租约时工作台只读，领取被服务端拒绝', async () => {
    // 另一账号经真实 API 领取该 episode（episode 作用域租约，与工作台共用同一把锁）。
    await apiLoginProgram(kUsernameOther, kPasswordOther);
    const resOtherClaim = await apiCall('POST', `/v1/packages/${strPackage}/annotation/episodes/0/claim`, {});
    check(resOtherClaim.status === 201, `他人领取失败：HTTP ${resOtherClaim.status} ${resOtherClaim.text.slice(0, 200)}`);
    check(
      typeof resOtherClaim.json.lease_token === 'string' && resOtherClaim.json.lease_token.length > 0,
      '他人领取未返回租约',
    );
    strOtherLeaseToken = resOtherClaim.json.lease_token;

    // 切回操作员程序会话（后续断言都以操作员身份读）。
    await apiLoginProgram(kUsername, kPassword);

    await gotoHash(`/annotation/${strPackage}/${nSourceVersion}/0`);
    await page.getByRole('heading', { name: '标注工作区' }).waitFor({ timeout: 30_000 });
    await openPrecheck();

    // 未持有租约 → 编辑控件只读，且不出现提交入口。
    check(await hOutcome().isDisabled(), '他人持锁时「结果」下拉必须是 disabled（只读）');
    check(await hInstruction().isDisabled(), '他人持锁时「任务指令」必须是 disabled（只读）');
    check((await page.getByRole('button', { name: /^提交质检/ }).count()) === 0, '未持锁时不应出现提交入口');
    const hClaim = page.getByRole('button', { name: '领取编辑权' });
    await hClaim.waitFor({ timeout: 25_000 });
    const strBody = await page.locator('main').innerText();
    check(
      strBody.includes(kDisplayNameOther) || /已被 .* 领取/.test(strBody),
      `页面应显示租约持有者或"已被领取"提示：${strBody.slice(0, 400)}`,
    );

    // 点「领取编辑权」→ 服务端 409 lease_conflict（真实拒绝），页面给出只读原因。
    await hClaim.click();
    await page.getByText(/已被 .* 领取/).first().waitFor({ timeout: 25_000 });

    const jsEpisode = await readEpisodeStatus();
    check(
      jsEpisode.lease?.display_name === kDisplayNameOther,
      `点击领取被拒后服务端持有者应仍是他人：${JSON.stringify(jsEpisode.lease)}`,
    );
    check(await hOutcome().isDisabled(), '领取被拒后「结果」应保持只读');
    log(`  只读态：结果/指令 disabled · 服务端持有者=${jsEpisode.lease.display_name}（领取被 409 拒绝）`);
  });

  await stage('对方释放后刷新页面自动取得租约', async () => {
    await apiLoginProgram(kUsernameOther, kPasswordOther);
    // 释放接口要求把令牌放请求体（不出现在 URL），且无论令牌是否匹配都回 204。
    const resRelease = await apiCall(
      'DELETE',
      `/v1/packages/${strPackage}/annotation/episodes/0/claim`,
      { lease_token: strOtherLeaseToken },
    );
    check(
      resRelease.status === 204,
      `他人释放租约失败：HTTP ${resRelease.status} ${resRelease.text.slice(0, 200)}`,
    );
    await apiLoginProgram(kUsername, kPassword);

    await page.reload({ waitUntil: 'domcontentloaded', timeout: 30_000 });
    await page.getByRole('heading', { name: '标注工作区' }).waitFor({ timeout: 30_000 });
    // 工作台进入即自动领取（无需再点按钮）。
    await page.getByRole('button', { name: /^提交质检/ }).waitFor({ timeout: 30_000 });
    await openPrecheck();
    check(await hOutcome().isEnabled(), '取得租约后「结果」应可编辑');
    await checkEpisodeReadOnlySync('annotation');

    const jsEpisode = await readEpisodeStatus();
    check(
      jsEpisode.lease?.display_name === '标注员E2E',
      `租约持有者应为当前操作员：${JSON.stringify(jsEpisode.lease)}`,
    );
    check(typeof jsEpisode.lease.expires_at === 'string' && jsEpisode.lease.expires_at.length > 0, '租约应带到期时间');
    log(`  自动领取成功：持有者=${jsEpisode.lease.display_name} · 到期=${jsEpisode.lease.expires_at}`);
  });

  // 8) 标注工作台：真实 READY 状态、episode 下拉、真实媒体 URL。
  await stage('标注工作台加载 READY 状态、episode 与真实媒体 URL', async () => {
    await openPrecheck();
    check((await page.getByRole('heading', { name: '预览准备' }).count()) === 0, 'READY 后不应再显示预览准备卡片');
    const hEpisode = page.getByLabel(/Episode/);
    await hEpisode.waitFor({ timeout: 15_000 });
    await hEpisode.locator('option').filter({ hasText: '#0' }).waitFor({ state: 'attached' });
    const strEpisodeText = (await hEpisode.locator('option').allTextContents()).join('\n');
    check(/#0/.test(strEpisodeText), `episode 下拉应含 #0：${strEpisodeText}`);
    check(/30 帧/.test(strEpisodeText), `episode 下拉应显示服务端索引的 30 帧：${strEpisodeText}`);

    // 媒体源是真实 /v1/annotation-previews 路由（服务端 Range 语义），不是内联 data URI。
    const vSources = await page
      .locator('main video')
      .evaluateAll((vNodes) => vNodes.map((node) => node.getAttribute('src') ?? ''));
    const vPreviewUrls = vSources.filter((strSrc) => strSrc.includes('/v1/annotation-previews/'));
    check(vPreviewUrls.length >= 1, `应渲染真实预览媒体 URL：${JSON.stringify(vSources).slice(0, 300)}`);
    check(
      vPreviewUrls.every((strSrc) => strSrc.includes('/episodes/0/cameras/')),
      `媒体 URL 应指向本集相机：${vPreviewUrls.join(',')}`,
    );
    jsStats.nCameraFeeds = vPreviewUrls.length;
    log(`  episode=#0 · 相机媒体 ${vPreviewUrls.length} 路（${vPreviewUrls[0].slice(0, 78)}…）`);
  });

  // 9) 浏览器内创建事件（真实拖拽手势 → 待定选区 → 选标签）。
  await stage('拖拽时间轴创建事件并等待自动保存落盘', async () => {
    const hTrack = page.locator('.timeline-track');
    await hTrack.waitFor({ timeout: 20_000 });
    const hEmpty = await hTrack.locator('.event').count();
    check(hEmpty === 0, `初始不应有事件条：${hEmpty}`);
    const jsBox = await hTrack.boundingBox();
    log(`  轨道尺寸：${JSON.stringify(jsBox)}`);
    // 轨道必须保留可操作的命中带；像素基线只会冻结“细线”这一既有缺陷，
    // 因此这里用独立几何门槛保护真实拖拽、拖边界和键盘滚动。
    check(jsBox !== null && jsBox.width > 100 && jsBox.height >= 64,
      `时间轴轨道命中带过窄：${JSON.stringify(jsBox)}`);
    const nY = jsBox.y + jsBox.height / 2;

    // 拖动 → "待定选区" → 选标签创建，这是工作台既有交互（不是桩）。
    // 首次手势若被浏览器输入调度丢失，重做一次并把重试打出来，不静默吞掉。
    const hPending = page.getByRole('status').filter({ hasText: /已选区间/ });
    for (let nAttempt = 1; nAttempt <= 2; nAttempt += 1) {
      await page.mouse.move(jsBox.x + jsBox.width * 0.15, nY);
      await page.mouse.down();
      await page.mouse.move(jsBox.x + jsBox.width * 0.45, nY, { steps: 8 });
      await page.mouse.move(jsBox.x + jsBox.width * 0.78, nY, { steps: 8 });
      await page.mouse.up();
      const bPending = await hPending.waitFor({ timeout: 8_000 }).then(() => true).catch(() => false);
      if (bPending) break;
      if (nAttempt === 2) throw new Error('拖拽时间轴后未出现待定选区（真实手势未生效）');
      log('  拖拽未产生待定选区，重做一次');
    }
    await page.getByLabel('选择标签创建事件').selectOption(strLabelId);
    await page.locator('.timeline-track').locator('.event').first().waitFor({ timeout: 20_000 });
    jsStats.nTimelineEvents = await page.locator('.timeline-track').locator('.event').count();
    check(jsStats.nTimelineEvents === 1, `应创建 1 个事件，实际 ${jsStats.nTimelineEvents}`);
    const strTools = await page.locator('.wb-tools').innerText();
    check(/1 \/ \d+ 事件/.test(strTools), `事件计数应显示 1：${strTools}`);
    log(`  时间轴事件：${jsStats.nTimelineEvents} 个（标签 ${kLabelName}）`);
  });

  await stage('改草稿（结果 + 任务指令）并确认自动保存到服务端', async () => {
    await openPrecheck();
    await hOutcome().selectOption('success');
    await hInstruction().fill(kInstructionText);
    await page.locator('.chip.save-saved').waitFor({ timeout: 30_000 });
    await page.getByText(/已保存/).first().waitFor({ timeout: 30_000 });

    const jsEpisode = await readEpisodeStatus();
    check(jsEpisode.has_draft === true, `自动保存后服务端应有草稿：${JSON.stringify(jsEpisode)}`);
    check(jsEpisode.draft_revision >= 1, `草稿修订号应 ≥1：${jsEpisode.draft_revision}`);
    jsStats.nDraftRevision = jsEpisode.draft_revision;

    // 草稿阶段源包仍只有 v1（R5 的提交前一半），且该版本没有已发布标注。
    const resVersions = await apiCall('GET', `/v1/packages/${strPackage}/versions?limit=50`);
    const vBefore = (resVersions.json.items ?? []).map((item) => item.version);
    check(!vBefore.includes(nSourceVersion + 1), `提交前不应存在 v${nSourceVersion + 1}：${JSON.stringify(vBefore)}`);
    const jsView = await readEpisodeView(nSourceVersion);
    check(jsView.events.length === 0, `v${nSourceVersion} 还没有已发布标注，事件应为空：${jsView.events.length}`);
    log(`  草稿已落盘：draft_revision=${jsEpisode.draft_revision} · 提交前版本=${JSON.stringify(vBefore)}`);
  });

  await stage('断网保存失败保留草稿，恢复后重试只推进一次修订', async () => {
    const strDraftPath = `/v1/packages/${strPackage}/annotation/episodes/0/draft`;
    const nBefore = (await readEpisodeStatus()).draft_revision;
    let nDropped = 0;
    const fnOffline = async (route) => {
      if (route.request().method() !== 'PUT') return route.continue();
      route.request().__spExpectedFailure = true;
      nDropped += 1;
      jsStats.vExpectedNetworkFailures.push({ path: strDraftPath, kind: 'offline-before-send' });
      await route.abort('internetdisconnected');
    };
    await page.route(`**${strDraftPath}`, fnOffline);
    await hInstruction().fill('offline-recovery-draft');
    await page.locator('.chip.save-failed').waitFor();
    check(await hInstruction().inputValue() === 'offline-recovery-draft', '断网不得抹掉本地草稿');
    check((await readEpisodeStatus()).draft_revision === nBefore, '未送达的保存不得推进服务端修订');
    await page.unroute(`**${strDraftPath}`, fnOffline);
    await page.getByRole('button', { name: '重试保存', exact: true }).click();
    await page.locator('.chip.save-saved').waitFor();
    check(nDropped === 1, `失败后不应自动重试风暴：${nDropped}`);
    check((await readEpisodeStatus()).draft_revision === nBefore + 1, '恢复重试应恰好保存一次');
  });

  await stage('真实保存成功但响应丢失：重试 CAS 冲突，重领后恢复已存内容', async () => {
    const strDraftPath = `/v1/packages/${strPackage}/annotation/episodes/0/draft`;
    const nBefore = (await readEpisodeStatus()).draft_revision;
    let nLost = 0;
    const fnLoseAck = async (route) => {
      if (route.request().method() !== 'PUT' || nLost) return route.continue();
      nLost += 1;
      const response = await route.fetch();
      check(response.status() === 200, `上游必须真实保存成功：${response.status()}`);
      route.request().__spExpectedFailure = true;
      jsStats.vExpectedNetworkFailures.push({ path: strDraftPath, kind: 'committed-response-lost' });
      await route.abort('connectionreset');
    };
    await page.route(`**${strDraftPath}`, fnLoseAck);
    await hInstruction().fill(kInstructionText);
    await page.locator('.chip.save-failed').waitFor();
    check((await readEpisodeStatus()).draft_revision === nBefore + 1, '响应丢失前上游保存应已确认');
    await page.unroute(`**${strDraftPath}`, fnLoseAck);
    const hConflict = page.waitForResponse((res) => new URL(res.url()).pathname === strDraftPath && res.status() === 409);
    await page.getByRole('button', { name: '重试保存', exact: true }).click();
    check((await (await hConflict).json()).error.code === 'draft_conflict', '重复保存应由 CAS 拒绝');
    await page.getByText(/草稿修订号冲突/).first().waitFor();
    check(await hInstruction().inputValue() === kInstructionText, '冲突后必须仍显示本地编辑');
    check((await readEpisodeStatus()).draft_revision === nBefore + 1, '响应丢失重试不得二次保存');
    await page.getByRole('button', { name: '领取编辑权', exact: true }).click();
    await page.getByRole('button', { name: '放弃修改并继续', exact: true }).click();
    await page.getByRole('button', { name: /^提交质检/ }).waitFor();
    check(await hInstruction().inputValue() === kInstructionText, '重领必须读回服务端已保存内容');
    check(await page.locator('.timeline-track .event').count() === 1, '恢复不得重复创建事件');
    jsStats.nDraftRevision = (await readEpisodeStatus()).draft_revision;
  });

  await stage('两个真实浏览器会话争用同一 episode：旧租约保存被拒且本地草稿保留', async () => {
    const contextB = await hBrowser.newContext({ ignoreHTTPSErrors: kUiScheme === 'https' });
    const pageB = await contextB.newPage();
    pageB.on('pageerror', (err) => jsStats.vPageErrors.push(String(err)));
    try {
      await pageB.goto(strBaseUrl);
      await pageB.getByLabel('用户名').fill(kUsername);
      await pageB.getByLabel('密码').fill(kPassword);
      await pageB.getByRole('button', { name: '登录', exact: true }).click();
      await pageB.locator('.project-list').getByRole('button', { name: new RegExp(escapeRegExp(kProjectName)) }).click();
      await pageB.getByRole('heading', { name: '功能入口' }).waitFor();
      await pageB.goto(`${strBaseUrl}/#/annotation/${strPackage}/${nSourceVersion}/0`);
      await pageB.getByRole('button', { name: /^提交质检/ }).waitFor();
      const detailsB = pageB.locator('details.wb-precheck');
      if (!(await detailsB.evaluate((el) => el.open))) await detailsB.locator('summary').click();
      await pageB.getByLabel('任务指令（可选；留空沿用数据集自带的任务）').fill('session-B-saved');
      await pageB.locator('.chip.save-saved').waitFor();
      const nBefore = (await readEpisodeStatus()).draft_revision;
      const hRejected = page.waitForResponse((res) => res.url().endsWith('/episodes/0/draft') && res.status() === 409);
      await hInstruction().fill('session-A-unsaved');
      check((await (await hRejected).json()).error.code === 'lease_conflict', '旧浏览器租约必须被真实后端拒绝');
      await page.getByText(/编辑权已失效/).first().waitFor();
      check(await hInstruction().inputValue() === 'session-A-unsaved', '旧会话失权不得抹掉未保存草稿');
      check((await readEpisodeStatus()).draft_revision === nBefore, '失权保存不得覆盖新会话草稿');
      await page.getByRole('button', { name: '领取编辑权', exact: true }).click();
      await page.getByRole('button', { name: '保留草稿', exact: true }).click();
      check(await hInstruction().inputValue() === 'session-A-unsaved', '取消重领必须保留未保存内容');
      await pageB.getByRole('button', { name: '← 返回标注列表' }).click();
      await pageB.getByRole('heading', { name: '标注工作区' }).waitFor({ state: 'hidden' });
      await page.getByRole('button', { name: '领取编辑权', exact: true }).click();
      await page.getByRole('button', { name: '放弃修改并继续', exact: true }).click();
      await page.getByRole('button', { name: /^提交质检/ }).waitFor();
      check(await hInstruction().inputValue() === 'session-B-saved', '重领必须恢复新会话已保存草稿');
      await hInstruction().fill(kInstructionText);
      await page.locator('.chip.save-saved').waitFor();
      jsStats.nDraftRevision = (await readEpisodeStatus()).draft_revision;
    } finally {
      await contextB.close();
    }
  });

  // 10) 提交：真实 submit → 新版本。
  await stage('提交质检并发布为源包新版本', async () => {
    await page.getByRole('button', { name: /^提交质检/ }).click();
    const hDialog = page.getByRole('dialog', { name: '发布审核' });
    await hDialog.waitFor({ timeout: 15_000 });
    const strDialogText = await hDialog.innerText();
    check(strDialogText.includes('发布审核'), `发布审核单缺少标题：${strDialogText.slice(0, 200)}`);
    check(/事件[\s\S]*1 个/.test(strDialogText), `发布审核单应显示 1 个事件：${strDialogText.slice(0, 400)}`);
    check(strDialogText.includes(kInstructionText), `发布审核单应显示任务指令：${strDialogText.slice(0, 500)}`);
    await hDialog.getByRole('button', { name: '确认提交质检' }).click();
    await page.getByText(/已发布：v\d+/).waitFor({ timeout: 40_000 });
    const strPublished = await page.getByText(/已发布：v\d+/).first().innerText();

    jsStats.nPublishedVersion = nSourceVersion + 1;
    const resVersions = await apiCall('GET', `/v1/packages/${strPackage}/versions?limit=50`);
    const vVersions = (resVersions.json.items ?? []).map((item) => item.version);
    check(
      vVersions.includes(jsStats.nPublishedVersion),
      `提交后应存在 v${jsStats.nPublishedVersion}：${JSON.stringify(vVersions)}`,
    );
    check(
      new RegExp(`已发布：v${jsStats.nPublishedVersion}`).test(strPublished),
      `页面应宣告 v${jsStats.nPublishedVersion}：${strPublished}`,
    );

    const jsView = await readEpisodeView(jsStats.nPublishedVersion);
    check(
      jsView.published_version === jsStats.nPublishedVersion,
      `v${jsStats.nPublishedVersion} 的 published_version 应为自身：${jsView.published_version}`,
    );
    check(jsView.events.length === 1, `发布后应有 1 个事件：${JSON.stringify(jsView.events)}`);
    const jsEvent = jsView.events[0];
    check(jsEvent.kind === 'interval', `事件类型应为 interval：${jsEvent.kind}`);
    check(jsEvent.label_id === strLabelId, `事件标签应为本次创建的标签：${jsEvent.label_id} != ${strLabelId}`);
    check(jsEvent.label_name === kLabelName, `服务端应固化标签名：${jsEvent.label_name}`);
    check(
      Number.isFinite(jsEvent.start_us) && Number.isFinite(jsEvent.end_us) && jsEvent.start_us < jsEvent.end_us,
      `事件时间范围非法：${jsEvent.start_us}-${jsEvent.end_us}`,
    );
    check(jsEvent.end_us <= jsFixture.duration_us, `事件应落在 episode 时长内：${jsEvent.end_us}`);
    check(jsView.episode?.outcome === 'success', `结果应落盘为 success：${JSON.stringify(jsView.episode)}`);
    check(
      jsView.episode?.instruction?.text === kInstructionText,
      `任务指令应落盘：${JSON.stringify(jsView.episode?.instruction)}`,
    );

    const resVersion = await apiCall('GET', `/v1/packages/${strPackage}/versions/${jsStats.nPublishedVersion}`);
    check(resVersion.status === 200, `读新版本失败：HTTP ${resVersion.status}`);
    const vPaths = (resVersion.json.manifest?.entries ?? []).map((item) => item.path);
    const strAnnPath = 'annotations/lerobot_events/v2/episode-000000.jsonl';
    check(vPaths.includes(strAnnPath), `新版本清单应含标注条目 ${strAnnPath}：${JSON.stringify(vPaths)}`);
    check(
      !vPaths.includes('annotations/lerobot_events/v1/episode-000000.jsonl'),
      '新版本不应留下 v1 标注条目',
    );
    check(
      resVersion.json.latest_version === jsStats.nPublishedVersion,
      `包发布头应推进到 v${jsStats.nPublishedVersion}：${resVersion.json.latest_version}`,
    );
    check(
      resVersion.json.source?.package_id === strPackage && resVersion.json.source?.version === nSourceVersion,
      `新版本 source 应指向提交前发布头：${JSON.stringify(resVersion.json.source)}`,
    );
    // 新版本存在但旧版本没有标注（R5 的提交后一半）。
    const jsOld = await readEpisodeView(nSourceVersion);
    check(jsOld.events.length === 0 && jsOld.published_version === 0, `v${nSourceVersion} 不应有标注：${JSON.stringify(jsOld.published_version)}`);
    log(
      `  已发布 v${jsStats.nPublishedVersion} · 事件 1 个（${kLabelName} ${jsEvent.start_us}-${jsEvent.end_us}us）` +
        ` · outcome=success · 清单含 ${strAnnPath}`,
    );
  });

  // 11) 审核工作台：真实读取质检报告 → 自动领取 → 通过决策。
  await stage('审核工作台读取真实质检报告并自动领取审核租约', async () => {
    await gotoHash(`/review/${strPackage}/${nSourceVersion}/0`);
    await page.getByText('审核工作台').first().waitFor({ timeout: 30_000 });
    const hPanel = page.locator('section[aria-label="质检结果（只读）"]');
    await hPanel.waitFor({ timeout: 30_000 });
    // 质检包经 converted_by/source_* 标签由**服务端**检索得到，报告 Blob 真实读取。
    await page.getByText('无 QC 问题。').waitFor({ timeout: 30_000 });
    const jsEpisode = await readEpisodeStatus();
    check(
      jsEpisode.lease?.display_name === '标注员E2E',
      `审核页应自动取得租约：${JSON.stringify(jsEpisode?.lease)}`,
    );
    const hAccept = page.getByRole('button', { name: '提交质检结论（通过）' });
    await hAccept.waitFor({ timeout: 20_000 });
    check(await hAccept.isEnabled(), '质检全部通过时应可直接提交通过结论');
    log(`  质检报告已读取（qc 包 ${strQcPackage.slice(0, 8)}…）· 审核租约持有者=${jsEpisode.lease.display_name}`);
  });

  await stage('提交审核「通过」决策（真实 POST reviews 落盘）', async () => {
    const vBefore = await readReviews();
    check(vBefore.length === 0, `审核前不应有审核记录：${JSON.stringify(vBefore)}`);
    await page.getByRole('button', { name: '提交质检结论（通过）' }).click();
    await page.getByText('已提交：本集通过，可送入训练。').waitFor({ timeout: 30_000 });

    const vReviews = await readReviews();
    check(vReviews.length === 1, `审核后应有 1 条审核记录：${JSON.stringify(vReviews)}`);
    const jsReview = vReviews[0];
    check(jsReview.decision === 'ACCEPT', `审核决策应为 ACCEPT：${jsReview.decision}`);
    check(jsReview.review_seq === 1, `review_seq 应为 1：${jsReview.review_seq}`);
    check(/^[0-9a-f]{32}$/.test(jsReview.review_id ?? ''), `review_id 形状非法：${jsReview.review_id}`);
    check(jsReview.reviewer_id === strOperatorId, `reviewer_id 应为当前账号：${jsReview.reviewer_id}`);
    check(/^[0-9a-f]{64}$/.test(jsReview.old_annotation_digest ?? ''), '审核记录应带双摘要（old）');
    check(/^[0-9a-f]{64}$/.test(jsReview.new_annotation_digest ?? ''), '审核记录应带双摘要（new）');
    check(typeof jsReview.created_at === 'string' && jsReview.created_at.length > 0, '审核记录应带 created_at');
    jsStats.nReviewSeq = jsReview.review_seq;
    log(`  审核落盘：seq=${jsReview.review_seq} decision=${jsReview.decision} reviewer=${jsReview.reviewer_id}`);
  });

  // 12) 刷新后读回（服务端权威状态，非前端内存）。
  await stage('刷新后读回：审核记录 chip、已发布标注与草稿清空', async () => {
    await page.reload({ waitUntil: 'domcontentloaded', timeout: 30_000 });
    await page.locator('section[aria-label="质检结果（只读）"]').waitFor({ timeout: 30_000 });
    const hLast = page.locator('.chip.qc-last');
    await hLast.waitFor({ timeout: 30_000 });
    const strLast = await hLast.innerText();
    check(/上次：通过/.test(strLast), `刷新后应显示上次审核结论 chip：${strLast}`);
    log(`  审核 chip：${strLast.replace(/\s+/g, ' ').slice(0, 40)}`);

    // 回到标注工作台刷新：v1 视角按服务端返回（该版本无已发布标注、草稿已随提交清空）。
    await gotoHash(`/annotation/${strPackage}/${nSourceVersion}/0`);
    await page.getByRole('heading', { name: '标注工作区' }).waitFor({ timeout: 30_000 });
    await openPrecheck();

    const jsEpisode = await readEpisodeStatus();
    log(`  episode 状态：${JSON.stringify(jsEpisode)}`);
    check(jsEpisode.has_draft === false, `提交后草稿应清空：${JSON.stringify(jsEpisode)}`);
    check(
      jsEpisode.episode_published_version === jsStats.nPublishedVersion,
      `episode 发布版本应为 v${jsStats.nPublishedVersion}：${jsEpisode.episode_published_version}`,
    );
    check(jsEpisode.review_seq === 1, `episode 应带 review_seq=1：${jsEpisode.review_seq}`);

    const jsView = await readEpisodeView(jsStats.nPublishedVersion);
    check(jsView.events.length === 1 && jsView.events[0].label_name === kLabelName, '刷新后应仍能从服务端读回事件与标签名');
    check(jsView.episode?.instruction?.text === kInstructionText, '刷新后应仍能读回任务指令');
    log(`  读回：v${jsStats.nPublishedVersion} 事件 1 个（${kLabelName}）· 草稿已清空 · review_seq=1`);
  });

  // 13) 反向断言 R4：陈旧草稿修订号被服务端 409 拒绝（提交后由程序会话发起）。
  await stage('反向断言 R4：陈旧草稿修订号被服务端 409 拒绝', async () => {
    await apiLoginProgram(kUsername, kPassword);
    const resClaim = await apiCall('POST', `/v1/packages/${strPackage}/annotation/episodes/0/claim`, {});
    check(resClaim.status === 201, `程序会话领取失败：HTTP ${resClaim.status} ${resClaim.text.slice(0, 200)}`);
    const strLease = resClaim.json.lease_token;
    const nBase = resClaim.json.draft_revision;
    const jsDraft = {
      lease_token: strLease,
      expected_revision: nBase,
      events: [{ event_id: 'e-r4', kind: 'point', label_id: strLabelId, start_us: 500_000, end_us: 500_000 }],
    };
    const resDraft = await apiCall('PUT', `/v1/packages/${strPackage}/annotation/episodes/0/draft`, jsDraft);
    check(resDraft.status === 200, `首次写草稿应 200：HTTP ${resDraft.status} ${resDraft.text.slice(0, 200)}`);
    const resStale = await apiCall('PUT', `/v1/packages/${strPackage}/annotation/episodes/0/draft`, jsDraft);
    check(resStale.status === 409, `陈旧草稿修订号应 409，实际 ${resStale.status} ${resStale.text.slice(0, 200)}`);
    check(
      resStale.json?.error?.code === 'draft_conflict',
      `错误码应为 draft_conflict：${resStale.text.slice(0, 200)}`,
    );
    const resRelease = await apiCall(
      'DELETE',
      `/v1/packages/${strPackage}/annotation/episodes/0/claim`,
      { lease_token: strLease },
    );
    check(
      resRelease.status === 204,
      `释放租约失败：HTTP ${resRelease.status} ${resRelease.text.slice(0, 200)}`,
    );
    log(`  服务端拒绝陈旧修订号：409 draft_conflict（revision 已从 ${nBase} 推进）`);
  });

  await stage('保存时真实会话失效返回 401，重新登录另一用户不重放旧草稿', async () => {
    await gotoHash(`/annotation/${strPackage}/${jsStats.nPublishedVersion}/0`);
    await page.getByRole('button', { name: /^提交质检/ }).waitFor();
    await openPrecheck();
    const nBefore = (await readEpisodeStatus()).draft_revision;
    const nLogout = await page.evaluate(async () => {
      const session = await (await fetch('/v1/auth/session')).json();
      return (await fetch('/v1/auth/logout', { method: 'POST',
        headers: { 'Content-Type': 'application/json', 'X-CSRF-Token': session.csrf_token }, body: '{}' })).status;
    });
    check(nLogout === 204, `真实注销服务端会话失败：${nLogout}`);
    const hUnauthorized = page.waitForResponse((res) => res.url().endsWith('/episodes/0/draft') && res.status() === 401);
    await hInstruction().fill('must-not-replay-after-login');
    await hUnauthorized;
    await page.getByRole('button', { name: '登录', exact: true }).waitFor();
    check((await readEpisodeStatus()).draft_revision === nBefore, '401 不得写入旧草稿');
    await page.getByLabel('用户名').fill(kUsernameOther);
    await page.getByLabel('密码').fill(kPasswordOther);
    await page.getByRole('button', { name: '登录', exact: true }).click();
    const hRestoredClaim = page.waitForResponse((res) => res.request().method() === 'POST'
      && new URL(res.url()).pathname === `/v1/packages/${strPackage}/annotation/episodes/0/claim`);
    await page.locator('.project-list').getByRole('button', { name: new RegExp(escapeRegExp(kProjectName)) }).click();
    await page.locator('.project-list').waitFor({ state: 'hidden' });
    await page.getByRole('button', { name: '退出登录', exact: true }).waitFor();
    // 登录后会恢复原 hash 并自动领取。对相同 URL 再 goto 会在 WebKit 中整页重载，
    // 取消刚发出的真实 POST，不能把这种未确认写入过滤成预期取消。
    check(new URL(page.url()).hash === `#/annotation/${strPackage}/${jsStats.nPublishedVersion}/0`,
      '重新登录后应恢复原标注路由');
    const resRestoredClaim = await hRestoredClaim;
    check([201, 409].includes(resRestoredClaim.status()),
      `恢复页面自动领取应成功或明确租约冲突：${resRestoredClaim.status()}`);
    check((await resRestoredClaim.finished()) === null, '恢复页面自动领取的响应必须完整接收');
    if (resRestoredClaim.status() === 409) {
      check((await resRestoredClaim.json()).error?.code === 'lease_conflict',
        '恢复页面领取被拒时必须是明确的租约冲突');
    }
    await page.getByRole('heading', { name: '标注工作区' }).waitFor();
    await openPrecheck();
    check(!(await hInstruction().inputValue()).includes('must-not-replay-after-login'), '不得把上个用户未保存内容带入新用户');
    check((await readEpisodeStatus()).draft_revision === nBefore, '重新登录不得自动重放前一会话写请求');
  });

  await stage('全流程无 5xx / 无非注入失败请求 / 无页面异常', async () => {
    check(jsStats.nV1ServerErrors.length === 0, `存在 5xx：${jsStats.nV1ServerErrors.join('；')}`);
    // 页面导航/组件卸载会取消旧 GET 与媒体读取；三个引擎的取消错误名不同。
    // 只豁免明确的 GET 取消，写请求和其他传输错误一律保留为失败。
    const vRealFailures = jsStats.vFailedRequests.filter((strItem) =>
      !(strItem.startsWith('GET ') && /：(net::ERR_ABORTED|NS_BINDING_ABORTED|Load request cancelled)$/.test(strItem)));
    log('  浏览器取消的只读请求：' + (jsStats.vFailedRequests.length - vRealFailures.length));
    log('  已收到真实成功确认后取消不消费的响应体：' + (jsStats.vAcknowledgedResponseCancellations?.length ?? 0));
    check(vRealFailures.length === 0, `存在失败请求：${vRealFailures.join('；')}`);
    check(jsStats.vPageErrors.length === 0, `页面未捕获异常：${jsStats.vPageErrors.join('；')}`);
    check(jsStats.nV1Requests >= 30, `真实 /v1 请求过少（${jsStats.nV1Requests}），疑似没有打到后端`);
    log(`  请求账本：${jsStats.nV1Requests} 个 /v1 请求（浏览器）、0 个 5xx、0 个未捕获异常`);
  });
}

/** 标注工作台与审核工作台共用同一把 episode 租约：进入后不允许出现"只读（无项目写权限）"。 */
async function checkEpisodeReadOnlySync(strWhere) {
  const strBody = await jsPage.locator('main').innerText();
  check(!/只读（无项目写权限）/.test(strBody), `${strWhere} 页不应因权限而只读：${strBody.slice(0, 300)}`);
}

// ---- 入口：超时看门狗 + 信号处理 + 统一清理 ----
// 只有完整验收成功才能置零；异步清理未完成时自然退出也必须保留失败。
process.exitCode = 1;
const hWatchdog = setTimeout(() => {
  bTimedOut = true;
  process.exitCode = 3;
  console.error(`\n超时：超过 ${kTotalTimeoutMs}ms 未完成。`);
  void cleanup().then(() => process.exit(3));
}, kTotalTimeoutMs);

for (const [strSignal, nCode] of [['SIGINT', 130], ['SIGTERM', 143]]) {
  process.once(strSignal, () => {
    process.exitCode = nCode;
    clearTimeout(hWatchdog);
    console.error(`\n收到 ${strSignal}，清理子进程后退出。`);
    void cleanup().then(() => process.exit(nCode));
  });
}

try {
  await main();
  clearTimeout(hWatchdog);
  await cleanup();
  if (bTimedOut || [130, 143].includes(process.exitCode)) process.exit(process.exitCode);
  console.log('\n=== 通过 ===');
  console.log(
    `  浏览器 /v1 请求 ${jsStats.nV1Requests} 个（另有 E2E 侧 API 调用 ${jsStats.nApiCalls} 次）· ` +
      `源包 ${strPackage} v${nSourceVersion} → v${jsStats.nPublishedVersion}` +
      `${jsStats.nReviewSeq === 1 ? '（审核 ACCEPT）' : ''} · ` +
      `预览 READY ${(jsStats.nReadyMs / 1000).toFixed(1)}s · 夹具 ${(jsStats.nFixtureMs / 1000).toFixed(1)}s · ` +
      `总耗时 ${((Date.now() - jsStats.nStartMs) / 1000).toFixed(1)}s`,
  );
  console.log(`  通过检查 ${nPass} 项，失败 ${vFailures.length} 项。`);
  process.exit(0);
} catch (err) {
  clearTimeout(hWatchdog);
  const nExit = bTimedOut ? 3 : vFailures.length > 0 ? 1 : (process.exitCode === 2 ? 2 : 1);
  process.exitCode = [130, 143].includes(process.exitCode) ? process.exitCode : nExit;
  await cleanup();
  if (bTimedOut) {
    console.error(`\n=== 超时（>${kTotalTimeoutMs}ms），子进程与临时目录已清理（exit 3）===`);
  } else if (process.exitCode === 2) {
    console.error('\n=== 环境缺失，未执行（exit 2）===');
  } else {
    console.error('\n=== 失败 ===');
    console.error(`  通过 ${nPass} 项，失败 ${vFailures.length} 项：${vFailures.join('、')}`);
  }
  process.exit(process.exitCode);
}
