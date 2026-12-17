/**
 * 事件标注工作台的纯逻辑（docs/lerobot-annotation-design.md §4.2、§7）。
 *
 * - 不依赖 React 与浏览器 API（TextEncoder 由 node 提供），可被 node 直接编译测试。
 * - 校验函数只做即时反馈，服务端仍是权威判定。
 * - 续租以服务端剩余时长与单调时钟为准；按 expires_at 估算的路径只作旧调用点兼容。
 */

import type {
  AnnotationEpisodeRecord,
  AnnotationEvent,
  AnnotationEventAttrs,
  AnnotationFailureReason,
  AnnotationLabel,
  AnnotationOutcome,
} from "../api/client";

// 与后端一致的约束（§4.2）：每 episode ≤500 事件、备注 ≤512 UTF-8 字节。
export const kMaxEvents = 500;
export const kMaxNoteBytes = 512;
// episode 记录约束（方案 §11.1）：failures ≤16、instruction.text ≤1 KiB、lang ≤16、
// ontology_version ≤64。object_id 为 ≤64 字符的 [A-Za-z0-9_.:-] 串。
export const kMaxFailures = 16;
export const kMaxInstructionBytes = 1024;
export const kMaxOntologyVersionChars = 64;
export const kMaxObjectIdChars = 64;
// 失败原因受控词表（方案 §6.3，固定 11 项）。本模块无运行时依赖，词表以本地常量定义，
// client.ts 的 AnnotationFailureReason 类型从这里取。
export const kFailureReasonList: readonly AnnotationFailureReason[] = [
  "missed_grasp", "slip", "wrong_object", "wrong_place", "collision",
  "occlusion", "out_of_reach", "planning_error", "operator_error",
  "hardware_error", "unknown",
] as const;
export const kOutcomeList: readonly AnnotationOutcome[] = [
  "success", "partial_success", "failure", "ambiguous",
] as const;
// 界面文案：服务端枚举只进 JSONL，不进操作员的选项文字。
export const kOutcomeText: Record<AnnotationOutcome, string> = {
  success: "成功",
  partial_success: "部分成功",
  failure: "失败",
  ambiguous: "存疑",
};
export const kFailureReasonText: Record<AnnotationFailureReason, string> = {
  missed_grasp: "未抓到",
  slip: "打滑",
  wrong_object: "抓错物体",
  wrong_place: "放错位置",
  collision: "碰撞",
  occlusion: "遮挡",
  out_of_reach: "超出可达范围",
  planning_error: "规划错误",
  operator_error: "操作失误",
  hardware_error: "硬件故障",
  unknown: "未知",
};

/**
 * 找与 `us` 最近的源帧时间戳（§7：编辑手势吸附到源帧）。
 *
 * @param frames 升序帧时间戳（µs）。
 * @param us 目标时刻（µs）。
 * @returns 最近的帧时间戳；空数组原样返回 `us`。
 */
export function nearestFrameUs(frames: number[], us: number): number {
  if (frames.length === 0) return us;
  let lo = 0;
  let hi = frames.length - 1;
  if (us <= frames[0]) return frames[0];
  if (us >= frames[hi]) return frames[hi];
  while (lo + 1 < hi) {
    const mid = (lo + hi) >> 1;
    if (frames[mid] <= us) lo = mid;
    else hi = mid;
  }
  return us - frames[lo] <= frames[hi] - us ? frames[lo] : frames[hi];
}

/**
 * 找与 `us` 最近的源帧序号（0 基）。
 *
 * 时间轴显示「#帧」与端点微调都以它为准。
 *
 * @param frames 升序帧时间戳（µs）。
 * @param us 目标时刻（µs）。
 * @returns 帧序号；空数组返回 -1。
 */
export function nearestFrameIndex(frames: number[], us: number): number {
  if (frames.length === 0) return -1;
  let lo = 0;
  let hi = frames.length - 1;
  if (us <= frames[0]) return 0;
  if (us >= frames[hi]) return hi;
  while (lo + 1 < hi) {
    const mid = (lo + hi) >> 1;
    if (frames[mid] <= us) lo = mid;
    else hi = mid;
  }
  return us - frames[lo] <= frames[hi] - us ? lo : hi;
}

/**
 * 按帧数微调事件端点。
 *
 * 帧吸附与 cross 约束仍由 resizeEventTo 完成，保证 start < end 且不越出 episode 时长。
 *
 * @param frames 升序帧时间戳（µs）。
 * @param ev 待调整的事件。
 * @param edge 调整起点还是终点。
 * @param nFrames 带符号帧数，正数向右（时间增大）。
 * @param durationUs episode 时长（µs），0 表示未知、不设上界。
 * @returns 新事件；瞬时事件、空帧表或 `nFrames` 为 0 时原样返回。
 */
export function nudgeEventEdge(
  frames: number[],
  ev: AnnotationEvent,
  edge: "start" | "end",
  nFrames: number,
  durationUs: number,
): AnnotationEvent {
  if (ev.kind === "point" || frames.length === 0 || nFrames === 0) return ev;
  const nNow = nearestFrameIndex(frames, edge === "start" ? ev.start_us : ev.end_us);
  if (nNow < 0) return ev;
  const nNext = Math.max(0, Math.min(frames.length - 1, nNow + nFrames));
  if (nNext === nNow) return ev;
  return resizeEventTo(frames, ev, edge, frames[nNext], durationUs);
}

/**
 * 按 (start_us, end_us, event_id) 排序，与 JSONL 一致（§4.3）。
 *
 * @param events 事件列表，不修改入参。
 * @returns 新数组。
 */
export function sortEvents(events: AnnotationEvent[]): AnnotationEvent[] {
  return [...events].sort((a, b) => {
    if (a.start_us !== b.start_us) return a.start_us - b.start_us;
    if (a.end_us !== b.end_us) return a.end_us - b.end_us;
    return a.event_id < b.event_id ? -1 : a.event_id > b.event_id ? 1 : 0;
  });
}

/**
 * 备注的 UTF-8 字节数。
 *
 * 服务端按字节计上限，字符数不等于字节数。
 *
 * @param note 备注文本，可缺省。
 * @returns 字节数；空值返回 0。
 */
export function noteBytes(note?: string): number {
  return note ? new TextEncoder().encode(note).length : 0;
}

/**
 * 备注是否超过 UTF-8 字节上限。
 *
 * 服务端按 UTF-8 字节数判定，字符数（尤其 emoji/CJK）不等于字节数；模型预检与
 * 编辑器侧的长度守卫必须共用同一个判据，避免两处口径漂移。
 *
 * @param note 备注文本，可缺省。
 * @returns true 表示超过 `kMaxNoteBytes`。
 */
export function noteExceedsByteLimit(note?: string | null): boolean {
  return noteBytes(note ?? undefined) > kMaxNoteBytes;
}

// JS 字符串是 UTF-16：孤立的代理项编码成 UTF-8 时会变成 U+FFFD，不再是用户输入的内容。
// 服务端 validUtf8 只认合法 UTF-8，因此这里把孤立代理项判为不合法。
function hasLoneSurrogate(strText: string): boolean {
  for (let i = 0; i < strText.length; i += 1) {
    const nCode = strText.charCodeAt(i);
    if (nCode >= 0xd800 && nCode <= 0xdbff) {
      const nNext = strText.charCodeAt(i + 1);
      if (!(nNext >= 0xdc00 && nNext <= 0xdfff)) return true;
      i += 1;
    } else if (nCode >= 0xdc00 && nCode <= 0xdfff) {
      return true;
    }
  }
  return false;
}

/**
 * 备注合法性预检（与服务端 note 约束同一口径）。
 *
 * - 可缺省：`undefined` / `null` / 空串都合法。
 * - 必须是合法 UTF-8（拒绝孤立代理项）。
 * - 控制字符（含 `\n` / `\r` / `\t`）合法：服务端只校验字符串、字节数与 UTF-8，
 *   AI 导入的 caption 也可能带换行。
 * - UTF-8 字节数 ≤ `kMaxNoteBytes`。
 *
 * @param note 备注文本，可缺省。
 * @returns 第一条错误说明；合法返回 null。
 */
