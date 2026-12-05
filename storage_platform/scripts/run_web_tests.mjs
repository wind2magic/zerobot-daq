// Web 契约测试并行运行器（P2-12）。
//
// 背景：此前 `npm test` 是一条 `node test_a.mjs && node test_b.mjs && …` 的串行链——
// 无并行、无聚合退出码（第一个失败就短路）、失败清单要靠人读日志、没有 watch。
// 这些契约测试是**独立进程**（各自读源码或临时目录，无共享状态），可以按文件并发。
//
// 为什么不用 `node --test` / vitest：
//   - 18 个既有脚本是普通 ESM 程序（顶层断言 + process.exit），不是 node:test 用例；
//     迁到 node:test 要改每个文件的骨架，违背"既有契约脚本零改动"。
//   - vitest 需要新增 devDependencies；离线环境 npm install 不可用（本轮不联网）。
// 因此这里用 Node 内置能力（child_process + fs）实现按文件并发的运行器：
//   - 并发上限默认 min(CPU, 6)，`--jobs N` 可调，`--jobs 1` 即串行；
//   - 聚合退出码：任一文件失败/超时/无法启动 → 非零；失败清单含文件名与退出码；
//   - 默认只回放失败文件的输出（`--verbose` 回放全部），避免 700+ 行 ok 淹没失败；
//   - `--watch` 轮询 web/ 下源码与测试文件的 mtime，变化后重跑（node:test/vitest 的
//     watch 依赖进程内收集，纯脚本模式只能轮询，成本是每 700ms 一次 stat）。
//
// 覆盖率（P2-12 的"无覆盖率"）：本轮不做，理由与备选方案写在 web/README.md
// 「测试运行器与覆盖率」——不输出伪造的覆盖率数字。
//
// 用法：
//   node scripts/run_web_tests.mjs                 # 发现并并行跑 web/test_*.mjs
//   node scripts/run_web_tests.mjs --jobs 1        # 串行（排查并发相关问题时）
//   node scripts/run_web_tests.mjs --verbose       # 回放每个文件的完整输出
//   node scripts/run_web_tests.mjs --watch         # 文件变化后重跑
//   node scripts/run_web_tests.mjs test_client.mjs test_nav_guard.mjs
//   node scripts/run_web_tests.mjs --list
// 退出码：0 全部通过；1 有文件失败/超时；2 用法或内部错误。

import { spawn } from "node:child_process";
import { existsSync, readdirSync, statSync } from "node:fs";
import { cpus } from "node:os";
import { join, relative } from "node:path";
import { fileURLToPath } from "node:url";

const kWebDir = fileURLToPath(new URL("../web/", import.meta.url));
const kDefaultJobs = 6;
const kDefaultTimeoutMs = 300_000;
const kWatchIntervalMs = 700;

function usage() {
  console.log(`Web 契约测试并行运行器（P2-12）

用法：node scripts/run_web_tests.mjs [选项] [测试文件…]

选项：
  -j, --jobs N      并行 worker 数（默认 min(CPU, ${kDefaultJobs})；1 = 串行）
  -t, --timeout S   单文件超时秒数（默认 ${kDefaultTimeoutMs / 1000}）
  -v, --verbose     回放每个文件的完整输出（默认只回放失败文件）
  -w, --watch       监听 web/ 下源码与测试文件，变化后重跑
      --list        只列出将要运行的文件
  -h, --help        显示帮助

未给测试文件时自动发现 web/test_*.mjs（按文件名排序）。显式给出的相对路径
按 web/ 解析，也可传绝对路径。`);
}

