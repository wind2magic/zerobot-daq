// 侧栏导航项 ref 集合的生命周期契约（P2-8）。
//
// 缺陷：Sidebar.tsx 的 itemRefs 只在 ref 回调里 set，从不在 else（el === null）分支 delete。
// Map 本身是 useRef，组件存活期间不会被回收，因此每次卸载再挂载一个导航按钮都会多留一个
// detached 元素（切页/抽屉断开重挂都会发生）。
//
// 为什么这里只做静态断言：React 的 ref 回调由 react-dom 在提交阶段调用，node 契约测试没有
// DOM 与渲染器，无法真的"卸载再挂载 20 次"去读 Map.size。能静态判定的是**形状**：
// ref 回调必须成对 set/delete，且 delete 与 set 用同一个 key。行为级判据留给浏览器冒烟：
//   1) 在 Chromium 打开应用，用 DevTools 选择器把 Sidebar 的 `.nav-item` 记录为 detached
//      节点计数（Performance.monitor / Memory 快照均可）；
//   2) 通过 hash 路由切换 20 次页面（并开关一次移动抽屉），强制重挂；
//   3) 断言 detached `.nav-item` 计数为 0（修复前每切一次至少 +1）；
//   4) 若在 CI 里做，可在 smoke_batch5_a11y.mjs 的切页循环后取 `performance.memory`
//      不足以判定，建议用 CDP `HeapProfiler.takeHeapSnapshot` 过滤 detached HTMLElement。
//
// 运行：node web/test_sidebar_refs.mjs

import { readFileSync } from "node:fs";
import { fileURLToPath } from "node:url";

const strSource = readFileSync(
  fileURLToPath(new URL("./src/components/Sidebar.tsx", import.meta.url)),
  "utf8",
);

let nFailed = 0;
const check = (bCond, strWhat) => {
  if (bCond) {
    console.log(`  ok  ${strWhat}`);
  } else {
    nFailed += 1;
    console.log(`FAIL  ${strWhat}`);
  }
};

console.log("P2-8：导航项 ref 回调必须成对维护 Map（否则卸载后留下 detached 按钮）");

// 回调体内必须同时出现 set 与 delete，且 delete 用的是同一个 key —— 只匹配单个词会被
// 注释或别的变量误导，故按"同一个 ref 回调块"跨行匹配。
const reRefCallback = /ref=\{\(el\)\s*=>\s*\{([\s\S]*?)\}\}/;
const optMatch = reRefCallback.exec(strSource);
check(optMatch !== null, "能在 Sidebar.tsx 里定位 ref 回调");
const strCallback = optMatch?.[1] ?? "";

check(/if\s*\(el\s*!==\s*null\)\s*itemRefs\.current\.set\(item\.key,\s*el\);/.test(strCallback),
      "仍有 el !== null 的 set 分支（挂载时登记按钮）");
check(/else\s+itemRefs\.current\.delete\(item\.key\);/.test(strCallback) ||
      /itemRefs\.current\.delete\(item\.key\);/.test(strCallback),
      "else 分支 delete 同一个 key（卸载时移除，不泄漏 Map 条目）");

// 计数相等：将来新增第二个 ref 回调却忘记 delete 时，这条会先失败。
const vSets = strSource.match(/itemRefs\.current\.set\(/g) ?? [];
const vDeletes = strSource.match(/itemRefs\.current\.delete\(/g) ?? [];
check(vSets.length === 1 && vDeletes.length === 1,
      `set/delete 成对且各一处（实际 set=${vSets.length}、delete=${vDeletes.length}）`);

// 2026-12 平台原生重设计（SPEC_P5 改动 3）：
// 旧世界有一个独立的滑动胶囊元素 .nav-indicator，靠 itemRefs.get(active) 读几何量定位；
// 新世界按 macOS 规格删掉了该元素与全部测量逻辑，选中态由 .nav-item.active 自身承载。
// 因此这里改为断言"选中态确实落在导航项自己身上"，并反向保证没有把指示器偷偷加回来。
check(!/nav-indicator/.test(strSource),
      "已无 .nav-indicator 外部指示器（选中态不再依赖独立测量元素）");
check(!/itemRefs\.current\.get\(/.test(strSource),
      "已无 itemRefs.current.get(...) 测量读取（定位逻辑随指示器一并移除）");
check(/className=\{`nav-item\$\{active === item\.key \? " active" : ""\}`\}/.test(strSource),
      ".nav-item.active 由导航项自身承载选中（不依赖外部指示器）");
check(/aria-current=\{active === item\.key \? "page" : undefined\}/.test(strSource),
      "选中项同时给出 aria-current=page（视觉与语义同一来源）");

console.log(nFailed === 0 ? "\n全部通过" : `\n存在失败：${nFailed} 项`);
process.exit(nFailed === 0 ? 0 : 1);