export function noteValidationError(note?: string | null): string | null {
  if (note === undefined || note === null) return null;
  if (typeof note !== "string") return "note 必须是字符串";
  if (noteExceedsByteLimit(note)) return `note 超过 ${kMaxNoteBytes} 字节`;
  if (hasLoneSurrogate(note)) return "note 不是合法 UTF-8";
  return null;
}

// attrs 合法键（§4.2 v2）：未知键一律拒绝，与草稿校验和序列化同一口径。
const kAttrKeys = ["arm", "object_id"];

function validateAttrs(attrs: AnnotationEventAttrs): string | null {
  for (const key of Object.keys(attrs)) {
    if (!kAttrKeys.includes(key)) return `attrs 含未知键: ${key}`;
  }
  const arm = attrs.arm;
  if (arm !== undefined && arm !== null &&
      arm !== "left" && arm !== "right" && arm !== "both") {
    return "attrs.arm 只能是 left/right/both";
  }
  const objectId = attrs.object_id;
  if (objectId !== undefined && objectId !== null) {
    if (typeof objectId !== "string" || objectId.length === 0 ||
        objectId.length > kMaxObjectIdChars ||
        !/^[A-Za-z0-9_.:-]+$/.test(objectId)) {
      return "attrs.object_id 必须是 ≤64 字符的 [A-Za-z0-9_.:-] 串";
    }
  }
  return null;
}

/**
 * 事件合法性预检（§4.2）。
 *
 * 服务端仍是权威判定；这里只做即时反馈，避免把明显非法的草稿发出去。
 *
 * @param events 待校验事件列表。
 * @param durationUs episode 时长（µs），0 表示未知、不校时间上界。
 * @returns 第一条错误说明；全部合法返回 null。
 */
export function validateEvents(events: AnnotationEvent[], durationUs: number): string | null {
  if (events.length > kMaxEvents) return `事件数量超过上限 ${kMaxEvents}`;
  const ids = new Set<string>();
  for (const ev of events) {
    if (!ev.event_id) return "事件缺少 event_id";
    if (ids.has(ev.event_id)) return "event_id 在同一 episode 内必须唯一";
    ids.add(ev.event_id);
    if (ev.kind !== "interval" && ev.kind !== "point") return "kind 只能是 interval 或 point";
    // label_id 可缺省：此时片段标签即事件自己的 note，提交前由客户端提升为项目标签。
    // 一旦提供，仍必须是 32 位小写十六进制。
    if (ev.label_id !== undefined && ev.label_id !== null &&
        !/^[0-9a-f]{32}$/.test(ev.label_id)) {
      return "label_id 必须是 32 位十六进制";
    }
    if (ev.kind === "interval") {
      if (ev.start_us >= ev.end_us) return "区间事件要求 start_us < end_us";
    } else if (ev.start_us !== ev.end_us) {
      return "瞬时事件要求 start_us == end_us";
    }
    if (durationUs > 0 && ev.end_us > durationUs) return "事件时间超出 episode 时长";
    const strNoteError = noteValidationError(ev.note);
    if (strNoteError !== null) return strNoteError;
    if (ev.attrs !== undefined && ev.attrs !== null) {
      const strAttrs = validateAttrs(ev.attrs);
      if (strAttrs !== null) return strAttrs;
    }
  }
  return null;
}

/**
 * episode 记录预检（方案 §11.1）。
 *
 * 工作台把 outcome 设为必填：未选结果时提示，但服务端仍接受 null。
 *
 * @param record 记录体；null/undefined 在 outcome 必填时返回提示。
 * @param durationUs episode 时长（µs），0 表示未知、不校 at_us 上界。
 * @param optRequired.outcome 为 true 时要求 outcome 非空。
 * @returns 第一条错误说明；全部合法返回 null。
 */
export function validateEpisodeRecord(
  record: AnnotationEpisodeRecord | null | undefined,
  durationUs: number,
  optRequired: { outcome?: boolean } = {},
): string | null {
  if (record === null || record === undefined) {
    return optRequired.outcome ? "请选择本 episode 的结果（outcome）" : null;
  }
  const outcome = record.outcome;
  if (outcome !== undefined && outcome !== null &&
      outcome !== "success" && outcome !== "partial_success" &&
      outcome !== "failure" && outcome !== "ambiguous") {
    return "outcome 只能是 success/partial_success/failure/ambiguous 或 null";
  }
  if (optRequired.outcome && (outcome === undefined || outcome === null)) {
    return "请选择本 episode 的结果（outcome）";
  }
  const ontology = record.ontology_version;
  if (ontology !== undefined && ontology !== null) {
    if (typeof ontology !== "string" || ontology.length > kMaxOntologyVersionChars) {
      return `ontology_version 必须是 ≤${kMaxOntologyVersionChars} 字符的字符串`;
    }
  }
  const instruction = record.instruction;
  if (instruction !== undefined && instruction !== null) {
    if (typeof instruction !== "object") return "instruction 必须是对象或 null";
    if (instruction.text !== undefined && instruction.text !== null) {
      if (typeof instruction.text !== "string") return "instruction.text 必须是字符串";
      if (new TextEncoder().encode(instruction.text).length > kMaxInstructionBytes) {
        return "instruction.text 超过 1 KiB";
      }
    }
    if (instruction.lang !== undefined && instruction.lang !== null) {
      if (typeof instruction.lang !== "string" || instruction.lang.length > 16) {
        return "instruction.lang 必须是 ≤16 字符的字符串";
      }
    }
    const source = instruction.source;
    if (source !== undefined && source !== null &&
        source !== "annotator" && source !== "dataset" && source !== "station_sidecar") {
      return "instruction.source 只能是 annotator/dataset/station_sidecar";
    }
  }
  const failures = record.failures;
  if (failures !== undefined && failures !== null) {
    if (!Array.isArray(failures)) return "failures 必须是数组";
    if (failures.length > kMaxFailures) return `failures 超过 ${kMaxFailures} 项`;
    for (const item of failures) {
      if (item === null || typeof item !== "object") return "failures 每项必须是对象";
      const reason = item.reason;
      if (typeof reason !== "string" || reason.length === 0 || reason.length > 64) {
        return "failures[].reason 缺失或过长";
      }
      if (!kFailureReasonList.includes(reason as AnnotationFailureReason)) {
        return `failures[].reason 不在受控词表: ${reason}`;
      }
      if (item.at_us !== undefined && item.at_us !== null) {
        if (!Number.isInteger(item.at_us) || item.at_us < 0) {
          return "failures[].at_us 必须是非负整数微秒";
        }
        if (durationUs > 0 && item.at_us > durationUs) return "failures[].at_us 超出 episode 时长";
      }
    }
  }
  return null;
}

// 非加密路径下的进程内计数：见 makeEventId 的退化分支。
let s_nFallbackSeq = 0;

/**
 * 生成 32 位十六进制事件 ID。
 *
 * - 不用 `crypto.randomUUID`：它只在安全上下文可用，内网明文 HTTP 部署会直接抛错，
 *   与 api/client.ts 的幂等键同一考量；`crypto.subtle` 同理，只用 `getRandomValues`。
 * - 形态是既有契约：JSONL 的 event_id 限 1–64 字符、无控制字符、同 episode 唯一
 *   （docs/lerobot-annotation-design.md §4.2），服务端只校验长度与唯一性，不认 UUID。
 *
 * @returns 32 位小写十六进制串。
 */
export function makeEventId(): string {
  const arr = new Uint8Array(16);
  if (typeof globalThis.crypto?.getRandomValues === "function") {
    globalThis.crypto.getRandomValues(arr);
  } else {
    // 没有 getRandomValues 时不能只押在 Math.random 上：随机源可能被桩化或质量不足，
    // 那样每次调用都得到同一个 ID（event_id 重复、幂等键退化成常量）。
    // - 高 8 字节放进程内单调计数，唯一性由计数结构性保证。
    // - 低 8 字节填时钟与随机源，只用于跨进程/跨会话区分，不承担唯一性。
    const view = new DataView(arr.buffer);
    s_nFallbackSeq += 1;
    view.setBigUint64(0, BigInt(s_nFallbackSeq), false);
    view.setUint16(8, Math.floor(Date.now() / 0x100000000) & 0xffff, false);
    view.setUint32(10, Date.now() >>> 0, false);
    view.setUint16(14, Math.floor(Math.random() * 0x10000) & 0xffff, false);
  }
  return Array.from(arr, (b) => b.toString(16).padStart(2, "0")).join("");
}