function parseArgs(vArgv) {
  const jsOptions = {
    nJobs: 0,
    nTimeoutMs: kDefaultTimeoutMs,
    bVerbose: false,
    bWatch: false,
    bList: false,
    bHelp: false,
    vFiles: [],
  };
  const parseNumber = (strArg, strValue) => {
    const nValue = Number(strValue);
    if (!Number.isFinite(nValue) || nValue < 0) {
      console.error(`参数 ${strArg} 需要非负数字，收到：${strValue ?? "（缺失）"}`);
      process.exit(2);
    }
    return nValue;
  };
  for (let i = 0; i < vArgv.length; i += 1) {
    const strArg = vArgv[i];
    if (strArg === "-h" || strArg === "--help") jsOptions.bHelp = true;
    else if (strArg === "-v" || strArg === "--verbose") jsOptions.bVerbose = true;
    else if (strArg === "-w" || strArg === "--watch") jsOptions.bWatch = true;
    else if (strArg === "--list") jsOptions.bList = true;
    else if (strArg === "-j" || strArg === "--jobs") jsOptions.nJobs = parseNumber(strArg, vArgv[++i]);
    else if (strArg.startsWith("--jobs=")) jsOptions.nJobs = parseNumber("--jobs", strArg.slice("--jobs=".length));
    else if (strArg === "-t" || strArg === "--timeout") {
      jsOptions.nTimeoutMs = parseNumber(strArg, vArgv[++i]) * 1000;
    } else if (strArg.startsWith("--timeout=")) {
      jsOptions.nTimeoutMs = parseNumber("--timeout", strArg.slice("--timeout=".length)) * 1000;
    } else if (strArg.startsWith("-")) {
      console.error(`未知选项：${strArg}（--help 查看用法）`);
      process.exit(2);
    } else jsOptions.vFiles.push(strArg);
  }
  return jsOptions;
}

function discoverTests() {
  return readdirSync(kWebDir)
    .filter((strName) => /^test_.*\.mjs$/.test(strName))
    .sort()
    .map((strName) => join(kWebDir, strName));
}

function resolveFiles(vArgs) {
  if (vArgs.length === 0) return discoverTests();
  const vFiles = [];
  for (const strArg of vArgs) {
    const strPath = strArg.startsWith("/") ? strArg : join(kWebDir, strArg);
    if (!existsSync(strPath)) {
      console.error(`测试文件不存在：${strPath}`);
      process.exit(2);
    }
    vFiles.push(strPath);
  }
  return vFiles;
}

function terminateTestProcess(child) {
  if (process.platform === "win32") child.kill("SIGKILL");
  else process.kill(-child.pid, "SIGKILL");
}

// 运行单个测试文件。输出整体缓冲、完成后一次性回放：并行时不同文件的输出不会
// 交错成无法对账的碎片。
function runFile(strFile, nTimeoutMs, setChildren) {
  const dStart = Date.now();
  return new Promise((fnResolve) => {
    const child = spawn(process.execPath, [strFile], {
      cwd: kWebDir,
      env: process.env,
      stdio: ["ignore", "pipe", "pipe"],
      detached: process.platform !== "win32",
    });
    setChildren.add(child);
    let strOut = "";
    let strErr = "";
    let bTimedOut = false;
    let bFinished = false;
    child.stdout.on("data", (bufChunk) => { strOut += bufChunk; });
    child.stderr.on("data", (bufChunk) => { strErr += bufChunk; });
    const pushResult = (jsResult) => {
      if (bFinished) return;
      bFinished = true;
      setChildren.delete(child);
      fnResolve({ strFile, nMs: Date.now() - dStart, strOut, strErr, ...jsResult });
    };
    const hTimer = setTimeout(() => {
      bTimedOut = true;
      try {
        terminateTestProcess(child);
      } catch (error) {
        if (error.code !== "ESRCH") strErr += `\n终止测试进程组失败：${String(error)}`;
      }
      // 孙进程可能继承管道，D 状态进程也可能尚未响应 SIGKILL；不能靠 close 才结算超时。
      child.stdout.destroy();
      child.stderr.destroy();
      child.unref();
      pushResult({ nCode: null, bTimedOut: true, strSpawnError: null, strSignal: "SIGKILL" });
    }, nTimeoutMs);
    child.on("error", (err) => {
      clearTimeout(hTimer);
      pushResult({ nCode: null, bTimedOut: false, strSpawnError: String(err), strSignal: null });
    });
    child.on("close", (nCode, strSignal) => {
      clearTimeout(hTimer);
      pushResult({
        // 超时时 close 的 code 为 null；统一按失败处理。
        nCode: bTimedOut ? null : nCode,
        bTimedOut,
        strSpawnError: null,
        strSignal,
      });
    });
  });
}

