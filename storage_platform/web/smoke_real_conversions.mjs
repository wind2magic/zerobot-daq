// 真实 Worker 转换链路的浏览器端到端（**不使用任何业务 API 桩**）。
//
// 链路：真实 storage-server（Raft + RocksDB）→ 浏览器登录真实账号 → 在「转换中心」用
// 界面创建 `jsonl-compact` 任务 → 真实 Worker（`python -m sp_worker`，严格沙箱：
// unshare user+net namespace + Landlock）领取并执行 → UI 从「排队中」经「运行中」到
// 「转换成功」→ 打开转换结果数据包 → 在详情页点「下载」取回真实产物字节并校验内容。
//
// 为什么这条链路必须真跑：其它转换页测试都用 page.route 桩掉 /v1，只能证明"界面把
// 桩的状态画对了"，证明不了 Worker 会领取、会转换、会发布；本脚本的每一次请求都打到
// 真实服务端，产物字节来自真实 Blob 存储。
//
// 前置（缺失即 exit 2，不静默跳过）：
//   - 已编译的后端：build/storage-server（或 SP_TEST_SERVER_BIN 指定）；
//   - Worker 解释器：~/opt/lerobot-venv/bin/python（或 SP_E2E_WORKER_PYTHON），且能导入
//     `sp_worker`、`sp_client` 与 `lerobot`；
//   - playwright-core + chromium-headless-shell（web/ 里 npm ci 后即有）。
// 环境满足时：成功 exit 0，真实失败 exit 1（打印 Worker/后端日志尾部）；
// 快速模式总超时 300s，真实 HDF5 模式 900s，各阶段另设独立超时。
//
// 运行：cd web && node smoke_real_conversions.mjs
//   （SP_E2E_TIMEOUT_MS 可放宽总超时；SP_E2E_KEEP=1 保留临时目录便于排查）
//   node smoke_real_conversions.mjs --converter=hdf5-to-lerobot-v3 \
//     --hdf5=/path/to/recording.hdf5 --json=/tmp/real-converters.json

import { spawn, spawnSync } from 'node:child_process';
import { createHash, randomUUID } from 'node:crypto';
import { accessSync, closeSync, constants as fsConstants, existsSync, openSync } from 'node:fs';
import { mkdir, mkdtemp, readFile, rm, writeFile, chmod } from 'node:fs/promises';
import net from 'node:net';
import os from 'node:os';
import path from 'node:path';
import { fileURLToPath } from 'node:url';

import { chromium } from 'playwright-core';
import { createServer } from 'vite';

const kRepoRoot = path.resolve(path.dirname(fileURLToPath(import.meta.url)), '..');
const kWebDir = path.join(kRepoRoot, 'web');
const kWorkerDir = path.join(kRepoRoot, 'worker');
const kPythonDir = path.join(kRepoRoot, 'python');

const kProjectName = '真实转换 E2E';
const kUsername = 'conv.e2e';
const kPassword = process.env.SP_E2E_PASSWORD || 'real-conversions-e2e-pw-01';
const kWorkerId = 'conv-e2e-worker';
const kConverter = process.argv.find((value) => value.startsWith('--converter='))?.slice('--converter='.length)
  ?? process.env.SP_E2E_CONVERTER ?? 'jsonl-compact';
const kRealHdf5 = kConverter === 'hdf5-to-lerobot-v3';
const kHdf5Input = process.argv.find((value) => value.startsWith('--hdf5='))?.slice('--hdf5='.length)
  ?? process.env.SP_QC_E2E_HDF5 ?? '';
const kReportPath = process.argv.find((value) => value.startsWith('--json='))?.slice('--json='.length);
const kSourceJsonlPath = 'annotations/events.jsonl';
const kSourceNotePath = 'notes/notes.txt';
// 产物要能证明"确实被转换器改写过"：输入每行带空格缩进，输出是紧凑 JSON（无 `": "`）。
const kFixtureLines = Number(process.env.SP_E2E_FIXTURE_LINES ?? 20_000);
const kNoteText = 'carry-me-through-the-conversion\n';
const kTotalTimeoutMs = Number(process.env.SP_E2E_TIMEOUT_MS ?? (kRealHdf5 ? 900_000 : 300_000));

const strTmpRoot = await mkdtemp(path.join(os.tmpdir(), 'sp-real-conversions-'));
const jsState = {
  hBackend: null,
  hVite: null,
  hBrowser: null,
  hWorker: null,
  hContext: null,
  strProgramToken: '',
  report: null,
  stageResults: [],
  nBackendLogFd: null,
  nWorkerLogFd: null,
  strServerBin: '',
  strWorkerPython: '',
  strStorageRoot: path.join(strTmpRoot, 'storage'),
  strWorkDir: path.join(strTmpRoot, 'work'),
  strEndpoint: '',
  nBackendPort: 0,
  strBaseUrl: '',
  strProject: '',
  strWriteToken: '',
  strUserId: '',
  strSourcePackage: '',
  nSourceVersion: 1,
  strSourceBlobJsonl: '',
  strSourceBlobNote: '',
  strTaskId: '',
  strResultPackage: '',
  nResultVersion: 0,
  nStartMs: Date.now(),
};
const vChildren = new Set();
let bCleaned = false;
let hCleanupPromise = null;
let hWatchdog = null;
let hPage = null;
const vFailures = [];

// ————————————————————————— 基础工具 —————————————————————————
function log(strMessage) {
  const nSec = ((Date.now() - jsState.nStartMs) / 1000).toFixed(1);
  console.log(`[${nSec}s] ${strMessage}`);
}

function check(bCondition, strMessage) {
  if (!bCondition) throw new Error(strMessage);
}

function sleep(nMs) {
  return new Promise((fnResolve) => setTimeout(fnResolve, nMs));
}

function remainingMs() {
  return Math.max(0, kTotalTimeoutMs - (Date.now() - jsState.nStartMs));
}

/** 总超时看门狗：到点先清理子进程/临时目录，再以 1 退出（不留下孤儿进程）。 */
function armWatchdog() {
  hWatchdog = setTimeout(async () => {
    console.error(`\n错误：总超时 ${Math.round(kTotalTimeoutMs / 1000)}s 内未完成；开始清理。`);
    process.exitCode = 1;
    jsState.report = { status: 'timeout', converter: kConverter, work_dir: strTmpRoot,
      elapsed_ms: Date.now() - jsState.nStartMs, stages: vFailures,
      stage_results: jsState.stageResults };
    await writeFile(path.join(strTmpRoot, 'result.json'), JSON.stringify(jsState.report, null, 2));
    if (kReportPath) {
      await mkdir(path.dirname(path.resolve(kReportPath)), { recursive: true });
      await writeFile(kReportPath, JSON.stringify(jsState.report, null, 2));
    }
    cleanup().finally(() => process.exit(1));
  }, kTotalTimeoutMs);
  hWatchdog.unref?.();
}

async function stage(strName, fnRun, nTimeoutMs = 120_000) {
  log(strName);
  const result = { name: strName, status: 'running', timeout_ms: nTimeoutMs, started_at: new Date().toISOString() };
  jsState.stageResults.push(result);
  const started = Date.now();
  let timer;
  try {
    const value = await Promise.race([fnRun(), new Promise((_, reject) => {
      timer = setTimeout(() => reject(new Error(`阶段超时：${strName} (${nTimeoutMs}ms)`)), nTimeoutMs);
    })]);
    result.status = 'passed';
    return value;
  } catch (err) {
    result.status = 'failed';
    result.failure = String(err);
    vFailures.push(strName);
    console.error(`\nFAIL ${strName}`);
    throw err;
  } finally {
    result.elapsed_ms = Date.now() - started;
    clearTimeout(timer);
  }
}