/**
 * 构造可编辑的事件副本。
 *
 * label_name 由服务端附带，编辑时不需要，原样保留供只读展示。
 *
 * @param events 已发布的事件。
 * @returns 逐项浅拷贝的新数组。
 */
export function cloneEvents(events: AnnotationEvent[]): AnnotationEvent[] {
  return events.map((e) => ({ ...e }));
}

/**
 * 判定单路相机是否已终结。
 *
 * 用于「无可用主时钟时是否结束整段播放」。
 *
 * - 元素不存在：不算阻塞，视为终结。
 * - 加载失败（error 非空）：视为终结。旧实现只认 readyState>=1 且 ended，加载失败的路
 *   readyState 停在 0，条件恒假导致 rAF 永久空转。
 * - 就绪且到末帧：终结。
 * - 仍在加载：未终结，继续等待，不误暂停。
 *
 * @param js 相机元素的就绪快照。
 * @returns true 表示该路不再阻塞播放结束。
 */
export function cameraFinished(js: {
  bExists: boolean;
  bError: boolean;
  nReadyState: number;
  bEnded: boolean;
}): boolean {
  if (!js.bExists) return true;
  if (js.bError) return true;
  return js.nReadyState >= 1 && js.bEnded;
}

/**
 * 判定全部相机是否都已终结。
 *
 * @param vCameras 各路相机的就绪快照。
 * @returns 空数组返回 false，避免空网格被误判为播放结束。
 */
export function allCamerasFinished(vCameras: {
  bExists: boolean;
  bError: boolean;
  nReadyState: number;
  bEnded: boolean;
}[]): boolean {
  return vCameras.length > 0 && vCameras.every((c) => cameraFinished(c));
}

/**
 * 键盘快捷键可触发的动作集合。
 *
 * - 键盘处理抽成纯函数，便于在无浏览器契约测试里回归，条件组合写反不必靠端到端发现。
 * - `bHasLease`：持有当前 episode 的编辑权。播放/暂停只要求它。
 * - `bCanMutate`：可修改内容（有编辑权且未持提交锁）。删除等修改类动作要求它。
 * - `bFrozen`：导航/提交冻结。冻结期任何快捷键都不响应。
 */
export type AnnotationKeyAction =
  "" | "undo" | "redo" | "delete" | "toggle-play" | "step-prev" | "step-next";

/**
 * 把按键解析为标注动作。
 *
 * @param strKey 按键名，与 `KeyboardEvent.key` 一致。
 * @param jsOpt 修饰键与编辑权、可修改、冻结三个判据。
 * @returns 动作名；`""` 表示本次按键不由本处理器处理。
 */
export function resolveAnnotationKey(
  strKey: string,
  jsOpt: {
    bMetaOrCtrl: boolean;
    // Ctrl/⌘+Shift+Z = 重做，与撤销互补；不传按只识别撤销处理。
    bShift?: boolean;
    bHasSelection: boolean;
    bHasLease: boolean;
    bCanMutate: boolean;
    bFrozen: boolean;
  },
): AnnotationKeyAction {
  // 冻结期（导航事务或提交在途）：所有快捷键一律不响应，含撤销/重做/删除/播放。
  if (jsOpt.bFrozen) return "";
  const strLower = strKey.toLowerCase();
  if (jsOpt.bMetaOrCtrl && strLower === "z") return jsOpt.bShift === true ? "redo" : "undo";
  if (strKey === "Delete" || strKey === "Backspace") {
    // 删除是修改类动作：必须可修改且已选中。未选中/不可修改 → 不处理。
    if (!jsOpt.bCanMutate || !jsOpt.bHasSelection) return "";
    return "delete";
  }
  // 播放/暂停不是修改操作：只要求持有编辑权，不要求可修改。
  if (strKey === " ") {
    if (!jsOpt.bHasLease) return "";
    return "toggle-play";
  }
  if (strKey === "ArrowLeft") return "step-prev";
  if (strKey === "ArrowRight") return "step-next";
  return "";
}

/**
 * 当前时间格式化为 mm:ss.mmm（§7 显示当前时间）。
 *
 * @param us 整数微秒。
 * @returns 定长文本；负值按 0 处理。
 */
export function formatUs(us: number): string {
  const totalMs = Math.max(0, Math.round(us / 1000));
  const ms = totalMs % 1000;
  const totalSec = Math.floor(totalMs / 1000);
  const sec = totalSec % 60;
  const min = Math.floor(totalSec / 60);
  return `${String(min).padStart(2, "0")}:${String(sec).padStart(2, "0")}.${String(ms).padStart(3, "0")}`;
}

/**
 * 时间轴刻度标签格式化为 m:ss。
 *
 * @param us 整数微秒。
 * @returns 分钟与两位秒。
 */
export function formatTick(us: number): string {
  const totalSec = Math.max(0, Math.round(us / 1_000_000));
  const sec = totalSec % 60;
  const min = Math.floor(totalSec / 60);
  return `${min}:${String(sec).padStart(2, "0")}`;
}

/**
 * 按刻度间隔选择精度的刻度标签。
 *
 * 间隔小于 1 秒时必须带十分位：否则 0.5 秒与 1.0 秒两格都会四舍五入成 m:ss，
 * 标尺上出现成对重复标签。
 *
 * @param us 整数微秒。
 * @param stepUs 刻度间隔（µs）。
 * @returns m:ss 或 m:ss.t。
 */
export function formatTickAt(us: number, stepUs: number): string {
  if (stepUs >= 1_000_000) return formatTick(us);
  const totalTenths = Math.max(0, Math.round(us / 100_000));
  const tenth = totalTenths % 10;
  const totalSec = Math.floor(totalTenths / 10);
  const sec = totalSec % 60;
  const min = Math.floor(totalSec / 60);
  return `${min}:${String(sec).padStart(2, "0")}.${tenth}`;
}

/**
 * 从拖拽手势生成区间事件。
 *
 * 端点吸附到源帧，并保证起点 < 终点，与拖拽方向无关。未选择标签（`labelId` 缺省）
 * 时事件不带 `label_id`：此时片段标签就是事件自己的 note。
 *
 * @param frames 升序帧时间戳（µs）。
 * @param aUs 拖拽起点（µs）。
 * @param bUs 拖拽终点（µs）。
 * @param labelId 可选的标签 ID；缺省表示暂不绑定项目标签。
 * @returns 新事件；两侧吸附到同一帧时用相邻帧撑开最小可见区间。
 */
export function makeIntervalEvent(
  frames: number[],
  aUs: number,
  bUs: number,
  labelId?: string,
): AnnotationEvent {
  let start = nearestFrameUs(frames, Math.min(aUs, bUs));
  let end = nearestFrameUs(frames, Math.max(aUs, bUs));
  if (start === end) {
    // 退化为单帧吸附：用相邻帧撑开一个最小可见区间。
    const idx = frames.indexOf(start);
    const next = idx >= 0 && idx + 1 < frames.length ? frames[idx + 1] : start + 1;
    end = next > start ? next : start + 1;
  }
  const event: AnnotationEvent = {
    event_id: makeEventId(), kind: "interval", start_us: start, end_us: end,
  };
  if (labelId !== undefined && labelId !== null && labelId !== "") event.label_id = labelId;
  return event;
}

/**
 * 把瞬时事件吸附到最近的源帧（§4.2：start == end）。
 *
 * @param frames 升序帧时间戳（µs）。
 * @param atUs 目标时刻（µs）。
 * @param labelId 可选的标签 ID；缺省表示暂不绑定项目标签。
 * @returns 新事件。
 */
export function makePointEvent(frames: number[], atUs: number, labelId?: string): AnnotationEvent {
  const at = nearestFrameUs(frames, atUs);
  const event: AnnotationEvent = {
    event_id: makeEventId(), kind: "point", start_us: at, end_us: at,
  };
  if (labelId !== undefined && labelId !== null && labelId !== "") event.label_id = labelId;
  return event;
}

