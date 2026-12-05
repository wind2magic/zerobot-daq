// Web 纯逻辑契约（B5-6.9-01/02/05/06/07/08/09 及 03 的释放预算）。
//
// 覆盖 src/annotation/model.ts 与 src/annotation/navGuard.ts 的纯函数：
//   - 续租调度：服务端 lease_remaining_ms 减 RTT、TTL/3、旧服固定 10s、单调截止（01）。
//   - 盲审三态：未确定/缺失/权威（含空数组）、字段损坏不得当旧版缺字段（02，D6）。
//   - QC 候选选择：按发布时间选最新、时间非法是发现错误、精确检索标签（06）。
//   - 契约 ID/版本/episode 校验与端点保存失败提示（07/08）。
//   - 事件列表键盘导航的纯判定（05）。
//   - 释放预算：超时中止并返回"未确认"，不把失败当成功（03）。
//
// 做法同 test_annotation_model.mjs：tsc 编译真实源码后 node 直接跑。
// 运行：node web/test_batch5_web.mjs

import { strict as assert } from "node:assert";
import { execFileSync } from "node:child_process";
import { mkdtempSync, readdirSync, statSync, writeFileSync, readFileSync } from "node:fs";
import { tmpdir } from "node:os";
import { join } from "node:path";
import { fileURLToPath, pathToFileURL } from "node:url";

const kRoot = new URL(".", import.meta.url).pathname;

function compileAndLoad(strFile, strEntry) {
  const dir = mkdtempSync(join(tmpdir(), "sp-b5-web-"));
  execFileSync(
    process.execPath,
    [fileURLToPath(new URL("./node_modules/typescript/bin/tsc", import.meta.url)), new URL(`./src/${strFile}`, import.meta.url).pathname, "--outDir", dir,
     "--module", "esnext", "--target", "es2022", "--moduleResolution", "bundler",
     "--skipLibCheck"],
    { cwd: kRoot, stdio: "inherit" },
  );
  // tsc 会保留目录层级；node ESM 需要相对说明符带 .js，故编译后补扩展名。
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
  return { path: find(dir, strEntry), dir };
}

let nFailed = 0;
const check = (bCond, strWhat) => {
  if (bCond) console.log(`  ok  ${strWhat}`);
  else { nFailed += 1; console.error(`FAIL ${strWhat}`); }
};

const { path: strModelPath } = compileAndLoad("annotation/model.ts", "model.js");
const model = await import(pathToFileURL(strModelPath).href);
const navDir = compileAndLoad("annotation/navGuard.ts", "navGuard.js");
const nav = await import(pathToFileURL(navDir.path).href);

// ===========================================================================
// B5-6.9-01 续租调度：服务端剩余、RTT、单调截止、旧服 10s
// ===========================================================================
console.log("B5-6.9-01 续租：服务端 lease_remaining_ms 三态解析");
check(model.parseLeaseRemaining({ lease_remaining_ms: 90_000 }).kind === "ok",
      "非负整数 → ok");
check(model.parseLeaseRemaining({ lease_remaining_ms: 0 }).kind === "ok",
      "0 是合法剩余（即将到期）");
check(model.parseLeaseRemaining({}).kind === "absent",
      "缺字段 → absent（旧服，固定 10s，不能当协议错误）");
check(model.parseLeaseRemaining({ lease_remaining_ms: "90000" }).kind === "invalid",
      "字符串类型 → invalid（协议错误，不得当旧服）");
check(model.parseLeaseRemaining({ lease_remaining_ms: -1 }).kind === "invalid",
      "负数 → invalid");
check(model.parseLeaseRemaining({ lease_remaining_ms: 1.5 }).kind === "invalid",
      "非整数 → invalid");

console.log("B5-6.9-01 续租：剩余减 RTT、TTL/3、上限 30s");
{
  const plan = model.planLeaseRenewal({ kind: "ok", nRemainingMs: 90_000 }, 2_000);
  check(plan.bExact === true, "新服 → bExact=true（才谈得上精确剩余/后台编辑权）");
  check(plan.nTtlMs === 88_000, "保守取 remaining-RTT（90000-2000=88000）");
  check(plan.nIntervalMs === 29_333, "续租间隔 = TTL/3 下取整（29333）");
  const planClamp = model.planLeaseRenewal({ kind: "ok", nRemainingMs: 400_000 }, 0);
  check(planClamp.nIntervalMs === 30_000, "大租约续租间隔夹到上限 30s");
  const planShort = model.planLeaseRenewal({ kind: "ok", nRemainingMs: 4_000 }, 0);
  check(planShort.nIntervalMs === 1_333, "小租约续租间隔按 TTL/3（下限 1s 之上）");
  // 剩余减去 RTT 后 ≤0：已到期，不是"每秒续租"，而是标记到期停止编辑。
  const planExpired = model.planLeaseRenewal({ kind: "ok", nRemainingMs: 1_500 }, 2_000);
  check(planExpired.bExpired === true && planExpired.nTtlMs === 0,
        "remaining-RTT≤0 → bExpired（调用方停编辑/提示重领，不每秒续租）");
}
{
  const planLegacy = model.planLeaseRenewal({ kind: "absent" }, 5_000);
  check(planLegacy.nIntervalMs === model.kLegacyRenewIntervalMs,
        "旧服无字段 → 固定 10s 续租间隔");
  check(planLegacy.bExact === false, "旧服 → bExact=false（不显示精确剩余）");
  let bThrew = false;
  try { model.planLeaseRenewal({ kind: "invalid" }, 0); } catch { bThrew = true; }
  check(bThrew, "非法字段 → 抛协议错误（不得当作旧服）");
}

