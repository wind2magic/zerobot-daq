// 项目权限判定契约（auth/permissions.ts + Users.tsx 授权编辑表对账）。
//
//   - canDo：admin 旁路全部六类动作；非 admin 逐权限放行/拒绝；
//   - kProjectActions 与 kPermissionLabels 键集一致（新增动作两处必须同步）；
//   - Users.tsx 的 kGrantLabels 键集与 kProjectActions 完全一致（历史上这里
//     有一份手抄重复表，靠本测试防再次漂移）。
// 运行：node web/test_permissions.mjs

import { strict as assert } from "node:assert";
import { createRequire } from "node:module";
import { readFileSync } from "node:fs";
import { join } from "node:path";
import { fileURLToPath } from "node:url";
import vm from "node:vm";

const kRoot = fileURLToPath(new URL(".", import.meta.url));
const require = createRequire(import.meta.url);
const ts = require("typescript");

let nFailed = 0;
const check = (bCond, strWhat) => {
  if (bCond) console.log(`  ok  ${strWhat}`);
  else { nFailed += 1; console.error(`FAIL ${strWhat}`); }
};

// permissions.ts / Users.tsx 都是纯 TS（后者仅类型导入 react 命名空间之外的部分），
// 转成 CJS 在桩上下文里执行即可读取导出。
const loadModule = (strFile, jsRequire) => {
  const strSource = readFileSync(join(kRoot, "src", strFile), "utf8");
  const strCompiled = ts.transpileModule(strSource, {
    compilerOptions: {
      module: ts.ModuleKind.CommonJS,
      target: ts.ScriptTarget.ES2022,
      jsx: ts.JsxEmit.ReactJSX,
    },
  }).outputText;
  const module = { exports: {} };
  vm.runInNewContext(strCompiled, {
    module, exports: module.exports, require: jsRequire, Date, console,
  }, { filename: strFile });
  return module.exports;
};

const jsx = { jsx: () => ({}), jsxs: () => ({}), Fragment: "fragment" };
const reactStub = {
  useState: () => [null, () => {}], useRef: () => ({ current: null }),
  useMemo: (fn) => fn(), useCallback: (fn) => fn, useEffect: () => {},
};
// Users.tsx 的运行时依赖全部替换成空桩：这里只读它的导出常量，不渲染组件。
const stubRequire = (name) => {
  if (name === "react") return reactStub;
  if (name === "react/jsx-runtime") return jsx;
  if (name.includes("auth/permissions")) return loadModule("auth/permissions.ts", stubRequire);
  return new Proxy(function () {}, { get: () => () => ({}) });
};

const permissions = loadModule("auth/permissions.ts", stubRequire);
const { canDo, kProjectActions, kPermissionLabels } = permissions;
const usersMod = loadModule("pages/Users.tsx", stubRequire);

// ---- canDo 语义 -------------------------------------------------------------
{
  console.log("canDo：admin 旁路，非 admin 按持有权限判定");
  const probeAdmin = { isAdmin: true, hasPermission: () => false };
  check(kProjectActions.every((strAction) => canDo(probeAdmin, strAction) === true),
        "admin 对全部动作放行（即使 hasPermission 全否）");
  const probeUser = { isAdmin: false, hasPermission: (str) => str === "quality.review" };
  check(canDo(probeUser, "quality.review") === true, "持有权限的动作放行");
  check(kProjectActions.filter((str) => str !== "quality.review")
        .every((strAction) => canDo(probeUser, strAction) === false),
        "未持有的动作全部拒绝");
}

// ---- 键集对账 ----------------------------------------------------------------
{
  console.log("权限键集：三处表必须一致");
  const vActions = [...kProjectActions].sort();
  const vLabels = Object.keys(kPermissionLabels).sort();
  check(JSON.stringify(vActions) === JSON.stringify(vLabels),
        "kPermissionLabels 键集 == kProjectActions（新增动作必须两处同步）");
  check(kProjectActions.every((strAction) => typeof kPermissionLabels[strAction] === "string"
        && kPermissionLabels[strAction].length > 0),
        "每个动作都有非空显示文案");
  const vGrants = Object.keys(usersMod.kGrantLabels).sort();
  check(JSON.stringify(vGrants) === JSON.stringify(vActions),
        "Users.tsx 授权编辑表键集 == kProjectActions（手抄重复表防漂移）");
  check(usersMod.kGrantLabels !== undefined && kProjectActions.every((strAction) =>
        typeof usersMod.kGrantLabels[strAction] === "string"),
        "管理台每个动作都有完整中文名");
}

if (nFailed > 0) {
  console.error(`权限判定契约：${nFailed} 项失败`);
  process.exit(1);
}
console.log("权限判定契约全部通过");