/**
 * 「新建事件该用哪个标签」的唯一解析结果。
 *
 * - `ok`：可以直接创建事件。`labelId` 缺省表示不绑定项目标签：片段的标签就是它
 *   自己的 note（提交前再提升为项目标签）。
 * - `none`：显式选择无效，`error` 是可读的拒绝原因。
 */
export type CreationLabel =
  | { kind: "ok"; labelId?: string }
  | { kind: "none"; error: string };

/**
 * 解析新建事件要用的标签（唯一入口）。
 *
 * 规则：
 * - 只考虑已启用（`active`）且 `label_id` 是合法 32 位十六进制的标签。
 * - 只有一个启用标签时无需操作员再选，直接用它。
 * - 有多个启用标签且未显式选择时不猜：返回 `ok` 但不带 `labelId`，由 note 承载
 *   片段标签（标签不再必填）。
 * - 没有启用标签时同样返回 `ok` 且不带 `labelId`；创建事件永远不被标签缺失阻断。
 * - 显式选择必须命中启用标签，否则返回 `none` 与明确原因。
 *
 * @param labels 项目标签列表。
 * @param optExplicitLabelId 操作员显式选择的标签 ID；未选择时缺省。
 * @returns 解析结果；显式选择无效时拒绝，其余情况都允许创建。
 */
export function resolveCreationLabel(
  labels: readonly AnnotationLabel[],
  optExplicitLabelId?: string | null,
): CreationLabel {
  const vActive = labels.filter(
    (label): label is AnnotationLabel & { label_id: string } =>
      label.active && typeof label.label_id === "string" &&
      /^[0-9a-f]{32}$/.test(label.label_id),
  );
  if (optExplicitLabelId !== undefined && optExplicitLabelId !== null &&
      optExplicitLabelId !== "") {
    const optHit = vActive.find((label) => label.label_id === optExplicitLabelId);
    return optHit !== undefined
      ? { kind: "ok", labelId: optHit.label_id }
      : { kind: "none", error: "所选标签未启用或不存在，请重新选择标签。" };
  }
  if (vActive.length === 1) return { kind: "ok", labelId: vActive[0].label_id };
  // 0 个启用标签，或多个但未选择：允许创建不带 label_id 的事件（片段标签 = note）。
  return { kind: "ok" };
}


/**
 * 新建事件的结果：要么带合法事件，要么带可读的拒绝原因。
 */
export type CreationResult =
  | { ok: true; event: AnnotationEvent }
  | { ok: false; error: string };

/**
 * 解析标签并创建区间事件（唯一创建入口）。
 *
 * 只有一个启用标签时无需显式选择；多个或没有启用标签时允许创建不带 label_id 的
 * 事件（片段标签 = note）。显式选择无效时仍拒绝创建。
 */
export function createIntervalEvent(
  frames: number[],
  aUs: number,
  bUs: number,
  labels: readonly AnnotationLabel[],
  optExplicitLabelId?: string | null,
): CreationResult {
  const choice = resolveCreationLabel(labels, optExplicitLabelId);
  if (choice.kind === "none") return { ok: false, error: choice.error };
  return { ok: true, event: makeIntervalEvent(frames, aUs, bUs, choice.labelId) };
}

/**
 * 解析标签并创建瞬时事件（唯一创建入口）。
 *
 * 行为与 createIntervalEvent 一致：唯一启用标签可省略显式选择；没有标签时也可创建。
 */
export function createPointEvent(
  frames: number[],
  atUs: number,
  labels: readonly AnnotationLabel[],
  optExplicitLabelId?: string | null,
): CreationResult {
  const choice = resolveCreationLabel(labels, optExplicitLabelId);
  if (choice.kind === "none") return { ok: false, error: choice.error };
  return { ok: true, event: makePointEvent(frames, atUs, choice.labelId) };
}

/**
 * 把数值钳制到 [lo, hi]。
 *
 * @param value 待钳制的值。
 * @param lo 下界。
 * @param hi 上界。
 * @returns 钳制结果。
 */
export function clamp(value: number, lo: number, hi: number): number {
  return Math.min(hi, Math.max(lo, value));
}

/**
 * 像素换算为微秒。
 *
 * 时间轴缩放与拖动定位的唯一换算入口。
 *
 * @param x 容器内像素偏移。
 * @param width 容器宽度（px）。
 * @param durationUs 时间轴总时长（µs）。
 * @returns µs，夹在 [0, durationUs]；宽高非法时返回 0。
 */
export function xToUs(x: number, width: number, durationUs: number): number {
  if (width <= 0 || durationUs <= 0) return 0;
  return clamp(Math.round((x / width) * durationUs), 0, durationUs);
}

/**
 * 整体平移事件并吸附起点到帧。
 *
 * @param frames 升序帧时间戳（µs）。
 * @param ev 原事件。
 * @param deltaUs 平移量（µs），可负。
 * @param durationUs episode 时长（µs）。
 * @returns 新事件；宽度不变，起点不越出 [0, durationUs - width]。
 */
export function moveEventTo(
  frames: number[],
  ev: AnnotationEvent,
  deltaUs: number,
  durationUs: number,
): AnnotationEvent {
  const width = ev.end_us - ev.start_us; // 瞬时事件为 0
  const start = clamp(nearestFrameUs(frames, ev.start_us + deltaUs), 0, Math.max(0, durationUs - width));
  return { ...ev, start_us: start, end_us: start + width };
}

/**
 * 调整区间端点。
 *
 * 吸附到帧并保证 start < end；瞬时事件不允许拉伸，恒为点。
 *
 * @param frames 升序帧时间戳（µs）。
 * @param ev 原事件。
 * @param edge 调整起点还是终点。
 * @param us 目标时刻（µs）。
 * @param durationUs episode 时长（µs），0 表示未知。
 * @returns 新事件。
 */
export function resizeEventTo(
  frames: number[],
  ev: AnnotationEvent,
  edge: "start" | "end",
  us: number,
  durationUs: number,
): AnnotationEvent {
  if (ev.kind === "point") return ev;
  const at = clamp(nearestFrameUs(frames, us), 0, durationUs);
  if (edge === "start") {
    const start = Math.min(at, ev.end_us - 1);
    return { ...ev, start_us: Math.max(0, start) };
  }
  const end = Math.max(at, ev.start_us + 1);
  return { ...ev, end_us: Math.min(durationUs > 0 ? durationUs : end, end) };
}

/**
 * 为每个事件分配一条独占轨道。
 *
 * 不用「不重叠就复用同一行」的紧凑布局：连续事件会连成一条长条
 * （|---事件1---|--事件2--|），无法一眼看出每个事件的边界。事件多时由
 * .timeline-track 纵向滚动访问后续轨道。
 *
 * @param events 事件列表。
 * @returns 与 `events` 同序的轨道号，按开始时间排序后依次下排。
 */
export function assignTracks(events: AnnotationEvent[]): number[] {
  const order = events
    .map((_, i) => i)
    .sort((a, b) => {
      const ea = events[a];
      const eb = events[b];
      if (ea.start_us !== eb.start_us) return ea.start_us - eb.start_us;
      return ea.end_us - eb.end_us;
    });
  const tracks = new Array<number>(events.length).fill(0);
  order.forEach((idx, nLane) => {
    tracks[idx] = nLane;
  });
  return tracks;
}

/**
 * 轨道总数。
 *
 * @param tracks 轨道号列表。
 * @returns 最大轨道号加 1；空列表返回 0。
 */
export function trackCount(tracks: number[]): number {
  return tracks.length === 0 ? 0 : Math.max(...tracks) + 1;
}

/**
 * 命中测试：找覆盖点击位置且宽度最小的事件。
 *
 * 带 `paddingUs` 容差，便于点中细窄或瞬时事件。
 *
 * @param events 事件列表。
 * @param tracks 与事件同序的轨道号。
 * @param us 点击时刻（µs）。
 * @param track 点击所在轨道。
 * @param paddingUs 命中容差（µs）。
 * @returns 事件下标；未命中返回 -1。
 */