/** 子进程统一登记：清理开始后再 spawn 出来的进程立即杀掉（防止超时后留下孤儿）。 */
function trackChild(hChild) {
  vChildren.add(hChild);
  hChild.once('exit', () => vChildren.delete(hChild));
  if (bCleaned) {
    try {
      hChild.kill('SIGKILL');
    } catch {
      /* 已退出 */
    }
  }
  return hChild;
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

async function tailFile(strPath, nLines = 25) {
  try {
    const strText = await readFile(strPath, 'utf8');
    return strText.trimEnd().split('\n').slice(-nLines).join('\n');
  } catch {
    return '(日志不可读)';
  }
}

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

function cleanup() {
  if (hCleanupPromise === null) hCleanupPromise = runCleanup();
  return hCleanupPromise;
}

/** 幂等清理：Worker → 浏览器 → Vite → 后端 → 临时目录。 */
async function runCleanup() {
  if (bCleaned) return;
  bCleaned = true;
  if (hWatchdog !== null) {
    clearTimeout(hWatchdog);
    hWatchdog = null;
  }
  if (jsState.hWorker !== null) {
    try {
      jsState.hWorker.kill('SIGTERM');
      if (!(await waitExit(jsState.hWorker, 8000))) jsState.hWorker.kill('SIGKILL');
    } catch (err) {
      console.error(`（停止 Worker 失败：${String(err)}）`);
    }
    jsState.hWorker = null;
  }
  if (jsState.hBrowser !== null) {
    try {
      await jsState.hContext?.tracing.stop({ path: path.join(strTmpRoot, 'trace.zip') });
      await jsState.hBrowser.close();
    } catch (err) {
      console.error(`（关闭浏览器失败：${String(err)}）`);
    }
    jsState.hBrowser = null;
  }
  if (jsState.hVite !== null) {
    try {
      await jsState.hVite.close();
    } catch (err) {
      console.error(`（关闭 Vite 失败：${String(err)}）`);
    }
    jsState.hVite = null;
  }
  if (jsState.hBackend !== null) {
    try {
      jsState.hBackend.kill('SIGTERM');
      if (!(await waitExit(jsState.hBackend, 5000))) jsState.hBackend.kill('SIGKILL');
    } catch (err) {
      console.error(`（停止 storage-server 失败：${String(err)}）`);
    }
    jsState.hBackend = null;
  }
  for (const hChild of vChildren) {
    try {
      hChild.kill('SIGKILL');
    } catch {
      /* 已退出 */
    }
  }
  vChildren.clear();
  for (const [strName, nFd] of [['backend', jsState.nBackendLogFd], ['worker', jsState.nWorkerLogFd]]) {
    if (nFd !== null) {
      try {
        closeSync(nFd);
      } catch {
        /* 已关闭 */
      }
      if (strName === 'backend') jsState.nBackendLogFd = null;
      else jsState.nWorkerLogFd = null;
    }
  }
  if (process.env.SP_E2E_KEEP === '1' || process.exitCode || kRealHdf5 || kReportPath) {
    console.error(`（保留诊断目录 ${strTmpRoot}）`);
    return;
  }
  try {
    await rm(strTmpRoot, { recursive: true, force: true });
  } catch (err) {
    console.error(`（清理临时目录失败：${String(err)}）`);
  }
}

// ————————————————————————— 环境解析（缺失一律 exit 2）—————————————————————————
function dieEnvironment(strMessage, strHint = '') {
  console.error(`\n环境不满足，未执行转换 E2E（退出码 2）：${strMessage}`);
  if (strHint) console.error(strHint);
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
    dieEnvironment(
      `${strExplicit ? 'SP_TEST_SERVER_BIN 指定的后端二进制不可用' : '缺少后端二进制'}：`
      + `${strBin}（${strReason}）`,
      '先执行 cmake --build build，或用 SP_TEST_SERVER_BIN 指定已编译的 storage-server。',
    );
  }
  return strBin;
}

/** Worker 解释器：真实 LeRobot venv，且必须能导入 sp_worker/sp_client/lerobot。 */
function resolveWorkerPython() {
  const strExplicit = (process.env.SP_E2E_WORKER_PYTHON ?? '').trim();
  const strPython = strExplicit
    || path.join(os.homedir(), 'opt', 'lerobot-venv', 'bin', 'python');
  if (!existsSync(strPython)) {
    dieEnvironment(
      `缺少 Worker 的 Python 解释器：${strPython}`,
      '安装 LeRobot 环境（或设置 SP_E2E_WORKER_PYTHON 指向装有 lerobot/worker 依赖的解释器）。',
    );
  }
  const resProbe = spawnSync(strPython, ['-c', [
    'import importlib.util as u, sys',
    'missing = [m for m in ("sp_worker", "sp_client", "lerobot") if u.find_spec(m) is None]',
    'print("MISSING:" + ",".join(missing) if missing else "OK")',
  ].join('; ')], {
    encoding: 'utf8',
    env: { ...process.env, PYTHONPATH: `${kWorkerDir}:${kPythonDir}` },
    timeout: 60_000,
  });
  if (resProbe.error || resProbe.status !== 0) {
    dieEnvironment(
      `Worker 解释器无法运行：${strPython}（${resProbe.error?.message ?? resProbe.stderr?.trim() ?? '未知原因'}）`,
    );
  }
  const strOut = (resProbe.stdout ?? '').trim();
  if (strOut !== 'OK') {
    dieEnvironment(
      `Worker 解释器缺少依赖：${strPython} → ${strOut}（PYTHONPATH=${kWorkerDir}:${kPythonDir}）`,
      'sp_worker 来自 worker/ 包，lerobot 来自 LeRobot 环境；缺任一项本链路都无法真实转换。',
    );
  }
  return strPython;
}

async function launchBrowser() {
  try {
    return await chromium.launch({
      channel: 'chromium-headless-shell',
      args: [
        '--no-sandbox',
        '--no-proxy-server',
        '--disable-background-networking',
        '--disable-component-update',
        '--disable-sync',
        '--no-first-run',
        '--disable-default-apps',
        '--mute-audio',
      ],
    });
  } catch (err) {
    const vLines = String(err && err.message ? err.message : err)
      .split('\n').map((strLine) => strLine.replace(/[║╔╗╚╝═]/g, ' ').trim())
      .filter((strLine) => strLine.length > 0);
    dieEnvironment(
      `无法启动 chromium-headless-shell：${vLines.slice(0, 2).join(' ').slice(0, 300)}`,
      '在 web/ 执行 npm ci，并确认已安装 chromium-headless-shell。',
    );
  }
}

// ————————————————————————— 后端 / Vite —————————————————————————
function runBootstrap(vArgs, optInput) {
  const res = spawnSync(jsState.strServerBin, vArgs, {
    env: { ...process.env, STORAGE_ROOT: jsState.strStorageRoot },
    input: optInput,
    encoding: 'utf8',
    maxBuffer: 8 << 20,
  });
  if (res.error) throw new Error(`执行 storage-server ${vArgs[0]} 失败：${res.error.message}`);
  if (res.status !== 0) {
    throw new Error(
      `storage-server ${vArgs[0]} 退出码 ${res.status}：`
      + `${(res.stderr || '').trim() || (res.stdout || '').trim() || '(无输出)'}`,
    );
  }
  return res.stdout ?? '';
}

function bootstrapField(strStdout, strField) {
  const strLine = strStdout.split('\n').find((strItem) => strItem.startsWith(`${strField}: `));
  if (strLine === undefined) {
    throw new Error(`引导输出缺少字段 ${strField}：${strStdout.trim().slice(0, 400)}`);
  }
  return strLine.slice(strField.length + 2).trim();
}

async function waitBackendReady(strEndpoint, nTimeoutMs) {
  const nDeadline = Date.now() + nTimeoutMs;
  let strLast = '(尚未发起)';
  while (Date.now() < nDeadline) {
    if (jsState.hBackend.exitCode !== null) {
      throw new Error(
        `storage-server 提前退出（code=${jsState.hBackend.exitCode}），日志末尾：\n`
        + await tailFile(path.join(strTmpRoot, 'backend.log')),
      );
    }
    try {
      const resHttp = await fetch(`${strEndpoint}/health/ready`, { signal: AbortSignal.timeout(1000) });
      if (resHttp.status === 200) return;
      strLast = `HTTP ${resHttp.status}`;
    } catch (err) {
      strLast = String(err);
    }
    await sleep(120);
  }
  throw new Error(`storage-server ${nTimeoutMs}ms 内未就绪（最后错误：${strLast}）`);
}

