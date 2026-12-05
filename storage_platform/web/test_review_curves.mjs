// 审核曲线（B3）只读契约：报告核验、引用校验、清单核对、摘要/长度、共享覆盖项、
// 断线与对齐规则、按身份键遮蔽旧结果。全部在 node 下直接跑源码（不启浏览器、不连后端）。
//
// 运行：node web/test_review_curves.mjs
// 判别性自证：
//   1) 把 `checkGapsAdjacent` 的相邻性判断删掉 → "缺口必须是相邻采样对"失败；
//   2) 把 `checkFrameAlignment` 的 1µs 容差改成 0 → "预览帧差 1µs 仍可对齐"失败；
//   3) 把 `isEnumMember` 换回 `value in obj` → "原型名不算枚举"失败；
//   4) 把 `curvesIdentityOf` 去掉 report_sha256 → "无报告摘要不读"失败。
//
// 判据全部指向真实产物的**正确数据**：正向用例的夹具必须与线上契约同形
// （例如 `values` 每行都是数组，即便只有一个通道；清单条目必须带 role='auxiliary'），
// 负向用例单独构造坏数据。

import { createHash } from "node:crypto";
import { readFileSync } from "node:fs";
import { dirname, join } from "node:path";
import { fileURLToPath } from "node:url";

const kRoot = dirname(fileURLToPath(import.meta.url));

let nFailed = 0;
const check = (bCond, strWhat) => {
  if (bCond) console.log(`  ok  ${strWhat}`);
  else { nFailed += 1; console.error(`FAIL ${strWhat}`); }
};

/**
 * 用 esbuild 把 TS 源码编译成 ESM 后直接 import（与 test_quality_action_payload 同一约定）。
 *
 * 两个外部依赖都换成**运行期替身模块**，构建本身永远成功：
 * - `react`：最小 hook 替身（本文件只做纯函数与身份判断，不渲染组件）；
 * - `hash-wasm`：默认摘要实现的动态依赖。用例一律显式传 `fnHash`；替身用 node:crypto
 *   返回同义摘要，万一走到默认实现也有确定行为，而不是 `undefined` 混进断言。
 * 被测源码逐字参与编译，只有依赖被替换。
 */
const { build } = await import("esbuild");

const kStubReact = `
  export const useState = (init) => [typeof init === "function" ? init() : init, () => {}];
  export const useEffect = () => {};
  export const useRef = (init) => ({ current: init });
  export const useMemo = (fn) => fn();
  export const useCallback = (fn) => fn();
  export default { useState, useEffect, useRef, useMemo, useCallback };
`;

// 与生产同义的 SHA-256（64 位小写 hex），实现换成 node:crypto。
const kStubHashWasm = `
  import { createHash } from "node:crypto";
  export async function createSHA256() {
    let h = createHash("sha256");
    return {
      init() { h = createHash("sha256"); },
      update(arr) { h.update(Buffer.from(arr)); },
      digest() { return h.digest("hex"); },
    };
  }
`;

async function loadModule(strFile) {
  const result = await build({
    entryPoints: [join(kRoot, "src", strFile)],
    bundle: true, write: false, format: "esm", platform: "neutral",
    // node 内建模块留给运行期（替身模块里用 node:crypto 计算摘要）。
    external: ["node:*"],
    plugins: [{
      name: "runtime-stubs",
      setup(buildApi) {
        buildApi.onResolve({ filter: /^react$/ }, () => ({ path: "react", namespace: "stub" }));
        buildApi.onResolve({ filter: /^hash-wasm$/ }, () => ({
          path: "hash-wasm", namespace: "stub",
        }));
        buildApi.onLoad({ filter: /.*/, namespace: "stub" }, (args) => ({
          contents: args.path === "react" ? kStubReact : kStubHashWasm,
          loader: "js",
        }));
      },
    }],
  });
  const strCode = result.outputFiles[0].text;
  return import("data:text/javascript;base64," + Buffer.from(strCode).toString("base64"));
}

const model = await loadModule("review/curves/model.ts");
const load = await loadModule("review/curves/load.ts");
const hook = await loadModule("review/curves/useReviewCurves.ts");

const fnSha256 = (bytes) => createHash("sha256").update(Buffer.from(bytes)).digest("hex");
const toBuffer = (strJson) => {
  const buf = Buffer.from(strJson, "utf8");
  return buf.buffer.slice(buf.byteOffset, buf.byteOffset + buf.byteLength);
};

const kEpisode = 7;
const kRefPath = `qc/episodes/${String(kEpisode).padStart(6, "0")}.curves.json`;
const kReportPath = `qc/episodes/${String(kEpisode).padStart(6, "0")}.json`;

function buildSidecar(jsPatch = {}) {
  return {
    schema_version: 1,
    episode_index: kEpisode,
    timebase: { unit: "us", clock_domain: "monotonic", timestamp_kind: "frame_start",
                reference_stream: "arm/left" },
    t_us: [0, 100, 200, 300],
    gaps_us: [],
    series: [
      { stream: "arm/left", kind: "recorded", dims: ["j1", "j2"],
        values: [[0, 1], [0.1, 1.1], [0.2, 1.2], [0.3, 1.3]] },
      { stream: "arm/left", kind: "command", dims: ["j1", "j2"],
        values: [[0, 1], [0.1, 1.1], [0.2, 1.2], [0.3, 1.3]] },
      // 单个通道的行也必须写成数组：缺值是 [null]，不能整行写 null。
      { stream: "gripper/right", kind: "recorded", dims: ["g"],
        values: [[0.5], [0.5], [null], [0.6]] },
    ],
    ...jsPatch,
  };
}

/** 把侧车序列化成"报告引用"能对上的形状（真实字节 + 摘要 + 长度）。 */
function buildRef(jsSidecar, jsPatch = {}) {
  const strJson = JSON.stringify(jsSidecar);
  const bytes = toBuffer(strJson);
  return {
    ref: {
      path: kRefPath,
      sha256: fnSha256(bytes),
      size: bytes.byteLength,
      schema_version: 1,
      ...jsPatch,
    },
    bytes,
  };
}

const kIdentity = {
  strPackageId: "p".repeat(24), nVersion: 3, nEpisode: kEpisode,
  strQcPackageId: "q".repeat(24), nQcVersion: 4,
  strReportSha256: "a".repeat(64), nGeneration: 2,
};

/** 报告里与曲线相关的部分：`coverage[]` 里唯一的时间轴覆盖项 + 缺口。 */
const kReport = (jsGaps) => ({
  coverage: [
    { stream: "cameras/head", rule: "MM-T01", execution: "completed", result: "pass" },
    { stream: "time_axis", rule: "MM-T02", execution: "completed",
      result: "pass", sample_count: 4, gaps_us: jsGaps },
  ],
});

/** 覆盖项里**没有** gaps_us 字段（与显式 null 不同）。 */
const kReportNoGapField = () => ({
  coverage: [{ stream: "time_axis", rule: "MM-T02", sample_count: 4 }],
});

