// 标注工作台纯逻辑测试（docs/lerobot-annotation-design.md §4.2、§7）。
//
// src/annotation/model.ts 不依赖 React 或浏览器 API，用 tsc 编译后直接用 node 跑，
// 与 test_client.mjs 同一做法（不引入打包器或测试框架依赖）。
// 运行：node web/test_annotation_model.mjs

import { strict as assert } from "node:assert";
import { execFileSync } from "node:child_process";
import { mkdtempSync } from "node:fs";
import { tmpdir } from "node:os";
import { join } from "node:path";
import { fileURLToPath, pathToFileURL } from "node:url";

const kRoot = new URL(".", import.meta.url).pathname;
const kSrc = new URL("./src/annotation/model.ts", import.meta.url).pathname;
const dir = mkdtempSync(join(tmpdir(), "sp-annot-model-"));
execFileSync(
  process.execPath,
  [fileURLToPath(new URL("./node_modules/typescript/bin/tsc", import.meta.url)), kSrc, "--outDir", dir, "--module", "esnext", "--target", "es2022",
   "--moduleResolution", "bundler", "--skipLibCheck"],
  { cwd: kRoot, stdio: "inherit" },
);
// model.ts 相对导入 ../api/client 的类型，tsc 因此保留目录层级（annotation/model.js）；
// 定位产物而不是假定平铺落盘，避免改导入时测试静默找不到模块。
const { readdirSync, statSync } = await import("node:fs");
const findModule = (strDir) => {
  for (const strEntry of readdirSync(strDir)) {
    const strPath = join(strDir, strEntry);
    if (statSync(strPath).isDirectory()) {
      const strFound = findModule(strPath);
      if (strFound) return strFound;
    } else if (strEntry === "model.js") {
      return strPath;
    }
  }
  return null;
};
const strModulePath = findModule(dir);
if (strModulePath === null) throw new Error("未找到编译产物 model.js");
const mod = await import(pathToFileURL(strModulePath).href);
const {
  assignTracks, clamp, cloneEvents, formatTick, formatTickAt, formatUs, hitTest,
  kMaxEvents, makeIntervalEvent, makePointEvent, moveEventTo, nearestFrameIndex, nearestFrameUs,
  nudgeEventEdge, noteBytes, noteExceedsByteLimit, noteValidationError,
  resolveCreationLabel, createIntervalEvent, createPointEvent,
  resizeEventTo, sortEvents, tickStepUs, trackCount, validateEvents, kMaxNoteBytes,
  kRenewIntervalMs, renewIntervalFor, leaseTtlFor, renewIntervalForTtl,
  resolveReviewKey, reviewFingerprint, validateEpisodeRecord, kMaxFailures,
  kFailureReasonList, kOutcomeList, orderReviewQueue, needsReview, priorityRank,
  resolveBlindSet, formatQcScore, isQueueMember, resolveAnnotationKey,
  cameraFinished, allCamerasFinished, makeEventId,
} = mod;

let nFailed = 0;
const check = (bCond, strWhat) => {
  if (bCond) console.log(`  ok  ${strWhat}`);
  else {
    nFailed += 1;
    console.log(`FAIL  ${strWhat}`);
  }
};

// ---- 帧吸附（§7：编辑手势吸附到源帧时间戳）----
const frames = [0, 33333, 66666, 100000, 133333];
check(nearestFrameUs(frames, 34000) === 33333, "吸附到最近帧（偏左）");
check(nearestFrameUs(frames, 50000) === 66666, "吸附到最近帧（等距时取右）");
check(nearestFrameUs(frames, -5) === 0, "低于首帧钳制到首帧");
check(nearestFrameUs(frames, 9e9) === 133333, "高于末帧钳制到末帧");
check(nearestFrameUs([], 123) === 123, "空帧表保持原值");

// ---- 帧号与边界帧级微调（标签先行创建后的边界编辑）----
check(nearestFrameIndex(frames, 34000) === 1, "帧号定位到最近帧");
check(nearestFrameIndex([], 5) === -1, "空帧表没有帧号");
const evNudge = makeIntervalEvent(frames, 33333, 100000, "a".repeat(32));
check(nudgeEventEdge(frames, evNudge, "start", -1, 133333).start_us === 0,
      "起点左移一帧");
check(nudgeEventEdge(frames, evNudge, "end", 1, 133333).end_us === 133333,
      "终点右移一帧");
check(nudgeEventEdge(frames, evNudge, "end", 10, 133333).end_us === 133333,
      "连续右移钳制到末帧");
check(nudgeEventEdge(frames, evNudge, "start", 10, 133333).start_us <
      nudgeEventEdge(frames, evNudge, "start", 10, 133333).end_us,
      "起点越过终点时保持 start < end");

