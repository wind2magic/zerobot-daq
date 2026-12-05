// 代码分割契约（P1-10）：
//   判据 1：首屏 entry chunk ≤120 KiB（未压缩字节）；构建产物 JS chunk 数 ≥4。
//   判据 2：三条重页面路由（标注/审核/抽样）在源码里是动态 import + React.lazy，
//          且不存在同名静态 import（静态 import 会把页面重新并回入口 chunk）。
//   判据 3：vite.config.ts 的 manualChunks 把 react/react-dom/scheduler 单独成
//          vendor-react chunk（否则 vendor 与业务代码同 chunk，缓存与并行都变差）。
//
// 前两条静态规则在**不构建**时也能判别（npm test 在 CI 里先于 build 执行）：删掉
// lazy 或 manualChunks 会立刻失败。产物断言只在 dist/index.html 存在时执行——构建
// 产物不入库，全新检出没有 dist 时跳过而不是伪造结论。
//
// 运行：node web/test_code_splitting.mjs
// 判别性自证：
//   1) 把 App.tsx 的 lazy 改回静态 import → "三条路由均为动态 import" 失败；
//   2) 删掉 vite.config.ts 的 manualChunks → "vendor 单独成 chunk" 失败；
//   3) 构建后把入口 chunk 撑到 >120 KiB → 产物断言失败（预算脚本同口径）。

import { strict as assert } from "node:assert";
import { existsSync, readdirSync, readFileSync, statSync } from "node:fs";
import { fileURLToPath } from "node:url";

const kRoot = fileURLToPath(new URL(".", import.meta.url));
const kEntryLimitBytes = 120 * 1024; // 120 KiB（gzip 前，P1-10 判据）
const kMinChunkCount = 4;

let nFailed = 0;
const check = (bCond, strWhat) => {
  if (bCond) console.log(`  ok  ${strWhat}`);
  else {
    nFailed += 1;
    console.error(`FAIL ${strWhat}`);
  }
};

const strApp = readFileSync(`${kRoot}/src/App.tsx`, "utf8");
const strVite = readFileSync(`${kRoot}/vite.config.ts`, "utf8");

console.log("P1-10 代码分割：三条重路由必须是动态 import + React.lazy");
// 允许 import 名与文件名的写法差异，但路径必须精确指向三条页面模块。
for (const [strRoute, strFile] of [
  ["标注", "Annotation"],
  ["审核", "ReviewQueue"],
  ["抽样", "SamplingReport"],
]) {
  // 动态 import 形态：import("./pages/X") 出现在 lazy(...) 的加载器里。
  const reDynamic = new RegExp(`lazy\\(\\s*\\(\\)\\s*=>\\s*import\\("\\./pages/${strFile}"\\)`);
  // 静态 import 形态：import { XPage } from "./pages/X"。
  const reStatic = new RegExp(`import\\s*\\{[^}]*\\}\\s*from\\s*"\\./pages/${strFile}"`);
  check(reDynamic.test(strApp), `${strRoute}页路由用 React.lazy + import("./pages/${strFile}")`);
  check(!reStatic.test(strApp), `${strRoute}页不存在静态 import（否则会被并回入口 chunk）`);
}
check(/<Suspense\b/.test(strApp) && /fallback=\{/.test(strApp),
      "懒加载路由外包 Suspense 且有 fallback（加载期间不空白，失败仍由 ErrorBoundary 兜底）");

console.log("P1-10 代码分割：vendor 单独成 chunk");
check(/manualChunks/.test(strVite), "vite.config.ts 声明了 manualChunks");
check(/build\s*:\s*\{[\s\S]*rollupOptions\s*:\s*\{[\s\S]*output\s*:\s*\{[\s\S]*manualChunks/
        .test(strVite),
      "manualChunks 真正接在 build.rollupOptions.output 上（只声明不接线不会生效）");
check(/["']vendor-react["']/.test(strVite), "存在独立的 vendor-react chunk 名");
check(/\/react\//.test(strVite), "manualChunks 覆盖 react 包");
check(/\/react-dom\//.test(strVite), "manualChunks 覆盖 react-dom 包");
check(/\/scheduler\//.test(strVite), "manualChunks 覆盖 scheduler 包（react-dom 的运行期依赖）");
// 只按 node_modules 一刀切成一个大 vendor 会把按需加载的依赖（如 hash-wasm）
// 也提前拉进首屏，反而不利于首屏体积；断言没有这种兜底分支。
check(!/node_modules[\s\S]{0,200}?return\s+["']vendor["']/.test(strVite),
      "没有把所有 node_modules 兜底成同一个 vendor chunk");

console.log("P1-10 代码分割：构建产物（dist 存在时才判定）");
const strDist = `${kRoot}/dist`;
const strIndexHtml = `${strDist}/index.html`;
if (!existsSync(strIndexHtml)) {
  console.log("  skip  dist/index.html 不存在：本轮 npm test 未构建，产物判据留给 npm run build 后的 bundle 门禁");
} else {
  const strHtml = readFileSync(strIndexHtml, "utf8");
  // 入口 = index.html 里 <script src> 的 JS（modulepreload 是懒加载分包，不计入）。
  const vEntry = [...strHtml.matchAll(/<script\b[^>]*\bsrc\s*=\s*["']([^"']+\.js)["']/gi)]
    .map((m) => m[1].replace(/^\//, ""));
  const strAssets = `${strDist}/assets`;
  const vJs = existsSync(strAssets)
    ? readdirSync(strAssets).filter((strName) => strName.endsWith(".js"))
    : [];
  check(vEntry.length === 1, `index.html 恰好一个入口 script（实际 ${vEntry.length}）`);
  check(vJs.length >= kMinChunkCount,
        `产物 JS chunk 数 ≥${kMinChunkCount}（实际 ${vJs.length}：${vJs.join(", ")}）`);
  // 懒加载的路由页必须各自成 chunk：文件名前缀即 Rollup 的 chunk 名。
  for (const strName of ["Annotation", "ReviewQueue", "SamplingReport", "vendor-react"]) {
    check(vJs.some((strFile) => strFile.startsWith(`${strName}-`)),
          `产物含 ${strName} 独立 chunk`);
  }
  let nEntryBytes = 0;
  for (const strRel of vEntry) {
    const strFile = `${strDist}/${strRel}`;
    if (!existsSync(strFile)) continue;
    nEntryBytes = statSync(strFile).size;
    const nKiB = nEntryBytes / 1024;
    // 与 scripts/check_bundle_budget.py 同口径：未压缩字节。
    check(nEntryBytes <= kEntryLimitBytes,
          `入口 ${strRel} = ${nEntryBytes} B（${nKiB.toFixed(1)} KiB）≤ ${kEntryLimitBytes} B（120 KiB）`);
  }
  check(nEntryBytes > 0, "入口 chunk 存在且大小可读（产物清单不是空转）");
  // 入口与 vendor 必须是不同文件：manualChunks 生效时 vendor 不在 script src 里。
  check(!vEntry.some((strRel) => strRel.includes("vendor-react")),
        "入口 script 不含 vendor-react（vendor 已分离，走 modulepreload）");
  const bPreloadVendor = /rel=["']modulepreload["'][^>]*vendor-react-[^"']*\.js|vendor-react-[^"']*\.js[^>]*rel=["']modulepreload["']/i
    .test(strHtml);
  check(bPreloadVendor, "index.html 以 modulepreload 并行预取 vendor-react（不阻塞入口执行）");
}

console.log(nFailed === 0 ? "\n代码分割契约全部通过" : `\n存在失败：${nFailed} 项`);
process.exit(nFailed === 0 ? 0 : 1);