console.log("B5-6.9-01 续租：单调截止与唤醒判定（后台不补跑积压）");
{
  const plan = model.planLeaseRenewal({ kind: "ok", nRemainingMs: 90_000 }, 0);
  const deadlines = model.leaseDeadlines(1_000, plan);
  check(deadlines.nRenewAtMs === 1_000 + 30_000, "续租点 = 单调 now + 间隔");
  check(deadlines.nExpireAtMs === 1_000 + 90_000, "到期点 = 单调 now + TTL");
  check(model.leaseTick(1_000, deadlines) === "idle", "未到点 → idle");
  check(model.leaseTick(31_000, deadlines) === "renew", "到续租点 → renew");
  check(model.leaseTick(91_000, deadlines) === "expired", "到到期点 → expired（优先于 renew）");
  // 后台唤醒：直接跳到远超续租点，只判一次（不补跑积压周期）。
  check(model.leaseTick(1_000_000, deadlines) === "expired",
        "远超到期点仍只判一次 expired（不连续追发）");
  const legacy = model.leaseDeadlines(0, model.planLeaseRenewal({ kind: "absent" }, 0));
  check(!Number.isFinite(legacy.nExpireAtMs),
        "旧服无精确 TTL → 到期为 +∞，靠 409 判定，不误算已到期");
}

// ===========================================================================
// B5-6.9-02 盲审三态（D6）
// ===========================================================================
console.log("B5-6.9-02 盲审三态：读取失败=未确定，条目/字段缺失=缺失，有效数组=权威");
{
  const rFail = model.resolveBlindState({ kind: "failed", message: "503" });
  check(rFail.state === "unknown" && rFail.list === undefined,
        "读取失败 → 未确定（绝不退成回退名单，避免泄露盲审标记）");
  const rNoPkg = model.resolveBlindState({ kind: "no_package" });
  check(rNoPkg.state === "missing" && rNoPkg.list === null, "无 QC 包 → 缺失");
  const rNoEntry = model.resolveBlindState({ kind: "no_entry" });
  check(rNoEntry.state === "missing", "无 sampling 条目 → 缺失");
  const rNoField = model.resolveBlindState({ kind: "report", report: { schema_version: 1 } });
  check(rNoField.state === "missing", "报表缺 blind 字段 → 缺失");
  const rEmpty = model.resolveBlindState({ kind: "report", report: { blind: [] } });
  check(rEmpty.state === "authoritative" && rEmpty.list.length === 0,
        "权威空数组 → 权威（这批没有盲审），不按长度改走回退");
  const rGood = model.resolveBlindState({ kind: "report", report: { blind: [3, 9] } });
  check(rGood.state === "authoritative" && rGood.list[0] === 3, "有效数组 → 权威");
  const rCorrupt = model.resolveBlindState({ kind: "report", report: { blind: "oops" } });
  check(rCorrupt.state === "unknown" && Boolean(rCorrupt.error),
        "字段存在但损坏 → 未确定并报错（不当旧版缺字段）");
  const rCorrupt2 = model.resolveBlindState({ kind: "report", report: { blind: [1, -2] } });
  check(rCorrupt2.state === "unknown", "数组含非法元素 → 未确定");
}