// ---- 排序（与 JSONL 一致：start,end,event_id）----
const sorted = sortEvents([
  { event_id: "b", kind: "point", label_id: "0".repeat(32), start_us: 10, end_us: 10 },
  { event_id: "a", kind: "point", label_id: "0".repeat(32), start_us: 10, end_us: 10 },
  { event_id: "c", kind: "interval", label_id: "0".repeat(32), start_us: 5, end_us: 9 },
]);
check(sorted.map((e) => e.event_id).join("") === "cab", "按 (start,end,id) 排序");

// ---- 校验（§4.2）----
const okEvents = [
  { event_id: "e1", kind: "interval", label_id: "a".repeat(32), start_us: 0, end_us: 100 },
  { event_id: "e2", kind: "point", label_id: "b".repeat(32), start_us: 50, end_us: 50 },
];
check(validateEvents(okEvents, 1000) === null, "合法事件集通过预检");
check(validateEvents([{ ...okEvents[0], start_us: 100, end_us: 100 }], 1000) !== null,
  "区间起点==终点被拒");
check(validateEvents([{ ...okEvents[1], end_us: 60 }], 1000) !== null, "瞬时事件两点不等被拒");
check(validateEvents([okEvents[0], { ...okEvents[0] }], 1000) !== null, "重复 event_id 被拒");
check(validateEvents([{ ...okEvents[0], end_us: 2000 }], 1000) !== null, "超出时长被拒");
check(validateEvents([{ ...okEvents[0], note: "x".repeat(kMaxNoteBytes + 1) }], 1000) !== null,
  "备注超字节上限被拒");
check(noteBytes("中文") === 6, "备注按 UTF-8 字节计数");
check(validateEvents([{ ...okEvents[0], kind: "span" }], 1000) !== null, "非法 kind 被拒");

// ---- 备注自由文本（caption）：字节上限按 UTF-8 字节而非字符数 ----
// 服务端按 UTF-8 字节判定 512，CJK/emoji 的字符数远小于字节数，边界必须按字节算。
check(noteBytes("a".repeat(kMaxNoteBytes)) === kMaxNoteBytes, "ASCII 512 字符 = 512 字节");
check(noteBytes("😀") === 4, "emoji 按 4 个 UTF-8 字节计数");
check(noteValidationError(undefined) === null && noteValidationError(null) === null &&
  noteValidationError("") === null, "备注可缺省（undefined/null/空串合法）");
check(noteValidationError("a".repeat(kMaxNoteBytes)) === null, "恰好 512 字节通过");
check(noteValidationError("a".repeat(kMaxNoteBytes + 1)) !== null, "513 字节被拒");
check(noteExceedsByteLimit("a".repeat(kMaxNoteBytes)) === false &&
  noteExceedsByteLimit("a".repeat(kMaxNoteBytes + 1)) === true, "字节上限判据边界");
// 170 个 CJK 字 = 510 字节；再补 2 个 ASCII 恰好 512。
const strCjk512 = "中".repeat(170) + "ab";
check(noteBytes(strCjk512) === 512 && noteValidationError(strCjk512) === null,
  "CJK 恰好 512 字节通过（按字节不是按字符）");
check(noteValidationError(strCjk512 + "c") !== null, "CJK 补 1 字节 → 513 被拒");
// 128 个 emoji = 512 字节（JS length 256，但 UTF-8 是 512 字节）。
const strEmoji512 = "😀".repeat(128);
check(noteBytes(strEmoji512) === 512 && noteValidationError(strEmoji512) === null,
  "128 个 emoji 恰好 512 UTF-8 字节通过");
check(noteValidationError(strEmoji512 + "a") !== null, "emoji 再补 1 字节 → 513 被拒");
check(validateEvents([{ ...okEvents[0], note: strCjk512 }], 1000) === null,
  "模型预检接受 512 字节的 CJK 备注");
check(validateEvents([{ ...okEvents[0], note: strCjk512 + "c" }], 1000) !== null,
  "模型预检拒绝 513 字节的 CJK 备注");
check(noteValidationError("第一行\n第二行") === null,
  "备注接受换行（服务端只校验字符串/字节/UTF-8，AI caption 可含换行）");
check(noteValidationError("行尾\r\n\t缩进") === null, "备注接受 CR/LF/TAB 控制字符");
check(noteValidationError("bad\u0000note") === null, "备注接受 NUL 控制字符（服务端口径）");
check(noteValidationError("\ud800") !== null, "备注拒绝非法 UTF-8（孤立代理项）");
check(validateEvents([{ ...okEvents[0], note: "第一行\n第二行" }], 1000) === null,
  "模型预检接受含换行的备注");
check(noteValidationError("合法 caption 😀") === null, "普通自由文本走 note 字段");