async function startBackend() {
  const nPort = jsState.nBackendPort;
  const strLogPath = path.join(strTmpRoot, 'backend.log');
  jsState.nBackendLogFd = openSync(strLogPath, 'w');
  jsState.hBackend = trackChild(spawn(jsState.strServerBin, [], {
    env: {
      ...process.env,
      STORAGE_ROOT: jsState.strStorageRoot,
      NODE_ID: 'node-1',
      CLUSTER_NODES: 'node-1',
      LISTEN_ADDRESS: '127.0.0.1',
      PORT: String(nPort),
      LOG_PATH: strLogPath,
      // 种子数据用项目写令牌造包（与服务端集成用例一致的 shadow 窗口）。
      AUTH_LEGACY_TOKEN_MODE: 'shadow',
      // 登录限流默认 10/min：浏览器与 Worker 都会登录，放宽（限流本身另有专项用例）。
      WEB_LOGIN_RATE_LIMIT: '600/min',
      // Vite dev proxy 以 changeOrigin 转发，登录接口的"来源必须同源"检查需要白名单。
      CORS_ALLOWED_ORIGIN: jsState.strBaseUrl,
    },
    stdio: ['ignore', jsState.nBackendLogFd, jsState.nBackendLogFd],
  }));
  await waitBackendReady(jsState.strEndpoint, 30_000);
  log(`  storage-server 就绪：${jsState.strEndpoint}（STORAGE_ROOT=${jsState.strStorageRoot}）`);
}

async function startVite() {
  // vite.config.ts 加载时读 SP_API_ORIGIN 作为 /v1、/health 的代理目标。
  process.env.SP_API_ORIGIN = jsState.strEndpoint;
  // port 0 会被 Vite 当成"未配置"而回落到 5173（本机常有其它 dev server 占用）。
  let strLastError = '';
  for (let nAttempt = 0; nAttempt < 3; nAttempt += 1) {
    const nPort = 5500 + Math.floor(Math.random() * 400);
    try {
      const hServer = await createServer({
        root: kWebDir,
        configFile: path.join(kWebDir, 'vite.config.ts'),
        logLevel: 'error',
        server: { host: '127.0.0.1', port: nPort, strictPort: false },
      });
      await hServer.listen();
      jsState.hVite = hServer;
      const hAddr = hServer.httpServer?.address();
      check(hAddr !== null && typeof hAddr === 'object', 'Vite 未监听端口');
      jsState.strBaseUrl = `http://127.0.0.1:${hAddr.port}`;
      log(`  Vite 就绪：${jsState.strBaseUrl}（/v1 → ${jsState.strEndpoint}）`);
      return;
    } catch (err) {
      strLastError = String(err && err.message ? err.message : err);
      await sleep(200);
    }
  }
  throw new Error(`Vite dev server 启动失败：${strLastError}`);
}

// ————————————————————————— 输入数据包（真实上传 + 发布）—————————————————————————
const kSeedSource = String.raw`
import argparse, json, os, sys

ap = argparse.ArgumentParser()
ap.add_argument("--python-root", required=True)
ap.add_argument("--endpoint", required=True)
ap.add_argument("--project", required=True)
ap.add_argument("--token", required=True)
ap.add_argument("--workdir", required=True)
ap.add_argument("--lines", type=int, default=20000)
ap.add_argument("--jsonl-path", required=True)
ap.add_argument("--note-path", required=True)
ap.add_argument("--note-text", required=True)
ap.add_argument("--hdf5", default="")
a = ap.parse_args()

sys.path.insert(0, a.python_root)
from sp_client.client import StorageClient
from sp_client.manifest import build_manifest

os.makedirs(a.workdir, exist_ok=True)
if a.hdf5:
    import hashlib
    from pathlib import Path
    source = Path(a.hdf5).resolve()
    with StorageClient(a.endpoint, a.token, str_project=a.project) as client:
        blob = client.upload_file(source)
        package = client.create_package()
        version = client.create_version(package.str_package_id, 0, opt_note="real recorded HDF5")
        manifest = build_manifest([{"path": "hdf5/" + source.name, "role": "raw", "blob_id": blob.str_blob_id}])
        result = client.set_manifest(package.str_package_id, version.n_version, manifest)
        client.publish_version(package.str_package_id, version.n_version, result.str_manifest_digest)
        print("package_id: " + package.str_package_id)
        print("version: " + str(version.n_version))
        print("input_sha256: " + hashlib.sha256(source.read_bytes()).hexdigest())
        print("input_bytes: " + str(source.stat().st_size))
    sys.exit(0)
path_jsonl = os.path.join(a.workdir, "events.jsonl")
with open(path_jsonl, "w", encoding="utf-8") as h_file:
    for n_index in range(a.lines):
        h_file.write(json.dumps({
            "event_id": n_index,
            "label": "grasp" if n_index % 2 == 0 else "release",
            "start_us": n_index * 1000,
            "end_us": n_index * 1000 + 500,
            "points": [[n_index, n_index + 1, n_index + 2]],
            "note": "spaced  payload  with  padding",
        }, ensure_ascii=False) + "\n")
path_note = os.path.join(a.workdir, "notes.txt")
with open(path_note, "w", encoding="utf-8") as h_file:
    h_file.write(a.note_text)

with StorageClient(a.endpoint, a.token, str_project=a.project) as client:
    blob_jsonl = client.upload_file(path_jsonl)
    blob_note = client.upload_file(path_note)
    package = client.create_package()
    version = client.create_version(package.str_package_id, 0, opt_note="jsonl source")
    manifest = build_manifest([
        {"path": a.jsonl_path, "role": "raw", "blob_id": blob_jsonl.str_blob_id},
        {"path": a.note_path, "role": "auxiliary", "blob_id": blob_note.str_blob_id},
    ])
    res_manifest = client.set_manifest(package.str_package_id, version.n_version, manifest)
    client.publish_version(package.str_package_id, version.n_version,
                           res_manifest.str_manifest_digest)
    print("package_id: " + package.str_package_id)
    print("version: " + str(version.n_version))
    print("blob_jsonl: " + blob_jsonl.str_blob_id)
    print("blob_note: " + blob_note.str_blob_id)
    print("jsonl_bytes: " + str(os.path.getsize(path_jsonl)))
`;

async function seedSourcePackage() {
  const strSeedPy = path.join(strTmpRoot, 'seed_input.py');
  await writeFile(strSeedPy, kSeedSource, 'utf8');
  await mkdir(jsState.strWorkDir, { recursive: true });
  const resSeed = spawnSync(jsState.strWorkerPython, [
    strSeedPy,
    '--python-root', kPythonDir,
    '--endpoint', jsState.strEndpoint,
    '--project', jsState.strProject,
    '--token', jsState.strWriteToken,
    '--workdir', jsState.strWorkDir,
    '--lines', String(kFixtureLines),
    '--jsonl-path', kSourceJsonlPath,
    '--note-path', kSourceNotePath,
    '--note-text', kNoteText,
    ...(kRealHdf5 ? ['--hdf5', path.resolve(kHdf5Input)] : []),
  ], {
    encoding: 'utf8',
    env: { ...process.env, PYTHONPATH: kPythonDir },
    timeout: 120_000,
    maxBuffer: 8 << 20,
  });
  if (resSeed.error || resSeed.status !== 0) {
    dieEnvironment(
      `无法用 SDK 造输入数据包（seed_input.py exit=${resSeed.status}）：`
      + `${(resSeed.stderr || resSeed.stdout || '').trim().slice(0, 600)}`,
      '输入样本由 sp_client 真实上传；失败说明 SDK/服务端不可用。',
    );
  }
  jsState.strSourcePackage = bootstrapField(resSeed.stdout, 'package_id');
  jsState.nSourceVersion = Number(bootstrapField(resSeed.stdout, 'version'));
  if (kRealHdf5) {
    jsState.input = { path: path.resolve(kHdf5Input), sha256: bootstrapField(resSeed.stdout, 'input_sha256'),
      bytes: Number(bootstrapField(resSeed.stdout, 'input_bytes')), kind: 'external-recording' };
    check(/^[0-9a-f]{32}$/.test(jsState.strSourcePackage), '输入包 ID 非法');
    log(`  真实 HDF5 已上传：${jsState.input.bytes} B，SHA256=${jsState.input.sha256}`);
    return;
  }
  jsState.strSourceBlobJsonl = bootstrapField(resSeed.stdout, 'blob_jsonl');
  jsState.strSourceBlobNote = bootstrapField(resSeed.stdout, 'blob_note');
  const nBytes = Number(bootstrapField(resSeed.stdout, 'jsonl_bytes'));
  check(/^[0-9a-f]{32}$/.test(jsState.strSourcePackage), '输入包 ID 形状非法');
  log(`  输入数据包已发布：${jsState.strSourcePackage} v${jsState.nSourceVersion}`
    + `（${kSourceJsonlPath} ${(nBytes / 1024).toFixed(0)} KiB + ${kSourceNotePath}）`);
}

