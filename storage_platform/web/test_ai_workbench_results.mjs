// AI 标注草稿时间轴与分段 QC 视图模型契约测试。
//
// 覆盖（docs/ai-annotation-qc-design.md §8/§10/§11）：
// - 草稿：服务端稳定 event_id + 独立来源映射；严格时间/点区间/标签校验；任一条
//   非法整批失败；不覆盖人工事件；同任务 dismissed 不因重放复活；编辑/删除/撤销；
//   初始授权后直接可编辑、非正式、无需二次确认。
// - QC：按精确 event_id 逐段出结论；CURRENT/STALE 分离；NOT_CHECKED/TIMEOUT/
//   INSUFFICIENT_EVIDENCE 互不混同；不推导 PASS/APPROVED/score；证据 locator 可定位；
//   结果枚举只接受 SUPPORTED/PROBLEM/INSUFFICIENT_EVIDENCE。
// 运行：node web/test_ai_workbench_results.mjs

import { strict as assert } from "node:assert";
import { createRequire } from "node:module";
import { readFileSync } from "node:fs";
import { join } from "node:path";
import { fileURLToPath } from "node:url";
import vm from "node:vm";

const kRoot = fileURLToPath(new URL(".", import.meta.url));
const require = createRequire(import.meta.url);
const ts = require("typescript");

const compile = (strFile) => {
  const strSource = readFileSync(join(kRoot, "src", strFile), "utf8");
  return ts.transpileModule(strSource, {
    compilerOptions: {
      module: ts.ModuleKind.CommonJS,
      target: ts.ScriptTarget.ES2022,
      jsx: ts.JsxEmit.ReactJSX,
    },
  }).outputText;
};

let nFailed = 0;
const check = (bCond, strWhat) => {
  if (bCond) console.log(`  ok  ${strWhat}`);
  else {
    nFailed += 1;
    console.error(`FAIL ${strWhat}`);
  }
};

const catchError = (fn) => {
  try {
    fn();
    return null;
  } catch (err) {
    return err;
  }
};

function makeLoader() {
  const cache = new Map();
  const load = (strFile) => {
    if (cache.has(strFile)) return cache.get(strFile);
    const module = { exports: {} };
    const req = (name) => {
      if (name.endsWith("annotation/model")) return load("annotation/model.ts");
      return new Proxy({}, { get: (_, key) => String(key) });
    };
    vm.runInNewContext(compile(strFile), {
      module,
      exports: module.exports,
      require: req,
      TextEncoder,
      Date,
      console,
    }, { filename: strFile });
    cache.set(strFile, module.exports);
    return module.exports;
  };
  return { load };
}

const { load } = makeLoader();
const draft = load("ai/draftTimeline.ts");
const qc = load("ai/segmentQc.ts");

const kLabelA = "a".repeat(32);
const kLabelB = "b".repeat(32);
const kLabelOff = "c".repeat(32);
const kLabels = [
  { label_id: kLabelA, name: "抓取", color: "#111", active: true },
  { label_id: kLabelB, name: "放置", color: "#222", active: true },
  { label_id: kLabelOff, name: "停用", color: "#333", active: false },
];

const kAiA = "1".repeat(32);
const kAiB = "2".repeat(32);
const kAiC = "3".repeat(32);

const mkCandidate = (strId, jsExtra = {}) => ({
  event_id: strId,
  kind: "interval",
  label_id: kLabelA,
  label_name: "抓取",
  start_us: 1000,
  end_us: 2000,
  ...jsExtra,
});

const mkProvenance = (strId, strTask = "task-1", jsExtra = {}) => ({
  event_id: strId,
  task_id: strTask,
  window_id: "win-1",
  suggestion_id: "d".repeat(32),
  result_ref: "pkg/ref",
  import_action: "ACCEPT",
  ...jsExtra,
});

const kManual = {
  event_id: "manual-1",
  kind: "interval",
  label_id: kLabelB,
  start_us: 100,
  end_us: 200,
  note: "人工事件",
};

const kExistingAiId = "f".repeat(32);
const kExistingAi = {
  event_id: kExistingAiId,
  kind: "interval",
  label_id: kLabelA,
  start_us: 300,
  end_us: 400,
  note: "已有 AI 事件",
};

