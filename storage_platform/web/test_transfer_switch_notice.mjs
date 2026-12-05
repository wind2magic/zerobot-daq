// 端点切换的可见提示与手动确认契约（P2-10）。
//
// 缺陷：App.tsx 的 `<TransferProvider key={`${endpoint}:${user.id}`}>` 在端点/账号切换时
// 整树重挂，TransferProvider 的卸载清理调用 manager.cancelAll()——在途上传/下载被静默
// 取消，用户看不到任何提示。
//
// 决策（钉在 App.tsx 的 TransferProvider 调用点）：切换端点/账号就应取消在途传输——
// 每个请求都绑定提交时的端点、用户与 CSRF，跨会话继续跑只会写向旧端点或被新会话拒绝；
// 但取消不允许静默：TransferProvider 通过 onActiveChange 把在途数上报给 Shell，设置
// 面板在端点确实改变且仍有在途作业时显示提示，并要求二次确认。
//
// 本用例覆盖两层：
//   1) 纯逻辑：switchGuard.endpointSwitchWarning 的提示条件与文案，用 esbuild 打包后
//      直接跑，无需浏览器；
//   2) 静态接线：App.tsx 的二次确认路径、TransferProvider 的上报与卸载复位，防止
//      "逻辑写了但没接上"（删掉任一接线即失败）。
//
// 运行：node web/test_transfer_switch_notice.mjs
// 判别性自证：
//   1) 把 App.tsx 的 `if (strSwitchWarning !== null && !bSwitchConfirm)` 删掉 → 二次确认
//      接线失败；
//   2) 把 endpointSwitchWarning 的 nActive 判断删掉 → "无在途不提示"失败；
//   3) 把 TransferProvider 的 refOnActiveChange.current?.(0) 删掉 → 卸载复位失败。

import { execFileSync } from "node:child_process";
import { mkdtempSync, readFileSync } from "node:fs";
import { tmpdir } from "node:os";
import { join } from "node:path";
import { pathToFileURL } from "node:url";

const strRoot = new URL(".", import.meta.url).pathname;
const strTemp = mkdtempSync(join(tmpdir(), "sp-switch-notice-"));
async function bundle(strSource) {
  const strOutput = join(strTemp, strSource + ".mjs");
  execFileSync(
    "node_modules/.bin/esbuild",
    [`src/transfers/${strSource}.ts`, "--bundle", "--format=esm", "--platform=node",
     `--outfile=${strOutput}`],
    { cwd: strRoot, stdio: "pipe" },
  );
  return import(pathToFileURL(strOutput).href);
}

let nFailed = 0;
const check = (bCond, strWhat) => {
  if (bCond) console.log(`  ok  ${strWhat}`);
  else {
    nFailed += 1;
    console.error(`FAIL ${strWhat}`);
  }
};
const checkEq = (jsActual, jsExpected, strWhat) =>
  check(jsActual === jsExpected, `${strWhat}（实际: ${JSON.stringify(jsActual)}）`);

const { endpointSwitchWarning } = await bundle("switchGuard");

console.log("P2-10 切换提示：仅在端点改变且有在途作业时出现");
{
  const strA = "https://storage-a.test";
  const strB = "https://storage-b.test";
  checkEq(endpointSwitchWarning(strA, strA, 3), null, "端点未改变（即使有在途）不提示");
  checkEq(endpointSwitchWarning(`  ${strA}  `, strA, 2), null, "仅空白差异不提示");
  checkEq(endpointSwitchWarning(strB, strA, 0), null, "端点改变但没有在途作业不提示");
  checkEq(endpointSwitchWarning(strB, strA, -2), null, "脏的负数在途数不提示");
  checkEq(endpointSwitchWarning(strB, strA, Number.NaN), null, "NaN 在途数不提示");
  const strOne = endpointSwitchWarning(strB, strA, 2);
  check(strOne !== null && strOne.includes("2 个") && strOne.includes("取消"),
        `两个在途作业：文案含数量与"取消"（${strOne ?? "null"}）`);
  check(strOne !== null && strOne.includes("临时文件"),
        "文案说明已上传分片/下载临时文件保留（用户知道可恢复）");
  check((endpointSwitchWarning(strB, strA, 1.9) ?? "").includes("1 个"),
        "小数在途数向下取整，不出现 1.9 个");
}

console.log("P2-10 接线：App.tsx 的决策注释与二次确认");
{
  const strApp = readFileSync(`${strRoot}/src/App.tsx`, "utf8");
  // key 语义保持不变：端点 + 用户是传输作业的身份边界。
  check(/<TransferProvider\s+key=\{`\$\{endpoint\}:\$\{session\.user\.id\}`\}/.test(strApp),
        "TransferProvider 仍以端点:用户为 key（切换即重挂）");
  check(/onActiveChange=\{setNTransferActive\}/.test(strApp) &&
        /const \[nTransferActive, setNTransferActive\] = useState\(0\)/.test(strApp),
        "Shell 经 onActiveChange 接收在途数并存入 state");
  // 注释规范禁止评审编号（P2-10 已删除）；这里改为钉住决策理由本身。
  check(/取消在途传输/.test(strApp) && /二次确认/.test(strApp) && /提示/.test(strApp),
        "App.tsx 注释保留决策理由（切换取消在途传输 + 可见提示 + 二次确认）");
  check(/endpointSwitchWarning\(endpointDraft, endpoint, nTransferActive\)/.test(strApp),
        "提示由纯函数按 draft/当前端点/在途数计算");
  check(/role="status"/.test(strApp) && /确认切换并取消传输/.test(strApp),
        "提示条可见（role=status）且确认按钮文案明确写出会取消传输");
  check(/if \(strSwitchWarning !== null && !bSwitchConfirm\) \{\s*setBSwitchConfirm\(true\);\s*return;/.test(strApp),
        "第一次点击只进入确认态、不切换（二次确认）");
  check(/setBSwitchConfirm\(false\);\s*\n\s*setShowSettings\(false\);/.test(strApp),
        "切换完成后复位确认态");
}

console.log("P2-10 接线：TransferProvider 上报在途数并在卸载时复位");
{
  const strProvider = readFileSync(`${strRoot}/src/transfers/TransferProvider.tsx`, "utf8");
  check(/onActiveChange\?: \(nActive: number\) => void/.test(strProvider),
        "Provider 暴露 onActiveChange 回调（父组件可读取在途数）");
  check(/refOnActiveChange\.current\?\.\(nActive\)/.test(strProvider),
        "在途作业数变化时上报父组件");
  check(/manager\.cancelAll\(\)[\s\S]{0,200}refOnActiveChange\.current\?\.\(0\)/.test(strProvider),
        "卸载清理 cancelAll 后把在途数复位为 0（避免旧数字残留到下一次挂载）");
  // 在途集合 = 未完成（PENDING/RUNNING/PAUSED）：暂停中的传输仍占着「有未完成传输」
  // 这个全局提示，否则暂停后徽标会消失、用户以为已结束。
  check(/nActive = vJobs\.filter\(\(job\) => \["PENDING", "RUNNING", "PAUSED"\]\.includes\(job\.strState\)\)\.length/.test(strProvider),
        "在途判定与作业状态机一致（PENDING/RUNNING/PAUSED）");
}

console.log(nFailed === 0 ? "\nP2-10 端点切换提示契约全部通过" : `\n存在失败：${nFailed} 项`);
process.exit(nFailed === 0 ? 0 : 1);