// ————————————————————————— 真实 Worker —————————————————————————
async function startWorker() {
  const strPasswordFile = path.join(strTmpRoot, 'worker.pass');
  await writeFile(strPasswordFile, `${kPassword}\n`, 'utf8');
  await chmod(strPasswordFile, 0o600);
  const strLogPath = path.join(strTmpRoot, 'worker.log');
  jsState.nWorkerLogFd = openSync(strLogPath, 'w');
  jsState.hWorker = trackChild(spawn(jsState.strWorkerPython, ['-m', 'sp_worker'], {
    cwd: strTmpRoot,
    env: {
      ...process.env,
      PYTHONPATH: `${kWorkerDir}:${kPythonDir}`,
      SP_ENDPOINT: jsState.strEndpoint,
      SP_USERNAME: kUsername,
      SP_PASSWORD_FILE: strPasswordFile,
      SP_PROJECT_ID: jsState.strProject,
      SP_WORKER_ID: kWorkerId,
      // 快速领取，缩短"排队中"窗口；转换时长由输入规模决定。
      SP_POLL_SECONDS: '0.3',
      SP_CONVERT_TIMEOUT_SECONDS: kRealHdf5 ? '300' : '120',
    },
    stdio: ['ignore', jsState.nWorkerLogFd, jsState.nWorkerLogFd],
  }));
  // Worker 启动序列（严格沙箱探测 + 登录）失败会以 2 退出：那是环境问题，不是用例失败。
  const nWaitEnd = Date.now() + 25_000;
  while (Date.now() < nWaitEnd) {
    if (jsState.hWorker.exitCode !== null) {
      const strLog = await tailFile(strLogPath);
      if (jsState.hWorker.exitCode === 2) {
        dieEnvironment(
          `真实 Worker 拒绝启动（strict 沙箱/认证，exit=2）：\n${strLog}`,
          'Worker 要求 unshare user+net namespace 与 Landlock；不满足时不允许未隔离执行。',
        );
      }
      throw new Error(`真实 Worker 提前退出（exit=${jsState.hWorker.exitCode}）：\n${strLog}`);
    }
    const strLog = await tailFile(strLogPath, 5);
    if (strLog.includes('启动:')) return;
    await sleep(100);
  }
  throw new Error(`真实 Worker 25s 内未完成启动：\n${await tailFile(strLogPath)}`);
}

// ————————————————————————— 浏览器流程 —————————————————————————
async function gotoAppHome(strUrl) {
  let strLast = '';
  for (let nAttempt = 1; nAttempt <= 3; nAttempt += 1) {
    try {
      await hPage.goto(`${strUrl}/`, { waitUntil: 'domcontentloaded', timeout: 25_000 });
      // 首次进入是「登录」标题；Cookie 仍在时重载可能直接到项目选择或主界面侧栏。
      await hPage
        .getByRole('heading', { name: '登录', exact: true })
        .or(hPage.getByRole('heading', { name: '选择项目', exact: true }))
        .or(hPage.locator('nav.side-nav'))
        .first()
        .waitFor({ timeout: 20_000 });
      return;
    } catch (err) {
      strLast = String(err).split('\n')[0];
      if (bCleaned) throw err;   // 看门狗已开始清理：不再假装重试
      log(`  页面加载失败（第 ${nAttempt} 次）：${strLast}`);
      await sleep(400);
    }
  }
  throw new Error(`首页加载失败：${strLast}`);
}

async function loginAndSelectProject() {
  await gotoAppHome(jsState.strBaseUrl);
  await hPage.getByLabel('用户名').fill(kUsername);
  await hPage.getByLabel('密码').fill(kPassword);
  await hPage.getByRole('button', { name: '登录', exact: true }).click();
  // 登录成功后：只有一个项目时可能直接进入外壳，否则先出项目选择器。
  const locPicker = hPage.getByRole('heading', { name: '选择项目' });
  const locNav = hPage.locator('nav.side-nav');
  const bPicker = await Promise.race([
    locPicker.waitFor({ timeout: 30_000 }).then(() => true).catch(() => false),
    locNav.waitFor({ timeout: 30_000 }).then(() => false).catch(() => false),
  ]);
  if (bPicker) {
    await hPage.getByRole('button', { name: new RegExp(kProjectName) }).click();
    await locNav.waitFor({ timeout: 20_000 });
  }
  // 顶栏当前项目必须是我们引导出来的那个项目。
  await hPage.getByRole('button', { name: new RegExp(`^项目：${kProjectName}$`) })
    .waitFor({ timeout: 20_000 });
  check(!(await hPage.locator('#login-error').count()), '登录后仍显示登录错误');
  log('  真实账号登录成功，当前项目已选中');
}

async function openConversionsPage() {
  const locNav = hPage.locator('nav.side-nav');
  await locNav.getByRole('button', { name: /^转换中心$/ }).click();
  await hPage.getByRole('heading', { name: '转换中心' }).waitFor({ timeout: 25_000 });
  // 输入数据包下拉来自服务端 listPackages：等到我们的输入包出现。
  const locPackage = hPage.getByLabel('输入数据包');
  await locPackage.waitFor({ timeout: 20_000 });
  await hPage.waitForFunction((strId) => Array.from(
    document.querySelectorAll('select option')).some((el) => el.value === strId),
  jsState.strSourcePackage, { timeout: 25_000, polling: 100 });
}

async function createTaskViaUi() {
  await hPage.getByLabel('输入数据包').selectOption(jsState.strSourcePackage);
  // 版本列表按包拉取；等 v1 出现再选。
  await hPage.waitForFunction((nWant) => Array.from(
    document.querySelectorAll('select option')).some((el) => el.value === String(nWant)
      && el.closest('select') !== null),
  jsState.nSourceVersion, { timeout: 25_000, polling: 100 });
  await hPage.getByLabel('输入版本').selectOption(String(jsState.nSourceVersion));
  await hPage.getByLabel('转换器').selectOption(kConverter);
  await hPage.getByLabel('参数（JSON）').fill('{}');
  const locCreate = hPage.getByRole('button', { name: '创建任务', exact: true });
  check(await locCreate.isEnabled(), '填齐输入包/版本/转换器后「创建任务」仍不可用');
  await locCreate.click();
  // 创建后页面会立刻 GET 一次任务并显示"当前任务"横幅。
  const locBanner = hPage.locator('.banner[role="status"]').filter({ hasText: '当前任务' });
  await locBanner.waitFor({ timeout: 25_000 });
  const strBanner = (await locBanner.innerText()).replace(/\s+/g, ' ');
  const mTask = /当前任务：\s*([0-9a-f]{32})/.exec(strBanner);
  check(mTask !== null, `横幅里没有任务 ID：${strBanner}`);
  jsState.strTaskId = mTask[1];
  log(`  浏览器已创建任务 ${jsState.strTaskId}：${strBanner.slice(0, 80)}`);
}

/** 在页面内装一个 200ms 的状态探针：真实点击「立即刷新」+ 记录任务行状态变化。 */
async function installUiStateProbe() {
  await hPage.evaluate((strShortId) => {
    const jsProbe = { states: [], timer: null };
    window.__spConvProbe = jsProbe;
    const fnRead = () => {
      const elRow = Array.from(document.querySelectorAll('.conv-table tbody tr'))
        .find((el) => el.textContent.includes(strShortId));
      if (elRow === undefined) return;
      const strState = (elRow.querySelector('.col-state')?.textContent ?? '').trim();
      const strProgress = (elRow.querySelector('.col-progress')?.textContent ?? '').trim();
      const strText = `${strState} · ${strProgress}`;
      if (jsProbe.states.length === 0 || jsProbe.states[jsProbe.states.length - 1].text !== strText) {
        jsProbe.states.push({ text: strText, at: Math.round(performance.now()) });
      }
    };
    const fnRefresh = () => {
      const elCard = document.querySelector('.conv-table')?.closest('section.card');
      const elButton = elCard?.querySelector('button');
      if (elButton !== undefined && !elButton.disabled) elButton.click();
    };
    // 每次 tick 先记录再点刷新：刷新是真实的 GET /v1/conversions（无桩），
    // 200ms 采样才能在 jsonl-compact 这种秒级任务上捕捉到 RUNNING。
    jsProbe.timer = window.setInterval(() => { fnRead(); fnRefresh(); }, 200);
    fnRead();
  }, jsState.strTaskId.slice(0, 8));
}