export function hitTest(
  events: AnnotationEvent[],
  tracks: number[],
  us: number,
  track: number,
  paddingUs: number,
): number {
  let best = -1;
  let bestWidth = Number.POSITIVE_INFINITY;
  for (let i = 0; i < events.length; i += 1) {
    if (tracks[i] !== track) continue;
    const ev = events[i];
    const lo = ev.start_us - paddingUs;
    const hi = (ev.kind === "point" ? ev.start_us : ev.end_us) + paddingUs;
    if (us >= lo && us <= hi) {
      const width = ev.end_us - ev.start_us;
      if (width < bestWidth) {
        bestWidth = width;
        best = i;
      }
    }
  }
  return best;
}

/**
 * 选择刻度间隔，保证标签不重叠。
 *
 * @param durationUs 时间轴总时长（µs）。
 * @param width 容器宽度（px）。
 * @param nMinPx 每格最小像素宽度。
 * @returns 刻度间隔（µs），取候选档位中不小于原始值的第一个；时长或宽度非法时返回 1s。
 */
export function tickStepUs(durationUs: number, width: number, nMinPx: number): number {
  if (durationUs <= 0 || width <= 0) return 1_000_000;
  const raw = (durationUs / width) * nMinPx; // 每 nMinPx 像素对应的微秒
  const candidates = [100_000, 250_000, 500_000, 1_000_000, 2_000_000, 5_000_000,
    10_000_000, 30_000_000, 60_000_000];
  for (const step of candidates) {
    if (step >= raw) return step;
  }
  return candidates[candidates.length - 1];
}

// 续租间隔上限（§4.2）。服务端可把租约配到 30 秒下限，UI 不能写死「每 30 秒续租」，
// 否则低配租约会来不及续租。实际间隔按到期时长的 1/3 取，夹在 [1s, 30s]；时间可注入以便测试。
export const kRenewIntervalMs = 30_000;
// 旧服务端不回 lease_remaining_ms 时固定 10s 续租间隔（整批开发设计 §8.1）。旧响应无法
// 证明剩余期限，因此不从 expires_at 与本机墙钟推 TTL：时钟偏差会把租约算成已到期或超长。
export const kLegacyRenewIntervalMs = 10_000;
// 服务端租约时长（ANNOTATION_LEASE_SECONDS，30–3600 秒；默认 90 秒）的合法区间。
// 前端不读服务端配置，只在领取时据响应观测时长并夹在该区间内。
export const kMinLeaseTtlMs = 30_000;
export const kMaxLeaseTtlMs = 3_600_000;
// 缺到期时间或时间非法时的默认租约时长（服务端默认 90 秒 = 续租间隔上限 ×3）。
export const kDefaultLeaseTtlMs = kRenewIntervalMs * 3;

// ---- 审核队列排序（方案 §9.2/§9.5）----
// 优先级：P0 物理冲突 > P1 边界严重 > P2 其余；同级按 QC 分升序（最不确定的先审）。
export interface ReviewQueueItem {
  episode_index: number;
  decision: string;
  priority: string;
  s_event?: number | null;
  has_draft: boolean;
  lease_holder?: string | null;
}

/**
 * 优先级的数值序。
 *
 * @param strPriority 优先级码；缺省按 P2 处理。
 * @returns 0/1/2；未知值返回 3，排在已知级别之后。
 */
export function priorityRank(strPriority: string | undefined): number {
  return { P0: 0, P1: 1, P2: 2 }[String(strPriority ?? "P2")] ?? 3;
}

/**
 * 排序审核队列。
 *
 * 优先级升（P0 在前）→ QC 分升（最不确定的先审）→ episode_index 升（稳定）。
 *
 * @param items 队列条目，不修改入参。
 * @returns 新数组。
 */
export function orderReviewQueue(items: ReviewQueueItem[]): ReviewQueueItem[] {
  return [...items].sort((a, b) => {
    const ra = priorityRank(a.priority);
    const rb = priorityRank(b.priority);
    if (ra !== rb) return ra - rb;
    const sa = a.s_event ?? 0;
    const sb = b.s_event ?? 0;
    if (sa !== sb) return sa - sb;
    return a.episode_index - b.episode_index;
  });
}

/**
 * 计算盲审集合（已下线，仅作回归资产与抽样报表口径）。
 *
 * 审核流程不再加载或使用名单：自动质检证据始终可见，页面不得据此隐藏证据。
 *
 * - 原口径：以 QC 包抽样报表 `qc/sampling.json` 的 `blind` 为准，队列页与工作台共用
 *   同一份名单，避免两处判定不一致。
 * - 报表缺失（无 QC 包、旧 QC 包无 sampling.json、报表无 blind 字段）时，按 episode
 *   序号升序均匀取确定性 10% 作为回退。
 * - 回退固定种子 0，不在刷新时递增；种子参数保留只为兼容既有回归，调用方一律不传，
 *   同一包在任何页面看到的盲审集合完全一致。
 *
 * @param optBlind 权威名单；非 null 时直接返回副本。
 * @param vEpisodeIndexes 全部 episode 序号，升序。
 * @param nSeed 回退起点偏移，默认 0。
 * @returns 盲审条目；空输入返回空数组。
 */
export function resolveBlindSet(optBlind: number[] | null, vEpisodeIndexes: number[],
                                nSeed: number = 0): number[] {
  if (optBlind !== null) return [...optBlind];
  if (vEpisodeIndexes.length === 0) return [];
  const nLen = vEpisodeIndexes.length;
  const nOffset = ((nSeed % nLen) + nLen) % nLen;
  const vRotated = [...vEpisodeIndexes.slice(nOffset), ...vEpisodeIndexes.slice(0, nOffset)];
  const nBlind = Math.max(1, Math.round(nLen * 0.1));
  const vOut: number[] = [];
  for (let i = 0; i < nBlind; i += 1) {
    vOut.push(vRotated[Math.floor((i * nLen) / nBlind)]);
  }
  return vOut;
}

/**
 * 名单三态。
 *
 * - `unknown`：读取中或读取失败，隐藏全部自动证据。
 * - `missing`：权威报表不存在，走回退。
 * - `authoritative`：权威名单，可以是空数组。
 *
 * 类型或内容损坏的 blind 字段保持 unknown，不当作「旧版缺字段」处理，否则会泄露证据。
 */
export type BlindResolution =
  | { state: "unknown"; list: undefined }
  | { state: "missing"; list: null }
  | { state: "authoritative"; list: number[] };

/**
 * 由抽样报表解析结果得到名单三态。
 *
 * - `failed`：读取失败（网络、503、Blob 或版本读不到），判为未确定。
 * - `no_package` / `no_entry`：没有 QC 包、包内没有该条目，判为缺失。
 * - `report`：含有效 blind 数组判为权威；缺字段判为缺失；
 *   字段存在但类型或内容损坏判为未确定，并带回原因。
 *
 * @param jsInput 报表解析结果或读取失败的分类。
 * @returns 名单三态；未确定时附错误说明。
 */
export function resolveBlindState(
  jsInput:
    | { kind: "failed"; message?: string }
    | { kind: "no_package" }
    | { kind: "no_entry" }
    | { kind: "report"; report: unknown },
): BlindResolution & { error?: string } {
  if (jsInput.kind === "failed") {
    return { state: "unknown", list: undefined, error: jsInput.message ?? "读取失败" };
  }
  if (jsInput.kind === "no_package" || jsInput.kind === "no_entry") {
    return { state: "missing", list: null };
  }
  const report = jsInput.report;
  if (report === null || typeof report !== "object") {
    return { state: "unknown", list: undefined, error: "抽样报表不是对象" };
  }
  const vBlind = (report as Record<string, unknown>).blind;
  if (vBlind === undefined) return { state: "missing", list: null };
  if (!Array.isArray(vBlind) || !vBlind.every((n) => Number.isInteger(n) && (n as number) >= 0)) {
    // 字段存在但类型/内容损坏：不能当旧版缺字段处理（那会静默走回退、泄露证据）。
    return { state: "unknown", list: undefined, error: "blind 字段类型或内容损坏" };
  }
  return { state: "authoritative", list: vBlind as number[] };
}