// ============================================================================
// 1. 草稿：稳定 ID/来源映射、人工保留、可编辑非正式项
// ============================================================================
console.log("草稿：严格校验后直接生成可编辑草稿项");
{
  const ai1 = mkCandidate(kAiA, { attrs: { arm: "left", object_id: null }, note: "AI 候选" });
  const ai2 = mkCandidate(kAiB, { kind: "point", start_us: 5000, end_us: 5000 });
  const timeline = draft.buildAiDraftTimeline({
    task_id: "task-1",
    candidates: [ai1, ai2],
    provenance: [mkProvenance(kAiA), mkProvenance(kAiB)],
    existing_events: [kManual],
    labels: kLabels,
    duration_us: 10000,
  });
  check(timeline.events.length === 3, "人工事件与两条 AI 草稿合并");
  check(timeline.skipped.length === 0, "没有跳过项");
  const manual = timeline.events.find((event) => event.event_id === "manual-1");
  check(manual !== undefined && manual.note === "人工事件" && manual.label_id === kLabelB,
    "人工事件字段原样保留");
  const added = timeline.events.find((event) => event.event_id === kAiA);
  check(added !== undefined && added.note === "AI 候选", "AI 草稿进入时间轴");
  check(added !== undefined && added.attrs?.arm === "left" &&
        !Object.prototype.hasOwnProperty.call(added.attrs, "object_id"),
    "attrs 的 null 成员被省略");
  check(timeline.events.map((event) => event.start_us).every((value, index, array) =>
        index === 0 || array[index - 1] <= value),
    "输出事件按既有 sortEvents 规则排序");
  check(timeline.provenance.length === 2 &&
        timeline.provenance.every((row) => row.task_id === "task-1"),
    "来源映射独立保存，不写进事件");

  const allowed = new Set([
    "event_id", "kind", "label_id", "label_name", "start_us", "end_us", "note", "attrs",
  ]);
  check(timeline.events.every((event) => Object.keys(event).every((key) => allowed.has(key))),
    "事件只含 AnnotationEvent 正式字段，无隐藏正式字段");

  const items = draft.toAiDraftItems(timeline);
  check(items.length === 2, "视图只列 AI 来源项，人工事件不混入");
  check(items.every((item) => item.bEditable === true &&
        item.bRequiresSecondConfirmation === false && item.bFormal === false),
    "初始授权后直接可编辑、无需二次确认、非正式事件");
  check(items.every((item) => !("approved" in item) && !("score" in item)),
    "草稿项没有 approved/score 等派生字段");
}

// ============================================================================
// 2. 草稿：同任务 dismissed 不复活，其他任务不受影响
// ============================================================================
console.log("草稿：同任务删除记录在重放时生效");
{
  const ai1 = mkCandidate(kAiA);
  const ai2 = mkCandidate(kAiB);
  const sameTask = draft.buildAiDraftTimeline({
    task_id: "task-1",
    candidates: [ai1, ai2],
    provenance: [mkProvenance(kAiA), mkProvenance(kAiB)],
    dismissed: [{ event_id: kAiA, task_id: "task-1", suggestion_id: "d".repeat(32) }],
    labels: kLabels,
    duration_us: 10000,
  });
  check(!sameTask.events.some((event) => event.event_id === kAiA),
    "同任务已删除的候选不再加入");
  check(sameTask.skipped.some((row) => row.event_id === kAiA &&
        row.reason === "dismissed_same_task"),
    "跳过原因明确为 dismissed_same_task");
  check(sameTask.events.some((event) => event.event_id === kAiB),
    "同任务其他候选不受影响");

  const otherTask = draft.buildAiDraftTimeline({
    task_id: "task-2",
    candidates: [ai1],
    provenance: [mkProvenance(kAiA, "task-2")],
    dismissed: [{ event_id: kAiA, task_id: "task-1" }],
    labels: kLabels,
    duration_us: 10000,
  });
  check(otherTask.events.some((event) => event.event_id === kAiA),
    "其他任务的删除记录不误伤本任务候选");
}