async function readUiStates() {
  return hPage.evaluate(() => (window.__spConvProbe?.states ?? []).map((item) => item.text));
}

/** 等 UI 上出现匹配某个正则的状态（例如「排队中」）；中间状态不是终态，不能走终态等待。 */
async function waitUiStateMatch(reState, nTimeoutMs) {
  const nEnd = Date.now() + nTimeoutMs;
  let strLast = '';
  while (Date.now() < nEnd) {
    const vStates = await readUiStates();
    strLast = vStates.length > 0 ? vStates[vStates.length - 1] : '';
    if (reState.test(strLast)) return strLast;
    await sleep(150);
  }
  return strLast;
}

async function waitUiFinalState(nTimeoutMs) {
  const nEnd = Date.now() + nTimeoutMs;
  let strLast = '';
  while (Date.now() < nEnd) {
    const vStates = await readUiStates();
    strLast = vStates.length > 0 ? vStates[vStates.length - 1] : '';
    if (/转换成功|转换失败|已取消/.test(strLast)) return vStates;
    await sleep(400);
  }
  return await readUiStates();
}

/** 打开转换结果数据包并校验版本/来源/条目都真实出现在界面上。 */
async function openResultPackageInUi() {
  const locLink = hPage.getByRole('link', { name: /打开当前任务的转换结果/ });
  await locLink.waitFor({ timeout: 20_000 });
  const strLinkText = (await locLink.innerText()).replace(/\s+/g, ' ');
  const mVersion = /v(\d+)/.exec(strLinkText);
  check(mVersion !== null, `转换结果链接没有版本号：${strLinkText}`);
  const strHref = await locLink.getAttribute('href');
  const mHref = /^#\/package\/([0-9a-f]{32})$/.exec(strHref ?? '');
  check(mHref !== null, `转换结果链接形状非法：${strHref}`);
  jsState.strResultPackage = mHref[1];
  jsState.nResultVersion = Number(mVersion[1]);
  await locLink.click();
  await hPage.getByRole('heading', { name: /^数据包/ }).waitFor({ timeout: 25_000 });
  const locTimeline = hPage.locator('.timeline');
  await locTimeline.waitFor({ timeout: 20_000 });
  // 结果版本必须是已发布且带来源（转换自输入包的 v1）。
  await hPage.waitForFunction(() => {
    const elChip = Array.from(document.querySelectorAll('.timeline .chip'))
      .find((el) => el.textContent.includes('转换自'));
    return elChip !== undefined;
  }, null, { timeout: 25_000, polling: 150 });
  const strTimeline = (await locTimeline.innerText()).replace(/\s+/g, ' ');
  check(/转换自/.test(strTimeline), `结果版本没有"转换自"来源标记：${strTimeline.slice(0, 160)}`);
  const strSourceShort = jsState.strSourcePackage.slice(0, 8);
  check(strTimeline.includes(strSourceShort), `来源标记不是输入包 ${strSourceShort}`);
  check(/已发布/.test(strTimeline), '结果版本不是已发布状态');
  // 清单里的两个条目都来自真实 manifest。
  const locRows = hPage.locator('.timeline table tbody tr');
  for (const entry of kRealHdf5 ? ['meta/info.json', 'conversion/report.json'] : [kSourceJsonlPath, kSourceNotePath]) {
    await locRows.filter({ hasText: entry }).waitFor({ timeout: 20_000 });
  }
  // 转换器标签（converted_by）由 Worker 写入 manifest metadata。
  const strDetail = (await hPage.locator('.timeline').innerText()).replace(/\s+/g, ' ');
  check(new RegExp(`converted_by=${kConverter}`).test(strDetail),
    `详情页没有显示 converted_by 标签：${strDetail.slice(0, 200)}`);
  log(`  已打开结果数据包 ${jsState.strResultPackage}（来源 ${strSourceShort}，条目与标签真实渲染）`);
  return locTimeline;
}

/** 在详情页点「下载」，取回真实 Blob 字节并与转换器语义对账。 */
async function downloadEntryViaUi(strEntryPath) {
  const locRow = hPage.locator('.timeline table tbody tr').filter({ hasText: strEntryPath });
  await locRow.waitFor({ timeout: 20_000 });
  const hDownload = hPage.waitForEvent('download', { timeout: 60_000 });
  await locRow.getByRole('button', { name: '下载' }).click();
  const hResult = await hDownload;
  const strSuggested = hResult.suggestedFilename();
  const strPath = await hResult.path();
  check(strPath !== null, `下载事件没有落盘路径：${strEntryPath}`);
  const hBytes = await readFile(strPath);
  return { strSuggested, hBytes };
}

/** 校验转换器产物：紧凑 JSON 行（无 `": "`）、行数一致、首行可解析。 */
function verifyConvertedJsonl(hBytes) {
  const strText = hBytes.toString('utf8');
  const vLines = strText.split('\n').filter((strLine) => strLine.trim().length > 0);
  check(vLines.length === kFixtureLines,
    `紧凑产物的行数应与输入一致：期望 ${kFixtureLines}，实际 ${vLines.length}`);
  check(!vLines[0].includes('": '), '产物仍是带空格的 JSON，说明没有经过 jsonl-compact');
  const jsFirst = JSON.parse(vLines[0]);
  check(jsFirst.event_id === 0, `产物首行不是输入首条事件：${JSON.stringify(jsFirst).slice(0, 120)}`);
  check(JSON.parse(vLines[vLines.length - 1]).event_id === kFixtureLines - 1, '产物末行事件号不符');
  return { nLines: vLines.length, nBytes: hBytes.length, strFirstLine: vLines[0].slice(0, 100) };
}

async function programHeaders() {
  if (!jsState.strProgramToken) {
    const login = await postJson('/v1/auth/login', { username: kUsername, password: kPassword, client: 'program' });
    jsState.strProgramToken = login.session_token;
    await postJson('/v1/auth/project', { project_id: jsState.strProject },
      { Authorization: `Bearer ${jsState.strProgramToken}` });
  }
  return { Authorization: `Bearer ${jsState.strProgramToken}` };
}

async function apiJson(method, route, body) {
  const response = await fetch(`${jsState.strEndpoint}${route}`, { method,
    headers: { ...await programHeaders(), 'Content-Type': 'application/json' },
    ...(body === undefined ? {} : { body: JSON.stringify(body) }), signal: AbortSignal.timeout(20_000) });
  check(response.ok, `${method} ${route}: HTTP ${response.status} ${response.ok ? '' : await response.text()}`);
  return response.status === 204 ? null : response.json();
}

async function waitForJson(route, predicate, nTimeoutMs) {
  const deadline = Date.now() + nTimeoutMs;
  let value;
  while (Date.now() < deadline) {
    check(jsState.hWorker?.exitCode === null, '等待阶段真实 Worker 已退出');
    value = await apiJson('GET', route);
    if (predicate(value)) return value;
    await sleep(500);
  }
  throw new Error(`阶段等待超时 ${route}: ${JSON.stringify(value)}`);
}