/**
 * 合并为回退名单所需的完整 episode 集合。
 *
 * 必须来自预览索引的全部 episode 序号，不得用队列筛选结果或部分分页集合计算；
 * 权威名单不依赖它。
 *
 * @param vSources 多处 episode 序号来源。
 * @returns 去重升序的序号列表。
 */
export function mergeEpisodeIndexes(vSources: number[][]): number[] {
  const set = new Set<number>();
  for (const vSrc of vSources) for (const n of vSrc) if (Number.isInteger(n) && n >= 0) set.add(n);
  return [...set].sort((a, b) => a - b);
}

/**
 * 由三态得到最终盲审集合。
 *
 * unknown 返回 null，调用方据此隐藏证据并提示重试；其余走 resolveBlindSet
 * （缺失按固定种子 0 回退，权威严格使用数组）。
 *
 * @param jsRes 名单三态。
 * @param vEpisodeIndexes 全部 episode 序号。
 * @returns 盲审集合；未确定时返回 null。
 */
export function blindSetFromResolution(jsRes: BlindResolution, vEpisodeIndexes: number[]): Set<number> | null {
  if (jsRes.state === "unknown") return null;
  return new Set(resolveBlindSet(jsRes.list, vEpisodeIndexes, 0));
}

/**
 * 格式化 QC 分（§11.2）。
 *
 * 索引里的 `score` 是 0–100 的整数（`round(核心事件最差 S_event×100)`），
 * null/undefined 表示没有可用核心事件分，不等于 0 分。
 *
 * @param optScore QC 分。
 * @returns 整数文本；缺失时返回 `-`。
 */
export function formatQcScore(optScore: number | null | undefined): string {
  return optScore === null || optScore === undefined ? "-" : String(Math.round(optScore));
}

/**
 * 判定是否需人工处理。
 *
 * 只有 REVIEW/REJECT 进队列；PASS 按比例抽检另行处理（§9.2/§10.2）。
 *
 * @param strDecision 机器判定。
 * @returns true 表示需人工。
 */
export function needsReview(strDecision: string | undefined): boolean {
  return strDecision === "REVIEW" || strDecision === "REJECT";
}

/**
 * 判定是否属于审核队列成员（§9.2）。
 *
 * 需人工判定的，或被抽样报表抽中的：PASS/REJECT 被抽中后同样要成为可领取的复核任务，
 * 否则抽样结果没有任务入口。
 *
 * @param strDecision 机器判定。
 * @param bSampled 是否被抽样抽中。
 * @returns true 表示可领取。
 */
export function isQueueMember(strDecision: string | undefined, bSampled: boolean): boolean {
  return bSampled || needsReview(strDecision);
}


/**
 * 由 expires_at 估计租约时长（§4.2）。
 *
 * 结果夹在服务端合法区间 [30s, 3600s]。必须夹：`expires_at` 是服务端时钟给出的绝对时刻，
 * 本机时钟可能快或慢几十秒，直接用 `Date.parse(expires_at) - Date.now()` 当剩余时间，
 * 本机快 90 秒以上会把租约算成已到期，续租退化为每秒一次的死循环。夹到下限后即使本机
 * 快于服务端，也只得到 30 秒租约、10 秒续租。
 *
 * @param strExpiresAt 服务端返回的到期时刻（ISO 字符串）。
 * @param nNowMs 本机当前时刻（ms），可注入以便测试。
 * @returns 租约时长（ms）；缺失或不可解析时返回默认值。
 */
export function leaseTtlFor(strExpiresAt: string | null | undefined,
                           nNowMs: number = Date.now()): number {
  if (!strExpiresAt) return kDefaultLeaseTtlMs;
  const nExpires = Date.parse(strExpiresAt);
  if (!Number.isFinite(nExpires)) return kDefaultLeaseTtlMs;
  const nObserved = nExpires - nNowMs;
  return Math.min(kMaxLeaseTtlMs, Math.max(kMinLeaseTtlMs, nObserved));
}

/**
 * 由已记录的租约时长得到续租间隔。
 *
 * 用记录的 TTL 而不是每次都拿本机时钟去减：调用方在领取/续租成功后记录 TTL，
 * 续租计时只用这个稳定值与单调时钟推进，墙钟跳变不改变节奏。
 *
 * @param nTtlMs 租约时长（ms）。
 * @returns 间隔（ms），取 TTL/3 并夹在 [1s, 30s]。
 */
export function renewIntervalForTtl(nTtlMs: number): number {
  return Math.max(1_000, Math.min(kRenewIntervalMs, Math.floor(nTtlMs / 3)));
}

/**
 * 兼容旧调用点的续租间隔。
 *
 * 先按到期时间推 TTL 再算间隔。不再返回 1 秒：已到期或时钟偏快都会被夹到租约下限，
 * 避免退化成每秒续租。
 *
 * @param strExpiresAt 服务端返回的到期时刻（ISO 字符串）。
 * @param nNowMs 本机当前时刻（ms）。
 * @returns 间隔（ms）。
 */
export function renewIntervalFor(strExpiresAt: string | null | undefined,
                                nNowMs: number = Date.now()): number {
  return renewIntervalForTtl(leaseTtlFor(strExpiresAt, nNowMs));
}

// ---- 续租调度（整批开发设计 §8.1）----
// claim/renew 成功响应带 `lease_remaining_ms`（非负整数），由服务端按该响应最终的
// expires_at 与服务器此刻计算。浏览器不用 Date.now 减墙钟推 TTL：本机时钟快或慢几十秒
// 会把租约算错。旧服务端没有该字段时固定 10s 续租，不从 expires_at 推 TTL。

/**
 * 服务端剩余租约字段的三态。
 *
 * - `ok`：字段存在且为非负整数。
 * - `absent`：旧服务端没有该字段，按 10s 兼容。
 * - `invalid`：字段存在但类型或取值非法，属协议错误，不得当作旧服务端（§8.1）。
 */
export type LeaseRemaining =
  | { kind: "ok"; nRemainingMs: number }
  | { kind: "absent" }
  | { kind: "invalid" };

/**
 * 解析服务端剩余租约字段。
 *
 * @param jsRes claim/renew 的响应体。
 * @returns 三态；字段缺失与 null 响应都判为 absent。
 */
export function parseLeaseRemaining(
  jsRes: { lease_remaining_ms?: unknown } | null | undefined,
): LeaseRemaining {
  if (jsRes === null || jsRes === undefined) return { kind: "absent" };
  const vField = (jsRes as Record<string, unknown>).lease_remaining_ms;
  if (vField === undefined) return { kind: "absent" };
  if (typeof vField !== "number" || !Number.isInteger(vField) || vField < 0) {
    return { kind: "invalid" };
  }
  return { kind: "ok", nRemainingMs: vField };
}

/**
 * 一次成功的 claim/renew 之后的续租计划。
 *
 * 新服务端按（剩余减 RTT）保守取有效 TTL，间隔为 TTL/3 并夹在 [1s, 30s]；
 * 旧服务端固定 10s。TTL ≤ 0（含减 RTT 之后）标记 `bExpired`，调用方据此停止编辑并
 * 提示重领，而不是每秒续租。
 */
export interface LeasePlan {
  nIntervalMs: number;
  nTtlMs: number;
  // 是否来自服务端 lease_remaining_ms。只有为 true 才能显示精确剩余、承诺后台编辑权（§8.1）。
  bExact: boolean;
  bExpired: boolean;
}

/**
 * 由剩余租约与 RTT 计算续租计划。
 *
 * @param jsRemaining 解析后的剩余租约。
 * @param nRttMs 请求往返耗时（ms），非正数按 0 处理。
 * @returns 续租计划。
 * @throws 字段存在但非法时抛出，属协议错误，不降级为旧服务端。
 */