// ============================================================================
// 3. 草稿：不覆盖已有同 ID 事件
// ============================================================================
console.log("草稿：同 event_id 已有事件不被覆盖");
{
  const timeline = draft.buildAiDraftTimeline({
    task_id: "task-1",
    candidates: [mkCandidate(kExistingAiId, { start_us: 9000, end_us: 9500 })],
    provenance: [mkProvenance(kExistingAiId)],
    existing_events: [kExistingAi],
    labels: kLabels,
    duration_us: 10000,
  });
  const existing = timeline.events.find((event) => event.event_id === kExistingAiId);
  check(existing !== undefined && existing.start_us === 300 && existing.end_us === 400,
    "已有事件时间字段未被候选覆盖");
  check(timeline.skipped.some((row) => row.event_id === kExistingAiId &&
        row.reason === "existing_event"),
    "已有事件候选被明确跳过");
}

// ============================================================================
// 4. 草稿：任一条非法使整批失败
// ============================================================================
console.log("草稿：严格校验失败整批");
{
  const badPoint = mkCandidate(kAiB, { kind: "point", start_us: 5000, end_us: 5001 });
  const errPoint = catchError(() => draft.buildAiDraftTimeline({
    task_id: "task-1",
    candidates: [mkCandidate(kAiA), badPoint],
    provenance: [mkProvenance(kAiA), mkProvenance(kAiB)],
    labels: kLabels,
    duration_us: 10000,
  }));
  check(errPoint instanceof draft.AiDraftError && errPoint.code === "malformed_event" &&
        errPoint.index === 1, "点事件两端不相等使整批失败并指向第二条");

  const badLabel = mkCandidate(kAiB, { label_id: kLabelOff });
  const errLabel = catchError(() => draft.buildAiDraftTimeline({
    task_id: "task-1",
    candidates: [badLabel],
    provenance: [mkProvenance(kAiB)],
    labels: kLabels,
    duration_us: 10000,
  }));
  check(errLabel instanceof draft.AiDraftError && errLabel.code === "malformed_event",
    "非当前 active 标签使整批失败");

  // 无项目标签的候选：片段标签由 note 承载；空 note 仍被拒绝。
  const noLabel = mkCandidate(kAiB, { label_id: undefined, label_name: undefined,
    note: "把杯子放到盒子里" });
  const timelineNoLabel = draft.buildAiDraftTimeline({
    task_id: "task-1",
    candidates: [noLabel],
    provenance: [mkProvenance(kAiB)],
    labels: kLabels,
    duration_us: 10000,
  });
  const noLabelEvent = timelineNoLabel.events.find((event) => event.event_id === kAiB);
  check(noLabelEvent !== undefined && noLabelEvent.label_id === undefined &&
    noLabelEvent.note === "把杯子放到盒子里",
    "没有 label_id 的候选可渲染，片段标签保留在 note");

  const noLabelNoNote = mkCandidate(kAiB, { label_id: undefined, note: undefined });
  const errNoNote = catchError(() => draft.buildAiDraftTimeline({
    task_id: "task-1",
    candidates: [noLabelNoNote],
    provenance: [mkProvenance(kAiB)],
    labels: kLabels,
    duration_us: 10000,
  }));
  check(errNoNote instanceof draft.AiDraftError && errNoNote.code === "malformed_event",
    "没有 label_id 且没有 note 的候选被拒绝");

  const badTime = mkCandidate(kAiB, { start_us: 200, end_us: 100 });
  const errTime = catchError(() => draft.buildAiDraftTimeline({
    task_id: "task-1",
    candidates: [badTime],
    provenance: [mkProvenance(kAiB)],
    labels: kLabels,
    duration_us: 10000,
  }));
  check(errTime instanceof draft.AiDraftError && errTime.code === "malformed_event",
    "区间起止倒置使整批失败");

  const badBeyond = mkCandidate(kAiB, { start_us: 9000, end_us: 10001 });
  const errBeyond = catchError(() => draft.buildAiDraftTimeline({
    task_id: "task-1",
    candidates: [badBeyond],
    provenance: [mkProvenance(kAiB)],
    labels: kLabels,
    duration_us: 10000,
  }));
  check(errBeyond instanceof draft.AiDraftError && errBeyond.code === "malformed_event",
    "超出 episode 时长使整批失败");

  const hidden = mkCandidate(kAiB, { formal: true });
  const errHidden = catchError(() => draft.buildAiDraftTimeline({
    task_id: "task-1",
    candidates: [hidden],
    provenance: [mkProvenance(kAiB)],
    labels: kLabels,
    duration_us: 10000,
  }));
  check(errHidden instanceof draft.AiDraftError && errHidden.code === "malformed_event",
    "候选携带隐藏正式字段使整批失败");

  const errMissingProv = catchError(() => draft.buildAiDraftTimeline({
    task_id: "task-1",
    candidates: [mkCandidate(kAiA)],
    provenance: [],
    labels: kLabels,
    duration_us: 10000,
  }));
  check(errMissingProv instanceof draft.AiDraftError &&
        errMissingProv.code === "malformed_provenance",
    "缺少来源映射使整批失败");
}