// ---- v2 事件 attrs 预检（方案 §11.1）----
check(validateEvents([{ ...okEvents[0], attrs: { arm: "left" } }], 1000) === null,
  "合法 attrs.arm 通过预检");
check(validateEvents([{ ...okEvents[0], attrs: { arm: "both", object_id: "cup_01" } }], 1000) === null,
  "合法 attrs.arm+object_id 通过预检");
check(validateEvents([{ ...okEvents[0], attrs: { arm: "middle" } }], 1000) !== null,
  "attrs.arm 非 left/right/both 被拒");
check(validateEvents([{ ...okEvents[0], attrs: { object_id: "bad id!" } }], 1000) !== null,
  "attrs.object_id 含非法字符被拒");
check(validateEvents([{ ...okEvents[0], attrs: { object_id: "a".repeat(65) } }], 1000) !== null,
  "attrs.object_id 超过 64 字符被拒");
check(validateEvents([{ ...okEvents[0], attrs: { extra: 1 } }], 1000) !== null,
  "attrs 含未知键被拒");

// ---- v2 episode 记录预检（方案 §11.1）----
const kDur = 10_000_000;
check(validateEpisodeRecord(null, kDur) === null, "episode 缺省通过（旧客户端兼容）");
check(validateEpisodeRecord({ outcome: "success" }, kDur) === null, "outcome=success 通过");
check(validateEpisodeRecord(
  { outcome: "failure", failures: [{ reason: "missed_grasp", at_us: 5_200_000 }] }, kDur) === null,
  "failure + failures[] 通过");
check(validateEpisodeRecord(
  { instruction: { text: "把红色杯子放到盒子里。", lang: "zh", source: "annotator" } }, kDur) === null,
  "instruction 三字段通过");
check(validateEpisodeRecord({ outcome: "bad" }, kDur) !== null, "非法 outcome 被拒");
check(validateEpisodeRecord({}, kDur, { outcome: true }) !== null, "outcome 必填时缺失被拒");
check(validateEpisodeRecord({ failures: [{ reason: "not_in_vocab" }] }, kDur) !== null,
  "failures.reason 不在词表被拒");
check(validateEpisodeRecord(
  { failures: new Array(kMaxFailures + 1).fill({ reason: "slip" }) }, kDur) !== null,
  "failures 超过 16 项被拒");
check(validateEpisodeRecord({ failures: [{ reason: "slip", at_us: kDur + 1 }] }, kDur) !== null,
  "failures[].at_us 超出时长被拒");
check(validateEpisodeRecord({ instruction: { source: "guess" } }, kDur) !== null,
  "instruction.source 非法被拒");
check(validateEpisodeRecord({ instruction: { text: "x".repeat(1025) } }, kDur) !== null,
  "instruction.text 超过 1 KiB 被拒");
check(validateEpisodeRecord({ ontology_version: "v".repeat(65) }, kDur) !== null,
  "ontology_version 超过 64 字符被拒");
check(kFailureReasonList.length === 11 && kOutcomeList.length === 4,
  "受控词表项数固定（失败原因 11 / 结果 4）");

// ---- 审核队列排序（C-1，方案 §9.5）----
check(priorityRank("P0") < priorityRank("P1") && priorityRank("P1") < priorityRank("P2"),
  "优先级 P0 < P1 < P2");
const q = orderReviewQueue([
  { episode_index: 3, decision: "REVIEW", priority: "P2", s_event: 0.9, has_draft: false },
  { episode_index: 1, decision: "REVIEW", priority: "P0", s_event: 0.5, has_draft: false },
  { episode_index: 2, decision: "REVIEW", priority: "P1", s_event: 0.7, has_draft: false },
]);
check(q.map((x) => x.episode_index).join("") === "123", "审核队列按 P0>P1>P2 排序");
const q2 = orderReviewQueue([
  { episode_index: 5, decision: "REVIEW", priority: "P2", s_event: 0.8, has_draft: false },
  { episode_index: 4, decision: "REVIEW", priority: "P2", s_event: 0.6, has_draft: false },
]);
check(q2[0].episode_index === 4, "同级按 QC 分升序（最不确定先审）");
check(needsReview("REVIEW") && needsReview("REJECT") && !needsReview("PASS"),
  "仅 REVIEW/REJECT 进人工队列");

// ---- 拖拽创建（§4.2/§7）----
const made = makeIntervalEvent(frames, 70000, 120000, "c".repeat(32));
// 70000→66666，120000→133333（取最近帧，等距取右）。
check(made.kind === "interval" && made.start_us === 66666 && made.end_us === 133333,
  "拖拽创建区间并吸附两端");