// 固定 worker 池：每个 worker 取下一个未开始的索引，直到队列耗尽。
async function runPool(vFiles, nJobs, fnRunFile, fnOnResult) {
  const vResults = new Array(vFiles.length);
  let nNext = 0;
  const worker = async () => {
    for (;;) {
      const nIdx = nNext;
      nNext += 1;
      if (nIdx >= vFiles.length) return;
      const jsResult = await fnRunFile(vFiles[nIdx]);
      vResults[nIdx] = jsResult;
      fnOnResult(jsResult);
    }
  };
  await Promise.all(Array.from({ length: Math.min(nJobs, vFiles.length) }, () => worker()));
  return vResults;
}

function countChecks(strOut) {
  return strOut.split("\n").filter((strLine) => /^\s{0,2}ok\s/.test(strLine)).length;
}

function formatDuration(nMs) {
  return nMs >= 10_000 ? `${(nMs / 1000).toFixed(1)}s` : `${(nMs / 1000).toFixed(2)}s`;
}

function describeFailure(jsResult) {
  if (jsResult.bTimedOut) return "超时";
  if (jsResult.strSpawnError) return `启动失败：${jsResult.strSpawnError}`;
  if (jsResult.nCode === null) return `被信号终止（${jsResult.strSignal ?? "unknown"}）`;
  return `exit ${jsResult.nCode}`;
}

async function runOnce(vFiles, nJobs, jsOptions, setChildren) {
  const dStart = Date.now();
  const strJobs = nJobs === 1 ? "1 个 worker（串行）" : `${nJobs} 个并行 worker`;
  console.log(`\nweb 契约测试：${vFiles.length} 个文件 · ${strJobs}（${cpus().length} CPU）· 单文件超时 ${jsOptions.nTimeoutMs / 1000}s`);
  const vResults = await runPool(
    vFiles,
    nJobs,
    (strFile) => runFile(strFile, jsOptions.nTimeoutMs, setChildren),
    (jsResult) => {
      const strName = relative(kWebDir, jsResult.strFile);
      const bPass = jsResult.nCode === 0 && !jsResult.bTimedOut && !jsResult.strSpawnError;
      if (bPass) {
        console.log(`  PASS ${strName}（${formatDuration(jsResult.nMs)}，${countChecks(jsResult.strOut)} 项 ok）`);
        if (jsOptions.bVerbose && jsResult.strOut.trim() !== "") console.log(jsResult.strOut.trimEnd());
        return;
      }
      console.log(`\n── 失败输出：${strName} ──`);
      if (jsResult.strOut.trim() !== "") console.log(jsResult.strOut.trimEnd());
      if (jsResult.strErr.trim() !== "") console.log(jsResult.strErr.trimEnd());
      console.log(`  FAIL ${strName}（${describeFailure(jsResult)}，${formatDuration(jsResult.nMs)}）`);
    },
  );
  const vFailed = vResults.filter(
    (jsResult) => jsResult.nCode !== 0 || jsResult.bTimedOut || jsResult.strSpawnError,
  );
  if (vFailed.length > 0) {
    console.log(`\n失败清单（${vFailed.length} 个）：`);
    for (const jsResult of vFailed) {
      console.log(`  - ${relative(kWebDir, jsResult.strFile)}（${describeFailure(jsResult)}）`);
    }
  }
  const nTotalMs = Date.now() - dStart;
  console.log(`\n聚合结果：PASS ${vResults.length - vFailed.length} / FAIL ${vFailed.length} · 耗时 ${formatDuration(nTotalMs)}（并行 ${nJobs} worker）`);
  if (vFailed.length === 0) {
    console.log("全部通过：任一文件失败/超时都会让本命令以非零退出并列出该文件。");
  }
  // 覆盖率如实登记：不输出伪造数字。评估结论见 web/README.md。
  console.log(
    "覆盖率：未启用（本轮评估结论见 web/README.md「测试运行器与覆盖率」；" +
    "NODE_V8_COVERAGE 只能覆盖被执行的脚本，本套契约测试多为读取源码文本，映射到 " +
    "web/src 需引入 vitest/jsdom 依赖，离线环境不可安装，未做）。",
  );
  return vFailed.length;
}