// ============================================================================
// 5. 草稿：编辑/撤销、人工事件不可改、稳定 ID 不可改
// ============================================================================
console.log("草稿：编辑/撤销保持来源与稳定 event_id");
{
  const ai1 = mkCandidate(kAiA);
  const built = draft.buildAiDraftTimeline({
    task_id: "task-1",
    candidates: [ai1, mkCandidate(kAiB)],
    provenance: [mkProvenance(kAiA), mkProvenance(kAiB)],
    existing_events: [kManual],
    labels: kLabels,
    duration_us: 10000,
  });
  const edited = draft.editAiDraftEvent(
    built, kAiA, { label_id: kLabelB, start_us: 1500, end_us: 2600, note: "人工调整" },
    kLabels, 10000);
  const event = edited.timeline.events.find((row) => row.event_id === kAiA);
  check(event !== undefined && event.label_id === kLabelB && event.label_name === "放置" &&
        event.start_us === 1500 && event.note === "人工调整",
    "编辑更新可编辑字段并同步标签显示名");
  check(edited.timeline.provenance.some((row) => row.event_id === kAiA),
    "编辑保留来源映射");
  const restored = draft.undoAiDraftAction(edited.undo);
  check(JSON.stringify(restored) === JSON.stringify(built), "撤销恢复编辑前完整视图");

  const errManual = catchError(() => draft.editAiDraftEvent(
    built, "manual-1", { note: "改人工" }, kLabels, 10000));
  check(errManual instanceof draft.AiDraftError &&
        errManual.code === "event_not_ai_draft",
    "人工事件不通过 AI 草稿入口改写");

  const errId = catchError(() => draft.editAiDraftEvent(
    built, kAiA, { event_id: kAiB }, kLabels, 10000));
  check(errId instanceof draft.AiDraftError && errId.code === "malformed_event",
    "稳定 event_id 不可被编辑改写");

  const errBounds = catchError(() => draft.editAiDraftEvent(
    built, kAiA, { start_us: 3000, end_us: 2500 }, kLabels, 10000));
  check(errBounds instanceof draft.AiDraftError && errBounds.code === "malformed_event",
    "编辑后的非法边界被拒绝");
}

// ============================================================================
// 6. 草稿：删除、撤销、重放不复活
// ============================================================================
console.log("草稿：删除/撤销与同任务重放");
{
  const built = draft.buildAiDraftTimeline({
    task_id: "task-1",
    candidates: [mkCandidate(kAiA), mkCandidate(kAiB)],
    provenance: [mkProvenance(kAiA), mkProvenance(kAiB)],
    existing_events: [kManual],
    labels: kLabels,
    duration_us: 10000,
  });
  const deleted = draft.deleteAiDraftEvent(built, kAiA, "task-1");
  check(!deleted.timeline.events.some((event) => event.event_id === kAiA),
    "删除移除事件");
  check(!deleted.timeline.provenance.some((row) => row.event_id === kAiA),
    "删除同时移除来源映射");
  check(deleted.timeline.dismissed.some((row) => row.event_id === kAiA &&
        row.task_id === "task-1"),
    "删除追加同任务删除记录");
  const restored = draft.undoAiDraftAction(deleted.undo);
  check(JSON.stringify(restored) === JSON.stringify(built), "撤销删除恢复事件与来源");

  const replay = draft.buildAiDraftTimeline({
    task_id: "task-1",
    candidates: [mkCandidate(kAiA), mkCandidate(kAiB)],
    provenance: [mkProvenance(kAiA), mkProvenance(kAiB)],
    dismissed: deleted.timeline.dismissed,
    labels: kLabels,
    duration_us: 10000,
  });
  check(!replay.events.some((event) => event.event_id === kAiA),
    "同任务重放不复活已删除 AI 事件");

  const errManualDelete = catchError(() => draft.deleteAiDraftEvent(built, "manual-1", "task-1"));
  check(errManualDelete instanceof draft.AiDraftError &&
        errManualDelete.code === "event_not_ai_draft",
    "人工事件不通过 AI 草稿入口删除");
}