const madeReverse = makeIntervalEvent(frames, 120000, 70000, "c".repeat(32));
check(madeReverse.start_us < madeReverse.end_us, "反向拖拽仍得到 start<end");
const madeDegenerate = makeIntervalEvent(frames, 50000, 50000, "c".repeat(32));
check(madeDegenerate.start_us < madeDegenerate.end_us, "退化拖拽撑开最小区间");
const madePoint = makePointEvent(frames, 51000, "d".repeat(32));
check(madePoint.kind === "point" && madePoint.start_us === madePoint.end_us,
  "瞬时事件 start==end 且吸附到帧");

// ---- 新建事件标签解析（标签可缺省：片段标签就是事件 note）----
const kLabelA = { label_id: "1".repeat(32), name: "抓取", color: "#112233", active: true };
const kLabelB = { label_id: "2".repeat(32), name: "放置", color: "#445566", active: true };
const kLabelOff = { label_id: "3".repeat(32), name: "旧标签", color: "#778899", active: false };
{
  const sole = resolveCreationLabel([kLabelA]);
  check(sole.kind === "ok" && sole.labelId === kLabelA.label_id,
    "唯一启用标签：无需显式选择即可解析");
  const madeSole = createIntervalEvent(frames, 0, 1000, [kLabelA]);
  check(madeSole.ok === true && madeSole.event.label_id === kLabelA.label_id &&
    madeSole.event.event_id.length === 32,
    "唯一启用标签：区间创建不要求显式选择，且 label_id 仍为 32 位十六进制");
  const madeSolePoint = createPointEvent(frames, 50000, [kLabelA]);
  check(madeSolePoint.ok === true && madeSolePoint.event.label_id === kLabelA.label_id,
    "唯一启用标签：瞬时创建不要求显式选择");

  const multiNoChoice = resolveCreationLabel([kLabelA, kLabelB]);
  check(multiNoChoice.kind === "ok" && multiNoChoice.labelId === undefined,
    "多个启用标签：未显式选择也允许创建（不猜标签）");
  const madeMulti = createIntervalEvent(frames, 0, 1000, [kLabelA, kLabelB]);
  check(madeMulti.ok === true && madeMulti.event.label_id === undefined &&
    !Object.prototype.hasOwnProperty.call(madeMulti.event, "label_id"),
    "多个启用标签：未显式选择创建不带 label_id 的事件（片段标签 = note）");
  const madeMultiPoint = createPointEvent(frames, 50000, [kLabelA, kLabelB]);
  check(madeMultiPoint.ok === true && madeMultiPoint.event.label_id === undefined,
    "多个启用标签：瞬时事件同样可创建且不带 label_id");

  const multiWithChoice = resolveCreationLabel([kLabelA, kLabelB], kLabelB.label_id);
  check(multiWithChoice.kind === "ok" && multiWithChoice.labelId === kLabelB.label_id,
    "多个启用标签：显式选择路径仍然可用");
  const madeChoice = createIntervalEvent(frames, 0, 1000, [kLabelA, kLabelB], kLabelB.label_id);
  check(madeChoice.ok === true && madeChoice.event.label_id === kLabelB.label_id,
    "多个启用标签：显式选择的区间事件使用所选标签");

  const noneActive = resolveCreationLabel([kLabelOff]);
  check(noneActive.kind === "ok" && noneActive.labelId === undefined,
    "没有启用标签：允许创建，片段标签由 note 承载");
  const madeNone = createIntervalEvent(frames, 0, 1000, [kLabelOff]);
  check(madeNone.ok === true && madeNone.event.label_id === undefined,
    "没有启用标签：创建不带 label_id 的事件");
  check(resolveCreationLabel([]).kind === "ok", "空标签列表：仍允许创建");

  const badExplicit = resolveCreationLabel([kLabelA, kLabelB], "f".repeat(32));
  check(badExplicit.kind === "none" && badExplicit.error.includes("未启用"),
    "显式选择未启用/不存在的标签：拒绝而不静默回退");
  const badIfActive = resolveCreationLabel([kLabelA, kLabelB], "not-32-hex");
  check(badIfActive.kind === "none", "显式选择非法 label_id：拒绝（不放宽显式选择）");
}
check(validateEvents([{ ...okEvents[0], label_id: undefined }], 1000) === null,
  "缺少 label_id 的事件通过预检（片段标签由 note 承载）");
check(validateEvents([{ ...okEvents[0], label_id: "not-32-hex" }], 1000) !== null,
  "提供 label_id 时仍必须是 32 位十六进制（未放宽）");
check(validateEvents([{ ...okEvents[0], label_id: "A".repeat(32) }], 1000) !== null,
  "label_id 必须是小写十六进制");

