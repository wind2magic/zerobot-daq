#!/usr/bin/env node
/**
 * 真实后端浏览器 E2E（前端 P0）：**不桩任何业务 API**。
 *
 * 业务结果由真实后端产生；故障注入仅断开请求或丢弃上游已成功保存的响应。
 * 真实启动的 build/storage-server（分布式引擎 + 真实 RocksDB/ChunkStore），浏览器侧的
 * 页面逻辑、Cookie 会话、CSRF、上传分片、清单发布、下载与项目隔离全部走实际实现。
 *
 * 启动链路（后端部分与 python/tests/sp_server.py 同一口径）：
 *   1. 临时 STORAGE_ROOT；用 storage-server 的 bootstrap-* 子命令**离线**建两个项目、
 *      一个写令牌（给种子脚本用）和一个账号（密码只经 stdin 传入，绝不出现在命令行）。
 *   2. Vite dev server（自选空闲端口，strictPort）；SP_API_ORIGIN 指向真实后端，
 *      /v1 由仓库 vite.config.ts 的 dev proxy 转发，浏览器始终同源（Cookie/CSRF 与生产一致）。
 *   3. NODE_ID=node-1 / CLUSTER_NODES=node-1 / 动态端口启动 storage-server，等 /health/ready。
 *      启动顺序如此是因为 dev proxy 用字符串 target，Vite 会 changeOrigin=true（Host 变成
 *      后端地址），登录接口的同源校验需要把 UI 来源列入 CORS_ALLOWED_ORIGIN——这是生产上
 *      "UI 与 API 不同来源"的既有配置，不是绕过鉴权。
 *   4. 用仓库自带 web/seed_smoke.py 经公开 API 造一个两版本的种子包（真响应，不是桩）。
 *   5. playwright-core 的 chromium-headless-shell 访问页面。
 *
 * 覆盖流程：登录（含一次错误密码的反向验证）→ 选择项目 → 数据包列表 → 数据包详情
 * → 单文件下载（校验字节与 SHA-256）→ 标注入口（真实 annotation 能力响应）
 * → 上传一个真实文件夹并发布（断言文件数/版本）→ 项目切换（跨项目隔离）
 * → 登出（会话 Cookie 清除、匿名请求 401）。
 *
 * 反向验证（区分“真实响应”与“空列表桩”）：
 *   - 列表页必须出现种子包的 package_id/device/标签；若服务端返回 {items: []} 会直接超时失败。
 *   - 切到项目 B 后同一条断言必须变成“当前页没有匹配的数据包”，切回 A 又出现，
 *     证明列表来自服务端且按 X-Project-ID 隔离，不是前端缓存或固定桩。
 *   - 页面上下文里再用 fetch 直接取 /v1/packages，断言返回 2 个包。
 *
 * 运行：cd web && node smoke_real_backend.mjs
 * 可选环境变量：
 *   SP_E2E_BROWSER           chromium（默认）/ firefox / webkit
 *   SP_E2E_KEEP_WORK         1 保留日志、JSON、截图与 trace.zip；默认清理
 *   SP_TEST_SERVER_BIN  后端二进制路径（默认 <repo>/build/storage-server，显式配置无效即失败）
 *   SP_PYTHON           Python 解释器（默认 python3，用于 seed_smoke.py）
 *   SP_E2E_TIMEOUT_MS   总超时（默认 180000；验收要求 180s 内完成）
 *
 * 退出码：0 通过；1 断言/流程失败；2 环境缺失（服务端二进制、浏览器、Python/种子脚本、
 * Vite 启动失败）；3 超时（>180s）。**缺二进制或浏览器一律 exit 2，不会 skip 成 0。**
 *
 * 清理：浏览器、Vite、storage-server 子进程与临时目录在 finally/信号处理里统一回收。
 */
import { createHash } from 'node:crypto';
import { spawn, spawnSync } from 'node:child_process';
import { existsSync, accessSync, constants as fsConstants, openSync, closeSync } from 'node:fs';
import { mkdtemp, mkdir, rm, writeFile, readFile, link } from 'node:fs/promises';
import net from 'node:net';
import { get as getHttps } from 'node:https';
import os from 'node:os';
import path from 'node:path';
import { fileURLToPath } from 'node:url';

// ---- 固定标识与数据（与 web/seed_smoke.py 的产物一一对应）----
const kRepoRoot = path.resolve(path.dirname(fileURLToPath(import.meta.url)), '..');
const kWebDir = path.join(kRepoRoot, 'web');
const kProjectAName = '真实后端项目 A';
const kProjectBName = '真实后端项目 B';
const kUsername = 'e2e.operator';
// 密码只经 stdin 传给 bootstrap-user；不出现命令行、不写日志、不进 URL。
const kPassword = process.env.SP_E2E_PASSWORD || 'real-backend-e2e-pw-01';
const kPasswordWrong = 'wrong-password-for-reverse-check';
// seed_smoke.py 的 raw 载荷：b"seed-mcap-payload" * 100。
const kSeedRaw = Buffer.from('seed-mcap-payload'.repeat(100));
const kSeedRawSha256 = createHash('sha256').update(kSeedRaw).digest('hex');
const kSeedDevice = 'robot-01';
const kSeedTask = 'capture-20260924-001';
// 文件夹上传：3 个文件（含子目录），发布后应成为 v1 的 3 条 raw 条目。
const kUploadFolder = 'e2e-capture-0001';
const vUploadFiles = [
  { strPath: 'raw/session.mcap', arrBytes: Buffer.alloc((9 << 20) + 37, 0x53) },
  { strPath: 'meta/info.json', arrBytes: Buffer.from(JSON.stringify({ codebase_version: 'v3.0', robot: 'e2e' })) },
  { strPath: 'annotations/labels.jsonl', arrBytes: Buffer.from('{"episode":0,"label":"pick"}\n') },
];
const kTotalTimeoutMs = Number(process.env.SP_E2E_TIMEOUT_MS ?? 180_000);