// ============================================================================
// 7. QC：逐段精确 event_id、三种结果与未检查/超时分离
// ============================================================================
console.log("QC：逐段结论与证据定位");
const kContext = {
  submission_id: "sub-1",
  round: 2,
  annotation_digest: "a".repeat(64),
  qc_ref_sha256: "b".repeat(64),
};
const kSegments = [
  { event_id: "e1", kind: "interval", label_id: kLabelA, start_us: 1000, end_us: 2000, record: "event" },
  { event_id: "e2", kind: "interval", label_id: kLabelA, start_us: 3000, end_us: 4000 },
  { event_id: "e3", kind: "interval", label_id: kLabelB, start_us: 5000, end_us: 6000 },
  { event_id: "e4", kind: "point", label_id: kLabelB, start_us: 7000, end_us: 7000 },
  { event_id: "e5", kind: "point", label_id: kLabelA, start_us: 8000, end_us: 8000 },
];
const mkEvidence = (nTimeUs, jsExtra = {}) => ({
  evidence_id: "ev-1",
  sha256: "c".repeat(64),
  path: "evidence/ev-1.jpg",
  locator: { time_us: nTimeUs, camera_key: "head", frame_index: 3, ...jsExtra },
});
const mkResult = (strId, strResult, jsExtra = {}) => ({
  event_id: strId,
  result: strResult,
  message: "模型说明",
  evidence: [],
  context: kContext,
  ...jsExtra,
});
{
  const view = qc.buildSegmentQcView({
    segments: kSegments,
    results: [
      mkResult("e1", "SUPPORTED", { message: "边界与标签一致", evidence: [mkEvidence(1200)] }),
      mkResult("e2", "PROBLEM", { message: "起点偏晚", evidence: [mkEvidence(3200)] }),
      mkResult("e3", "INSUFFICIENT_EVIDENCE", { message: "遮挡导致证据不足" }),
    ],
    timed_out_event_ids: ["e4"],
    current_context: kContext,
  });
  check(view.rows.length === 5, "每个固定段落恰好一行");
  check(view.rows.map((row) => row.event_id).join(",") === "e1,e2,e3,e4,e5",
    "行顺序沿用固定段落顺序，按精确 event_id 对齐");
  const byId = new Map(view.rows.map((row) => [row.event_id, row]));
  check(byId.get("e1").conclusion === "SUPPORTED" && byId.get("e1").state === "CURRENT",
    "SUPPORTED 是当前结论");
  check(byId.get("e1").event.record === "event",
    "固定段落保留既有正式事件字段（如 record）");
  check(byId.get("e1").seek_us === 1200 && byId.get("e1").evidence.length === 1,
    "证据链接带可定位 time_us");
  check(byId.get("e2").conclusion === "PROBLEM", "PROBLEM 独立展示");
  check(byId.get("e3").conclusion === "INSUFFICIENT_EVIDENCE" &&
        byId.get("e3").conclusion_text === "证据不足",
    "证据不足是独立结论");
  check(byId.get("e4").conclusion === "TIMEOUT" &&
        byId.get("e4").conclusion_text === "检查超时",
    "超时不是证据不足，也不是 AI 结果");
  check(byId.get("e5").conclusion === "NOT_CHECKED" &&
        byId.get("e5").conclusion_text === "未检查",
    "未检查与超时/证据不足分开");
  check(new Set(view.rows.map((row) => row.conclusion)).size === 5,
    "五种结论互不混同");
  check(view.rows.every((row) => !("approved" in row) && !("score" in row) && !("pass" in row)),
    "不推导 APPROVED/PASS/score");
  check(view.unmatched_result_event_ids.length === 0, "没有未匹配结果");
}