// ---- 平移与调整（保持整数微秒与吸附）----
const moved = moveEventTo(frames, { ...made }, 40000, 133333);
check(moved.start_us % 1 === 0 && frames.includes(moved.start_us), "整体平移吸附到帧");
check(moved.end_us - moved.start_us === made.end_us - made.start_us, "整体平移保持宽度");
const movedPast = moveEventTo(frames, { ...made }, 1e9, 133333);
check(movedPast.end_us <= 133333, "平移不越出时长");
const resizedEnd = resizeEventTo(frames, { ...made }, "end", 133333, 133333);
check(resizedEnd.end_us === 133333, "调整右端吸附并夹到时长");
const resizedFlip = resizeEventTo(frames, { ...made }, "start", 999999, 133333);
check(resizedFlip.start_us < resizedFlip.end_us, "调整起点越过终点时保持 start<end");
const resizedPoint = resizeEventTo(frames, { ...madePoint }, "end", 133333, 133333);
check(resizedPoint.start_us === resizedPoint.end_us, "瞬时事件不可拉伸");

// ---- 重叠布局（多层轨道）----
const vOverlap = [
  { event_id: "1", kind: "interval", label_id: "a".repeat(32), start_us: 0, end_us: 100 },
  { event_id: "2", kind: "interval", label_id: "a".repeat(32), start_us: 50, end_us: 150 },
  { event_id: "3", kind: "interval", label_id: "a".repeat(32), start_us: 200, end_us: 260 },
];
const tracks = assignTracks(vOverlap);
check(tracks[0] === 0 && tracks[1] === 1, "重叠事件分到不同轨道");
check(tracks[2] === 2, "不重叠事件也各占一层（不连成长条）");
check(trackCount(tracks) === 3, "每个事件一条轨道");
check(assignTracks([]).length === 0 && trackCount([]) === 0, "空事件集返回零轨道");

// ---- 命中测试（点选最细的事件）----
const vHit = [
  { event_id: "wide", kind: "interval", label_id: "a".repeat(32), start_us: 0, end_us: 100 },
  { event_id: "narrow", kind: "interval", label_id: "a".repeat(32), start_us: 40, end_us: 60 },
];
const hitTracks = assignTracks(vHit);
const nHit = hitTest(vHit, hitTracks, 50, hitTracks[1], 0);
check(vHit[nHit].event_id === "narrow", "命中测试选中更窄的事件");
check(hitTest(vHit, hitTracks, 500, 0, 0) === -1, "空白处不命中");

// ---- 格式化与刻度 ----
check(formatUs(1250000).startsWith("00:01.250"), "微秒格式化为 mm:ss.mmm");
check(formatUs(0) === "00:00.000", "零点格式化");
check(formatTick(65_000_000) === "1:05", "标尺刻度格式化为 m:ss");
// 亚秒刻度必须带十分位，否则相邻两格会折叠成同一 m:ss（§7 标尺可读性）。
check(formatTickAt(500_000, 100_000) === "0:00.5", "亚秒刻度带十分位");
check(formatTickAt(1_000_000, 100_000) === "0:01.0", "1 秒刻度带十分位");
check(formatTickAt(5_000_000, 1_000_000) === "0:05", "整秒刻度不带十分位");
// 刻度间隔随可视时长增长（放大时更细，全览时更粗）。
check(tickStepUs(1_000_000, 1000, 68) === 100_000, "1 秒窗口用 0.1 秒刻度");
check(tickStepUs(60_000_000, 1000, 68) === 5_000_000, "60 秒窗口用 5 秒刻度");
check(tickStepUs(1_000_000, 1000, 68) < tickStepUs(60_000_000, 1000, 68),
  "刻度间隔随窗口放大");
check(clamp(15, 0, 10) === 10 && clamp(-3, 0, 10) === 0, "clamp 边界");
check(cloneEvents(okEvents)[0] !== okEvents[0], "克隆事件得到独立对象");

// §4.2 续租间隔：按领取时观测到的租约时长 TTL 计算（TTL/3，夹在 [1s, 30s]），
// 不再写死 30 秒、也不再按"本机时钟 - 服务端到期时刻"退化。
const kBaseMs = Date.parse("2026-10-08T00:00:00Z");
check(renewIntervalFor("2026-10-08T00:01:30Z", kBaseMs) === 30_000, "90 秒租约按上限 30 秒续租");
check(renewIntervalFor("2026-10-08T00:00:30Z", kBaseMs) === 10_000,
  "30 秒租约（配置下限）按 1/3 = 10 秒续租，不再写死 30 秒");
check(renewIntervalFor(null, kBaseMs) === kRenewIntervalMs, "缺到期时间回落默认 30 秒");
check(renewIntervalFor("not-a-date", kBaseMs) === kRenewIntervalMs, "到期时间非法回落默认值");