// ---- 运行状态 ----
const strTmpRoot = await mkdtemp(path.join(os.tmpdir(), 'sp-real-backend-e2e-'));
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
  nListedRows: 0,
  nSeedVersions: 0,
  nSeedEntries: 0,
  nDownloadedBytes: 0,
  nUploadFiles: 0,
  nUploadVersion: 0,
  nAnnotationStatus: 0,
  nProjects: 0,
  hWarmupPromise: Promise.resolve(false),
  nStartMs: Date.now(),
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

/** 打印失败现场：最后若干 /v1 请求、页面地址与文本。 */
async function dumpScene() {
  const page = jsPage;
  if (page === null) return;
  const vTail = jsStats.vV1Recent.slice(-25);
  console.error(`  --- 最近 /v1 请求（共 ${jsStats.nV1Requests} 条）---`);
  for (const jsReq of vTail) {
    console.error(`  ${jsReq.strMethod.padEnd(6)} ${jsReq.strPath} → ${jsReq.nStatus ?? '(未完成)'}`);
  }
  try {
    console.error(`  地址栏：${page.url()}`);
    console.error(`  hash：${await page.evaluate(() => window.location.hash)}`);
    const strBody = await page.locator('body').innerText();
    console.error(`  页面文本（截断）：${strBody.slice(0, 1500)}`);
    if (jsStats.vPageErrors.length > 0) console.error(`  页面异常：${jsStats.vPageErrors.join('；').slice(0, 800)}`);
    if (jsStats.vConsoleErrors.length > 0) console.error(`  控制台错误：${jsStats.vConsoleErrors.slice(-5).join('；').slice(0, 800)}`);
    if (jsStats.vFailedRequests.length > 0) console.error(`  失败请求：${jsStats.vFailedRequests.slice(-5).join('；')}`);
  } catch (err) {
    console.error(`  （页面不可读：${String(err)}）`);
  }
}

async function stage(strName, fnRun) {
  const nStart = Date.now();
  log(`\n▶ ${strName}`);
  try {
    await fnRun();
    ok(strName, `${((Date.now() - nStart) / 1000).toFixed(1)}s`);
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
  console.error('真实后端 E2E 需要已编译的后端与本地 chromium-headless-shell，缺失时不会跳过。');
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

function resolvePython() {
  const strPython = (process.env.SP_PYTHON ?? 'python3').trim() || 'python3';
  const resProbe = spawnSync(strPython, ['-c', 'import sys; sys.stdout.write(sys.version.split()[0])'], {
    encoding: 'utf8',
  });
  if (resProbe.error || resProbe.status !== 0) {
    dieEnvironment(`无法运行 Python（${strPython}）：${resProbe.error?.message ?? resProbe.stderr?.trim() ?? '未知原因'}`);
  }
  const strSeed = path.join(kWebDir, 'seed_smoke.py');
  if (!existsSync(strSeed)) dieEnvironment(`缺少种子脚本：${strSeed}`);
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
        // 被测目标恒为 127.0.0.1，禁掉宿主代理可避免代理抖动（Linux 上的 Chromium 会读
        // http_proxy 环境变量）。
        '--no-proxy-server',
        // 关闭后台网络/组件更新/同步等与测试无关的流量：容器/WSL 里网络状态变化会以
        // net::ERR_NETWORK_CHANGED 中断在途请求，减少无关连接能显著降低这种抖动。
        '--disable-background-networking',
        '--disable-component-update',
        '--disable-sync',
        '--no-first-run',
        '--disable-default-apps',
        '--mute-audio',
      ],
    });
  } catch (err) {
    // Playwright 的报错是带边框的多行横幅；只保留前两行有效信息，便于在 CI 日志里定位。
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
  // vite.config.ts 在加载时读取 SP_API_ORIGIN 作为 /v1、/health 的代理目标。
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
  // 端口必须自己挑：vite 对 `port: 0` 会回退到配置文件里的 5173（本仓库多个 smoke
  // 脚本常同时运行），strictPort 保证失败时立刻暴露而不是悄悄换端口。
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
        // 预热放到后台：与后端启动、造种子并行，浏览器启动前才等它（见 main）。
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
 * 预转换首屏与懒加载路由模块。Vite 首次遇到新依赖会重新预构建并强制整页刷新，若正好
 * 撞上 React.lazy 的动态 import，浏览器会拿到 "Failed to fetch dynamically imported
 * module"。把这一步挪到浏览器启动之前（且与后端启动并行）即可消除该竞态。
 * 失败不致命：真出问题会在流程里以真实失败暴露，这里只记录。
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
    '/src/pages/Home.tsx',
    '/src/pages/PackageList.tsx',
    '/src/pages/PackageDetail.tsx',
    '/src/pages/Transfers.tsx',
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
      // 依赖预构建产物就绪（/node_modules/.vite/deps）后再放行。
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
      // 种子脚本用项目写令牌造包：令牌在 shadow 模式下仍可用（与服务端集成用例一致）。
      AUTH_LEGACY_TOKEN_MODE: 'shadow',
      // 登录限流默认 10/min：本脚本会做一次错误密码 + 一次正确登录，放宽到 600/min
      // （限流本身由后端专项用例覆盖）。
      WEB_LOGIN_RATE_LIMIT: '600/min',
      PART_SIZE: String(4 << 20),
      MAX_FILE_SIZE: String(64 << 20),
      MAX_PARTS: '16',
      // Vite 的 dev proxy 以字符串 target 配置，Vite 会采用 changeOrigin=true（Host 变成
      // 后端地址），登录接口的"Origin 必须与 Host 同源"检查因此需要把 UI 来源列入白名单。
      // 这正是生产上 UI 与 API 不同来源时的既有配置项，不是绕过鉴权。
      CORS_ALLOWED_ORIGIN: strUiOrigin,
    },
    stdio: ['ignore', nBackendLogFd, nBackendLogFd],
  }));
  if (bCleaned) return strEndpoint;
  hBackend.once('exit', (nCode) => {
    if (!bCleaned) console.error(`storage-server 退出 code=${nCode}`);
  });
  await waitServerReady(strEndpoint, 30_000);
  log(`  storage-server 已就绪（${((Date.now() - jsStats.nStartMs) / 1000).toFixed(1)}s）：${strEndpoint}（STORAGE_ROOT=${strStorageRoot}）`);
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

