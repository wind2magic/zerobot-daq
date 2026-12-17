// 片段标签提升（promoteClipLabel）的客户端编排契约测试。
//
// 覆盖：
//   - PUT 标签时发送**完整**期望列表与 expected_revision（不误停用其它标签）；
//   - 同名 active 标签按大小写折叠复用，不重复创建；
//   - 未指定颜色时从固定调色板选择 #RRGGBB；
//   - 有 AI 来源时草稿保存携带 ai_edit_reasons（AI 草稿路径）；
//   - 标签已创建但回绑保存失败时返回 distinct 的 rebind 失败；
//   - 失败后重试复用已有标签，不创建第二个；
//   - 服务端限额/校验错误原样上抛可读信息与 code。
//
// 运行：node web/test_annotation_promotion.mjs

import { createRequire } from "node:module";
import { readFileSync } from "node:fs";
import { join } from "node:path";
import { fileURLToPath } from "node:url";

const kRoot = fileURLToPath(new URL(".", import.meta.url));
const require = createRequire(import.meta.url);
const ts = require("typescript");

const compile = (strFile) => {
  const strSource = readFileSync(join(kRoot, "src", strFile), "utf8");
  return ts.transpileModule(strSource, {
    compilerOptions: {
      module: ts.ModuleKind.CommonJS,
      target: ts.ScriptTarget.ES2022,
    },
  }).outputText;
};

// promoteClipLabel.ts 只做类型导入，编译后无运行时依赖。
const module = { exports: {} };
const req = () => { throw new Error("promoteClipLabel 不应有运行时 import"); };
new Function("module", "exports", "require", "TextEncoder", compile("pages/annotation/promoteClipLabel.ts"))(
  module, module.exports, req, TextEncoder);
const { promoteClipLabel, kClipLabelPalette } = module.exports;

let nFailed = 0;
const check = (bCond, strWhat) => {
  if (bCond) console.log(`  ok  ${strWhat}`);
  else { nFailed += 1; console.error(`FAIL ${strWhat}`); }
};

const kLabelA = { label_id: "a".repeat(32), name: "抓取", color: "#111111", active: true };
const kLabelB = { label_id: "b".repeat(32), name: "放置", color: "#222222", active: true };
const kLabelOff = { label_id: "c".repeat(32), name: "旧标签", color: "#333333", active: false };
const kNewId = "d".repeat(32);
const kPackageId = "p".repeat(32);

class ApiError extends Error {
  constructor(status, code, message) {
    super(message ?? code);
    this.status = status;
    this.code = code;
  }
}

const mkEvent = (strId, jsExtra = {}) => ({
  event_id: strId,
  kind: "interval",
  start_us: 0,
  end_us: 1000,
  note: "片段备注",
  ...jsExtra,
});

/**
 * 可控的标签/草稿假服务端。
 *
 * - `labels` / `revision` 是服务端当前状态；PUT 后按服务端语义分配新标签 ID。
 * - `fnPut` / `fnSave` 可注入失败，用来制造 partial failure 与重试。
 */
function makeApi(jsOptions = {}) {
  let labels = jsOptions.labels ?? [kLabelA, kLabelB, kLabelOff];
  let revision = jsOptions.revision ?? 5;
  let nNewLabel = 0;
  const vPutCalls = [];
  const vSaveCalls = [];
  const api = {
    async listAnnotationLabels() {
      if (jsOptions.fnList !== undefined) return jsOptions.fnList({ labels, revision });
      return { labels: labels.map((label) => ({ ...label })), revision };
    },
    async putAnnotationLabels(expectedRevision, vDesired) {
      vPutCalls.push({ expectedRevision, labels: vDesired });
      if (jsOptions.fnPut !== undefined) await jsOptions.fnPut({ expectedRevision, labels: vDesired });
      const vNext = vDesired.map((label) => (typeof label.label_id === "string"
        ? { ...label }
        : { ...label, label_id: `${nNewLabel++}`.padStart(32, "0") }));
      labels = vNext;
      revision = expectedRevision + 1;
      return { labels: labels.map((label) => ({ ...label })), revision };
    },
    async saveAnnotationDraft(packageId, episode, leaseToken, expectedRevision, events,
                              episodeRecord, reasons) {
      vSaveCalls.push({
        packageId, episode, leaseToken, expectedRevision, events, episodeRecord, reasons,
      });
      if (jsOptions.fnSave !== undefined) {
        const jsSaved = await jsOptions.fnSave({
          packageId, episode, leaseToken, expectedRevision, events, episodeRecord, reasons,
        });
        if (jsSaved !== undefined) return jsSaved;
      }
      return { draft_revision: expectedRevision + 1, saved_at: "T" };
    },
  };
  return { api, vPutCalls, vSaveCalls, get labels() { return labels; } };
}