console.log("续租间隔：本机时钟快于服务端时不得退化成每秒续租");
// 本机时钟快 90 秒：租约 90 秒，Date.parse(expires)-Date.now() = 0 → 旧实现返回 1 秒死循环。
// 新口径把已到期/时钟过快的观测时长夹到租约下限，再取 1/3 = 10 秒。
check(leaseTtlFor("2026-10-08T00:00:00Z", kBaseMs + 90_000) === 30_000,
  "时钟快 90 秒：观测时长被夹到租约下限 30 秒（不是 0）");
check(renewIntervalFor("2026-10-08T00:00:00Z", kBaseMs + 90_000) === 10_000,
  "时钟快 90 秒：续租间隔为 30s/3 = 10s，不是 1s（旧实现每秒续租且不停）");
check(renewIntervalFor("2026-10-08T00:00:00Z", kBaseMs + 600_000) === 10_000,
  "时钟快 10 分钟：仍夹到下限，不会塌成 0/1 秒");
// TTL 直接入参：TTL/3 且夹在 [1s,30s]。
check(renewIntervalForTtl(90_000) === 30_000, "TTL=90s → 30s");
check(renewIntervalForTtl(60_000) === 20_000, "TTL=60s → 20s");
check(renewIntervalForTtl(0) === 1_000 && renewIntervalForTtl(1_000) === 1_000,
  "极小 TTL 夹到下限 1s");

console.log("审核决策幂等键：随机键、不拼业务字段、同一意图失败可复用");
{
  const jsReviewA = { decision: "ACCEPT", rule_ids: ["R-TIME-01"], reason: "ok" };
  const jsReviewB = { decision: "ACCEPT", rule_ids: ["R-TIME-01"], reason: "ok" };
  const t1 = resolveReviewKey(null, jsReviewA);
  // 首次：生成随机键，长度远小于 128，不含业务字段。
  check(t1.strKey.length > 0 && t1.strKey.length <= 128,
    `键长度 ≤128（实际 ${t1.strKey.length}）`);
  check(/^[\x20-\x7e]+$/.test(t1.strKey), "键仅可打印 ASCII");
  check(t1.strKey.startsWith("web-annot-review-"), "键带固定前缀");
  check(!t1.strKey.includes("ACCEPT") && !t1.strKey.includes("R-TIME-01"),
    "键不拼接业务字段（决策/规则不进入键）");
  check(t1.bRetriable === false, "新键默认不可重试（成功前不视为同一意图）");
  // 可重试失败后同一意图复用同一键。
  const t2 = resolveReviewKey({ ...t1, bRetriable: true }, jsReviewB);
  check(t2.strKey === t1.strKey, "同一意图的可重试失败：复用同一键");
  // 不同审核意图（reason 变）→ 新键。
  const jsReviewC = { decision: "ACCEPT", rule_ids: ["R-TIME-01"], reason: "换个理由" };
  const t3 = resolveReviewKey({ ...t1, bRetriable: true }, jsReviewC);
  check(t3.strKey !== t1.strKey, "输入变化（reason）→ 新键");
  // 同一决策重做（上一次已成功、不可重试）→ 新键：ACCEPT→ESCALATE→ACCEPT 第三次不判回放。
  const t4 = resolveReviewKey({ ...t1, bRetriable: false }, jsReviewA);
  check(t4.strKey !== t1.strKey, "同一意图成功后再做同决策 → 新键（不被当回放）");
  // 两次独立意图（含同输入）→ 不同随机键（不同审核人/不同标签页不互判回放）。
  const r1 = resolveReviewKey(null, jsReviewA);
  const r2 = resolveReviewKey(null, jsReviewA);
  check(r1.strKey !== r2.strKey, "两次独立意图用不同随机键（不同审核人不互判回放）");
  check(reviewFingerprint(jsReviewA) === reviewFingerprint(jsReviewB),
    "同一输入指纹相同（键顺序无关）");
  check(reviewFingerprint(jsReviewA) !== reviewFingerprint(jsReviewC),
    "不同输入指纹不同");
}

// ---- 盲审名单（§9.5/C-3）：报表优先，缺失时确定性 10% 回退 ----
check(JSON.stringify(resolveBlindSet([3, 9], [0, 1, 2, 3, 4, 5, 6, 7, 8, 9])) === "[3,9]",
  "盲审名单以 QC 包抽样报表的 blind 为准（队列页与工作台同源）");