export function planLeaseRenewal(jsRemaining: LeaseRemaining, nRttMs: number): LeasePlan {
  if (jsRemaining.kind === "invalid") {
    throw new Error("服务端 lease_remaining_ms 非法（协议错误，不得当作旧服务端）");
  }
  if (jsRemaining.kind === "absent") {
    // 旧服务端：固定 10s。无法证明剩余期限，因此不设 TTL、不显示精确剩余、不保证后台编辑权。
    return { nIntervalMs: kLegacyRenewIntervalMs, nTtlMs: 0, bExact: false, bExpired: false };
  }
  const nRtt = Number.isFinite(nRttMs) && nRttMs > 0 ? nRttMs : 0;
  const nTtl = jsRemaining.nRemainingMs - nRtt;
  if (nTtl <= 0) {
    return { nIntervalMs: kLegacyRenewIntervalMs, nTtlMs: 0, bExact: true, bExpired: true };
  }
  return { nIntervalMs: renewIntervalForTtl(nTtl), nTtlMs: nTtl, bExact: true, bExpired: false };
}

/**
 * 单调时钟口径的续租与到期截止。
 *
 * 一次成功响应后用 `performance.now()` 安排，完全不依赖墙钟。旧服务端没有精确 TTL 时
 * 到期取 +∞（靠 409 判定），避免把未知剩余误算成已到期。
 */
export interface LeaseDeadlines { nRenewAtMs: number; nExpireAtMs: number }

/**
 * 由计划生成单调截止。
 *
 * @param nNowMonotonicMs 当前单调时刻（ms）。
 * @param jsPlan 续租计划。
 * @returns 续租时刻与到期时刻（ms，单调口径）。
 */
export function leaseDeadlines(nNowMonotonicMs: number, jsPlan: LeasePlan): LeaseDeadlines {
  return {
    nRenewAtMs: nNowMonotonicMs + Math.max(1_000, jsPlan.nIntervalMs),
    nExpireAtMs: jsPlan.bExact
      ? nNowMonotonicMs + Math.max(0, jsPlan.nTtlMs)
      : Number.POSITIVE_INFINITY,
  };
}

/**
 * 单调时钟到点判定（§8.1）。
 *
 * 后台标签页的定时器会被节流或停摆，唤醒后不能补跑积压定时器：要么立即续租一次，
 * 要么在单调到期后停止编辑，不连续追发。
 */
export type LeaseTick = "renew" | "expired" | "idle";

/**
 * 计算当前应执行的动作。
 *
 * @param nNowMonotonicMs 当前单调时刻（ms）。
 * @param jsDeadlines 单调截止。
 * @returns 到期优先于续租，其余为 idle。
 */
export function leaseTick(nNowMonotonicMs: number, jsDeadlines: LeaseDeadlines): LeaseTick {
  if (nNowMonotonicMs >= jsDeadlines.nExpireAtMs) return "expired";
  if (nNowMonotonicMs >= jsDeadlines.nRenewAtMs) return "renew";
  return "idle";
}

// ---- 契约 ID / 版本 / episode 校验（整批开发设计 §8.3）----
// package/blob/task 的 ID 是 32 位小写十六进制（docs/api.md）。动态 URL 路径段在编码前
// 必须先按契约校验：`encodeURIComponent('..')` 仍是 `..`，编码不能代替校验。

/**
 * 判定是否为契约 ID。
 *
 * @param strId 待判定值。
 * @returns true 表示 32 位小写十六进制串。
 */
export function isContractId(strId: unknown): strId is string {
  return typeof strId === "string" && /^[0-9a-f]{32}$/.test(strId);
}

/**
 * 判定是否为正整数版本号。
 *
 * @param v 待判定值。
 * @returns true 表示正安全整数。
 */
export function isPositiveVersion(v: unknown): v is number {
  return typeof v === "number" && Number.isInteger(v) && v > 0;
}

/**
 * 判定是否为 episode 序号。
 *
 * @param v 待判定值。
 * @returns true 表示非负整数。
 */
export function isEpisodeIndex(v: unknown): v is number {
  return typeof v === "number" && Number.isInteger(v) && v >= 0;
}

// ---- 审核决策幂等键 ----
// 键 = 固定前缀 + `makeEventId()` 随机段，不拼接业务字段，长度恒定且远小于 128 字符。
// - 业务字段只用于本地判断「这次调用是不是同一意图的重试」（指纹），绝不进入键。
// - 拼接 packageId/episode/decision/digest 会超过服务端 1–128 字符限制，且把审核人与
//   一次审核意图丢在键外，造成他人的决策被当作回放、同一人反复提交被回放。
export interface ReviewKeyState {
  strKey: string;
  strFingerprint: string;
  // 该意图上一次失败是否可重试（网络/5xx）。可重试时下一次同指纹调用复用键；
  // 4xx 已是确定答复，重放只会得到同一冲突，按新意图换键。
  bRetriable: boolean;
}

// 稳定序列化业务字段（键排序）得到意图指纹：同一输入必得同一指纹。
function stableFingerprint(value: unknown): string {
  if (value === null || typeof value !== "object") return JSON.stringify(value) ?? "null";
  if (Array.isArray(value)) return `[${value.map(stableFingerprint).join(",")}]`;
  const entries = Object.entries(value as Record<string, unknown>)
    .filter(([, val]) => val !== undefined)
    .sort(([a], [b]) => (a < b ? -1 : a > b ? 1 : 0));
  return `{${entries.map(([k, val]) => `${JSON.stringify(k)}:${stableFingerprint(val)}`).join(",")}}`;
}

/**
 * 意图指纹。
 *
 * @param jsReview 审核请求体。
 * @returns 键排序后的稳定序列化文本。
 */
export function reviewFingerprint(jsReview: unknown): string {
  return stableFingerprint(jsReview);
}

/**
 * 决定本次审核调用用的键。
 *
 * 仅当上一次是同一意图且失败可重试时复用旧键，否则生成新随机键。
 *
 * @param optPrev 上一次的键状态。
 * @param jsReview 本次审核请求体。
 * @returns 键状态；新键的 `bRetriable` 为 false。
 */
export function resolveReviewKey(optPrev: ReviewKeyState | null,
                                 jsReview: unknown): ReviewKeyState {
  const strFingerprint = reviewFingerprint(jsReview);
  if (optPrev !== null && optPrev.bRetriable && optPrev.strFingerprint === strFingerprint) {
    return optPrev;
  }
  return { strKey: `web-annot-review-${makeEventId()}`, strFingerprint, bRetriable: false };
}

// ---- QC 包发现与选择（整批开发设计 §8.2）----
/**
 * 一个候选 QC 包版本。
 *
 * 已按 source 标签精确过滤，并核对 source 一致、版本可读且为 PUBLISHED。
 */
export interface QcCandidate {
  strPackageId: string;
  nVersion: number;
  // 服务端给出的发布时间（ISO 字符串）。无效时间不降级为包 ID 推断（§8.2）。
  optPublishedAt?: string | null;
}

/**
 * 选包结果。
 *
 * 从候选中选最新：published_at 降序，相同则 package_id 升、version 升（确定性排序）。
 * 无效或缺失的时间值是发现错误，返回 `error`，不靠包 ID 推断时间，也不静默跳过候选。
 */
export type QcSelection =
  | { kind: "ok"; optCandidate: QcCandidate | null }
  | { kind: "error"; error: string };

/**
 * 从候选里选最新的 QC 包。
 *
 * @param vCandidates 已过滤的候选版本。
 * @returns 选中项（无候选时为 null）；任一候选时间非法时返回错误。
 */
export function selectLatestQcCandidate(vCandidates: QcCandidate[]): QcSelection {
  let best: QcCandidate | null = null;
  let bestTime = 0;
  for (const c of vCandidates) {
    const str = c.optPublishedAt;
    const nTime = str ? Date.parse(str) : NaN;
    if (str === null || str === undefined || !Number.isFinite(nTime)) {
      return { kind: "error", error: `QC 候选 ${c.strPackageId} v${c.nVersion} 的发布时间无效` };
    }
    if (best === null || nTime > bestTime ||
        (nTime === bestTime && compareCandidateId(c, best) < 0)) {
      best = c; bestTime = nTime;
    }
  }
  return { kind: "ok", optCandidate: best };
}

function compareCandidateId(a: QcCandidate, b: QcCandidate): number {
  if (a.strPackageId !== b.strPackageId) return a.strPackageId < b.strPackageId ? -1 : 1;
  return a.nVersion - b.nVersion;
}