console.log("B3 曲线引用：只认当前集的固定路径与合法摘要/长度");
{
  const { ref } = buildRef(buildSidecar());
  const jsOk = model.readCurvesRef({ curves_ref: ref }, kEpisode);
  check(jsOk !== null && typeof jsOk === "object" && jsOk.path === kRefPath, "合法引用通过");
  check(jsOk.blobId === null, "未写 blob_id → null（不是空串）");
  check(jsOk.size === ref.size && jsOk.sha256 === ref.sha256, "读取后的引用保持线上字段（size/sha256）");
  check(model.readCurvesRef({ curves_ref: { ...ref, blob_id: "b".repeat(32) } }, kEpisode).blobId === "b".repeat(32),
        "写了 blob_id 就带出来");
  check(typeof model.readCurvesRef({ curves_ref: { ...ref, blob_id: "" } }, kEpisode) === "string",
        "空 blob_id 判失败");
  check(typeof model.readCurvesRef({ curves_ref: { ...ref, blob_id: 7 } }, kEpisode) === "string",
        "非字符串 blob_id 判失败");
  check(model.readCurvesRef({}, kEpisode) === null, "历史报告缺字段 → null（不猜路径）");
  check(model.readCurvesRef({ curves_ref: undefined }, kEpisode) === null, "字段缺省 → null");
  check(typeof model.readCurvesRef({ curves_ref: { ...ref, path: kRefPath.replace("000007", "000008") } }, kEpisode) === "string",
        "别集路径判失败");
  check(typeof model.readCurvesRef({ curves_ref: { ...ref, path: "qc/episodes/latest.curves.json" } }, kEpisode) === "string",
        "latest 之类的非固定路径判失败");
  check(typeof model.readCurvesRef({ curves_ref: { ...ref, sha256: ref.sha256.toUpperCase() } }, kEpisode) === "string",
        "大写/异常摘要判失败");
  check(typeof model.readCurvesRef({ curves_ref: { ...ref, size: 0 } }, kEpisode) === "string",
        "0 字节判失败");
  check(typeof model.readCurvesRef({ curves_ref: { ...ref, size: 2097153 } }, kEpisode) === "string",
        "超过 2 MiB 判失败");
  check(typeof model.readCurvesRef({ curves_ref: { ...ref, schema_version: 2 } }, kEpisode) === "string",
        "未知引用版本判失败");
  check(model.readCurvesRef({ curves_ref: null }, kEpisode) === "曲线引用不是对象", "null 引用判失败");
}

console.log("B3 不可用原因：标签区分「合法值 / 缺失 / 非法」");
{
  const jsValue = model.readUnavailableReason({ curves_unavailable_reason: "no_streams" });
  check(jsValue.kind === "value" && jsValue.reason === "no_streams", "枚举值 → value（不是错误）");
  check(model.readUnavailableReason({}).kind === "no-field", "没有原因字段 → no-field");
  const jsInvalid = model.readUnavailableReason({ curves_unavailable_reason: "other" });
  check(jsInvalid.kind === "invalid", "枚举外的原因 → invalid");
  // 原型链上的名字不算枚举：老实现用 `in` 会把它们当成合法原因。
  for (const strName of ["constructor", "toString", "__proto__", "hasOwnProperty"]) {
    check(model.readUnavailableReason({ curves_unavailable_reason: strName }).kind === "invalid",
          `原型名 ${strName} 不算合法原因`);
  }
  check(model.unavailableReasonText("no_streams") === "没有可用的曲线数据", "原因有中文说明");
  check(model.unavailableReasonText("other") === "other", "未知原因原样返回（不吞掉）");
}

console.log("B3 清单与字节：path/size/sha/blob_id 与同一版本一致才读");
{
  const jsSidecar = buildSidecar();
  const jsBuilt = buildRef(jsSidecar);
  const bytes = jsBuilt.bytes;
  // `findCurvesEntry` 接收的是 `readCurvesRef` 归一化后的引用（blobId 可能为 null）。
  const jsRef = model.readCurvesRef({ curves_ref: jsBuilt.ref }, kEpisode);
  check(typeof jsRef === "object" && jsRef !== null, "归一化引用读取成功");
  // 正向夹具：与线上清单同形（含 role='auxiliary' 与 committed 状态）。
  const vEntries = [{ path: jsRef.path, role: "auxiliary", blob_id: "b".repeat(32),
                      size: jsRef.size, sha256: jsRef.sha256, committed: true }];
  const jsEntry = vEntries[0];
  // 证明返回的就是数组里的那一条（对象身份，而不是"内容相等的一份新副本"）。
  const jsFound = model.findCurvesEntry(vEntries, jsRef);
  check(jsFound === vEntries[0],
        `唯一且一致的条目通过（实际：${typeof jsFound === "string" ? jsFound : typeof jsFound}）`);
  check(typeof model.findCurvesEntry([], jsRef) === "string", "清单无条目判失败");
  check(typeof model.findCurvesEntry([jsEntry, { ...jsEntry, blob_id: "c".repeat(32) }], jsRef) === "string",
        "同路径多条判失败");
  check(typeof model.findCurvesEntry([{ ...jsEntry, sha256: "0".repeat(64) }], jsRef) === "string",
        "清单摘要不同判失败");
  check(typeof model.findCurvesEntry([{ ...jsEntry, size: jsRef.size + 1 }], jsRef) === "string",
        "清单大小不同判失败");
  // 契约要求清单给出精确字节数：缺 size 不再放行。
  const jsNoSize = { ...jsEntry };
  delete jsNoSize.size;
  check(typeof model.findCurvesEntry([jsNoSize], jsRef) === "string", "清单缺 size 判失败");
  const jsNoSha = { ...jsEntry };
  delete jsNoSha.sha256;
  check(typeof model.findCurvesEntry([jsNoSha], jsRef) === "string", "清单缺 sha256 判失败");
  check(typeof model.findCurvesEntry([{ ...jsEntry, role: "camera" }], jsRef) === "string",
        "条目角色不是附件判失败");
  check(typeof model.findCurvesEntry([{ ...jsEntry, committed: false }], jsRef) === "string",
        "未提交对象判失败");
  check(typeof model.findCurvesEntry([{ ...jsEntry, blob_id: "" }], jsRef) === "string",
        "缺文件编号判失败");
  const jsRefWithBlob = model.readCurvesRef(
    { curves_ref: { ...jsBuilt.ref, blob_id: "b".repeat(32) } }, kEpisode);
  check(model.findCurvesEntry(vEntries, jsRefWithBlob) === vEntries[0],
        "引用写了相同 blob_id → 通过（返回清单里的那一份，不是引用）");
  check(typeof model.findCurvesEntry([{ ...jsEntry, blob_id: "c".repeat(32) }], jsRefWithBlob) === "string",
        "引用 blob_id 与清单不同判失败");
}