// ---- 页面辅助 ----
function navButton(strLabel) {
  return jsPage.locator('nav.side-nav').getByRole('button', {
    name: new RegExp(`^${escapeRegExp(strLabel)}$`),
  });
}

/**
 * 点击侧栏并等待目标页渲染；React.lazy 的 chunk 若因 Vite 依赖重建/网络抖动加载失败，
 * 页面会出现错误边界（"页面渲染失败"）而不会自愈。真实用户会刷新重来，这里同样重载
 * 后重试一次，并把现象打出来（不静默）。
 */
async function gotoNav(strLabel, hExpected) {
  const hChunkError = jsPage.getByText(/页面渲染失败|Failed to fetch dynamically imported module/).first();
  for (let nAttempt = 1; nAttempt <= 2; nAttempt += 1) {
    await navButton(strLabel).click();
    const bOk = await Promise.race([
      hExpected.waitFor({ timeout: 25_000 }).then(() => true).catch(() => false),
      hChunkError.waitFor({ timeout: 25_000 }).then(() => false).catch(() => false),
    ]);
    if (bOk) return;
    if (nAttempt === 2) throw new Error(`导航到「${strLabel}」失败：页面未渲染`);
    log(`  导航到「${strLabel}」失败（疑似懒加载 chunk 中断），重载后重试`);
    await gotoAppHome(strBaseUrl);
  }
}

function switchProjectButton(strName) {
  return jsPage.getByRole('button', {
    name: new RegExp(`^项目：${escapeRegExp(strName)}$`),
  });
}

/**
 * 打开首页并等到可交互外壳渲染完成；瞬时网络错误重试一次（仍失败即失败）。
 *
 * 未登录时是「登录」标题的登录页；Cookie 仍在时重载可能直接进入项目选择或主界面。
 * 三者任一出现即视为加载完成，具体阶段由调用方继续断言（登录表单/项目列表/侧栏）。
 */