// QC 精确检索标签（§8.2）：Worker 写 source_package/source_version 两个检索标签
// （版本字符串化），converted_by 沿用既有值；Web 用三者精确过滤。
export const kQcConverterTag = "lerobot-event-qc@1.0.0";

/**
 * 构造 QC 包的检索标签。
 *
 * @param strSourcePackageId 源数据包 ID。
 * @param nSourceVersion 源版本号（正整数）。
 * @returns 三个标签，值均为字符串。
 */
export function qcSearchTags(strSourcePackageId: string, nSourceVersion: number): Record<string, string> {
  return {
    converted_by: kQcConverterTag,
    source_package: strSourcePackageId,
    source_version: String(nSourceVersion),
  };
}

/**
 * 核验旧的无 source 标签候选（§8.2）。
 *
 * 已带其它 source 标签的包不重复读取。
 *
 * @param jsSource 候选的来源标记。
 * @param strSourcePackageId 目标源包 ID。
 * @param nSourceVersion 目标源版本。
 * @returns true 表示该版本可作为目标源包的候选。
 */
export function matchesQcSource(
  jsSource: { package_id?: string; version?: number } | null | undefined,
  strSourcePackageId: string,
  nSourceVersion: number,
): boolean {
  return jsSource !== null && jsSource !== undefined &&
    jsSource.package_id === strSourcePackageId && jsSource.version === nSourceVersion;
}

// ---- 事件列表 roving tabindex / 键盘导航（整批开发设计 §9）----
// listbox/option 的 roving tabindex：方向键/Home/End 移动焦点项并返回新的焦点下标，
// Enter/Space 选择（选中即焦点项）。纯函数，便于无浏览器回归「焦点不会跑出列表」。

/** 事件列表可处理的按键；`""` 表示不处理。 */
export type TimelineNavKey = "ArrowDown" | "ArrowUp" | "Home" | "End" | "Enter" | " " | "";

/**
 * 归一化按键名。
 *
 * @param strKey 按键名。
 * @returns 可处理的按键；其余返回 `""`。
 */
export function resolveTimelineNavKey(strKey: string): TimelineNavKey {
  if (strKey === "ArrowDown" || strKey === "ArrowUp" ||
      strKey === "Home" || strKey === "End" ||
      strKey === "Enter" || strKey === " ") return strKey;
  return "";
}

/**
 * 计算下一个 roving 下标。
 *
 * 结果始终落在 [0, nCount-1]；Enter/Space 不移动焦点，由调用方转成选中。
 *
 * @param nIndex 当前下标。
 * @param nCount 列表项数。
 * @param strKey 归一化后的按键。
 * @returns 新下标；空列表返回 -1。
 */
export function moveTimelineFocus(nIndex: number, nCount: number, strKey: TimelineNavKey): number {
  if (nCount <= 0) return -1;
  // 越界下标先收敛到最近的合法项（超出则末项、小于 0 则首项），再按方向键移动。
  const nCur = Math.min(nCount - 1, Math.max(0, nIndex));
  switch (strKey) {
    case "ArrowDown": return Math.min(nCount - 1, nCur + 1);
    case "ArrowUp": return Math.max(0, nCur - 1);
    case "Home": return 0;
    case "End": return nCount - 1;
    default: return nCur;
  }
}

/**
 * 删除事件后焦点应落到哪一项。
 *
 * 优先原下标处（删除后即后继），超出末尾则回退到末项。
 *
 * @param nRemovedIndex 被删除项的原下标。
 * @param nCountAfter 删除后的项数。
 * @returns 新焦点下标；空列表返回 -1。
 */
export function focusAfterRemoval(nRemovedIndex: number, nCountAfter: number): number {
  if (nCountAfter <= 0) return -1;
  return Math.min(nRemovedIndex, nCountAfter - 1);
}

/**
 * 判定事件列表内是否允许 Delete/Backspace 删除（§9）。
 *
 * 与全局快捷键 resolveAnnotationKey 互补：这里额外要求焦点确实落在事件项上，
 * 且不在文字输入中。
 *
 * @param jsOpt 焦点、租约、文字输入与冻结判据。
 * @returns true 表示可以删除。
 */
export function timelineDeleteAllowed(jsOpt: { bEventFocused: boolean; bHasLease: boolean; bTextInput: boolean; bFrozen: boolean }): boolean {
  return jsOpt.bEventFocused && jsOpt.bHasLease && !jsOpt.bTextInput && !jsOpt.bFrozen;
}

// ---- 播放时钟回报节流（§7 主时钟）----
// rAF 主时钟若每帧把播放头写回上层（onSeek → 页面 setState），整棵工作台会每帧重渲染：
// 时间码之外的检查器、表单与 QC 面板都白白参与协调。时间码按约 15Hz 刷新在视觉上与
// 60Hz 无差，多路视频同步另有 kSyncIntervalMs 的漂移校正兜底（校正读的是
// <video>.currentTime 本身，不经过这条回报链），降频是安全的。
// 判据抽成纯函数，由无浏览器契约测试钉住「最多每 kClockReportIntervalMs 回报一次」。

/** 播放时钟回报频率（Hz）。15Hz ≈ 67ms 一格：时间码可读、播放头依旧平滑。 */
export const kClockReportHz = 15;

/** 回报最小间隔（ms）。向上取整，保证实际频率不高于 kClockReportHz。 */
export const kClockReportIntervalMs = Math.ceil(1000 / kClockReportHz);

export interface ClockThrottle {
  /** 上次回报的单调时刻（performance.now 口径）。初值 -∞ 保证首帧立即回报。 */
  nLastReportMs: number;
  /** 上次回报的播放头（µs）。初值 NaN 保证首帧一定"算作变化"。 */
  nLastUs: number;
}

/** 初始节流状态；首帧必定回报。 */
export function makeClockThrottle(): ClockThrottle {
  return { nLastReportMs: Number.NEGATIVE_INFINITY, nLastUs: Number.NaN };
}

export interface ClockReport {
  /** 推进后的节流状态（不回报时原样返回，调用方无需判空）。 */
  st: ClockThrottle;
  /** 需要向上层回报的播放头；null = 本帧不回报（未到间隔，或值未变化）。 */
  optUs: number | null;
}

/**
 * 推进一次回报节流判定。
 *
 * `bForce` 为 true 时用于暂停或整段结束时补报最后一帧：否则时间码停在上一格，
 * 读到的位置与视频实际停帧不一致，对逐帧标注不可接受。
 *
 * @param stPrev 上一次的节流状态。
 * @param nNowMs 当前单调时刻（ms）。
 * @param nUs 当前播放头（µs）。
 * @param bForce 强制回报。
 * @returns 推进后的状态与本帧需要上报的播放头（null 表示不回报）。
 */
export function advanceClockThrottle(stPrev: ClockThrottle, nNowMs: number, nUs: number,
                                     bForce: boolean): ClockReport {
  const bDue = bForce || nNowMs - stPrev.nLastReportMs >= kClockReportIntervalMs;
  if (!bDue) return { st: stPrev, optUs: null };
  const st: ClockThrottle = { nLastReportMs: nNowMs, nLastUs: nUs };
  // 同值不回报：暂停后 rAF 可能仍跑几帧，重复 setState 是无谓的整树重渲染。
  return { st, optUs: (bForce || nUs !== stPrev.nLastUs) ? nUs : null };
}

// ---- 端点保存失败提示（§8.3）----
/**
 * 保存端点并返回可操作的结果。
 *
 * 保存可能抛错（存储被禁用、配额耗尽）；必须返回错误，不得谎称已保存。
 *
 * @param strNext 新的端点值。
 * @param fnSave 实际写入函数，可抛错。
 * @returns 成功为 `bOk: true`；失败带浏览器存储相关的提示。
 */
export function applyEndpointSave(strNext: string,
                                  fnSave: (s: string) => void): { bOk: boolean; error?: string } {
  try {
    fnSave(strNext);
    return { bOk: true };
  } catch (e) {
    return { bOk: false, error: `端点未能保存（${e instanceof Error ? e.message : String(e)}）。请检查浏览器存储权限或改用同源部署。` };
  }
}