async function downloadArtifact(info, entryPath, prefix) {
  const entry = info.manifest?.entries?.find((item) => item.path === entryPath);
  check(entry, `真实产物清单缺少 ${entryPath}`);
  const response = await fetch(`${jsState.strEndpoint}/v1/blobs/${entry.blob_id}`, {
    headers: await programHeaders(), signal: AbortSignal.timeout(60_000) });
  check(response.status === 200, `产物下载 ${entryPath}: HTTP ${response.status}`);
  const bytes = Buffer.from(await response.arrayBuffer());
  const sha256 = createHash('sha256').update(bytes).digest('hex');
  const expected = response.headers.get('x-content-sha256') ?? response.headers.get('etag')?.replaceAll(String.fromCharCode(34), '');
  check(expected && /^[0-9a-f]{64}$/i.test(expected) && sha256 === expected, `Blob SHA256 不符：${entryPath}`);
  if (entry.sha256) check(sha256 === entry.sha256, `Manifest SHA256 不符：${entryPath}`);
  check(!path.isAbsolute(entryPath) && !entryPath.split('/').includes('..'), '产物路径非法');
  const localPath = path.join(strTmpRoot, 'artifacts', prefix, entryPath);
  await mkdir(path.dirname(localPath), { recursive: true });
  await writeFile(localPath, bytes);
  return { path: entryPath, blob_id: entry.blob_id, sha256, bytes: bytes.length, localPath, data: bytes };
}

async function runRealAnnotationAndQc() {
  const pkg = jsState.strResultPackage;
  const version = jsState.nResultVersion;
  const base = `/v1/packages/${pkg}/versions/${version}`;
  const artifacts = [];
  const keep = (item) => { const { data, ...metadata } = item; artifacts.push(metadata); return item; };
  let preview;
  let index;
  let episode;
  let browserMedia;
  let labelId;
  await stage('校验真实内转来源与 provenance', async () => {
    const enabled = await postJson('/v1/admin/features/quality-workflow', {},
      { ...await programHeaders(), 'Idempotency-Key': randomUUID() });
    check(enabled.enabled === true, '真实 QC 工作流未启用');
    const info = await apiJson('GET', base);
    check(info.source?.package_id === jsState.strSourcePackage && info.source?.version === jsState.nSourceVersion, '内转 source linkage 错误');
    const report = JSON.parse(keep(await downloadArtifact(info, 'conversion/report.json', 'derived')).data);
    check(report.converter?.name === kConverter, '内转报告 converter 不符');
    check(report.provenance?.hdf5_digest && report.provenance?.lerobot_digest, '内转报告缺少双摘要');
    check(report.provenance.hdf5_digest === jsState.input.sha256, '内转 provenance 不属于实际上传的录制文件');
    const labels = await apiJson('GET', '/v1/annotation-labels');
    const updated = await apiJson('PUT', '/v1/annotation-labels', { expected_revision: labels.revision,
      labels: [...labels.labels, { name: '真实链路事件', color: '#ff0000', active: true }] });
    labelId = updated.labels.find((item) => item.name === '真实链路事件')?.label_id;
    check(labelId, '标签未真实创建');
  });
  await stage('浏览器准备预览，真实 lerobot-v3-preview Worker 推进 READY', async () => {
    await hPage.goto(`${jsState.strBaseUrl}/#/annotation/${pkg}/${version}/0`);
    await hPage.getByRole('button', { name: '准备预览', exact: true }).click();
    const status = await waitForJson(`${base}/annotation`, (item) => {
      check(item.preparation?.state !== 'FAILED', `真实 preview 失败：${JSON.stringify(item.preparation)}`);
      return item.preparation?.state === 'READY';
    }, 180_000);
    preview = status.preparation;
    const task = await apiJson('GET', `/v1/conversions/${preview.task_id}`);
    check(task.state === 'SUCCEEDED' && task.converter === 'lerobot-v3-preview' && task.worker_id === kWorkerId, 'preview 非真实 Worker 产物');
    await hPage.getByRole('heading', { name: '标注工作区' }).waitFor({ timeout: 30_000 });
    await hPage.getByRole('button', { name: /^提交质检/ }).waitFor({ timeout: 30_000 });
  }, 210_000);
  await stage('下载预览索引、真实视频并校验帧数、时间轴、SHA256', async () => {
    const info = await apiJson('GET', `/v1/packages/${preview.preview_package_id}/versions/${preview.preview_version}`);
    index = JSON.parse(keep(await downloadArtifact(info, 'previews/index.json', 'preview')).data);
    check(index.source?.package_id === pkg && index.source?.version === version, 'preview source linkage 不符');
    check(Array.isArray(index.episodes) && index.episodes.length > 0, 'preview 无 episode');
    for (const item of index.episodes) {
      const timestamps = item.frame_timestamps_us;
      check(Number.isInteger(item.frame_count) && item.frame_count > 1 && Array.isArray(timestamps) && timestamps.length === item.frame_count, 'preview 帧数与时间轴不符');
      check(timestamps.every((value, i) => Number.isSafeInteger(value) && value >= 0 && (i === 0 || value > timestamps[i - 1])), 'preview 时间戳必须严格单调');
      check(Object.keys(item.cameras).length > 0, 'preview 无相机视频');
      for (const [camera, cameraPath] of Object.entries(item.cameras)) {
        check(index.cameras.includes(camera) && typeof cameraPath === 'string' && cameraPath.startsWith('previews/'), 'preview 相机路径不符');
        const video = keep(await downloadArtifact(info, cameraPath, 'preview'));
        const probe = spawnSync('ffprobe', ['-v', 'error', '-count_frames', '-select_streams', 'v:0',
          '-show_entries', 'stream=nb_read_frames,width,height', '-of', 'json', video.localPath], { encoding: 'utf8', timeout: 30_000 });
        check(!probe.error && probe.status === 0, `真实视频无法解码：${cameraPath} ${probe.stderr}`);
        const stream = JSON.parse(probe.stdout).streams?.[0];
        check(stream && Number(stream.nb_read_frames) === item.frame_count && stream.width > 0 && stream.height > 0, `真实视频帧数不符：${cameraPath} ${probe.stdout}`);
        artifacts[artifacts.length - 1].decoded_frames = Number(stream.nb_read_frames);
      }
    }
    episode = index.episodes.find((item) => item.episode_index === 0);
    check(episode, '真实输入必须含 episode 0');
    const sources = await hPage.locator('main video').evaluateAll((nodes) => nodes.map((node) => node.getAttribute('src')));
    check(sources.some((value) => value?.includes('/v1/annotation-previews/')), '浏览器未加载真实预览媒体');
    await hPage.waitForFunction((count) => {
      const videos = Array.from(document.querySelectorAll('main video'));
      return videos.length === count && videos.every((video) => video.error === null
        && video.readyState >= 1 && video.videoWidth > 0 && video.videoHeight > 0
        && Number.isFinite(video.duration) && video.duration > 0);
    }, Object.keys(episode.cameras).length, { timeout: 30_000 });
    browserMedia = await hPage.locator('main video').evaluateAll((videos) => videos.map((video) => ({
      src: video.getAttribute('src'), width: video.videoWidth, height: video.videoHeight,
      duration_seconds: video.duration, ready_state: video.readyState,
    })));
  }, 180_000);
  const qc = await createRealAnnotationAndQc(pkg, version, labelId, keep);
  return { preview: { ...preview, episodes: index.episodes.length, cameras: index.cameras,
      frame_count: episode.frame_count, browser_media: browserMedia }, ...qc, artifacts };
}