async function gotoAppHome(strUrl) {
  let strLast = '';
  for (let nAttempt = 1; nAttempt <= 2; nAttempt += 1) {
    try {
      await jsPage.goto(`${strUrl}/`, { waitUntil: 'domcontentloaded', timeout: 20_000 });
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

async function selectProject(strName) {
  // 已在目标项目时切换器面板里该按钮 disabled；先确认当前不是目标。
  await jsPage.getByRole('button', { name: /^项目：/ }).click();
  const hDialog = jsPage.getByRole('dialog', { name: '切换项目' });
  await hDialog.waitFor({ state: 'visible', timeout: 10_000 });
  await hDialog.getByRole('button', { name: new RegExp(escapeRegExp(strName)) }).click();
  await hDialog.waitFor({ state: 'detached', timeout: 15_000 });
  await switchProjectButton(strName).waitFor({ timeout: 15_000 });
}

// ---- 主流程 ----
let strServerBin = '';
let strStorageRoot = '';
let strEndpoint = '';
let strProjectA = '';
let strProjectB = '';
let strWriteToken = '';
let strUserId = '';
let strSeedPackage = '';
let strUploadPackage = '';
let nUiPort = 0;
let strBaseUrl = '';
const kUiScheme = process.env.SP_E2E_BROWSER === 'webkit' ? 'https' : 'http';
let jsUiTls;

async function main() {
  jsStats.nStartMs = Date.now();
  log('=== 真实后端浏览器 E2E（storage-server + Vite + chromium-headless-shell）===');

  // 1) 环境解析：缺二进制/浏览器/Python → exit 2。
  strServerBin = resolveServerBin();
  log(`  后端二进制：${strServerBin}`);
  const strPython = resolvePython();
  log(`  Python：${strPython}`);

  // 2) 临时根目录与离线引导：项目 A/B、写令牌（种子）、账号（密码 stdin）。
  strStorageRoot = path.join(strTmpRoot, 'storage');
  await mkdir(strStorageRoot, { recursive: true });

  const strOutProjectA = runBootstrap(['bootstrap-project', kProjectAName]);
  strProjectA = bootstrapField(strOutProjectA, 'project_id');
  const strOutProjectB = runBootstrap(['bootstrap-project', kProjectBName]);
  strProjectB = bootstrapField(strOutProjectB, 'project_id');
  check(strProjectA !== strProjectB, '两个项目 ID 不应相同');
  jsStats.nProjects = 2;

  const strOutToken = runBootstrap(['bootstrap-token', strProjectA, '--write']);
  strWriteToken = bootstrapField(strOutToken, 'token');
  check(/^[0-9a-f]{64}$/.test(strWriteToken), `写令牌形状非法：${strWriteToken.slice(0, 8)}…`);

  // 密码经 stdin 传入（argv 里只有用户名与项目授权，进程列表/日志看不到口令）。
  const strOutUser = runBootstrap(
    [
      'bootstrap-user',
      kUsername,
      '--display-name',
      'E2E 操作员',
      '--project',
      strProjectA,
      '--write',
      '--project',
      strProjectB,
      '--write',
    ],
    `${kPassword}\n`,
  );
  strUserId = bootstrapField(strOutUser, 'user_id');
  check(/^[0-9a-f]{32}$/.test(strUserId), `用户 ID 形状非法：${strUserId}`);
  log(`  引导完成（${((Date.now() - jsStats.nStartMs) / 1000).toFixed(1)}s）：项目 A=${strProjectA}、项目 B=${strProjectB}、用户=${strUserId}`);

  // 3) 先起 Vite（拿到 UI 来源），再起真实后端：后端需要把该来源列入 CORS 白名单，
  //    否则登录接口会以"未授权来源"拒绝 dev proxy 转发的同源登录（见 startBackend 注释）。
  const nBackendPort = await freePort();
  strEndpoint = `http://127.0.0.1:${nBackendPort}`;
  hVite = await startVite(strEndpoint);
  const hAddress = hVite.httpServer?.address();
  check(hAddress !== null && typeof hAddress === 'object', 'Vite 未监听端口');
  nUiPort = hAddress.port;
  check(nUiPort !== nBackendPort, `Vite 端口与后端端口冲突：${nUiPort}`);
  strBaseUrl = `${kUiScheme}://127.0.0.1:${nUiPort}`;
  log(`  Vite：${strBaseUrl}（/v1 → ${strEndpoint}，${((Date.now() - jsStats.nStartMs) / 1000).toFixed(1)}s）`);

  await startBackend(nBackendPort, strBaseUrl);

  // 4) 造种子数据（公开 API，写令牌）。
  const resSeed = spawnSync(
    strPython,
    [
      path.join(kWebDir, 'seed_smoke.py'),
      '--endpoint',
      strEndpoint,
      '--project',
      strProjectA,
      '--token',
      strWriteToken,
    ],
    { encoding: 'utf8', maxBuffer: 8 << 20 },
  );
  if (resSeed.status !== 0) {
    throw new Error(
      `seed_smoke.py 失败（exit=${resSeed.status}）：${(resSeed.stderr || resSeed.stdout || '').trim().slice(0, 800)}`,
    );
  }
  strSeedPackage = bootstrapField(resSeed.stdout, 'package_id');
  check(/^[0-9a-f]{32}$/.test(strSeedPackage), `种子包 ID 形状非法：${strSeedPackage}`);
  jsStats.nSeedVersions = 2; // seed_smoke.py 固定造 v1（raw）与 v2（raw + annotation）
  jsStats.nSeedEntries = 2; // v2 的条目数
  log(`  种子包（${((Date.now() - jsStats.nStartMs) / 1000).toFixed(1)}s）：${strSeedPackage}（v1、v2 已发布）`);

  // 5) 浏览器：先确认 Vite 已完成依赖预构建（预热与后端启动并行，通常此时已就绪）。
  // 预热只是消除"首次遇到新依赖 → 整页重载"的竞态；等太久会挤占 180s 预算，
  // 因此最多等 10s，后面还有 chunk 加载失败的重载重试兜底。
  const bWarmed = await Promise.race([jsStats.hWarmupPromise, sleep(10_000).then(() => false)]);
  log(`  Vite 预热：${bWarmed ? '完成' : '未就绪（继续，chunk 失败会重载重试）'}（${((Date.now() - jsStats.nStartMs) / 1000).toFixed(1)}s）`);
  hBrowser = await launchBrowser();
  log('  浏览器已启动');

  const hContext = await hBrowser.newContext({ ignoreHTTPSErrors: kUiScheme === 'https', acceptDownloads: true, viewport: { width: 1440, height: 900 } });
  // 无头 Chromium 在 127.0.0.1（安全上下文）上**确实**暴露 File System Access API，但
  // showSaveFilePicker / showDirectoryPicker 打开的是系统对话框：无头环境没有可交互窗口，
  // 调用会永久 pending（表现为点「下载」后既无进度也无提示）。这里把这两个能力置为
  // undefined，让 UI 走它自己实现的「锚点下载」兼容路径（页面同样会提示 64 MiB 上限）。
  // 这不是桩业务接口：/v1 请求、清单解析、字节与摘要校验全部真实。
  await hContext.addInitScript(() => {
    try {
      Object.defineProperty(window, 'showSaveFilePicker', { value: undefined, configurable: true });
      Object.defineProperty(window, 'showDirectoryPicker', { value: undefined, configurable: true });
    } catch {
      /* 属性不可配置时保持浏览器默认能力，下载阶段的自检会给出明确失败原因 */
    }
  });
  if (process.env.SP_E2E_KEEP_WORK === '1') await hContext.tracing.start({ screenshots: true, snapshots: true });
  const page = await hContext.newPage();
  jsPage = page;
  page.setDefaultTimeout(20_000);
  page.setDefaultNavigationTimeout(45_000);
  jsStats.vV1Recent = [];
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
    if (jsStats.vV1Recent.length > 200) jsStats.vV1Recent.shift();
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

  // ---- 登录（真实账号；先做一次错误密码的反向验证）----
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
        // 瞬时网络错误会让登录 POST 悬着（按钮停在"登录中…"）：重载后重试一次。
        if (nAttempt === 2) throw err;
        log(`  登录请求未返回（${String(err).split('\n')[0]}），重载页面后重试`);
        await gotoAppHome(strBaseUrl);
      }
    }
    check(/登录失败/.test(strError), `错误密码未给出统一登录失败提示：${strError}`);
    // 仍停在登录页：没有 Cookie 会话，也没有进入项目选择。
    check(
      (await page.getByRole('button', { name: '登录', exact: true }).count()) === 1,
      '错误密码后应仍停留在登录页',
    );
    log(`  错误密码提示：${strError.replace(/\s+/g, ' ').slice(0, 60)}`);
  });

  await stage('真实账号密码登录成功并进入项目选择', async () => {
    for (let nAttempt = 1; nAttempt <= 2; nAttempt += 1) {
      // 上一次响应可能丢失但 Cookie 已生效：重载后直接就是已登录状态。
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
      (await page.locator('.project-list button').count()) === 2,
      '项目选择器应展示服务端会话里的两个项目',
    );
    const vCookies = await hContext.cookies();
    const optSession = vCookies.find((item) => item.name === 'sp_web_session');
    check(optSession !== undefined, '登录成功后应有 HttpOnly 会话 Cookie');
    check(optSession.httpOnly === true, '会话 Cookie 必须是 HttpOnly');
  });

  await stage(`选择项目「${kProjectAName}」进入主界面`, async () => {
    await page.locator('.project-list').getByRole('button', { name: new RegExp(escapeRegExp(kProjectAName)) }).click();
    await switchProjectButton(kProjectAName).waitFor({ timeout: 20_000 });
    await page.getByRole('heading', { name: '功能入口' }).waitFor({ timeout: 20_000 });
  });

  // ---- 数据包列表（真实响应）----
  await stage('数据包列表返回真实种子包（空列表桩会在此失败）', async () => {
    await gotoNav('数据包', page.getByRole('heading', { name: '数据包', exact: true }));
    // 关键反向断言：种子包 ID 必须从服务端返回并渲染出来。
    await page.getByText(strSeedPackage, { exact: true }).first().waitFor({ timeout: 25_000 });
    const hTable = page.locator('table.package-table');
    await hTable.waitFor({ timeout: 10_000 });
    const vRows = hTable.locator('tbody tr');
    jsStats.nListedRows = await vRows.count();
    check(jsStats.nListedRows === 1, `项目 A 应只有 1 个种子包，实际 ${jsStats.nListedRows} 行`);
    const strRowText = await vRows.first().innerText();
    check(strRowText.includes(kSeedDevice), `列表行缺少真实设备字段 ${kSeedDevice}：${strRowText}`);
    check(strRowText.includes(kSeedTask), `列表行缺少真实任务字段 ${kSeedTask}：${strRowText}`);
    check(strRowText.includes('scene=warehouse'), `列表行缺少真实标签 scene=warehouse：${strRowText}`);
    check(strRowText.includes('v2'), `列表行应显示最新发布头 v2：${strRowText}`);
    log(`  列表计数：${jsStats.nListedRows} 个包、设备 ${kSeedDevice}`);
  });

  // ---- 数据包详情 + 下载 ----
  await stage('数据包详情展示已发布版本与清单条目', async () => {
    await page.locator(`a[href="#/package/${strSeedPackage}"]`).first().click();
    await page.getByRole('heading', { name: new RegExp(strSeedPackage) }).waitFor({ timeout: 20_000 });
    await page.getByRole('heading', { name: '版本时间线' }).waitFor({ timeout: 15_000 });
    // 版本列表是异步请求（GET /v1/packages/{id}/versions）：等版本按钮出现再断言，
    // 否则会在请求返回前读到空时间线。
    await page.locator('.timeline').getByRole('button', { name: 'v2', exact: true }).waitFor({ timeout: 25_000 });
    const hTimeline = page.locator('.timeline');
    const strTimeline = await hTimeline.innerText();
    check(/v1/.test(strTimeline) && /v2/.test(strTimeline), `时间线应含 v1、v2：${strTimeline}`);
    check(strTimeline.includes('最新发布头'), '时间线应标记最新发布头');

    // 首屏自动展开最新版本（v2），清单由 GET /v1/packages/{id}/versions/2 真实返回。
    await page.getByText('raw/session.mcap', { exact: true }).waitFor({ timeout: 25_000 });
    const hEntries = page.locator('.version-body table.list tbody tr');
    const nEntries = await hEntries.count();
    check(nEntries === jsStats.nSeedEntries, `v2 应有 ${jsStats.nSeedEntries} 条清单条目，实际 ${nEntries}`);
    const strEntries = await page.locator('.version-body table.list').innerText();
    check(strEntries.includes('annotations/labels.jsonl'), 'v2 清单应含 annotation 条目');
    check(/1\.7 KiB/.test(strEntries), `清单应显示真实大小（1700 B ≈ 1.7 KiB）：${strEntries}`);
  });

  await stage('单文件下载返回真实字节（校验 SHA-256）', async () => {
    // 先用自检确认页面确实处于「无 File System Access API」的兼容模式，否则点击会卡在
    // 不可见的系统对话框上（无头环境不会有任何进度或提示）。
    const jsCaps = await page.evaluate(() => ({
      strSave: typeof window.showSaveFilePicker,
      strDir: typeof window.showDirectoryPicker,
    }));
    check(
      jsCaps.strSave === 'undefined' && jsCaps.strDir === 'undefined',
      `下载兼容路径未生效（showSaveFilePicker=${jsCaps.strSave}、showDirectoryPicker=${jsCaps.strDir}）`,
    );
    const hRow = page.locator('.version-body table.list tbody tr').filter({ hasText: 'raw/session.mcap' });
    const [hDownload] = await Promise.all([
      page.waitForEvent('download', { timeout: 40_000 }),
      hRow.getByRole('button', { name: '下载', exact: true }).click(),
    ]);
    check(hDownload.suggestedFilename() === 'session.mcap', `下载文件名不符：${hDownload.suggestedFilename()}`);
    const strPath = await hDownload.path();
    check(strPath !== null, '下载未落盘');
    const arrBytes = await readFile(strPath);
    jsStats.nDownloadedBytes = arrBytes.length;
    check(arrBytes.length === kSeedRaw.length, `下载大小不符：期望 ${kSeedRaw.length}，实际 ${arrBytes.length}`);
    const strSha = createHash('sha256').update(arrBytes).digest('hex');
    check(strSha === kSeedRawSha256, `下载内容 SHA-256 不符：${strSha}`);
    await page.getByText(/已提交 v2 下载：raw\/session\.mcap/).waitFor({ timeout: 15_000 });
    log(`  下载字节：${arrBytes.length} B，sha256=${strSha.slice(0, 12)}…`);
  });

  // ---- 标注入口（真实能力响应）----
  await stage('标注入口调用真实 annotation 能力接口', async () => {
    const hV2 = page.locator('.timeline li').filter({
      has: page.getByRole('button', { name: 'v2', exact: true }),
    });
    await hV2.getByRole('button', { name: '标注', exact: true }).click();
    const hPanel = page.locator('.annotation-entry');
    await hPanel.waitFor({ timeout: 20_000 });
    // 面板先显示"正在查询标注能力…"，必须等服务端结论渲染后再读，否则读到的是加载态。
    await page
      .getByText(/该版本不支持事件标注：|事件标注可用|标注能力不可查询/)
      .first()
      .waitFor({ timeout: 25_000 });
    const strPanel = await hPanel.innerText();
    // 该种子包不是 LeRobot v3 数据集：真实服务端返回 enabled=false 并给出原因。
    check(
      /该版本不支持事件标注：.+/.test(strPanel) || /事件标注可用/.test(strPanel),
      `标注能力面板未展示服务端结论：${strPanel}`,
    );
    check(!/标注能力不可查询/.test(strPanel), `标注能力接口不应失败：${strPanel}`);
    jsStats.nAnnotationStatus = 1;
    log(`  标注能力（真实响应）：${strPanel.replace(/\s+/g, ' ').slice(0, 120)}`);
  });

  // ---- 上传一个文件夹并发布 ----
  const strUploadDir = path.join(strTmpRoot, kUploadFolder);
  for (const jsFile of vUploadFiles) {
    const strFile = path.join(strUploadDir, jsFile.strPath);
    await mkdir(path.dirname(strFile), { recursive: true });
    await writeFile(strFile, jsFile.arrBytes);
  }
  jsStats.nUploadFiles = vUploadFiles.length;

  await stage('上传一个真实文件夹（3 个文件）并发布成 v1', async () => {
    const mapCreates = new Map();
    const mapParts = new Map();
    let fnInterrupted;
    const hInterrupted = new Promise((resolve) => { fnInterrupted = resolve; });
    const fnObserve = (res) => {
      const req = res.request();
      const strPath = new URL(res.url()).pathname;
      if (strPath === '/v1/uploads' && req.method() === 'POST' && res.status() === 201) {
        const strName = req.postDataJSON().filename;
        mapCreates.set(strName, (mapCreates.get(strName) ?? 0) + 1);
      }
      if (/\/uploads\/[^/]+\/parts\/\d+$/.test(strPath) && res.status() === 200) {
        mapParts.set(strPath, (mapParts.get(strPath) ?? 0) + 1);
      }
    };
    page.on('response', fnObserve);
    const fnInterrupt = async (route) => {
      if (!/\/parts\/[1-9]\d*$/.test(new URL(route.request().url()).pathname)) return route.continue();
      route.request().__spExpectedFailure = true;
      await route.abort('connectionreset');
      fnInterrupted();
    };
    await page.route('**/v1/uploads/*/parts/*', fnInterrupt);
    await gotoNav('传输', page.getByRole('heading', { name: '本地上传' }));
    // webkitdirectory 输入框：Playwright 直接传目录，浏览器自己填 webkitRelativePath。
    await page.locator('input.folder-picker-input').setInputFiles(strUploadDir);
    await Promise.race([hInterrupted, sleep(30_000).then(() => { throw new Error('未命中真实多分片中断'); })]);
    check([...mapParts.keys()].some((key) => key.endsWith('/parts/0')), '中断前必须至少有一个服务端确认分片');
    const vConfirmedParts = [...mapParts.keys()];
    await page.reload({ waitUntil: 'domcontentloaded' });
    await page.unroute('**/v1/uploads/*/parts/*', fnInterrupt);
    await page.getByText(/上次文件夹上传未完成/).waitFor();
    const strWrongDir = path.join(strTmpRoot, 'wrong-selection', kUploadFolder);
    for (const file of vUploadFiles) {
      const strTarget = path.join(strWrongDir, file.strPath === 'raw/session.mcap' ? 'raw/wrong.mcap' : file.strPath);
      await mkdir(path.dirname(strTarget), { recursive: true });
      await link(path.join(strUploadDir, file.strPath), strTarget);
    }
    let nUnexpectedUploads = 0;
    const fnRejectObserve = (req) => {
      if (new URL(req.url()).pathname.startsWith('/v1/uploads') && !['GET', 'HEAD'].includes(req.method())) nUnexpectedUploads += 1;
    };
    page.on('request', fnRejectObserve);
    await page.locator('input.folder-picker-input').setInputFiles(strWrongDir);
    await page.getByText(/缺少文件：raw\/session.mcap/).waitFor();
    check(nUnexpectedUploads === 0, '目录路径不匹配时不得发起上传');
    page.off('request', fnRejectObserve);
    await page.locator('input.folder-picker-input').setInputFiles(strUploadDir);
    // 上传完成后进入「发布前确认」，这里已真实走过 /v1/uploads → parts → complete。
    const hReview = page.getByRole('heading', { name: new RegExp(`发布前确认：${escapeRegExp(kUploadFolder)}`) });
    await hReview.waitFor({ timeout: 90_000 });
    for (const strPath of vConfirmedParts) check(mapParts.get(strPath) === 1, `已确认分片不得重传：${strPath}`);
    for (const file of vUploadFiles) check(mapCreates.get(path.basename(file.strPath)) === 1, `刷新恢复不得重建上传：${file.strPath} counts=${JSON.stringify([...mapCreates])}`);
    page.off('response', fnObserve);
    const strReview = await page.locator('section[aria-label="待发布数据包审核"]').innerText();
    check(
      new RegExp(`${vUploadFiles.length} 个文件`).test(strReview),
      `发布前确认应显示 ${vUploadFiles.length} 个文件：${strReview}`,
    );
    log(`  上传完成：${vUploadFiles.length} 个文件（${vUploadFiles.reduce((n, f) => n + f.arrBytes.length, 0)} B）`);

    await page.getByLabel('设备').fill('robot-e2e');
    await page.getByLabel('任务').fill('capture-e2e-001');
    await page.getByRole('button', { name: '确认发布数据包' }).click();

    const hCreated = page.locator('ul.folder-created');
    await hCreated.waitFor({ timeout: 60_000 });
    const strCreated = await hCreated.innerText();
    check(strCreated.includes('已发布'), `发布结果应标记已发布：${strCreated}`);
    check(strCreated.includes(kUploadFolder), `发布结果应含文件夹名：${strCreated}`);
    const strHref = await hCreated.getByRole('link').first().getAttribute('href');
    const matchId = /#\/package\/([0-9a-f]{32})/.exec(strHref ?? '');
    check(matchId !== null, `发布结果链接非法：${strHref}`);
    strUploadPackage = matchId[1];
    check(strUploadPackage !== strSeedPackage, '新上传的包 ID 不应与种子包相同');
    await page.getByText('已创建 1 个数据包').waitFor({ timeout: 15_000 });
    jsStats.nUploadVersion = 1;
    log(`  已发布：package_id=${strUploadPackage}`);
  });

  await stage('发布后的数据包详情：v1 含 3 个真实条目', async () => {
    await page.locator('ul.folder-created').getByRole('link').first().click();
    await page.getByRole('heading', { name: new RegExp(strUploadPackage) }).waitFor({ timeout: 20_000 });
    const hTimeline = page.locator('.timeline');
    await hTimeline.getByRole('button', { name: 'v1', exact: true }).waitFor({ timeout: 25_000 });
    const strTimeline = await hTimeline.innerText();
    check(/v1/.test(strTimeline), `新包时间线应含 v1：${strTimeline}`);
    check(/已发布/.test(strTimeline), `新包 v1 应为已发布状态：${strTimeline}`);
    jsStats.nUploadVersion = 1;

    // 首屏自动展开唯一版本 v1，清单由真实 GET …/versions/1 返回。
    await page.getByText('raw/session.mcap', { exact: true }).waitFor({ timeout: 25_000 });
    const hEntries = page.locator('.version-body table.list tbody tr');
    const nEntries = await hEntries.count();
    check(nEntries === vUploadFiles.length, `v1 应有 ${vUploadFiles.length} 条条目，实际 ${nEntries}`);
    const strVersionBody = await page.locator('.version-body').innerText();
    const strEntries = await page.locator('.version-body table.list').innerText();
    for (const jsFile of vUploadFiles) {
      check(strEntries.includes(jsFile.strPath), `v1 清单缺少 ${jsFile.strPath}：${strEntries.slice(0, 400)}`);
      check(strEntries.includes('raw'), `v1 条目角色应为 raw：${jsFile.strPath}`);
    }
    check(/设备 robot-e2e/.test(strVersionBody), `v1 元数据应保留发布时填写的设备：${strVersionBody.slice(0, 200)}`);
    log(`  条目计数：${nEntries} 个文件 · 版本 v${jsStats.nUploadVersion}`);
    const resManifest = await fetch(`${strEndpoint}/v1/packages/${strUploadPackage}/versions/1`, {
      headers: { Authorization: `Bearer ${strWriteToken}` },
    });
    check(resManifest.status === 200, '必须从真实后端读回发布清单');
    const jsManifest = await resManifest.json();
    for (const file of vUploadFiles) {
      const entry = jsManifest.manifest.entries.find((item) => item.path === file.strPath);
      check(entry !== undefined, `发布清单缺少 ${file.strPath}`);
      const resBlob = await fetch(`${strEndpoint}/v1/blobs/${entry.blob_id}`, {
        headers: { Authorization: `Bearer ${strWriteToken}` },
      });
      check(resBlob.status === 200, `Blob 下载失败 ${file.strPath}`);
      const bytes = Buffer.from(await resBlob.arrayBuffer());
      check(bytes.length === file.arrBytes.length &&
        createHash('sha256').update(bytes).digest('hex') === createHash('sha256').update(file.arrBytes).digest('hex'),
      `恢复后文件 SHA256 不一致：${file.strPath}`);
    }
  });

  await stage('真实上传遇持久化配额耗尽仍完成，刷新明确提示恢复降级', async () => {
    const contextQuota = await hBrowser.newContext({ ignoreHTTPSErrors: kUiScheme === 'https' });
    const pageQuota = await contextQuota.newPage();
    pageQuota.on('pageerror', (err) => jsStats.vPageErrors.push(String(err)));
    const vCompleted = [];
    const vPending = [];
    pageQuota.on('response', (res) => {
      if (res.url().includes('/v1/uploads/') && res.url().endsWith('/complete') && res.status() === 200) {
        vPending.push(res.json().then((body) => vCompleted.push(body)));
      }
    });
    try {
      await pageQuota.addInitScript(() => {
        const fnSet = Storage.prototype.setItem;
        Storage.prototype.setItem = function (key, value) {
          if (String(key).startsWith('sp.folder.jobs.') || String(key).startsWith('sp.transfer.upload.')) {
            throw new DOMException('Quota exhausted by regression injection', 'QuotaExceededError');
          }
          return fnSet.call(this, key, value);
        };
      });
      await pageQuota.goto(strBaseUrl);
      await pageQuota.getByLabel('用户名').fill(kUsername);
      await pageQuota.getByLabel('密码').fill(kPassword);
      await pageQuota.getByRole('button', { name: '登录', exact: true }).click();
      await pageQuota.locator('.project-list').getByRole('button', { name: new RegExp(escapeRegExp(kProjectAName)) }).click();
      await pageQuota.getByRole('heading', { name: '功能入口' }).waitFor();
      await pageQuota.goto(`${strBaseUrl}/#/transfers`);
      await pageQuota.getByRole('heading', { name: '本地上传' }).waitFor();
      await pageQuota.getByRole('status').filter({ hasText: '浏览器存储不可用' }).waitFor();
      await pageQuota.locator('input.folder-picker-input').setInputFiles(strUploadDir);
      await pageQuota.getByRole('heading', { name: new RegExp(`发布前确认：${escapeRegExp(kUploadFolder)}`) }).waitFor({ timeout: 90_000 });
      await Promise.all(vPending);
      check(vCompleted.length === vUploadFiles.length, `配额不足仍必须真实完成所有文件：${vCompleted.length}`);
      for (const file of vUploadFiles) {
        check(vCompleted.some((item) => item.size === file.arrBytes.length && item.sha256 === createHash('sha256').update(file.arrBytes).digest('hex')),
          `配额降级后服务端完成结果缺少文件：${file.strPath}`);
      }
      await pageQuota.reload();
      await pageQuota.getByRole('heading', { name: '本地上传' }).waitFor();
      await pageQuota.getByRole('status').filter({ hasText: '浏览器存储不可用' }).waitFor();
      check(await pageQuota.locator('section[aria-label="待发布数据包审核"]').count() === 0, '配额耗尽后不得伪装已持久化恢复');
    } finally {
      await contextQuota.close();
    }
  });

  // ---- 项目切换（跨项目隔离的第二个反向断言）----
  await stage(`切换到项目「${kProjectBName}」后列表为空`, async () => {
    await selectProject(kProjectBName);
    await gotoNav('数据包', page.getByRole('heading', { name: '数据包', exact: true }));
    await page.getByText('当前页没有匹配的数据包').waitFor({ timeout: 25_000 });
    const strBody = await page.locator('main').innerText();
    check(!strBody.includes(strSeedPackage), '项目 B 不应出现项目 A 的种子包');
    check(!strBody.includes(strUploadPackage), '项目 B 不应出现项目 A 上传的包');
    log('  项目隔离：项目 B 列表为空且不含 A 的包');
  });

  await stage(`切回项目「${kProjectAName}」后列表恢复`, async () => {
    await selectProject(kProjectAName);
    await gotoNav('数据包', page.getByRole('heading', { name: '数据包', exact: true }));
    await page.getByText(strSeedPackage, { exact: true }).first().waitFor({ timeout: 25_000 });
    await page.getByText(strUploadPackage, { exact: true }).first().waitFor({ timeout: 20_000 });
    const vRows = page.locator('table.package-table tbody tr');
    const nRows = await vRows.count();
    jsStats.nListedRows = nRows;
    check(nRows === 2, `项目 A 应有 2 个包（种子 + 上传），实际 ${nRows}`);
    log(`  列表恢复：${nRows} 个包`);
  });

  // ---- 页面上下文直取 API：证明不是空列表桩 ----
  await stage('页面内直接调用 /v1/packages 返回两个真实包', async () => {
    const jsResult = await page.evaluate(async () => {
      const resHttp = await fetch('/v1/packages?limit=50', { headers: { Accept: 'application/json' } });
      return { nStatus: resHttp.status, jsBody: await resHttp.json() };
    });
    check(jsResult.nStatus === 200, `GET /v1/packages 状态异常：${jsResult.nStatus}`);
    const vIds = (jsResult.jsBody.items ?? []).map((item) => item.package_id);
    check(vIds.includes(strSeedPackage), '接口返回缺少种子包（疑似空列表桩）');
    check(vIds.includes(strUploadPackage), '接口返回缺少刚上传的包');
    check(vIds.length === 2, `项目 A 接口应返回 2 个包，实际 ${vIds.length}`);
    log(`  接口核对：items=${vIds.length}`);
  });

  // ---- 登出 ----
  await stage('登出后回到登录页且会话失效', async () => {
    await page.getByRole('button', { name: '退出登录' }).click();
    await page.getByRole('heading', { name: '登录', exact: true }).waitFor({ timeout: 25_000 });
    await page.getByRole('button', { name: '登录', exact: true }).waitFor({ timeout: 10_000 });
    const vCookies = await hContext.cookies();
    check(
      vCookies.every((item) => item.name !== 'sp_web_session' || item.value === ''),
      '登出后会话 Cookie 应被清除',
    );
    const jsAnon = await page.evaluate(async () => {
      const resPackages = await fetch('/v1/packages?limit=1', { headers: { Accept: 'application/json' } });
      const resSession = await fetch('/v1/auth/session', { headers: { Accept: 'application/json' } });
      return { nPackages: resPackages.status, nSession: resSession.status };
    });
    check(jsAnon.nPackages === 401, `登出后 /v1/packages 应 401，实际 ${jsAnon.nPackages}`);
    check(jsAnon.nSession === 401, `登出后 /v1/auth/session 应 401，实际 ${jsAnon.nSession}`);
  });

  // ---- 总体健康检查：没有 5xx、没有失败请求、没有未捕获异常 ----
  await stage('全流程无 5xx / 无失败请求 / 无页面异常', async () => {
    check(jsStats.nV1ServerErrors.length === 0, `存在 5xx：${jsStats.nV1ServerErrors.join('；')}`);
    // 页面导航/组件卸载会取消旧 GET 与媒体读取；三个引擎的取消错误名不同。
    // 只豁免明确的 GET 取消，写请求和其他传输错误一律保留为失败。
    const vRealFailures = jsStats.vFailedRequests.filter((strItem) =>
      !(strItem.startsWith('GET ') && /：(net::ERR_ABORTED|NS_BINDING_ABORTED|Load request cancelled)$/.test(strItem)));
    log('  浏览器取消的只读请求：' + (jsStats.vFailedRequests.length - vRealFailures.length));
    log('  已收到真实成功确认后取消不消费的响应体：' + (jsStats.vAcknowledgedResponseCancellations?.length ?? 0));
    check(vRealFailures.length === 0, `存在失败请求：${vRealFailures.join('；')}`);
    check(jsStats.vPageErrors.length === 0, `页面未捕获异常：${jsStats.vPageErrors.join('；')}`);
    check(jsStats.nV1Requests >= 25, `真实 /v1 请求过少（${jsStats.nV1Requests}），疑似没有打到后端`);
    log(`  请求账本：${jsStats.nV1Requests} 个 /v1 请求、0 个 5xx`);
  });
}

// ---- 入口：超时看门狗 + 信号处理 + 统一清理 ----
// 只有完整验收成功才能置零；异步清理未完成时自然退出也必须保留失败。
process.exitCode = 1;
const hWatchdog = setTimeout(() => {
  bTimedOut = true;
  process.exitCode = 3;
  console.error(`\n超时：超过 ${kTotalTimeoutMs}ms 未完成（验收要求 180s 内）。`);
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
    `  真实 /v1 请求 ${jsStats.nV1Requests} 个 · 项目 ${jsStats.nProjects} 个 · ` +
      `种子包 1 个（v${jsStats.nSeedVersions}，${jsStats.nSeedEntries} 条目） · ` +
      `上传 ${jsStats.nUploadFiles} 个文件 → v${jsStats.nUploadVersion} · ` +
      `下载 ${jsStats.nDownloadedBytes} B · 标注能力查询 ${jsStats.nAnnotationStatus} 次 · ` +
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
