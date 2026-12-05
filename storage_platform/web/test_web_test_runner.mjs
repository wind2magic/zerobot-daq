// 并行测试运行器契约（P2-12）。
//
// scripts/run_web_tests.mjs 取代了 `node a.mjs && node b.mjs && …` 的串行链。运行器
// 本身是测试基础设施，错的时候必须能被自己的套件发现：
//   - 有文件失败时退出码非零，且失败清单里点名该文件（不能只看"最后一个文件"）；
//   - 多个 worker 并行时，聚合结果计数正确、顺序无关；
//   - 非 1 的退出码原样传递（fixture 用 3，证明不是把任何非零都当 1 或吞掉）；
//   - 全部通过时退出 0；--jobs 1 退化为串行且输出如实说明。
//
// 为什么用夹具而不是驱动真实契约测试：真实用例要跑 20s，且无法在不修改它们的前提下
// 制造失败；运行器的判据是"退出码 + 清单 + 输出形状"，夹具足够且判别性明确。
//
// 运行：node web/test_web_test_runner.mjs
// 判别性自证：
//   1) 把运行器的聚合退出码改成恒 0 → "失败时退出码非零"失败；
//   2) 删掉失败清单 → "点名失败文件"失败；
//   3) 把并行 worker 数改成 1 → "--jobs 2 使用两个 worker"失败。

import { spawnSync } from "node:child_process";
import { fileURLToPath } from "node:url";

const kRoot = fileURLToPath(new URL(".", import.meta.url));
const kRunner = process.env.SP_WEB_RUNNER_BIN || fileURLToPath(new URL("../scripts/run_web_tests.mjs", import.meta.url));
const kPass = "test_fixtures/runner_pass.mjs";
const kFail = "test_fixtures/runner_fail.mjs";

let nFailed = 0;
const check = (bCond, strWhat) => {
  if (bCond) console.log(`  ok  ${strWhat}`);
  else {
    nFailed += 1;
    console.error(`FAIL ${strWhat}`);
  }
};

function runRunner(vArgs, nTimeout = 60_000) {
  const res = spawnSync(process.execPath, [kRunner, ...vArgs], {
    cwd: kRoot,
    encoding: "utf8",
    timeout: nTimeout,
  });
  return {
    nStatus: res.status,
    bSignal: res.signal,
    strOut: res.stdout ?? "",
    strErr: res.stderr ?? "",
  };
}

console.log("P2-12 运行器：并行跑通过 + 失败文件，聚合退出码与失败清单");
{
  const res = runRunner(["--jobs", "2", kPass, kFail]);
  check(res.nStatus === 1, `有失败文件时退出码为 1（实际 ${res.nStatus}，signal=${res.bSignal}）`);
  check(res.strOut.includes("2 个并行 worker"),
        "输出含并行 worker 数（--jobs 2）");
  check(res.strOut.includes(`PASS ${kPass}`), "通过的文件在结果里逐个列出");
  check(res.strOut.includes(`FAIL ${kFail}`), "失败文件在结果里点名");
  check(res.strOut.includes("失败清单（1 个）") && res.strOut.includes(`- ${kFail}（exit 3）`),
        "失败清单含文件名与原始退出码 3（非零码原样传递，不是只认 1）");
  check(res.strOut.includes("FAIL fixture 故意失败（退出码 3）"),
        "失败文件的输出被回放（stderr 也包含）");
  check(res.strOut.includes("聚合结果：PASS 1 / FAIL 1"),
        "聚合结果 PASS/FAIL 计数正确（顺序无关）");
  check(res.strOut.includes("覆盖率：未启用"),
        "覆盖率状态如实输出（未启用 + 评估结论指针，不伪造数字）");
}

console.log("P2-12 运行器：全部通过时退出 0");
{
  const res = runRunner(["--jobs", "2", kPass]);
  check(res.nStatus === 0, `全部通过时退出码为 0（实际 ${res.nStatus}）`);
  check(res.strOut.includes("聚合结果：PASS 1 / FAIL 0"), "聚合结果为 PASS 1 / FAIL 0");
  check(res.strOut.includes("全部通过"), "明确结论行存在");
}

console.log("P2-12 运行器：--jobs 1 退化为串行且如实说明");
{
  const res = runRunner(["--jobs", "1", kPass]);
  check(res.nStatus === 0, `串行模式退出 0（实际 ${res.nStatus}）`);
  check(res.strOut.includes("1 个 worker（串行）"), "输出说明当前是串行（不是静默降级）");
}

console.log("P2-12 运行器：父进程退出但孙进程持有管道时，仍按时判超时");
{
  const res = runRunner(["--jobs", "1", "--timeout", "0.1",
    "test_fixtures/runner_inherited_pipe.mjs"], 3000);
  check(res.nStatus === 1, `继承管道不阻塞运行器退出（实际 ${res.nStatus}）`);
  check(res.strOut.includes("FAIL test_fixtures/runner_inherited_pipe.mjs（超时"),
    "超时文件明确列为失败");
  check(res.strOut.includes("聚合结果：PASS 0 / FAIL 1"), "超时计入聚合失败");
}

console.log(nFailed === 0 ? "\n并行运行器契约全部通过" : `\n存在失败：${nFailed} 项`);
process.exit(nFailed === 0 ? 0 : 1);