// 轮询快照：Linux 上 fs.watch 不支持 recursive，轮询 mtime 与平台无关；
// 只 stat web/ 下的源码/测试/样式文件（排除 node_modules、dist、点目录）。
function snapshotSources() {
  const mapMtime = new Map();
  const walk = (strDir) => {
    for (const dirent of readdirSync(strDir, { withFileTypes: true })) {
      if (dirent.name.startsWith(".")) continue;
      const strPath = join(strDir, dirent.name);
      if (dirent.isDirectory()) {
        if (dirent.name === "node_modules" || dirent.name === "dist") continue;
        walk(strPath);
      } else if (/\.(mjs|ts|tsx|css|json|html)$/.test(dirent.name)) {
        mapMtime.set(strPath, statSync(strPath).mtimeMs);
      }
    }
  };
  walk(kWebDir);
  return mapMtime;
}

function snapshotChanged(mapBefore, mapAfter) {
  if (mapBefore.size !== mapAfter.size) return true;
  for (const [strPath, dMtime] of mapBefore) {
    if (mapAfter.get(strPath) !== dMtime) return true;
  }
  return false;
}

const setChildren = new Set();
process.on("SIGINT", () => {
  for (const child of setChildren) {
    try { terminateTestProcess(child); } catch { /* 进程组可能已退出 */ }
  }
  console.error("\n已中止：已向测试进程组发送 SIGKILL。");
  process.exit(130);
});

const jsOptions = parseArgs(process.argv.slice(2));
if (jsOptions.bHelp) {
  usage();
  process.exit(0);
}
const vFiles = resolveFiles(jsOptions.vFiles);
if (vFiles.length === 0) {
  console.error("未发现测试文件（web/test_*.mjs）。");
  process.exit(2);
}
if (jsOptions.bList) {
  for (const strFile of vFiles) console.log(relative(kWebDir, strFile));
  process.exit(0);
}
const nJobs = jsOptions.nJobs > 0
  ? Math.min(jsOptions.nJobs, vFiles.length)
  : Math.min(cpus().length, kDefaultJobs, vFiles.length);

let nFailed = await runOnce(vFiles, nJobs, jsOptions, setChildren);
if (!jsOptions.bWatch) process.exit(nFailed === 0 ? 0 : 1);

// --watch：先跑一轮，之后文件变化即重跑；Ctrl-C 退出（不影响退出码语义）。
console.log(`\nwatch：监听 web/ 下的源码与测试文件（每 ${kWatchIntervalMs}ms 检查），Ctrl-C 退出。`);
let mapLast = snapshotSources();
for (;;) {
  await new Promise((fnResolve) => setTimeout(fnResolve, kWatchIntervalMs));
  const mapNow = snapshotSources();
  if (!snapshotChanged(mapLast, mapNow)) continue;
  mapLast = mapNow;
  console.log(`\n──────── ${new Date().toLocaleTimeString()} 检测到变更，重新运行 ────────`);
  nFailed = await runOnce(vFiles, nJobs, jsOptions, setChildren);
}