check(resolveBlindSet([], [0, 1, 2]).length === 0, "报表给出空名单时不回退（确实没有盲审任务）");
const vFallback = resolveBlindSet(null, [0, 1, 2, 3, 4, 5, 6, 7, 8, 9]);
check(vFallback.length === 1 && vFallback[0] === 0, "无报表时按 10% 回退（10 条取 1 条）");
check(JSON.stringify(resolveBlindSet(null, [7, 8, 9])) === "[7]", "少量 episode 至少取 1 条且取首项");
check(JSON.stringify(resolveBlindSet(null, [])) === "[]", "无 episode 时盲审名单为空");
check(resolveBlindSet(null, [0, 1, 2, 3, 4, 5, 6, 7, 8, 9], 3)[0] === 3,
  "回退名单按 seed 轮换（刷新换一组）");
check(JSON.stringify(resolveBlindSet(null, [0, 1], 5)) ===
  JSON.stringify(resolveBlindSet(null, [0, 1], 1)), "同一 seed 结果确定（可复现）");
check(JSON.stringify(resolveBlindSet([4], [0, 1], 9)) === "[4]", "有报表时 seed 不生效");

// ---- 「QC 分」展示（§11.2：0–100 整数；无可用核心事件分为 null）----
check(formatQcScore(87.4) === "87" && formatQcScore(100) === "100", "QC 分按整数展示");
check(formatQcScore(0) === "0" && formatQcScore(null) === "-" &&
  formatQcScore(undefined) === "-", "0 分与无分区分（无分显示 -）");

// ---- 队列成员（§9.2）：需人工的判定或抽中样本 ----
check(isQueueMember("REVIEW", false) && isQueueMember("REJECT", false), "REVIEW/REJECT 进队列");
check(isQueueMember("PASS", true), "PASS 被抽中后进队列（抽检任务入口）");
check(!isQueueMember("PASS", false), "未抽中的 PASS 不进队列");

// ---- 快捷键 → 动作的纯判定----
// 三个状态（编辑权 / 可修改 / 冻结）语义不同，曾因条件组合写反而导致删除/空格全失效；
// 纯函数 + 契约测试钉住，避免只能靠端到端发现。
check(typeof resolveAnnotationKey === "function", "resolveAnnotationKey 已导出");
const kKey = (strKey, js = {}) => resolveAnnotationKey(strKey, {
  bMetaOrCtrl: false, bHasSelection: false, bHasLease: true, bCanMutate: true, bFrozen: false,
  ...js,
});
check(kKey("Delete", { bHasSelection: true }) === "delete",
  "删除键：已选中且可修改 → delete（回归：曾恒提前返回而失效）");
check(kKey("Backspace", { bHasSelection: true }) === "delete", "退格键同删除");
check(kKey("Delete", { bHasSelection: false }) === "",
  "删除键：未选中 → 不处理（不得误删/清空选中）");
check(kKey("Delete", { bHasSelection: true, bCanMutate: false }) === "",
  "删除键：不可修改（提交锁）→ 不处理");
check(kKey("Delete", { bHasSelection: true, bFrozen: true }) === "", "删除键：冻结期间 → 不处理");
check(kKey(" ") === "toggle-play",
  "空格：持租约即播放/暂停（回归：曾要求 !可修改 导致恒不触发）");
check(kKey(" ", { bCanMutate: false }) === "toggle-play",
  "空格：提交锁不应阻断播放（播放不是修改操作）");
check(kKey(" ", { bHasLease: false }) === "", "空格：无编辑权 → 不处理");
check(kKey(" ", { bFrozen: true }) === "", "空格：冻结期间 → 不处理");
check(kKey("z", { bMetaOrCtrl: true }) === "undo", "Ctrl/Cmd+Z → 撤销");
check(kKey("z", { bMetaOrCtrl: true, bFrozen: true }) === "", "冻结期间撤销不响应");
check(kKey("ArrowLeft") === "step-prev" && kKey("ArrowRight") === "step-next",
  "左右方向键 → 步进一帧");
check(kKey("a") === "", "无关按键 → 不处理");

// ---- 相机"已终结"判定----
// 加载失败的路必须算终结，否则"全部终结"恒假、rAF 空转、播放永不结束。
const kReady = { bExists: true, bError: false, nReadyState: 4, bEnded: true };
const kPlaying = { bExists: true, bError: false, nReadyState: 4, bEnded: false };
const kLoading = { bExists: true, bError: false, nReadyState: 0, bEnded: false };
const kFailed = { bExists: true, bError: true, nReadyState: 0, bEnded: false };
const kAbsent = { bExists: false, bError: false, nReadyState: 0, bEnded: false };
check(cameraFinished(kReady), "已到末帧 → 终结");
check(!cameraFinished(kPlaying), "播放中未到末帧 → 未终结");
check(!cameraFinished(kLoading), "仍在加载 → 未终结（继续等待，不误暂停）");
check(cameraFinished(kFailed),
  "加载失败 → 终结（回归：旧实现认未终结，导致播放永不结束）");
