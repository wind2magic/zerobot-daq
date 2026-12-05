// QC 发现与缓存的行为契约（B5-6.9-06）。
//
// 覆盖 src/annotation/qcDiscovery.ts：严格三标签 + 旧无标签回退扫描、按发布时间选最新、
// 缓存（成功 TTL 30s / 空 5s / 失败不缓存）、在途合并、上下文隔离、显式刷新失效、
// 100 页预算不静默返回 absent。用 tsc 编译真实源码后 node 直接跑（无浏览器）。
// 运行：node web/test_batch5_qc_discovery.mjs

import { strict as assert } from "node:assert";
import { execFileSync } from "node:child_process";
import { mkdtempSync, readdirSync, statSync, writeFileSync, readFileSync } from "node:fs";
import { tmpdir } from "node:os";
import { join } from "node:path";
import { fileURLToPath, pathToFileURL } from "node:url";

const kRoot = new URL(".", import.meta.url).pathname;
const dir = mkdtempSync(join(tmpdir(), "sp-qc-disc-"));
execFileSync(
  process.execPath,
  [fileURLToPath(new URL("./node_modules/typescript/bin/tsc", import.meta.url)), new URL("./src/annotation/qcDiscovery.ts", import.meta.url).pathname, "--outDir", dir,
   "--module", "esnext", "--target", "es2022", "--moduleResolution", "bundler", "--skipLibCheck"],
  { cwd: kRoot, stdio: "inherit" },
);
const rewrite = (strDir) => {
  for (const strE of readdirSync(strDir)) {
    const strP = join(strDir, strE);
    if (statSync(strP).isDirectory()) { rewrite(strP); continue; }
    if (!strE.endsWith(".js")) continue;
    const s = readFileSync(strP, "utf8");
    const out = s.replace(/(from\s+|import\()(['"])(\.\.?\/[^'"]+?)(['"])/g,
      (m, p1, q1, spec, q2) => (spec.endsWith(".js") ? m : `${p1}${q1}${spec}.js${q2}`));
    if (out !== s) writeFileSync(strP, out);
  }
};
rewrite(dir);
const find = (d, name) => {
  for (const e of readdirSync(d)) {
    const p = join(d, e);
    if (statSync(p).isDirectory()) { const f = find(p, name); if (f) return f; }
    else if (e === name) return p;
  }
  return null;
};
const qc = await import(pathToFileURL(find(dir, "qcDiscovery.js")).href);
const model = await import(pathToFileURL(find(dir, "model.js")).href);

let nFailed = 0;
const check = (bCond, strWhat) => {
  if (bCond) console.log(`  ok  ${strWhat}`);
  else { nFailed += 1; console.error(`FAIL ${strWhat}`); }
};

const kSrc = "3".repeat(32);
const kQcNew = "a".repeat(32);
const kQcOld = "b".repeat(32);
const kQcOther = "c".repeat(32);

// 严格三标签查询由服务端按 AND 过滤；命中的条目必然带目标源的两个检索标签（设计 §8.2）。
const kStrictTags = (nSourceVersion) =>
  ({ source_package: kSrc, source_version: String(nSourceVersion) });

// 可编排的桩 API：记录调用，按标签返回可配置的包列表。
function makeDeps(strScope, jsPlan = {}) {
  const calls = { listPackages: [], getVersion: [] };
  return {
    scopeId: strScope,
    calls,
    listPackages: async (params) => {
      calls.listPackages.push(params);
      const bStrict = params.tags && params.tags.source_package === kSrc;
      const pages = bStrict
        ? (jsPlan.strictPages ?? [{ items: jsPlan.strictItems ?? [], next_cursor: null }])
        : (jsPlan.broadPages ?? [{ items: jsPlan.broadItems ?? [], next_cursor: null }]);
      const idx = params.cursor ? Number(params.cursor) : 0;
      return pages[Math.min(idx, pages.length - 1)];
    },
    getVersion: async (id, v) => {
      calls.getVersion.push({ id, v });
      if (jsPlan.versionFor) return jsPlan.versionFor(id, v);
      return { package_id: id, version: v, state: "PUBLISHED", published_at: "2026-10-01T00:00:00Z",
               source: { package_id: kSrc, version: 1 } };
    },
  };
}

// ===========================================================================
console.log("B5-6.9-06 发现：严格三标签命中，按发布时间选最新（不被首个匹配误导）");
qc.resetQcDiscoveryCache();
{
  const deps = makeDeps("s|p|u", {
    strictItems: [
      { package_id: kQcOld, version: 1, published_at: "2026-10-01T00:00:00Z",
        tags: kStrictTags(1) },
      { package_id: kQcNew, version: 2, published_at: "2026-10-05T00:00:00Z",
        tags: kStrictTags(1) },
    ],
  });
  const out = await qc.discoverQcPackage(deps, kSrc, 1);
  check(out.kind === "found" && out.qcPackageId === kQcNew,
        "两个命中包中选发布时间最新的（不是列表首个）");
  // 严格查询只缩小候选：选用前仍逐个 getVersion 核对权威 source（默认桩返回目标源）。
  check(deps.calls.getVersion.length === 2, "严格命中逐个 getVersion 核对权威 source");
}

console.log("B5-6.9-06 发现：严格三标签命中走服务端过滤，请求量少于回退扫描");
qc.resetQcDiscoveryCache();
{
  const deps = makeDeps("s-strict-tags", {
    strictItems: [{ package_id: kQcNew, version: 2, published_at: "2026-10-05T00:00:00Z",
                    tags: kStrictTags(1) }],
  });
  const out = await qc.discoverQcPackage(deps, kSrc, 1);
  check(out.kind === "found" && out.qcPackageId === kQcNew, "严格查询命中带目标源标签的包");
  const jsTags = deps.calls.listPackages[0].tags;
  check(jsTags.converted_by === model.kQcConverterTag &&
        jsTags.source_package === kSrc && jsTags.source_version === "1",
        "严格查询把三标签交给服务端过滤（结果集由服务端缩小）");
  // 标签只是检索线索：来源是否一致必须由权威版本记录证明，故严格命中同样逐个核验。
  check(deps.calls.getVersion.length === 1,
        "严格命中仍逐个 getVersion 核验权威 source（标签不作为来源事实）");
}
{
  // 同一目标源、升级前发布的无标签历史包：只能走回退扫描。
  const deps = makeDeps("s-fallback-tags", {
    strictItems: [],
    broadItems: [
      { package_id: kQcOld, version: 1, published_at: "2026-10-09T00:00:00Z", tags: {} },
      { package_id: kQcOther, version: 1, published_at: "2026-10-02T00:00:00Z", tags: {} },
    ],
  });
  const out = await qc.discoverQcPackage(deps, kSrc, 1);
  check(out.kind === "found" && out.qcPackageId === kQcOld, "回退扫描仍能找到无标签历史包");
  check(deps.calls.listPackages.length === 2 && deps.calls.getVersion.length === 2,
        "两条路径都做 2 次列表查询；回退路径对 2 个无标签候选逐个核验，"
        + "严格路径只核验标签命中的候选（差异可断言）");
}

console.log("B5-6.9-06 发现：严格查询命中但标签与目标源不一致 → 不得误选");
qc.resetQcDiscoveryCache();
{
  // 服务端忽略未知过滤键时，严格查询会把别的源的包也返回。标签与目标源不一致的条目
  // 既不能当严格候选，也不能盖过回退扫描核验过的历史候选。
  const deps = makeDeps("s-strict-mismatch", {
    strictItems: [
      { package_id: kQcOther, version: 1, published_at: "2026-10-09T00:00:00Z",
        tags: { source_package: "d".repeat(32), source_version: "1" } },
    ],
    broadItems: [
      { package_id: kQcNew, version: 2, published_at: "2026-10-08T00:00:00Z", tags: {} },
    ],
  });
  const out = await qc.discoverQcPackage(deps, kSrc, 1);
  check(out.kind === "found" && out.qcPackageId === kQcNew,
        "标签指向其它源的严格命中被排除，选回退核验过的目标源包（不误选）");
}
{
  // 严格结果里出现无标签条目（服务端根本没过滤）：不得直接采信，交给回退核验 source。
  const jsUntagged = { package_id: kQcOther, version: 1,
                       published_at: "2026-10-09T00:00:00Z", tags: {} };
  const deps = makeDeps("s-strict-untagged", {
    strictItems: [jsUntagged],
    broadItems: [jsUntagged],
  });
  const out = await qc.discoverQcPackage(deps, kSrc, 1);
  check(out.kind === "found" && out.qcPackageId === kQcOther &&
        deps.calls.getVersion.length === 1,
        "严格结果里的无标签条目不直接采信，改由回退核验 source 后采用");
}

console.log("B5-6.9-06 发现：旧无 source 标签包回退扫描（bounded parallel 核验）");
qc.resetQcDiscoveryCache();
{
  const deps = makeDeps("s|p|u", {
    strictItems: [],
    broadItems: [
      // 无 source 标签：应被 getVersion 核验后纳入。
      { package_id: kQcOld, version: 1, published_at: "2026-10-02T00:00:00Z", tags: {} },
      // 已带其它 source 标签：不重复读取。
      { package_id: kQcOther, version: 1, published_at: "2026-10-09T00:00:00Z",
        tags: { source_package: "d".repeat(32) } },
    ],
  });
  const out = await qc.discoverQcPackage(deps, kSrc, 1);
  check(out.kind === "found" && out.qcPackageId === kQcOld,
        "新标签包一个没有时，回退扫描找到无标签旧包（不遗漏更新的旧包）");
  const vReadIds = deps.calls.getVersion.map((c) => c.id);
  check(vReadIds.includes(kQcOld) && !vReadIds.includes(kQcOther),
        "只核验无 source 标签候选，已带其它 source 标签的包不重复读取");
}

console.log("B5-6.9-06 发现：确定 absent 才算 absent；读取失败保持 error");
qc.resetQcDiscoveryCache();
{
  const depsEmpty = makeDeps("s-empty", { strictItems: [], broadItems: [] });
  const out = await qc.discoverQcPackage(depsEmpty, kSrc, 1);
  check(out.kind === "absent" && depsEmpty.calls.listPackages.length >= 2,
        "两个查询都翻完仍无候选 → 确定 absent");
}
{
  const depsErr = makeDeps("s-err", {
    strictItems: [],
    broadItems: [],
    versionFor: () => { const e = new Error("503"); e.status = 503; throw e; },
  });
  // broad 里放一个无标签候选，其 getVersion 抛 503：无法证明它不存在，整轮必须 error。
  depsErr.listPackages = (async (params) => {
    const bStrict = params.tags && params.tags.source_package === kSrc;
    return { items: bStrict ? [] : [{ package_id: kQcOld, version: 1, published_at: "2026-10-02T00:00:00Z", tags: {} }],
             next_cursor: null };
  });
  const out = await qc.discoverQcPackage(depsErr, kSrc, 1);
  check(out.kind === "error" && /503/.test(out.message),
        "历史候选读取失败（503）→ 整轮 error，不当作确定 absent");
  const nReadsFirst = depsErr.calls.getVersion.length;
  const outRetry = await qc.discoverQcPackage(depsErr, kSrc, 1);
  check(outRetry.kind === "error" && depsErr.calls.getVersion.length > nReadsFirst,
        "读取失败不缓存：再次发现会重新读取（不会把 error 缓存成 absent）");
}
{
  // 404 是唯一"确定不存在"的候选读取失败：跳过它，整体无候选才是 absent。
  const depsGone = makeDeps("s-gone", {
    strictItems: [{ package_id: kQcOld, version: 1, published_at: "2026-10-02T00:00:00Z",
                    tags: kStrictTags(1) }],
    versionFor: () => { const e = new Error("版本不存在"); e.status = 404; throw e; },
  });
  const out = await qc.discoverQcPackage(depsGone, kSrc, 1);
  check(out.kind === "absent", "候选版本 404（确定不存在）→ 可跳过，整体无候选为 absent");
}
{
  // 部分候选失败：最新候选 503、旧候选可读 → 必须 error，不能静默选旧候选。
  const depsPartial = makeDeps("s-partial", {
    strictItems: [
      { package_id: kQcNew, version: 2, published_at: "2026-10-05T00:00:00Z",
        tags: kStrictTags(1) },
      { package_id: kQcOld, version: 1, published_at: "2026-10-01T00:00:00Z",
        tags: kStrictTags(1) },
    ],
    versionFor: (id) => {
      if (id === kQcNew) { const e = new Error("503 service unavailable"); e.status = 503; throw e; }
      return { package_id: id, version: 1, state: "PUBLISHED",
               published_at: "2026-10-01T00:00:00Z", source: { package_id: kSrc, version: 1 } };
    },
  });
  const out = await qc.discoverQcPackage(depsPartial, kSrc, 1);
  check(out.kind === "error" && !/found/.test(out.kind),
        "最新候选读不到、旧候选可读 → 整轮 error（不得静默选中旧结果）");
}
{
  // 失败后重试成功：第一次 503 → error；第二次可读 → found，并被缓存。
  let nCalls = 0;
  const depsRetry = makeDeps("s-retry", {
    strictItems: [{ package_id: kQcNew, version: 2, published_at: "2026-10-05T00:00:00Z",
                    tags: kStrictTags(1) }],
    versionFor: (id) => {
      nCalls += 1;
      if (nCalls === 1) { const e = new Error("503"); e.status = 503; throw e; }
      return { package_id: id, version: 2, state: "PUBLISHED",
               published_at: "2026-10-05T00:00:00Z", source: { package_id: kSrc, version: 1 } };
    },
  });
  const first = await qc.discoverQcPackage(depsRetry, kSrc, 1);
  const second = await qc.discoverQcPackage(depsRetry, kSrc, 1);
  const nCallsAfterSecond = nCalls;
  const third = await qc.discoverQcPackage(depsRetry, kSrc, 1);
  check(first.kind === "error", "首次候选 503 → error（不缓存、不当 absent）");
  check(second.kind === "found" && second.qcPackageId === kQcNew,
        "重试成功 → found（失败不影响后续发现）");
  check(third.kind === "found" && nCalls === nCallsAfterSecond,
        "成功结果按 TTL 缓存（第三次不再读取）");
}

console.log("B5-6.9-06 缓存：成功 TTL 命中、显式刷新失效、失败不缓存");
qc.resetQcDiscoveryCache();
{
  const deps = makeDeps("s-cache", {
    strictItems: [{ package_id: kQcNew, version: 2, published_at: "2026-10-05T00:00:00Z",
                    tags: kStrictTags(1) }],
  });
  await qc.discoverQcPackage(deps, kSrc, 1);
  const nAfterFirst = deps.calls.listPackages.length;
  await qc.discoverQcPackage(deps, kSrc, 1);
  check(deps.calls.listPackages.length === nAfterFirst,
        "同一上下文重复发现命中缓存（不再发请求）");
  await qc.discoverQcPackage(deps, kSrc, 1, { bRefresh: true });
  check(deps.calls.listPackages.length > nAfterFirst, "显式刷新使缓存失效并重新查询");
}

console.log("B5-6.9-06 在途合并：并发发现合并为一次底层查询");
qc.resetQcDiscoveryCache();
{
  let nList = 0;
  const deps = {
    scopeId: "s-inflight",
    listPackages: async (params) => {
      nList += 1;
      await new Promise((r) => setTimeout(r, 5));
      const bStrict = params.tags && params.tags.source_package === kSrc;
      return { items: bStrict ? [] : [], next_cursor: null };
    },
    getVersion: async () => { throw new Error("unused"); },
  };
  const [a, b, c] = await Promise.all([
    qc.discoverQcPackage(deps, kSrc, 1),
    qc.discoverQcPackage(deps, kSrc, 1),
    qc.discoverQcPackage(deps, kSrc, 1),
  ]);
  check(a.kind === "absent" && b.kind === "absent" && c.kind === "absent",
        "并发三次都得到同一结果");
  check(nList === 2, "在途合并为一次发现（两次查询：严格 + 回退），而非 3×2");
}

console.log("B5-6.9-06 上下文隔离：不同 scopeId 不复用缓存");
qc.resetQcDiscoveryCache();
{
  const depsA = makeDeps("scopeA", { strictItems: [{ package_id: kQcNew, version: 2,
    published_at: "2026-10-05T00:00:00Z", tags: kStrictTags(1) }] });
  const depsB = makeDeps("scopeB", { strictItems: [] });
  const a = await qc.discoverQcPackage(depsA, kSrc, 1);
  const b = await qc.discoverQcPackage(depsB, kSrc, 1);
  check(a.kind === "found" && b.kind === "absent",
        "不同上下文各自发现（切换项目/端点不拿旧结果）");
}

console.log("B5-6.9-06 超页预算：达到 100 页仍有 cursor → 可重试 error，不是 absent");
qc.resetQcDiscoveryCache();
{
  const deps = {
    scopeId: "s-budget",
    listPackages: async () => ({ items: [], next_cursor: "more" }), // 永远有下一页
    getVersion: async () => { throw new Error("unused"); },
  };
  const out = await qc.discoverQcPackage(deps, kSrc, 1);
  check(out.kind === "error" && /预算/.test(out.message),
        "达到页预算仍不静默当 absent，返回可重试 error");
}

if (nFailed > 0) {
  console.error(`\nQC 发现契约：${nFailed} 项失败`);
  process.exit(1);
}
console.log("\nQC 发现契约全部通过");