async function createRealAnnotationAndQc(pkg, version, labelId, keep) {
  let flow;
  await stage('浏览器创建标注并保存真实草稿', async () => {
    const track = hPage.locator('.timeline-track');
    await track.waitFor();
    const box = await track.boundingBox();
    check(box && box.width > 100 && box.height >= 64, '时间轴缺少可操作命中区');
    await hPage.mouse.move(box.x + box.width * .15, box.y + box.height / 2);
    await hPage.mouse.down();
    await hPage.mouse.move(box.x + box.width * .7, box.y + box.height / 2, { steps: 20 });
    await hPage.mouse.up();
    await hPage.getByRole('status').filter({ hasText: /已选区间/ }).waitFor();
    await hPage.getByLabel('选择标签创建事件').selectOption(labelId);
    await track.locator('.event').first().waitFor();
    const details = hPage.locator('details.wb-precheck');
    if (!(await details.evaluate((element) => element.open))) await details.locator('summary').click();
    await hPage.getByLabel('结果（必填）').selectOption('success');
    await hPage.getByLabel('任务指令（可选；留空沿用数据集自带的任务）').fill('真实录制链路验收');
    await hPage.locator('.chip.save-saved').waitFor({ timeout: 30_000 });
    check(await track.locator('.event').count() === 1, '浏览器应保存一个事件');
  });
  await stage('浏览器提交质检，真实 lerobot-event-qc Worker 完成', async () => {
    await hPage.getByRole('button', { name: /^提交质检/ }).click();
    const dialog = hPage.getByRole('dialog', { name: '发布审核' });
    await dialog.getByRole('button', { name: '确认提交质检' }).click();
    await hPage.getByText(/已发布：v\d+/).first().waitFor({ timeout: 30_000 });
    flow = await waitForJson(`/v1/quality/packages/${pkg}/episodes/0`, (item) => {
      check(item.state !== 'QC_FAILED', `真实 QC 失败：${JSON.stringify(item)}`);
      return item.state === 'AWAITING_REVIEW';
    }, 180_000);
    const task = await apiJson('GET', `/v1/conversions/${flow.task_id}`);
    check(task.state === 'SUCCEEDED' && task.converter === 'lerobot-event-qc' && task.worker_id === kWorkerId, 'QC 非真实 Worker 执行');
    const view = await apiJson('GET', `/v1/packages/${pkg}/versions/${flow.annotation_version}/annotation/episodes/0`);
    check(view.events?.length === 1 && view.events[0].label_id === labelId, '服务端未读回浏览器发布的标注');
  }, 210_000);
  await stage('下载真实 QC 包并在审核台读取同一轮结果', async () => {
    const ref = flow.qc_ref;
    check(ref?.package_id && ref?.version, 'QC 缺少实际结果包引用');
    const info = await apiJson('GET', `/v1/packages/${ref.package_id}/versions/${ref.version}`);
    check(info.source?.package_id === pkg && info.source?.version === flow.annotation_version, 'QC 包 source linkage 不符');
    const qcIndex = JSON.parse(keep(await downloadArtifact(info, 'qc/index.json', 'qc')).data);
    check(qcIndex.source?.package_id === pkg && qcIndex.source?.version === flow.annotation_version, 'QC index source/version 不符');
    const source = await apiJson('GET', `/v1/packages/${pkg}/versions/${flow.annotation_version}`);
    check(qcIndex.source.manifest_digest === source.manifest_digest, 'QC index 缺少实际来源 Manifest 摘要');
    const report = keep(await downloadArtifact(info, 'qc/episodes/000000.json', 'qc'));
    const body = JSON.parse(report.data);
    check(body.decision === flow.machine_decision && report.blob_id === ref.report_blob_id && report.sha256 === ref.report_sha256, 'QC 报告与 workflow 引用不一致');
    check(body.annotation_digest === ref.annotation_digest, 'QC annotation digest 不符');
    keep(await downloadArtifact(info, 'qc/sampling.json', 'qc'));
    await hPage.goto(`${jsState.strBaseUrl}/#/review/${pkg}/${flow.annotation_version}/0`);
    const panel = hPage.getByRole('region', { name: '标注质检流转' });
    await panel.getByText(/机器意见：/).waitFor({ timeout: 30_000 });
    const text = await panel.innerText();
    check(text.includes(`标注 v${flow.annotation_version}`) && text.includes(`第${flow.round}轮`), '审核台未读取当前 QC 轮次');
    const displayed = await apiJson('GET', `/v1/quality/packages/${pkg}/episodes/0`);
    check(displayed.qc_ref?.package_id === ref.package_id, '审核台 QC 引用漂移');
    await hPage.screenshot({ path: path.join(strTmpRoot, 'review.png'), fullPage: true });
  });
  return { qc: flow.qc_ref, machine_decision: flow.machine_decision, annotation_version: flow.annotation_version };
}