console.log("B5-6.9-02 盲审集合：全集回退固定种子 0；权威严格使用数组");
{
  const vAll = model.mergeEpisodeIndexes([[5, 3, 3], [1]]);
  check(JSON.stringify(vAll) === "[1,3,5]", "回退集合来自完整 episode 全集，排序去重");
  const bUnknown = model.blindSetFromResolution({ state: "unknown", list: undefined }, vAll);
  check(bUnknown === null, "未确定 → null（调用方隐藏全部证据）");
  // "同参调两次得到同一结果"是恒真断言，证明不了调用点不传轮换种子（D6）。改断言：
  //   1) 共用函数的缺失口径结果严格等于**固定种子 0** 的结果；
  //   2) 该断言有区分力（种子 1 会得到不同名单）；
  //   3) 两处调用点都不直接调用带种子参数的 resolveBlindSet（源码检查在
  //      test_batch5_review_route.mjs）。
  const vLong = model.mergeEpisodeIndexes([Array.from({ length: 40 }, (_, i) => i)]);
  const bMissing = model.blindSetFromResolution({ state: "missing", list: null }, vLong);
  check(JSON.stringify([...bMissing]) === JSON.stringify(model.resolveBlindSet(null, vLong, 0)),
        "缺失口径 = 固定种子 0 的结果（种子由共用函数固定，不由调用点传入）");
  check(JSON.stringify([...bMissing]) !== JSON.stringify(model.resolveBlindSet(null, vLong, 1)),
        "种子 1 会得到不同名单（上面的 0 断言有区分力，不是恒真）");
  const auth = model.blindSetFromResolution({ state: "authoritative", list: [] }, vAll);
  check(auth !== null && auth.size === 0, "权威空数组 → 空集合（非 null）");
}

// ===========================================================================
// B5-6.9-06 QC 候选选择
// ===========================================================================
console.log("B5-6.9-06 QC 候选：按发布时间选最新，时间非法是发现错误");
{
  const sel = model.selectLatestQcCandidate([
    // 版本更高的包发布时间**更早**：若按版本/包 ID 选会选错旧 QC。
    { strPackageId: "b".repeat(32), nVersion: 9, optPublishedAt: "2026-10-01T00:00:00Z" },
    { strPackageId: "a".repeat(32), nVersion: 2, optPublishedAt: "2026-10-03T00:00:00Z" },
  ]);
  check(sel.kind === "ok" && sel.optCandidate.nVersion === 2,
        "发布时间较晚者胜（不因版本号更大就选中更早发布的旧 QC）");
  const tie = model.selectLatestQcCandidate([
    { strPackageId: "b".repeat(32), nVersion: 2, optPublishedAt: "2026-10-01T00:00:00Z" },
    { strPackageId: "a".repeat(32), nVersion: 1, optPublishedAt: "2026-10-01T00:00:00Z" },
  ]);
  check(tie.kind === "ok" && tie.optCandidate.strPackageId === "a".repeat(32),
        "时间相同按 package_id 升序确定");
  const bad = model.selectLatestQcCandidate([
    { strPackageId: "a".repeat(32), nVersion: 1, optPublishedAt: "not-a-time" },
  ]);
  check(bad.kind === "error", "无效发布时间是发现错误，不靠包 ID 推断");
  const none = model.selectLatestQcCandidate([]);
  check(none.kind === "ok" && none.optCandidate === null, "无候选 → 空（确定 absent）");
}
check(model.qcSearchTags("a".repeat(32), 7).source_version === "7",
      "精确检索标签把版本字符串化");
check(model.qcSearchTags("a".repeat(32), 7).source_package === "a".repeat(32),
      "精确检索标签带 source_package");
check(model.matchesQcSource({ package_id: "a".repeat(32), version: 7 }, "a".repeat(32), 7),
      "无标签历史候选按 source 核验一致");
check(!model.matchesQcSource({ package_id: "a".repeat(32), version: 8 }, "a".repeat(32), 7),
      "source 版本不一致 → 非候选");

// ===========================================================================
// B5-6.9-08 契约 ID/版本/episode 校验
// ===========================================================================
console.log("B5-6.9-08 契约校验：32 位小写十六进制、正整数版本、非负 episode");
check(model.isContractId("a".repeat(32)), "32 位小写十六进制合法");
check(!model.isContractId("A".repeat(32)), "大写十六进制非法");
check(!model.isContractId(".."), "`..` 非法（encodeURIComponent('..') 仍是 '..'）");
check(!model.isContractId("a".repeat(31)), "长度不足非法");
check(!model.isContractId("p".repeat(32) + "/x"), "含路径分隔非法");
check(model.isPositiveVersion(1) && model.isPositiveVersion(99), "正整数版本合法");
check(!model.isPositiveVersion(0) && !model.isPositiveVersion(-1) &&
      !model.isPositiveVersion(1.5), "0/负数/小数版本非法");
check(model.isEpisodeIndex(0) && model.isEpisodeIndex(12), "非负整数 episode 合法");
check(!model.isEpisodeIndex(-1), "负 episode 非法");

// ===========================================================================
// B5-6.9-07 端点保存失败提示
// ===========================================================================
console.log("B5-6.9-07 端点保存：存储抛错必须报可操作错误，不谎称成功");
{
  let vSaved = [];
  const ok = model.applyEndpointSave("https://x", (s) => vSaved.push(s));
  check(ok.bOk === true && vSaved[0] === "https://x", "正常保存 → 成功并落盘");
  const fail = model.applyEndpointSave("https://x", () => { throw new Error("QuotaExceeded"); });
  check(fail.bOk === false && typeof fail.error === "string" && fail.error.includes("端点未能保存"),
        "存储抛错 → 返回可操作错误，不谎称已保存");
}