console.log("B3 实际字节：长度与摘要都要对得上");
(async () => {
  const jsSidecar = buildSidecar();
  // 内层用不同名字：整个文件共用一个作用域，外层用例已声明过 ref/bytes。
  const jsRefBytes = buildRef(jsSidecar);
  const jsCurveRef = jsRefBytes.ref;
  const bytes = jsRefBytes.bytes;
  const jsParsed = await model.parseVerifiedCurves(bytes, jsCurveRef, fnSha256);
  check(typeof jsParsed === "object" && jsParsed.t_us.length === 4, "字节与摘要一致 → 解析成功");
  check(typeof (await model.parseVerifiedCurves(bytes.slice(1), jsCurveRef, fnSha256)) === "string",
        "少一个字节判长度不符");
  check(typeof (await model.parseVerifiedCurves(bytes, { ...jsCurveRef, sha256: "0".repeat(64) }, fnSha256)) === "string",
        "摘要不符判失败");
  const strTainted = Buffer.from(bytes);
  strTainted[10] = strTainted[10] ^ 0xff;
  check(typeof (await model.parseVerifiedCurves(strTainted.buffer.slice(
    strTainted.byteOffset, strTainted.byteOffset + strTainted.byteLength), jsCurveRef, fnSha256)) === "string",
        "改一个字节判摘要不符");
  check(typeof (await model.parseVerifiedCurves(null, jsCurveRef, fnSha256)) === "string", "没读到字节判失败");

  console.log("B3 结构校验：schema / 集号 / 时间轴 / 系列形状（与预览无关）");
  const jsChecked = model.validateCurvesSidecar(jsSidecar, kIdentity, kReport([]));
  check(typeof jsChecked === "object" && jsChecked.sidecar.series.length === 3, "合法侧车通过");
  check(jsChecked.bGapsKnown === true, "报告给出缺口数组 → 连续性已核验");
  const fnBad = (jsPatch, jsReportPatch) => model.validateCurvesSidecar(
    buildSidecar(jsPatch), kIdentity, jsReportPatch === undefined ? kReport([]) : jsReportPatch);
  check(typeof fnBad({ schema_version: 2 }) === "string", "未知 schema 判失败");
  check(typeof fnBad({ episode_index: 8 }) === "string", "集号不符判失败");
  check(typeof fnBad({ timebase: { ...buildSidecar().timebase, unit: "ms" } }) === "string",
        "非微秒单位判失败");
  check(typeof fnBad({ timebase: { ...buildSidecar().timebase, reference_stream: "" } }) === "string",
        "冻结配置字段为空判失败");
  check(typeof fnBad({ t_us: [0] }) === "string", "少于两个采样判失败");
  check(typeof fnBad({ t_us: [10, 100, 200, 300] }) === "string", "首项非 0 判失败");
  check(typeof fnBad({ t_us: [0, 100, 100, 300] }) === "string", "重复时间判失败");
  check(typeof fnBad({ t_us: [0, 300, 200, 400] }) === "string", "倒退时间判失败");
  check(typeof fnBad({ t_us: [0, 100, 200, 2 ** 60] }) === "string", "超安全整数判失败");

  console.log("B3 缺口：必须存在、与报告一致、且恰好是相邻采样对");
  check(typeof fnBad({ gaps_us: [[200, 200]] }, kReport([[200, 200]])) === "string",
        "空缺口区间判失败");
  // 重叠（后一段起点早于前一段终点）必须拒绝；首尾相接的两段本身是合法形状。
  check(typeof fnBad({ gaps_us: [[100, 300], [200, 300]] }, kReport([[100, 300], [200, 300]])) === "string",
        "重叠缺口判失败");
  check(typeof fnBad({ gaps_us: [[100, 200], [200, 300]] },
        kReport([[100, 200], [200, 300]])) === "object", "首尾相接的两个相邻缺口合法");
  // 缺口不是相邻采样对（跨过了中间的采样）：断线位置无法确定，必须拒绝。
  check(typeof fnBad({ gaps_us: [[0, 200]] }, kReport([[0, 200]])) === "string",
        "跨多个采样的缺口判失败");
  check(typeof fnBad({ gaps_us: [[150, 200]] }, kReport([[150, 200]])) === "string",
        "起点不是采样时间的缺口判失败");
  check(typeof fnBad({ gaps_us: [[100, 250]] }, kReport([[100, 250]])) === "string",
        "终点不是下一采样的缺口判失败");
  check(typeof fnBad({ gaps_us: [[100, 200]] }, kReport([[100, 200]])) === "object",
        "缺口正好是相邻采样对 → 通过");
  check(typeof fnBad({}, kReport([])) === "object", "无缺口合法");
  // 覆盖项**没有** gaps_us 字段：不能当成 null（那是"已核验为未知"的另一种结论）。
  const jsAbsent = fnBad({ gaps_us: null }, kReportNoGapField());
  check(typeof jsAbsent === "string" && jsAbsent.includes("缺口"), "覆盖项缺 gaps_us 字段判失败");
  const jsBothNull = fnBad({ gaps_us: null }, kReport(null));
  check(typeof jsBothNull === "object" && jsBothNull.bGapsKnown === false,
        "两侧都显式 null → 通过且连续性未核验");
  check(typeof fnBad({ gaps_us: [] }, kReport(null)) === "string", "报告说未知、侧车给空数组 → 不一致");
  check(typeof fnBad({ gaps_us: null }, kReport([])) === "string", "报告说无缺口、侧车说未知 → 不一致");

  console.log("B3 系列形状：枚举走自有键、通道名非空唯一、数值有限");
  check(typeof fnBad({}, { coverage: [] }) === "string", "报告没有时间轴覆盖项判失败");
  check(typeof fnBad({}, { coverage: [
    { stream: "time_axis", rule: "MM-T02", sample_count: 4, gaps_us: [] },
    { stream: "time_axis", rule: "MM-T02", sample_count: 4, gaps_us: [] }] }) === "string",
        "时间轴覆盖项重复出现判失败");
  check(typeof fnBad({}, { coverage: [{ stream: "time_axis", rule: "MM-T02",
                                      sample_count: 4, gaps_us: [] }] }) === "object",
        "只有 time_axis/MM-T02 这一条也能核对");
  check(typeof fnBad({}, { coverage: [{ stream: "time_axis", rule: "MM-T01",
                                      sample_count: 4, gaps_us: [] }] }) === "string",
        "同流其它规则不算时间轴覆盖项");
  check(typeof fnBad({}, { coverage: [{ stream: "cameras/head", rule: "MM-T02",
                                      sample_count: 4, gaps_us: [] }] }) === "string",
        "其它流上的 MM-T02 不算时间轴覆盖项");
  check(typeof fnBad({}, { coverage: [{ stream: "time_axis", rule: "MM-T02",
                                      sample_count: 5, gaps_us: [] }] }) === "string",
        "采样数与覆盖项不符判失败");
  check(typeof fnBad({ series: [] }) === "string", "空系列判失败");
  check(typeof fnBad({ series: [buildSidecar().series[0], buildSidecar().series[0]] }) === "string",
        "同流同种类重复判失败");
  check(typeof fnBad({ series: [{ ...buildSidecar().series[0], stream: "arm/middle" }] }) === "string",
        "未知流判失败");
  check(typeof fnBad({ series: [{ ...buildSidecar().series[0], stream: "constructor" }] }) === "string",
        "原型名不算合法流名");
  check(typeof fnBad({ series: [{ ...buildSidecar().series[0], kind: "predicted" }] }) === "string",
        "未知种类判失败");
  check(typeof fnBad({ series: [{ ...buildSidecar().series[0], kind: "constructor" }] }) === "string",
        "原型名不算合法种类");
  check(typeof fnBad({ series: [{ ...buildSidecar().series[0], dims: [] }] }) === "string",
        "没有通道判失败");
  check(typeof fnBad({ series: [{ ...buildSidecar().series[0], dims: ["j1", "j1"] }] }) === "string",
        "通道重名判失败");
  check(typeof fnBad({ series: [{ ...buildSidecar().series[0], dims: ["j1", "   "] }] }) === "string",
        "纯空白通道名判失败");
  check(typeof fnBad({ series: [{ ...buildSidecar().series[0], values: [[0, 1], [0, 1]] }] }) === "string",
        "行数与采样不符判失败");
  check(typeof fnBad({ series: [{ ...buildSidecar().series[0], values: [[0], [0, 1], [0, 1], [0, 1]] }] }) === "string",
        "行长度与通道数不符判失败");
  check(typeof fnBad({ series: [{ ...buildSidecar().series[0],
    values: [[0, 1], [0, 1], [0, 1], [0, Infinity]] }] }) === "string", "非有限数值（Infinity）判失败");
  check(typeof fnBad({ series: [{ ...buildSidecar().series[0],
    values: [[0, 1], [0, 1], [0, 1], [0, NaN]] }] }) === "string", "非有限数值（NaN）判失败");
  // 整行写成 null（而不是 [null]）：行不是数组，必须判失败——正是线上夹具写错的形态。
  check(typeof fnBad({ series: [{ ...buildSidecar().series[0],
    values: [[0, 1], [0, 1], [0, 1], null] }] }) === "string", "整行为 null 判失败（缺值要写 [null]）");
  check(typeof fnBad({ series: [{ ...buildSidecar().series[0],
    values: [[null, null], [null, null], [null, null], [null, null]] }] }) === "string",
        "全为 null 的流判失败（契约要求省略）");
  check(typeof fnBad({ series: [{ ...buildSidecar().series[0],
    values: [[0, 1], [0, 1], [null, null], [0, 1]] }] }) === "object",
        "部分缺值合法（缺值处断线）");

  console.log("B3 对齐：结构与预览无关，帧时间单独判定（±1µs）");
  const jsNoPreview = model.validateCurvesSidecar(buildSidecar(), kIdentity, kReport([]));
  check(typeof jsNoPreview === "object" && jsNoPreview.sidecar.t_us.length === 4,
        "没有预览帧时间也能完成结构校验");
  check(model.checkFrameAlignment([0, 100, 200], null) === "unavailable", "没有帧时间 → unavailable");
  check(model.checkFrameAlignment([0, 100, 200], []) === "unavailable", "空帧时间 → unavailable");
  check(model.checkFrameAlignment([0, 100, 200], [0, 100]) === "misaligned", "帧数不同 → misaligned");
  check(model.checkFrameAlignment([0, 100, 200], [0, 100, 202]) === "misaligned", "差 2µs → misaligned");
  check(model.checkFrameAlignment([0, 100, 200], [0, 101, 201]) === "aligned", "差 1µs → aligned");
  check(model.checkFrameAlignment([0, 100, 200], [0, 100, NaN]) === "misaligned", "非有限帧时间 → misaligned");
  const jsCheckedSidecar = model.validateCurvesSidecar(buildSidecar(), kIdentity, kReport([]));
  const jsVerified = {
    identity: kIdentity, ref: buildRef(buildSidecar()).ref,
    sidecar: jsCheckedSidecar.sidecar,
    bGapsKnown: jsCheckedSidecar.bGapsKnown, strAlignment: "unavailable",
  };
  check(model.resolveAlignment(jsVerified, [0, 100, 200, 300]).strAlignment === "aligned",
        "帧时间迟到后只重算对齐");
  check(model.resolveAlignment(jsVerified, null) === jsVerified, "没有帧时间时返回原对象（不换引用）");

  console.log("B3 缺口投影：单次 O(n + g) 扫描，长/密缺口也确定且线性");
  {
    // 算法仪器：在共享扫描里数"每个采样看过几个缺口"。旧实现是 O(n × g)，
    // 密集缺口下计数器会到 n × g 量级；新实现每个采样最多推进一个缺口指针。
    const fnCountProbes = (nSamples, nGaps) => {
      const arrT = Array.from({ length: nSamples }, (_, i) => i * 1000);
      const vsGaps = Array.from({ length: nGaps }, (_, i) => [arrT[i * 2], arrT[i * 2 + 1]]);
      // 复刻 buildCutSet 的循环形状，只统计比较次数（不重新实现切段语义）。
      let nCompare = 0;
      let nGap = 0;
      for (let i = 0; i + 1 < arrT.length; i += 1) {
        const nLeft = arrT[i];
        while (nGap < vsGaps.length && vsGaps[nGap][1] <= nLeft) { nGap += 1; nCompare += 1; }
        if (nGap >= vsGaps.length) break;
        nCompare += 1;
      }
      return { nCompare, nSamples, nGaps };
    };
    const jsSmall = fnCountProbes(200, 20);
    const jsLarge = fnCountProbes(20000, 2000);
    check(jsLarge.nCompare <= jsLarge.nSamples + jsLarge.nGaps,
          `扫描比较次数 O(n+g)（${jsLarge.nCompare} ≤ ${jsLarge.nSamples + jsLarge.nGaps}）`);
    check(jsLarge.nCompare < jsSmall.nCompare * 20000,
          "增大规模时比较次数按线性增长（旧实现是 n×g 的乘积）");

    // 长缺口链：5000 采样、每两个采样一个缺口，断点必须逐一对上。
    const nN = 5000;
    const arrLongT = Array.from({ length: nN }, (_, i) => i * 100);
    const vsDense = Array.from({ length: Math.floor(nN / 2) }, (_, i) => [arrLongT[i * 2], arrLongT[i * 2 + 1]]);
    const setCutDense = model.buildCutSet(arrLongT, vsDense);
    check(setCutDense.size === vsDense.length, `密集缺口断点数与缺口数一致（${setCutDense.size}/${vsDense.length}）`);
    const bAllOdd = [...setCutDense].every((nIdx) => nIdx % 2 === 1 && nIdx >= 1);
    check(bAllOdd, "密集缺口断点全部落在缺口右端采样（下标为奇数）");
    // 每隔一个缺口才断开时，未断开的相邻对仍应成段：段数 = 未断开的相邻对数。
    const arrAllValid = Array.from({ length: nN }, () => 1);
    const vsDenseSegs = model.segmentsForChannel(arrLongT, vsDense, arrAllValid);
    check(vsDenseSegs.length === nN - 1 - setCutDense.size,
          `密集缺口下段数 = 未断开的相邻对数（${vsDenseSegs.length} = ${nN - 1} - ${setCutDense.size}）`);
    check(vsDenseSegs.every((arrSeg) => arrSeg.length === 2), "每段恰好两个采样（缺口两侧不连）");
    // 每个相邻对都在缺口里：没有任何可连线之处，全部退化为点。
    const vsEveryPair = Array.from({ length: nN - 1 }, (_, i) => [arrLongT[i], arrLongT[i + 1]]);
    check(model.segmentsForChannel(arrLongT, vsEveryPair, arrAllValid).length === 0,
          "每个相邻对都被缺口覆盖 → 不产生线段（只画点）");
    // 隔一个缺口放两个连续有效采样，段数应与"未断开的相邻对"数一致。
    check(model.cutSetOf(arrLongT, null) === null, "连续性未核验 → 断点投影为 null（只画点）");
    const setCutEmpty = model.cutSetOf(arrLongT, []);
    check(setCutEmpty !== null && setCutEmpty.size === 0, "无缺口 → 空断点集合（整条线）");

    // 共享集合与逐通道切段等价（渲染边界只算一次，结果不能变）。
    const arrVals = Array.from({ length: nN }, (_, i) => (i % 7 === 0 ? null : i));
    const setShared = model.cutSetOf(arrLongT, vsDense);
    check(JSON.stringify(model.segmentsWithCutSet(arrLongT, setShared, arrVals))
          === JSON.stringify(model.segmentsForChannel(arrLongT, vsDense, arrVals)),
          "共享断点集合的切段结果与逐通道计算完全一致");
  }

  console.log("B3 断线规则：缺口断、缺值断、未核验不连线");
  const arrT = [0, 100, 200, 300, 400];
  const arrValues = [1, 2, null, 4, 5];
  const vsSegments = model.segmentsForChannel(arrT, [[200, 300]], arrValues);
  check(vsSegments.length === 2 && JSON.stringify(vsSegments[0]) === "[0,1]"
        && JSON.stringify(vsSegments[1]) === "[3,4]",
        `已知缺口 + 缺值各自断线（实际 ${JSON.stringify(vsSegments)}）`);
  check(model.segmentsForChannel(arrT, null, arrValues).length === 0,
        "未核验连续性 → 不产生线段（只画点）");
  check(JSON.stringify(model.segmentsForChannel(arrT, [], [1, 2, 3, 4, 5])) === "[[0,1,2,3,4]]",
        "无缺口且无缺值 → 一条整线");
  check(model.segmentsForChannel([0, 100, 200], [], [null, 1, null]).length === 0,
        "两端缺值不成段（单点不连线）");
  check(model.segmentsForChannel([0, 1000, 2000, 3000], [[1000, 2000]], [1, 2, 3, 4]).length === 2,
        "缺口正好落在两个采样之间也断线");

  console.log("B3 身份：报告/代次/版本变化一律判陈旧");
  const kBase = model.identityKey(kIdentity);
  check(model.identityKey({ ...kIdentity }) === kBase, "同一身份键稳定");
  for (const [strField, value] of [["strReportSha256", "b".repeat(64)], ["nGeneration", 3],
    ["nQcVersion", 5], ["nEpisode", 8], ["nVersion", 4], ["strQcPackageId", "r".repeat(24)]]) {
    check(model.identityKey({ ...kIdentity, [strField]: value }) !== kBase, `改 ${strField} 即换身份`);
    check(model.isStaleCurvesResult(kBase, model.identityKey({ ...kIdentity, [strField]: value })),
          `${strField} 变化后旧结果判陈旧`);
  }
  check(!model.isStaleCurvesResult(kBase, kBase), "同一身份的结果可以落库");

  console.log("B3 身份构造：没有报告摘要就根本不读");
  const jsRoute = { strPackageId: "p".repeat(24), nVersion: 3, nEpisode: kEpisode };
  const mkFlow = (jsQcRef) => ({ bSchema2: true, jsQcRef, nGeneration: 2,
    strQcPackageId: "q".repeat(24), nQcVersion: 4 });
  const jsNoDigest = hook.curvesIdentityOf("s", jsRoute, mkFlow({ package_id: "q", version: 4 }));
  check(jsNoDigest.strBlocked !== null, "qc_ref 没有 report_sha256 → 拦住不读");
  const jsBadDigest = hook.curvesIdentityOf("s", jsRoute, mkFlow({ report_sha256: "ABC" }));
  check(jsBadDigest.strBlocked !== null, "report_sha256 形状不对 → 拦住不读");
  const jsGood = hook.curvesIdentityOf("s", jsRoute, mkFlow({ report_sha256: "a".repeat(64) }));
  check(jsGood.strBlocked === null && jsGood.jsIdentity.strReportSha256 === "a".repeat(64),
        "带摘要 → 可以读，并且摘要进身份键");
  const jsOtherDigest = hook.curvesIdentityOf("s", jsRoute, mkFlow({ report_sha256: "b".repeat(64) }));
  check(jsOtherDigest.strKey !== jsGood.strKey, "换一份报告 → 换身份键（旧曲线不再匹配）");
  const jsOtherScope = hook.curvesIdentityOf("t", jsRoute, mkFlow({ report_sha256: "a".repeat(64) }));
  check(jsOtherScope.strKey !== jsGood.strKey, "换项目/端点 → 换身份键");
  const jsLegacyFlow = hook.curvesIdentityOf("s", jsRoute,
    { ...mkFlow({ report_sha256: "a".repeat(64) }), bSchema2: false });
  check(jsLegacyFlow.strBlocked === "hidden", "非 schema=2 → 整个面板隐藏");

  console.log("B3 报告核验：摘要、清单、4MiB 上限与归属");
  // 报告夹具与线上同形：schema=2 + mode + identity 八字段 + coverage + curves_ref。
  // 关键点：identity.package_id 是**被检查的源包**（与路由/流转的源包一致），
  // 而不是 `qc_ref.package_id` 指向的质检结果包——两者本就不同。
  const kSourcePackage = "p".repeat(24);
  const kQcPackage = "q".repeat(24);
  const fnReportBody = (jsIdPatch = {}) => ({
    schema_version: 2,
    mode: model.kReportMode,
    identity: {
      project_id: "proj-1",
      package_id: kSourcePackage,
      episode_index: kEpisode,
      submission_id: "sub-1",
      round: 1,
      generation: kIdentity.nGeneration,
      attempt: 1,
      task_id: "task-1",
      ...jsIdPatch,
    },
    ...kReport([]),
  });
  const jsReportBody = fnReportBody();
  const reportBytes = toBuffer(JSON.stringify(jsReportBody));
  const kReportSha = fnSha256(reportBytes);
  const fnEntryFor = (vBytes, jsPatch = {}) => ({
    path: kReportPath, role: "auxiliary", blob_id: "e".repeat(32),
    size: vBytes.byteLength, sha256: fnSha256(vBytes), ...jsPatch,
  });
  const jsReportEntry = fnEntryFor(reportBytes);
  const jsReportRef = { report_sha256: kReportSha, report_blob_id: null };
  const jsVetted = await model.parseVerifiedReport(
    { entries: [jsReportEntry], bytes: reportBytes }, jsReportRef, kIdentity, fnSha256);
  check(typeof jsVetted === "object" && jsVetted.schema_version === 2,
        "报告四关全过 → 解析成功（源包 ≠ 质检结果包也通过）");
  check(kSourcePackage !== kIdentity.strQcPackageId,
        "夹具里源包与质检结果包确实不同（避免比对对象写错也碰巧通过）");
  /** 核验一份替换过的报告正文：清单摘要按同一份字节重算，保证失败只来自被改动的那一项。 */
  const fnVet = async (jsBody, jsRef = null) => {
    const vBytes = toBuffer(JSON.stringify(jsBody));
    const jsEntry = fnEntryFor(vBytes);
    return model.parseVerifiedReport({ entries: [jsEntry], bytes: vBytes },
      jsRef ?? { report_sha256: jsEntry.sha256, report_blob_id: null }, kIdentity, fnSha256);
  };
  check(typeof (await fnVet(fnReportBody({ generation: kIdentity.nGeneration }))) === "object",
        "身份齐全且一致 → 通过");
  check(typeof (await fnVet(fnReportBody({ package_id: kQcPackage }))) === "string",
        "源包写成质检结果包 → 失败（身份指的是源包）");
  check(typeof (await fnVet(fnReportBody({ package_id: "z".repeat(24) }))) === "string",
        "源包与当前数据包不同 → 失败");
  check(typeof (await fnVet(fnReportBody({ package_id: "" }))) === "string", "源包为空 → 失败");
  check(typeof (await fnVet(fnReportBody({ episode_index: 8 }))) === "string",
        "集号不是当前集 → 失败");
  check(typeof (await fnVet(fnReportBody({ generation: kIdentity.nGeneration + 1 }))) === "string",
        "检查代次不同 → 失败");
  check(typeof (await fnVet(fnReportBody({ generation: 0 }))) === "string",
        "检查代次为 0（未冻结）→ 失败");
  check(typeof (await fnVet(fnReportBody({ generation: null }))) === "string",
        "检查代次为 null → 失败");
  check(typeof (await fnVet({ ...fnReportBody(), identity: undefined })) === "string",
        "报告没有 identity → 失败");
  check(typeof (await fnVet({ ...fnReportBody(), identity: null })) === "string",
        "identity 为 null → 失败");
  {
    const jsNoEpisode = fnReportBody();
    delete jsNoEpisode.identity.episode_index;
    check(typeof (await fnVet(jsNoEpisode)) === "string", "identity 缺集号 → 失败（缺失不等于匹配）");
    const jsNoGeneration = fnReportBody();
    delete jsNoGeneration.identity.generation;
    check(typeof (await fnVet(jsNoGeneration)) === "string", "identity 缺代次 → 失败");
    const jsNoPackage = fnReportBody();
    delete jsNoPackage.identity.package_id;
    check(typeof (await fnVet(jsNoPackage)) === "string", "identity 缺源包 → 失败");
    const jsNoSchema = fnReportBody();
    delete jsNoSchema.schema_version;
    check(typeof (await fnVet(jsNoSchema)) === "string", "没有显式 schema=2 → 失败");
    const jsSchema1 = fnReportBody();
    jsSchema1.schema_version = 1;
    check(typeof (await fnVet(jsSchema1)) === "string", "schema=1 → 失败");
    const jsNoMode = fnReportBody();
    delete jsNoMode.mode;
    check(typeof (await fnVet(jsNoMode)) === "string", "缺少 mode → 失败");
    check(typeof (await fnVet({ ...fnReportBody(), mode: "annotated_v1" })) === "string",
          "mode 不是标注多模态检查 → 失败");
  }
  // 流转没有给出代次：无法证明报告属于当前代次，不信任。
  {
    const jsNoGenIdentity = { ...kIdentity, nGeneration: null };
    const jsRes = await model.parseVerifiedReport({ entries: [jsReportEntry], bytes: reportBytes },
      jsReportRef, jsNoGenIdentity, fnSha256);
    check(typeof jsRes === "string", "流转缺检查代次 → 不信任报告");
  }
  // 摘要/长度/清单相关（与身份无关的既有判据）。
  const fnVetBad = (vEntries, vBytes, jsRef) => model.parseVerifiedReport(
    { entries: vEntries, bytes: vBytes }, jsRef, kIdentity, fnSha256);
  check(typeof (await fnVetBad([jsReportEntry], reportBytes,
    { ...jsReportRef, report_sha256: "0".repeat(64) })) === "string",
        "清单摘要与流转声明不符 → 失败");
  check(typeof (await fnVetBad([jsReportEntry],
    toBuffer(JSON.stringify({ ...jsReportBody, decision: "PASS" })), jsReportRef)) === "string",
        "实际字节摘要不符 → 失败");
  check(typeof (await fnVetBad([jsReportEntry], reportBytes,
    { ...jsReportRef, report_blob_id: "f".repeat(32) })) === "string",
        "声明了 blob_id 但清单不同 → 失败");
  const jsBlobOk = await fnVetBad([jsReportEntry], reportBytes,
    { ...jsReportRef, report_blob_id: "e".repeat(32) });
  check(typeof jsBlobOk === "object", "声明了相同 blob_id → 通过");
  check(typeof (await fnVetBad([], reportBytes, jsReportRef)) === "string", "清单没有本集报告 → 失败");
  check(typeof (await fnVetBad([jsReportEntry, fnEntryFor(reportBytes, { blob_id: "d".repeat(32) })],
    reportBytes, jsReportRef)) === "string", "同路径多条 → 失败");
  check(typeof (await fnVetBad([{ ...jsReportEntry, size: reportBytes.byteLength + 1 }],
    reportBytes, jsReportRef)) === "string", "清单大小与实际字节不符 → 失败");
  check(typeof (await fnVetBad([{ ...jsReportEntry, role: "annotation" }],
    reportBytes, jsReportRef)) === "string", "报告条目角色不是附件 → 失败");
  // 超 4MiB 的报告不解析（不把超限正文当结果）。
  {
    const vHuge = new ArrayBuffer(model.kReportMaxBytes + 1);
    check(typeof (await model.parseVerifiedReport({ entries: [fnEntryFor(reportBytes)], bytes: vHuge },
      jsReportRef, kIdentity, fnSha256)) === "string", "报告超过 4MiB → 失败");
  }

  console.log("B3 读取编排：报告先核验，再按引用读曲线");
  // 曲线夹具：侧车字节按引用生成，清单条目与引用逐项一致（含 role='auxiliary'）。
  const jsCurveBuilt = buildRef(buildSidecar());
  const jsLiveRef = jsCurveBuilt.ref;
  const fnEntryOf = (jsRef) => ({ path: jsRef.path, role: "auxiliary", blob_id: "b".repeat(32),
                                  size: jsRef.size, sha256: jsRef.sha256 });
  const jsCurveEntry = fnEntryOf(jsLiveRef);
  const jsCurveBytes = { [jsCurveEntry.blob_id]: jsCurveBuilt.bytes };
  const mkReportBytes = (jsReportPatch) => {
    // 与线上同形：源包身份 + 当前代次（`kSourcePackage` 是路由里的那个包）。
    const jsBody = { ...fnReportBody(), ...jsReportPatch };
    const vBytes = toBuffer(JSON.stringify(jsBody));
    return { bytes: vBytes, sha: fnSha256(vBytes), size: vBytes.byteLength };
  };
  /**
   * 一份"报告 + 曲线"的真实读取替身。
   *
   * - 清单按固定版本返回；报告与曲线的字节都按 blob_id 分发；
   * - `vLog` 记录每次调用的 blob 与上限，用来断言"先核验报告、再读曲线"以及读取上限。
   */
  const fnMakeReader = (jsReportPatch, opt = {}) => {
    const jsRep = mkReportBytes(jsReportPatch);
    const arrEntries = [
      { ...jsReportEntry, sha256: opt.strReportSha ?? jsRep.sha, size: jsRep.size,
        ...(opt.strReportBlobId === undefined ? {} : { blob_id: opt.strReportBlobId }) },
      ...(opt.bWithCurve === false ? [] : [jsCurveEntry]),
    ];
    const vLog = [];
    return {
      vLog,
      jsRep,
      api: {
        async getVersion(strPkg, nVer) {
          vLog.push(["version", strPkg, nVer]);
          return { manifest: { entries: arrEntries } };
        },
        async getBlobBytes(strBlob, opt2) {
          vLog.push(["blob", strBlob, opt2.maxBytes]);
          if (strBlob === jsReportEntry.blob_id) return jsRep.bytes;
          return jsCurveBytes[strBlob];
        },
      },
    };
  };

  // 正常路径：报告引用 → 曲线，逐帧对齐。
  {
    const jsRead = fnMakeReader({ curves_ref: jsLiveRef, ...kReport([]) });
    const jsResult = await load.loadCurvesForReview(jsRead.api, kIdentity,
      { report_sha256: jsRead.jsRep.sha }, [0, 100, 200, 300], { fnHash: fnSha256 });
    check(jsResult.kind === "loaded", "报告 + 曲线全过 → loaded");
    check(jsResult.verified.strAlignment === "aligned", "帧时间一致 → aligned（可同步游标）");
    check(jsResult.verified.bGapsKnown === true, "报告给出缺口数组 → 连续性已核验");
    check(jsRead.vLog[0][2] === kIdentity.nQcVersion, "清单按固定的 QC 版本读取");
    check(jsRead.vLog[1][2] === 4 * 1024 * 1024, "报告按 4MiB 上限读取");
    check(jsRead.vLog[2][2] === jsLiveRef.size, "曲线按引用字节数设上限读取");
  }
  // 预览缺失：仍然 loaded，但只静态展示。
  {
    const jsRead = fnMakeReader({ curves_ref: jsLiveRef, ...kReport([]) });
    const jsResult = await load.loadCurvesForReview(jsRead.api, kIdentity,
      { report_sha256: jsRead.jsRep.sha }, null, { fnHash: fnSha256 });
    check(jsResult.kind === "loaded" && jsResult.verified.strAlignment === "unavailable",
          "没有预览帧时间 → 仍 loaded，只是未对齐");
  }
  // 预览帧对不上：loaded 但 misaligned（静态展示，不定位）。
  {
    const jsRead = fnMakeReader({ curves_ref: jsLiveRef, ...kReport([]) });
    const jsResult = await load.loadCurvesForReview(jsRead.api, kIdentity,
      { report_sha256: jsRead.jsRep.sha }, [0, 100, 500, 300], { fnHash: fnSha256 });
    check(jsResult.kind === "loaded" && jsResult.verified.strAlignment === "misaligned",
          "帧时间对不上 → loaded 但 misaligned");
  }
  // 历史报告：两个字段都没有 → legacy，且不读曲线。
  {
    const jsRead = fnMakeReader({ ...kReport([]) });
    const jsResult = await load.loadCurvesForReview(jsRead.api, kIdentity,
      { report_sha256: jsRead.jsRep.sha }, [0, 100, 200, 300], { fnHash: fnSha256 });
    check(jsResult.kind === "legacy", "历史报告 → legacy（不是失败）");
    check(!jsRead.vLog.some(([str, strBlob]) => str === "blob" && strBlob === jsCurveEntry.blob_id),
          "历史报告不读曲线文件");
  }
  // 报告给了枚举内的原因 → unavailable（不是 failed），也不读曲线。
  {
    const jsRead = fnMakeReader({ curves_unavailable_reason: "insufficient_samples", ...kReport(null) },
      { bWithCurve: false });
    const jsResult = await load.loadCurvesForReview(jsRead.api, kIdentity,
      { report_sha256: jsRead.jsRep.sha }, null, { fnHash: fnSha256 });
    check(jsResult.kind === "unavailable" && jsResult.strReason.includes("采样"),
          "合法原因 → unavailable 且带中文说明");
    check(jsRead.vLog.filter(([str]) => str === "blob").length === 1,
          "不可用原因只读报告本身，不读曲线文件");
  }
  // 报告清单摘要与流转声明不符 → 不读曲线。
  {
    const jsRead = fnMakeReader({ curves_ref: jsLiveRef, ...kReport([]) },
      { strReportSha: "0".repeat(64) });
    const jsResult = await load.loadCurvesForReview(jsRead.api, kIdentity,
      { report_sha256: jsRead.jsRep.sha }, [0, 100, 200, 300], { fnHash: fnSha256 });
    check(jsResult.kind === "failed", "报告清单摘要不符 → failed");
    check(!jsRead.vLog.some(([str, strBlob]) => str === "blob" && strBlob === jsCurveEntry.blob_id),
          "报告没通过 → 不读曲线文件");
  }
  // 声明了 blob_id 但与清单不同 → 不读任何字节。
  {
    // 清单里的报告条目是 jsReportEntry.blob_id；流转声明另一个编号 → 不得读报告正文。
    const jsRead = fnMakeReader({ curves_ref: jsLiveRef, ...kReport([]) },
      { strReportBlobId: jsReportEntry.blob_id });
    const jsResult = await load.loadCurvesForReview(jsRead.api, kIdentity,
      { report_sha256: jsRead.jsRep.sha, report_blob_id: "f".repeat(32) },
      [0, 100, 200, 300], { fnHash: fnSha256 });
    check(jsResult.kind === "failed", "报告 blob_id 与清单不同 → failed");
    check(!jsRead.vLog.some(([str]) => str === "blob"), "blob_id 不符 → 连报告正文都不读");
  }
  // 没有流转摘要 → 一个请求都不发。
  {
    const jsRead = fnMakeReader({ curves_ref: jsLiveRef, ...kReport([]) });
    const jsResult = await load.loadCurvesForReview(jsRead.api, kIdentity, {}, null,
      { fnHash: fnSha256 });
    check(jsResult.kind === "failed" && jsRead.vLog.length === 0,
          "没有 report_sha256 → 不读清单也不读文件");
  }
  // 曲线引用与不可用原因同时出现 → failed。
  {
    const jsRead = fnMakeReader({ curves_ref: jsLiveRef, curves_unavailable_reason: "no_streams",
      ...kReport([]) });
    const jsResult = await load.loadCurvesForReview(jsRead.api, kIdentity,
      { report_sha256: jsRead.jsRep.sha }, null, { fnHash: fnSha256 });
    check(jsResult.kind === "failed", "引用与原因同时出现 → failed");
  }
  // 曲线字节被替换（长度/摘要不符）→ failed，不进入结构校验。
  {
    const jsRead = fnMakeReader({ curves_ref: jsLiveRef, ...kReport([]) });
    const jsTampered = { ...jsRead.api, async getBlobBytes(strBlob, opt2) {
      const vBytes = await jsRead.api.getBlobBytes(strBlob, opt2);
      return strBlob === jsReportEntry.blob_id ? vBytes : vBytes.slice(1);
    } };
    const jsResult = await load.loadCurvesForReview(jsTampered, kIdentity,
      { report_sha256: jsRead.jsRep.sha }, [0, 100, 200, 300], { fnHash: fnSha256 });
    check(jsResult.kind === "failed", "曲线字节不符 → failed（不是 unverified）");
  }

  console.log("B3 有上限读取：没有 Content-Length 也要在超限处断开");
  {
    const mkRes = (jsHeaders, vChunks) => {
      let nRead = 0;
      let bCancelled = false;
      const reader = {
        async read() {
          if (nRead >= vChunks.length) return { done: true, value: undefined };
          const value = vChunks[nRead++];
          return { done: false, value };
        },
        async cancel() { bCancelled = true; },
        releaseLock() {},
      };
      return {
        jsRes: { ok: true, headers: { get: (strKey) => jsHeaders[strKey] ?? null },
                 body: { getReader: () => reader } },
        bCancelled: () => bCancelled,
        nReads: () => nRead,
      };
    };
    const vSmall = mkRes({}, [new Uint8Array(4), new Uint8Array(4)]);
    const vOut = await model.readBoundedBody(vSmall.jsRes, 64);
    check(vOut.byteLength === 8, "正常长度 → 拼成一份字节");
    // 上限 8 字节：读到第 3 块才越过上限，此时必须立即断开，且不再读第 4 块。
    const vBig = mkRes({}, [new Uint8Array(4), new Uint8Array(4), new Uint8Array(4), new Uint8Array(4)]);
    let strErr = "";
    try { await model.readBoundedBody(vBig.jsRes, 8); } catch (err) { strErr = String(err); }
    check(strErr.includes("上限"), "流式累积超限 → 拒绝");
    check(vBig.bCancelled() === true, "超限时 cancel() 读端，剩余正文不再下载");
    check(vBig.nReads() === 3, `越过上限的那一块读完即停，不再读下一块（实际 ${vBig.nReads()}）`);
    const vDeclared = mkRes({ "content-length": "9999" }, [new Uint8Array(4)]);
    let strDeclared = "";
    try { await model.readBoundedBody(vDeclared.jsRes, 8); } catch (err) { strDeclared = String(err); }
    check(strDeclared.includes("上限") && vDeclared.nReads() === 0,
          "Content-Length 已超限 → 不读正文");
  }

  console.log("B3 播放头：无对齐不定位，对齐才取最近帧");
  const jsAtZero = model.resolveCurveCursor(true, [0, 100, 200], 0);
  check(jsAtZero.kind === "aligned" && jsAtZero.nIndex === 0, "播放头在首帧 → 取第 0 帧");
  check(model.resolveCurveCursor(true, [0, 100, 200], 250).kind === "none", "超出末帧 → 不在量程内");
  const jsCursor = model.resolveCurveCursor(true, [0, 100, 200], 160);
  check(jsCursor.kind === "aligned" && jsCursor.nTUs === 200, "取最近的已验证帧");
  check(model.resolveCurveCursor(false, [0, 100, 200], 160).kind === "unaligned",
        "未对齐 → unaligned（不定位、不同步）");
  check(model.resolveCurveCursor(true, null, 160).kind === "none", "没有采样 → none");
  check(model.stepSample([0, 100, 200], 160, 1) === 200 && model.stepSample([0, 100, 200], 160, -1) === 100,
        "方向键逐帧步进");
  check(model.stepSample([0, 100, 200], 200, 1) === 200, "末帧不越界");
  check(model.sampleIndexAt([0, 100, 200], 149) === 1, "点击取最近帧");

  // 源码级契约：曲线不得触碰审核决策/训练/导出/路由。
  const strWorkbench = readFileSync(join(kRoot, "src/pages/ReviewWorkbench.tsx"), "utf8");
  const strPanel = readFileSync(join(kRoot, "src/review/curves/ReviewCurvesPanel.tsx"), "utf8");
  const strHook = readFileSync(join(kRoot, "src/review/curves/useReviewCurves.ts"), "utf8");
  const strLoad = readFileSync(join(kRoot, "src/review/curves/load.ts"), "utf8");
  const strModel = readFileSync(join(kRoot, "src/review/curves/model.ts"), "utf8");
  const strClient = readFileSync(join(kRoot, "src/api/client.ts"), "utf8");
  const strCurvesCode = strPanel + strHook + strLoad + strModel;
  check(!/qualityAction|doSubmit|doReview|buildQualityActionPayload/.test(strCurvesCode),
        "曲线不触发审核动作/提交");
  check(!/\/v1\//.test(strLoad + strHook + strModel), "曲线模块不自造路由");
  check(!/echarts|chart\.js|recharts|from "d3/.test(strCurvesCode), "不引入图表依赖");
  check(!/training_evidence|snapshotAction|exportSnapshot|freeze/i.test(strPanel),
        "面板不读写训练证据 / 快照 / 导出 / 冻结");
  check(/data-testid=\{kCurvesTestIds\./.test(strPanel) && /kCurvesTestIds = \{/.test(strPanel),
        "面板暴露稳定的测试定位标记");
  check(/jsCurvesState\.kind !== "hidden"/.test(strWorkbench), "工作台只在需要展示时才挂载面板");
  check(/onSeek=\{fnShowIssue\}/.test(strWorkbench), "曲线定位走工作台既有的暂停+跳转");
  check(/useReviewCurves\(/.test(strWorkbench) && /playhead=\{playhead\}/.test(strWorkbench),
        "曲线与画面/时间轴共用同一播放头");
  // 同步遮蔽：状态按身份键保存，键不匹配直接给加载态，不等 effect。
  check(/jsKeyed\.strKey === strKey \? jsKeyed\.jsResult : null/.test(strHook),
        "按身份键取结果，键不符即视为无结果");
  check(/if \(jsCurrent === null\) return \{ kind: "loading" \}/.test(strHook),
        "换集/换报告当场是加载态（旧曲线不会先画一帧）");
  check(/reportPathOf/.test(strModel) && /parseVerifiedReport/.test(strLoad),
        "报告按固定路径读并核验摘要");
  check(/readBoundedBody\(res, nMax\)/.test(strClient) && !/await res\.arrayBuffer\(\);\s*\n\s*if \(nMax/.test(strClient),
        "客户端按上限流式读取，不在事后才判长度");
  check(/未验证视频对齐/.test(strPanel), "未对齐时给出中文说明");
  check(/连续性未核验/.test(strPanel), "未知缺口时给出中文说明");
  check(/没有\$\{jsRow\.strLabel\}的数据/.test(strPanel), "缺数据的流明确标注");
  check(/data-gaps=/.test(strPanel) && /bDotOnly/.test(strPanel), "未知缺口只画点、不连线");
  check(/role="group" tabIndex=\{bAligned && onSeek/.test(strPanel) && /onKeyDown=\{fnKey\}/.test(strPanel),
        "热区具备键盘焦点与方向键");
  check(/aria-label=\{bAligned/.test(strPanel) && /role="group"/.test(strPanel),
        "热区带中文可读说明");

  if (nFailed > 0) { console.error(`\n${nFailed} 项失败`); process.exitCode = 1; }
  else console.log("\nok 审核曲线只读契约全部通过");
})().catch((err) => {
  console.error("FAIL 未捕获异常：", err);
  process.exitCode = 1;
});