// ————————————————————————— 主流程 —————————————————————————
async function main() {
  if (!['jsonl-compact', 'hdf5-to-lerobot-v3'].includes(kConverter)) dieEnvironment(`未知转换器：${kConverter}`);
  if (kRealHdf5 && (!kHdf5Input || !existsSync(kHdf5Input))) {
    dieEnvironment('真实转换模式需要 --hdf5=/path/to/recording.hdf5 或 SP_QC_E2E_HDF5');
  }
  log('=== 真实 Worker 浏览器转换 E2E（storage-server + Worker + Vite + chromium）===');
  jsState.strServerBin = resolveServerBin();
  log(`  后端二进制：${jsState.strServerBin}`);
  jsState.strWorkerPython = resolveWorkerPython();
  log(`  Worker 解释器：${jsState.strWorkerPython}`);

  await mkdir(jsState.strStorageRoot, { recursive: true });
  const strOutProject = runBootstrap(['bootstrap-project', kProjectName]);
  jsState.strProject = bootstrapField(strOutProject, 'project_id');
  const strOutToken = runBootstrap(['bootstrap-token', jsState.strProject, '--write']);
  jsState.strWriteToken = bootstrapField(strOutToken, 'token');
  const strOutUser = runBootstrap([
    'bootstrap-user', kUsername, '--display-name', '转换 E2E', '--project',
    jsState.strProject, '--write',
    ...(kRealHdf5 ? ['--admin'] : []),
  ], `${kPassword}\n`);
  jsState.strUserId = bootstrapField(strOutUser, 'user_id');
  check(/^[0-9a-f]{32}$/.test(jsState.strProject), '项目 ID 形状非法');
  check(/^[0-9a-f]{32}$/.test(jsState.strUserId), '用户 ID 形状非法');
  log(`  引导完成：项目 ${jsState.strProject}、账号 ${kUsername}`);

  // 顺序有约束：后端端口先定（Vite 配置在加载时读 SP_API_ORIGIN 作代理目标），
  // 再用 Vite 的 UI 来源建后端（后端登录要求 Origin 在白名单内）。
  jsState.nBackendPort = await freePort();
  jsState.strEndpoint = `http://127.0.0.1:${jsState.nBackendPort}`;
  await startVite();
  await startBackend();

  await stage('真实上传并发布输入数据包（jsonl + 附件）', seedSourcePackage);

  jsState.hBrowser = await launchBrowser();
  const hContext = await jsState.hBrowser.newContext({
    acceptDownloads: true,
    viewport: { width: 1440, height: 900 },
  });
  jsState.hContext = hContext;
  await hContext.tracing.start({ screenshots: true, snapshots: true, sources: true });
  // 无头环境里 showSaveFilePicker/showDirectoryPicker 会永久 pending（没有可交互窗口）。
  // 置空后详情页走它自己的"锚点下载"兼容路径——下载的仍是真实 Blob，不是桩。
  await hContext.addInitScript(() => {
    try {
      Object.defineProperty(window, 'showSaveFilePicker', { value: undefined, configurable: true });
      Object.defineProperty(window, 'showDirectoryPicker', { value: undefined, configurable: true });
    } catch {
      /* 不可配置时保持默认能力，下载阶段会给出明确失败 */
    }
  });
  hPage = await hContext.newPage();
  hPage.setDefaultTimeout(25_000);
  hPage.setDefaultNavigationTimeout(45_000);
  const vPageErrors = [];
  const vServerErrors = [];
  hPage.on('pageerror', (err) => vPageErrors.push(String(err)));
  hPage.on('response', (resHttp) => {
    let url;
    try {
      url = new URL(resHttp.url());
    } catch {
      return;
    }
    if (url.pathname.startsWith('/v1/') && resHttp.status() >= 500) {
      vServerErrors.push(`${resHttp.request().method()} ${url.pathname} → ${resHttp.status()}`);
    }
  });
  log('  chromium-headless-shell 已启动');

  await stage('真实账号登录并选中项目', loginAndSelectProject);
  await stage('打开转换中心（输入包来自服务端）', openConversionsPage);

  let vStates = [];
  await stage('浏览器创建转换任务并看到「排队中」', async () => {
    await createTaskViaUi();
    await installUiStateProbe();
    // Worker 还没起：UI 必须显示等待领取，而不是假装在跑或直接成功。
    const strQueued = await waitUiStateMatch(/排队中/, 20_000);
    check(/排队中/.test(strQueued), `Worker 未启动时界面状态应为排队中，实际：${strQueued}`);
    log(`  任务在 UI 上处于：${strQueued}`);
  });

  await stage('真实 Worker 领取并完成（UI 排队中 → 运行中 → 转换成功）', async () => {
    await startWorker();
    log(`  真实 Worker 已启动（${kWorkerId}）`);
    vStates = await waitUiFinalState(kRealHdf5 ? 300_000 : 120_000);
    const strFinal = vStates.length > 0 ? vStates[vStates.length - 1] : '';
    check(/转换成功/.test(strFinal), `任务未在 UI 上到达「转换成功」，最后状态：${strFinal}`);
    const vTexts = vStates.map((strText) => strText);
    check(vTexts.some((strText) => /运行中/.test(strText)),
      `UI 状态序列里没有「运行中」（可能采样间隔太大）：${JSON.stringify(vStates)}`);
    log(`  UI 观察到的状态序列：${vTexts.map((t) => t.split(' · ')[0]).join(' → ')}`);
  }, kRealHdf5 ? 330_000 : 150_000);

  await stage('打开转换结果数据包（版本/来源/清单条目真实渲染）',
    () => openResultPackageInUi());

  if (kRealHdf5) {
    const artifacts = await runRealAnnotationAndQc();
    check(vPageErrors.length === 0, `页面异常：${vPageErrors.join(' | ')}`);
    check(vServerErrors.length === 0, `后端 5xx：${vServerErrors.join(' | ')}`);
    jsState.report = { status: 'passed', converter: kConverter, input: jsState.input,
      task_id: jsState.strTaskId, worker_id: kWorkerId, observed_states: vStates,
      source_package: jsState.strSourcePackage, source_version: jsState.nSourceVersion,
      result_package: jsState.strResultPackage, result_version: jsState.nResultVersion,
      ...artifacts, elapsed_ms: Date.now() - jsState.nStartMs, work_dir: strTmpRoot };
    log('=== 真实转换、预览、标注与 QC 通过 ===');
    console.log('RAW ' + JSON.stringify(jsState.report));
    return;
  }

  let jsJsonl = null;
  let jsNote = null;
  await stage('从详情页下载真实产物并校验内容', async () => {
    const jsDownload = await downloadEntryViaUi(kSourceJsonlPath);
    // 文件名沿用 manifest 路径的最后一段（浏览器下载事件的 suggestedFilename）。
    check(jsDownload.strSuggested === path.posix.basename(kSourceJsonlPath),
      `下载文件名不符：${jsDownload.strSuggested}`);
    jsJsonl = verifyConvertedJsonl(jsDownload.hBytes);
    log(`  产物 ${kSourceJsonlPath}：${jsJsonl.nBytes} B / ${jsJsonl.nLines} 行，首行 ${jsJsonl.strFirstLine}`);

    const jsNoteDownload = await downloadEntryViaUi(kSourceNotePath);
    jsNote = {
      strSuggested: jsNoteDownload.strSuggested,
      strText: jsNoteDownload.hBytes.toString('utf8'),
    };
    check(jsNote.strText === kNoteText,
      `carry 条目内容不符（应原样带过）：${JSON.stringify(jsNote.strText.slice(0, 60))}`);
    log(`  carry 条目 ${kSourceNotePath} 内容与输入一致（${jsNote.strText.trim()}）`);
  });

  // 结果对账：任务 / 版本 / 产物摘要一致。
  await stage('任务结果与数据包版本对账', async () => {
    const strTaskJson = await readTaskOverHttp();
    check(strTaskJson.state === 'SUCCEEDED', `任务状态不是 SUCCEEDED：${strTaskJson.state}`);
    check(strTaskJson.result_package_id === jsState.strResultPackage,
      `任务结果包与 UI 打开的不一致：${strTaskJson.result_package_id} vs ${jsState.strResultPackage}`);
    check(strTaskJson.worker_id === kWorkerId, `任务不是由本 Worker 完成：${strTaskJson.worker_id}`);
    log(`  任务 ${jsState.strTaskId} 由 ${strTaskJson.worker_id} 完成，`
      + `结果 ${jsState.strResultPackage} v${strTaskJson.result_version}`);
  });

  check(vPageErrors.length === 0, `页面运行期异常：${vPageErrors.join(' | ')}`);
  check(vServerErrors.length === 0, `真实后端出现 5xx：${vServerErrors.join(' | ')}`);

  const jsReport = {
    task_id: jsState.strTaskId,
    worker_id: kWorkerId,
    converter: kConverter,
    source_package: jsState.strSourcePackage,
    source_version: jsState.nSourceVersion,
    result_package: jsState.strResultPackage,
    result_version: jsState.nResultVersion,
    observed_states: vStates,
    artifact: jsJsonl === null ? null : {
      path: kSourceJsonlPath, bytes: jsJsonl.nBytes, lines: jsJsonl.nLines,
      first_line: jsJsonl.strFirstLine,
    },
    carried_entry: kSourceNotePath,
    elapsed_ms: Date.now() - jsState.nStartMs,
  };
  log('=== 通过 ===');
  jsState.report = { status: 'passed', ...jsReport, work_dir: strTmpRoot };
  console.log('RAW ' + JSON.stringify(jsReport));
}

/**
 * 用真实 HTTP 对账任务终态（Bearer 程序会话）：与浏览器看到的是同一个服务端事实。
 * 这不是桩——本脚本从不拦截 /v1。
 */
async function readTaskOverHttp() {
  const jsLogin = await postJson('/v1/auth/login', {
    username: kUsername, password: kPassword, client: 'program',
  });
  const strToken = jsLogin.session_token;
  const hHeaders = { Authorization: `Bearer ${strToken}` };
  await postJson('/v1/auth/project', { project_id: jsState.strProject }, hHeaders);
  const resTask = await fetch(`${jsState.strEndpoint}/v1/conversions/${jsState.strTaskId}`,
    { headers: hHeaders, signal: AbortSignal.timeout(15_000) });
  check(resTask.status === 200, `读取任务失败：HTTP ${resTask.status}`);
  return await resTask.json();
}

async function postJson(strPath, jsBody, hHeaders = {}) {
  const res = await fetch(`${jsState.strEndpoint}${strPath}`, {
    method: 'POST',
    headers: { 'Content-Type': 'application/json', ...hHeaders },
    body: JSON.stringify(jsBody),
    signal: AbortSignal.timeout(20_000),
  });
  // 先判状态再读体：把 (await res.text()) 放进断言消息会提前消费 body，后面 res.json() 就废了。
  if (!res.ok) {
    throw new Error(`POST ${strPath} 失败：HTTP ${res.status} ${(await res.text()).slice(0, 300)}`);
  }
  return await res.json();
}

// ————————————————————————— 入口 —————————————————————————
armWatchdog();
try {
  await main();
} catch (err) {
  jsState.report = { status: 'failed', converter: kConverter, failure: String(err),
    stages: vFailures, work_dir: strTmpRoot, elapsed_ms: Date.now() - jsState.nStartMs };
  if (hPage && !hPage.isClosed()) await hPage.screenshot({ path: path.join(strTmpRoot, 'failure.png'), fullPage: true }).catch(() => {});
  const strMessage = String(err && err.message ? err.message : err);
  if (strMessage.startsWith('ENV: ')) {
    console.error(`\n环境不满足：${strMessage.slice('ENV: '.length)}`);
  } else {
    console.error(`\n出错：${err && err.stack ? err.stack.split('\n').slice(0, 12).join('\n') : strMessage}`);
  }
  if (jsState.hWorker !== null) {
    console.error(`\nWorker 日志尾部：\n${await tailFile(path.join(strTmpRoot, 'worker.log'), 30)}`);
  }
  if (jsState.hBackend !== null) {
    console.error(`\n后端日志尾部：\n${await tailFile(path.join(strTmpRoot, 'backend.log'), 20)}`);
  }
  if (process.exitCode !== 2) process.exitCode = 1;
} finally {
  if (jsState.report) jsState.report.stage_results = jsState.stageResults;
  await writeFile(path.join(strTmpRoot, 'result.json'), JSON.stringify(jsState.report, null, 2) + '\n');
  if (kReportPath) {
    await mkdir(path.dirname(path.resolve(kReportPath)), { recursive: true });
    await writeFile(kReportPath, JSON.stringify(jsState.report, null, 2) + '\n');
  }
  await cleanup();
  if (vFailures.length > 0) console.error(`失败阶段：${vFailures.join('、')}`);
}