check(cameraFinished(kAbsent), "元素缺失 → 终结（不算阻塞）");
check(allCamerasFinished([kReady, kFailed]), "一就绪到帧 + 一加载失败 → 整段结束");
check(!allCamerasFinished([kReady, kLoading]), "有相机仍在加载 → 不结束（沿用原意）");
check(!allCamerasFinished([kReady, kPlaying]), "有相机仍在播放 → 不结束");
check(!allCamerasFinished([]), "空网格 → 不算结束（避免误判）");
check(allCamerasFinished([kReady, kReady]), "全部到帧 → 结束");

// ---- 事件 ID 生成（B5-6.9-04、整批开发设计 §8.3）----
// crypto.randomUUID / crypto.subtle 只在安全上下文（HTTPS、localhost）存在；内网明文 HTTP
// 访问时二者为 undefined。事件 ID 与传输作业 ID 都走 makeEventId，因此它不得依赖
// randomUUID，且在没有加密随机源时仍要给出 32 位十六进制、互不重复的 ID：JSONL 契约
// （docs/lerobot-annotation-design.md §4.2）要求 event_id 在同一 episode 内唯一。
const kIdPattern = /^[0-9a-f]{32}$/;
const kIdSamples = 20000;
const strIdSignatures = [];
const withInsecureEnv = (jsCrypto, fnRandom, fnRun) => {
  const jsCryptoBefore = Object.getOwnPropertyDescriptor(globalThis, "crypto");
  const fnRandomBefore = Math.random;
  Object.defineProperty(globalThis, "crypto", { value: jsCrypto, configurable: true, writable: true });
  if (fnRandom) Math.random = fnRandom;
  try {
    return fnRun();
  } finally {
    if (jsCryptoBefore) Object.defineProperty(globalThis, "crypto", jsCryptoBefore);
    else delete globalThis.crypto;
    Math.random = fnRandomBefore;
  }
};
const collectIds = () => {
  const setIds = new Set();
  let bFormatOk = true;
  for (let i = 0; i < kIdSamples; i += 1) {
    const strId = makeEventId();
    if (!kIdPattern.test(strId)) bFormatOk = false;
    setIds.add(strId);
  }
  return { nUnique: setIds.size, bFormatOk };
};
// 退化环境（1）：明文 HTTP——crypto 仍在但没有 randomUUID/subtle。把 randomUUID 换成会
// 抛错的桩：调用它就等于暴露"依赖安全上下文 API"，而不是静默生成不同 ID。
const jsRealCrypto = globalThis.crypto;
const jsHttpCrypto = {
  getRandomValues: (arr) => jsRealCrypto.getRandomValues(arr),
  randomUUID: () => { throw new Error("randomUUID 只在安全上下文可用"); },
};
const jsHttp = withInsecureEnv(jsHttpCrypto, null, collectIds);
check(jsHttp.bFormatOk, "无 randomUUID 的 HTTP 环境：ID 仍是 32 位小写十六进制");
check(jsHttp.nUnique === kIdSamples,
  `无 randomUUID 的 HTTP 环境：${kIdSamples} 个 ID 互不重复（唯一 ${jsHttp.nUnique}）`);
// 退化环境（2）：crypto 完全缺失且熵源被桩成常量。唯一性不能只押在 Math.random 上——
// 否则弱/被桩化的随机源会让所有 ID 相同，这与"不得把唯一性降到会碰撞的程度"相悖。
const jsNoCrypto = withInsecureEnv(undefined, () => 0.5, collectIds);
check(jsNoCrypto.bFormatOk, "无 crypto 且 Math.random 退化为常量：ID 仍是 32 位小写十六进制");
check(jsNoCrypto.nUnique === kIdSamples,
  `无 crypto 且 Math.random 退化为常量：${kIdSamples} 个 ID 互不重复（唯一 ${jsNoCrypto.nUnique}）`);
// 恢复默认环境后必须仍走加密随机源：ID 不能退化成"固定前缀 + 递增计数"的可预测序列。
const jsNormal = collectIds();
check(jsNormal.bFormatOk && jsNormal.nUnique === kIdSamples, "默认环境：ID 唯一且格式不变");
const setPrefixes = new Set();
for (let i = 0; i < 64; i += 1) setPrefixes.add(makeEventId().slice(0, 8));
strIdSignatures.push(setPrefixes.size);
check(strIdSignatures[0] > 8,
  `默认环境仍取随机源（64 个 ID 的前 8 位有 ${strIdSignatures[0]} 种，未收敛为计数器）`);

console.log(nFailed === 0 ? "标注模型测试全部通过" : `标注模型测试失败 ${nFailed} 项`);
process.exit(nFailed === 0 ? 0 : 1);