// ============================================================================
console.log("提升：完整标签列表 + CAS；调色板颜色；普通草稿保存");
{
  const h = makeApi();
  const vEvents = [mkEvent("e1".padEnd(32, "0")), mkEvent("e2".padEnd(32, "0"))];
  const jsResult = await promoteClipLabel({
    api: h.api,
    packageId: kPackageId,
    episode: 3,
    leaseToken: "lease-1",
    expectedRevision: 7,
    events: vEvents,
    eventIds: [vEvents[0].event_id],
    name: "新片段",
  });
  check(jsResult.ok === true && jsResult.stage === "done",
    "全量成功返回 done");
  check(h.vPutCalls.length === 1 && h.vPutCalls[0].expectedRevision === 5,
    "PUT 携带读到的 expected_revision=" + 5);
  const vBody = h.vPutCalls[0].labels;
  check(vBody.length === 4, "PUT 正文包含现有 3 个标签 + 新标签（完整列表）");
  check([kLabelA, kLabelB, kLabelOff].every((label) =>
        vBody.some((item) => item.label_id === label.label_id)),
    "未省略任何旧标签（不会把它们停用）");
  const jsNew = vBody.find((label) => typeof label.label_id !== "string");
  check(jsNew !== undefined && /^#[0-9A-Fa-f]{6}$/.test(jsNew.color) &&
        kClipLabelPalette.includes(jsNew.color),
    "未指定颜色时使用固定调色板的 #RRGGBB");
  check(jsResult.bLabelCreated === true && jsResult.label.label_id === "0".repeat(32),
    "返回服务端创建的标签 ID");
  check(h.vSaveCalls.length === 1 && h.vSaveCalls[0].reasons === undefined,
    "无 AI 来源时走普通草稿保存（不带 ai_edit_reasons）");
  check(h.vSaveCalls[0].events.find((event) => event.event_id === vEvents[0].event_id)
          .label_id === jsResult.label.label_id,
    "选中事件的 label_id 已回绑");
  check(h.vSaveCalls[0].events.find((event) => event.event_id === vEvents[1].event_id)
          .label_id === undefined,
    "未选中事件保持原样");
}

// ============================================================================
console.log("提升：同名 active 标签按大小写折叠复用，不创建重复标签");
{
  const existing = { label_id: "f".repeat(32), name: "Pick", color: "#010203", active: true };
  const h = makeApi({ labels: [existing], revision: 2 });
  const jsResult = await promoteClipLabel({
    api: h.api,
    packageId: kPackageId,
    episode: 0,
    leaseToken: "lease",
    expectedRevision: 1,
    events: [mkEvent("e1".padEnd(32, "0"))],
    eventIds: ["e1".padEnd(32, "0")],
    name: "  pick  ",
  });
  check(h.vPutCalls.length === 0, "同名 active 标签存在时不再 PUT");
  check(jsResult.ok === true && jsResult.bLabelCreated === false &&
        jsResult.label.label_id === existing.label_id,
    "复用现有标签，bLabelCreated=false");
}

// ============================================================================
console.log("提升：停用同名标签复用原 ID 重新启用，不新建同名标签");
{
  const inactive = { label_id: "e".repeat(32), name: "旧片段", color: "#123456", active: false };
  const h = makeApi({ labels: [inactive], revision: 3 });
  const jsResult = await promoteClipLabel({
    api: h.api,
    packageId: kPackageId,
    episode: 0,
    leaseToken: "lease",
    expectedRevision: 1,
    events: [mkEvent("e1".padEnd(32, "0"))],
    eventIds: ["e1".padEnd(32, "0")],
    name: "旧片段",
    color: "#ABCDEF",
  });
  const vBody = h.vPutCalls[0].labels;
  check(vBody.length === 1 && vBody[0].label_id === inactive.label_id &&
        vBody[0].active === true && vBody[0].color === "#ABCDEF",
    "保留原 label_id 并重新启用（不产生同名重复项）");
  check(jsResult.ok === true && jsResult.label.label_id === inactive.label_id,
    "返回复用的原标签");
}

// ============================================================================
console.log("提升：有 AI 来源时草稿保存带编辑理由");
{
  const h = makeApi();
  const strAiEventId = "a1".padEnd(32, "0");
  const jsResult = await promoteClipLabel({
    api: h.api,
    packageId: kPackageId,
    episode: 0,
    leaseToken: "lease",
    expectedRevision: 4,
    events: [mkEvent(strAiEventId, { label_id: kLabelA.label_id })],
    eventIds: [strAiEventId],
    name: "AI 片段",
    aiSources: [{
      event_id: strAiEventId, task_id: "t".repeat(32), window_id: "w".repeat(32),
      suggestion_id: "s".repeat(32), result_digest: "d".repeat(64),
      state: "ATTACHED", review_required: true,
    }],
    aiEditReason: "人工提升片段标签",
  });
  const jsReasons = h.vSaveCalls[0].reasons;
  check(jsResult.ok === true && jsReasons !== undefined &&
        jsReasons[strAiEventId] === "人工提升片段标签",
    "AI 来源事件的回绑保存携带按 event_id 的编辑理由");
  check(h.vSaveCalls.length === 1 && h.vSaveCalls[0].reasons !== undefined,
    "走 AI 草稿保存路径（第七参数存在）");
}