// ============================================================================
// 8. QC：STALE 与 CURRENT 分离
// ============================================================================
console.log("QC：旧 submission/round/digest 标为 STALE");
{
  const staleContext = { ...kContext, round: 1 };
  const view = qc.buildSegmentQcView({
    segments: kSegments.slice(0, 2),
    results: [
      mkResult("e1", "SUPPORTED", { context: staleContext, evidence: [mkEvidence(1200)] }),
      mkResult("e2", "PROBLEM", { evidence: [mkEvidence(3200)] }),
    ],
    current_context: kContext,
  });
  const byId = new Map(view.rows.map((row) => [row.event_id, row]));
  check(byId.get("e1").state === "STALE" && byId.get("e1").message.includes("旧"),
    "旧 round 的结果标记 STALE 并说明过期");
  check(byId.get("e2").state === "CURRENT", "同批当前结果保持 CURRENT");
  check(byId.get("e1").conclusion === "SUPPORTED", "STALE 不篡改原结果，只标记不可当当前结论");
}

// ============================================================================
// 9. QC：未匹配结果/非法结果/证据校验/消息清洗
// ============================================================================
console.log("QC：未匹配、非法枚举、证据与消息");
{
  const view = qc.buildSegmentQcView({
    segments: kSegments.slice(0, 1),
    results: [
      mkResult("e1", "SUPPORTED", { evidence: [mkEvidence(1200)] }),
      mkResult("missing", "SUPPORTED", { evidence: [mkEvidence(1300)] }),
    ],
    current_context: kContext,
  });
  check(view.unmatched_result_event_ids.includes("missing"),
    "未匹配任何固定段落的结果单独列出");

  const errCode = catchError(() => qc.buildSegmentQcView({
    segments: kSegments.slice(0, 1),
    results: [mkResult("e1", "APPROVED", { evidence: [mkEvidence(1200)] })],
    current_context: kContext,
  }));
  check(errCode instanceof qc.SegmentQcError && errCode.code === "invalid_result",
    "不假设更宽枚举；APPROVED 不被接受");

  const errEvidence = catchError(() => qc.buildSegmentQcView({
    segments: kSegments.slice(0, 1),
    results: [mkResult("e1", "SUPPORTED")],
    current_context: kContext,
  }));
  check(errEvidence instanceof qc.SegmentQcError &&
        errEvidence.code === "result_requires_evidence",
    "SUPPORTED/PROBLEM 必须带可定位证据");

  const errLocator = catchError(() => qc.buildSegmentQcView({
    segments: kSegments.slice(0, 1),
    results: [mkResult("e1", "PROBLEM", {
      evidence: [{ evidence_id: "ev-1", sha256: "c".repeat(64), locator: {} }],
    })],
    current_context: kContext,
  }));
  check(errLocator instanceof qc.SegmentQcError && errLocator.code === "malformed_evidence",
    "证据缺少 time_us locator 被拒绝");

  const errDuplicate = catchError(() => qc.buildSegmentQcView({
    segments: kSegments.slice(0, 1),
    results: [
      mkResult("e1", "SUPPORTED", { evidence: [mkEvidence(1200)] }),
      mkResult("e1", "PROBLEM", { evidence: [mkEvidence(1300)] }),
    ],
    current_context: kContext,
  }));
  check(errDuplicate instanceof qc.SegmentQcError && errDuplicate.code === "duplicate_result",
    "同一段落的重复结果被拒绝");

  const viewClean = qc.buildSegmentQcView({
    segments: kSegments.slice(0, 1),
    results: [mkResult("e1", "SUPPORTED", {
      message: "  a\u0000\n b  ",
      evidence: [mkEvidence(1200)],
    })],
    current_context: kContext,
  });
  check(viewClean.rows[0].message === "a b", "消息清洗控制字符并合并空白");
}

// ============================================================================
// 10. 纯逻辑边界：无网络、无路由、无按钮
// ============================================================================
console.log("纯逻辑：不包含网络/路由/按钮接线");
{
  for (const strFile of ["ai/draftTimeline.ts", "ai/segmentQc.ts"]) {
    const strSource = readFileSync(join(kRoot, "src", strFile), "utf8");
    check(!/fetch\(|XMLHttpRequest|\/v1\/|onClick|<button/.test(strSource),
      `${strFile} 不含网络/路由/按钮`);
  }
}

if (nFailed > 0) {
  console.error(`\nAI 工作台视图模型契约：${nFailed} 项失败`);
  process.exit(1);
}
console.log("\nAI 工作台视图模型契约全部通过");