// ===========================================================================
// B5-6.9-05 事件列表键盘导航
// ===========================================================================
console.log("B5-6.9-05 事件列表：roving 移动、边界、删除后焦点、删除约束");
check(model.resolveTimelineNavKey("ArrowDown") === "ArrowDown" &&
      model.resolveTimelineNavKey("Tab") === "",
      "只认方向键/Home/End/Enter/Space，其它键不截获");
check(model.moveTimelineFocus(1, 3, "ArrowDown") === 2, "下移");
check(model.moveTimelineFocus(2, 3, "ArrowDown") === 2, "末项下移不越界");
check(model.moveTimelineFocus(0, 3, "ArrowUp") === 0, "首项上移不越界");
check(model.moveTimelineFocus(1, 5, "Home") === 0 && model.moveTimelineFocus(1, 5, "End") === 4,
      "Home/End 到首/末项");
check(model.moveTimelineFocus(0, 0, "ArrowDown") === -1, "空列表 → -1（无焦点目标）");
check(model.moveTimelineFocus(9, 3, "ArrowUp") === 1, "越界下标先收敛到合法项再移动");
check(model.focusAfterRemoval(2, 4) === 2 && model.focusAfterRemoval(3, 3) === 2,
      "删除后焦点到邻项（末项删除回退前一项）");
check(model.focusAfterRemoval(0, 0) === -1, "删空后无焦点目标");
check(model.timelineDeleteAllowed({ bEventFocused: true, bHasLease: true, bTextInput: false, bFrozen: false }),
      "事件焦点 + 持租约 + 非文字输入 → 允许键盘删除");
check(!model.timelineDeleteAllowed({ bEventFocused: false, bHasLease: true, bTextInput: false, bFrozen: false }),
      "非事件焦点 → 不允许（页面别处按 Delete 不误删）");
check(!model.timelineDeleteAllowed({ bEventFocused: true, bHasLease: false, bTextInput: false, bFrozen: false }),
      "无租约 → 不允许");

// ===========================================================================
// B5-6.9-03 释放预算
// ===========================================================================
console.log("B5-6.9-03 释放预算：正常完成、超时中止、抛错均返回真实结果");
{
  let nAborted = 0;
  const fakeTimers = (() => {
    const q = [];
    return {
      setTimeout: (fn) => { q.push(fn); return q.length; },
      clearTimeout: () => {},
      fire: () => q.forEach((fn) => fn()),
    };
  })();
  const okRes = await nav.releaseWithinBudget(async () => {}, 5_000,
    { setTimeout: (fn, ms) => fakeTimers.setTimeout(fn, ms), clearTimeout: fakeTimers.clearTimeout });
  check(okRes.bOk === true, "释放成功 → 确认释放");
  const pSlow = nav.releaseWithinBudget(
    (signal) => new Promise((_resolve, reject) => {
      signal.addEventListener("abort", () => { nAborted += 1; reject(new Error("aborted")); });
    }),
    5_000,
    { setTimeout: (fn, ms) => fakeTimers.setTimeout(fn, ms), clearTimeout: fakeTimers.clearTimeout });
  fakeTimers.fire();
  const slowRes = await pSlow;
  check(slowRes.bOk === false && slowRes.error === nav.kReleaseBudgetMessage,
        "超预算 → 中止底层请求并报“租约可能保留至到期”（不把失败当成功）");
  check(nAborted === 1, "超预算确实中止了底层请求（signal abort）");
  // 抛错路径：与超时路径同一语义——失败不等于成功，提示"租约可能保留至到期"。
  const failRes = await nav.releaseWithinBudget(
    async () => { throw new Error("Error: 401 unauthenticated"); }, 5_000);
  check(failRes.bOk === false, "请求抛错 → 报失败（不把失败当成功）");
  check(String(failRes.error).includes("租约可能保留至到期"),
        "抛错路径与超时路径同一语义：“租约可能保留至到期”，实际：" + String(failRes.error));
  check(!String(failRes.error).includes("Error: "),
        "不带 Error 对象字符串化的重复前缀，实际：" + String(failRes.error));
  check(String(failRes.error).includes("401 unauthenticated"),
        "保留底层原因（可读但不吞掉服务端答复），实际：" + String(failRes.error));
}

console.log(nFailed === 0 ? "\n批次 5 Web 纯逻辑契约全部通过" : `\n存在失败：${nFailed} 项`);
process.exit(nFailed === 0 ? 0 : 1);