// ============================================================================
console.log("提升：草稿里每个 AI 来源都带自己的理由（未改动的写标签集变更）");
{
  const strAiEventId = "a1".padEnd(32, "0");
  const strOtherEventId = "b1".padEnd(32, "0");
  const h = makeApi({});
  const jsResult = await promoteClipLabel({
    api: h.api,
    packageId: kPackageId,
    episode: 0,
    leaseToken: "lease",
    expectedRevision: 4,
    events: [
      mkEvent(strAiEventId, { label_id: kLabelA.label_id }),
      mkEvent(strOtherEventId, {}),
    ],
    eventIds: [strAiEventId],
    name: "AI 片段",
    aiSources: [
      {
        event_id: strAiEventId, task_id: "t".repeat(32), window_id: "w".repeat(32),
        suggestion_id: "s".repeat(32), result_digest: "d".repeat(64),
        state: "ATTACHED", review_required: false,
      },
      {
        event_id: strOtherEventId, task_id: "t".repeat(32), window_id: "w".repeat(32),
        suggestion_id: "s".repeat(32), result_digest: "d".repeat(64),
        state: "ATTACHED", review_required: false,
      },
    ],
    aiEditReason: "人工提升片段标签",
  });
  const jsReasons = h.vSaveCalls[0].reasons ?? {};
  check(jsResult.ok === true &&
        jsReasons[strAiEventId] === "人工提升片段标签" &&
        typeof jsReasons[strOtherEventId] === "string" &&
        jsReasons[strOtherEventId].includes("本事件未改动"),
    "被回绑与未改动的 AI 来源都带理由（未改动的写标签集变更）");
}

// ============================================================================
console.log("提升：标签创建成功但回绑失败返回 distinct 状态");
{
  const h = makeApi({
    fnSave: () => { throw new ApiError(409, "draft_conflict", "草稿修订号不一致"); },
  });
  const jsResult = await promoteClipLabel({
    api: h.api,
    packageId: kPackageId,
    episode: 0,
    leaseToken: "lease",
    expectedRevision: 1,
    events: [mkEvent("e1".padEnd(32, "0"))],
    eventIds: ["e1".padEnd(32, "0")],
    name: "部分失败",
  });
  check(jsResult.ok === false && jsResult.stage === "rebind" && jsResult.bLabelCreated === true,
    "返回 stage=rebind 且 bLabelCreated=true（区别于标签阶段失败）");
  check(jsResult.code === "draft_conflict" && jsResult.error.includes("草稿修订号不一致") &&
        jsResult.label.label_id === "0".repeat(32),
    "带回失败 code、可读错误与已创建的标签");
}

// ============================================================================
console.log("提升：回绑失败后重试复用已创建标签，不创建第二个");
{
  let nSaveAttempts = 0;
  const h = makeApi({
    fnSave: () => {
      nSaveAttempts += 1;
      if (nSaveAttempts === 1) throw new ApiError(409, "draft_conflict", "首次失败");
      return undefined;
    },
  });
  const jsInput = {
    api: h.api,
    packageId: kPackageId,
    episode: 0,
    leaseToken: "lease",
    expectedRevision: 1,
    events: [mkEvent("e1".padEnd(32, "0"))],
    eventIds: ["e1".padEnd(32, "0")],
    name: "重试片段",
  };
  const jsFirst = await promoteClipLabel(jsInput);
  const jsSecond = await promoteClipLabel({ ...jsInput, expectedRevision: 2 });
  check(jsFirst.ok === false && jsFirst.stage === "rebind" && jsFirst.bLabelCreated === true,
    "第一次：标签已创建，回绑失败");
  check(h.vPutCalls.length === 1, "重试没有再发 PUT（不会创建第二个标签）");
  check(jsSecond.ok === true && jsSecond.bLabelCreated === false &&
        jsSecond.label.label_id === jsFirst.label.label_id,
    "第二次复用同一标签并保存成功");
  check(h.labels.filter((label) => label.name === "重试片段").length === 1,
    "服务端最终只有一个同名标签");
}

// ============================================================================
console.log("提升：服务端限额/校验错误原样上抛");
{
  const h = makeApi({
    fnPut: () => { throw new ApiError(422, "invalid_annotation", "标签数量超过上限 20"); },
  });
  const jsResult = await promoteClipLabel({
    api: h.api,
    packageId: kPackageId,
    episode: 0,
    leaseToken: "lease",
    expectedRevision: 1,
    events: [mkEvent("e1".padEnd(32, "0"))],
    eventIds: ["e1".padEnd(32, "0")],
    name: "超限标签",
  });
  check(jsResult.ok === false && jsResult.stage === "label" &&
        jsResult.bLabelCreated === false,
    "标签阶段失败：明确未创建标签");
  check(jsResult.code === "invalid_annotation" && jsResult.error.includes("标签数量超过上限 20"),
    "保留服务端 code 与限额说明");
  check(h.vSaveCalls.length === 0, "标签阶段失败时不再尝试保存草稿");
}

if (nFailed > 0) {
  console.error(`\n片段标签提升测试：${nFailed} 项失败`);
  process.exit(1);
}
console.log("\n片段标签提升测试全部通过");
