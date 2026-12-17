/**
 * 把片段标签（事件 note）提升为项目标签并回绑事件（客户端编排）。
 *
 * 服务端没有新增的“提升”端点，因此按既有契约分两步：
 * 1. `GET /v1/annotation-labels` 读当前标签与 revision；
 * 2. 用**完整**期望列表 + `expected_revision` 发 `PUT /v1/annotation-labels`，
 *    已存在但未出现在请求里的旧标签会被服务端停用，所以必须把现有标签全部带上。
 * 3. 把选中事件的 `label_id` 改成新标签，再走既有草稿保存；草稿含 AI 来源时
 *    同时提交 `ai_edit_reasons`（服务端自动走 AI 草稿保存路径）。
 *
 * 重试安全：函数每次都重新读取标签；同名的启用标签会被复用，不重复创建。若标签
 * 已创建但回绑保存失败，调用方可以直接重试，第二次不会再发 PUT 创建第二个标签。
 */

import type {
  AnnotationAiSource,
  AnnotationDraftResult,
  AnnotationEpisodeRecord,
  AnnotationEvent,
  AnnotationLabel,
  AnnotationLabelSet,
} from "../../api/client";

/** 新建片段标签时使用的固定调色板；不依赖主题或随机数。 */
export const kClipLabelPalette: readonly string[] = [
  "#2563EB",
  "#16A34A",
  "#D97706",
  "#DC2626",
  "#7C3AED",
  "#0891B2",
  "#DB2777",
  "#65A30D",
] as const;

/** 提升后的标签保证带 32 位十六进制 ID。 */
export type PromotedLabel = AnnotationLabel & { label_id: string };

/** 只依赖本编排需要的三个客户端方法，便于页面注入/测试替换。 */
export interface PromoteClipLabelApi {
  listAnnotationLabels(): Promise<AnnotationLabelSet>;
  putAnnotationLabels(
    expectedRevision: number,
    labels: AnnotationLabel[],
  ): Promise<AnnotationLabelSet>;
  saveAnnotationDraft(
    packageId: string,
    episode: number,
    leaseToken: string,
    expectedRevision: number,
    events: AnnotationEvent[],
    optEpisode?: AnnotationEpisodeRecord | null,
    optAiEditReasons?: Readonly<Record<string, string>>,
  ): Promise<AnnotationDraftResult>;
}

export interface PromoteClipLabelOptions {
  api: PromoteClipLabelApi;
  packageId: string;
  episode: number;
  leaseToken: string;
  /** 当前草稿修订号；回绑保存用它做 CAS。 */
  expectedRevision: number;
  /** 当前完整事件列表（未修改的副本由本函数生成）。 */
  events: readonly AnnotationEvent[];
  episodeRecord?: AnnotationEpisodeRecord | null;
  /** 要高亮提升的片段事件 ID。 */
  eventIds: readonly string[];
  /** 片段标签名称；会作为新项目标签名称（首尾空白会被去掉）。 */
  name: string;
  /** 可选颜色；未提供时从固定调色板选择。必须是 `#RRGGBB`。 */
  color?: string;
  /** 服务端权威 AI 来源；存在 ATTACHED 来源时保存会带编辑理由。 */
  aiSources?: readonly AnnotationAiSource[];
  /** AI 来源事件的编辑理由；未提供时使用一条有界默认理由。 */
  aiEditReason?: string;
  /** 标签集合变化后的回调（供工作台同步 useLabels 状态）。 */
  onLabelsChanged?: (set: AnnotationLabelSet) => void;
}

/** 全量成功：标签已就绪，回绑草稿也已保存。 */
export interface PromoteClipLabelSuccess {
  ok: true;
  stage: "done";
  bLabelCreated: boolean;
  label: PromotedLabel;
  labels: AnnotationLabel[];
  labelRevision: number;
  events: AnnotationEvent[];
  draftRevision: number;
  eventIds: string[];
}

/** 标签阶段失败：没有改名或回绑任何事件。 */
export interface PromoteClipLabelLabelFailure {
  ok: false;
  stage: "label";
  bLabelCreated: false;
  error: string;
  code: string | null;
  eventIds: string[];
}

/** 回绑阶段失败：标签已创建/复用，但草稿未保存；`bLabelCreated` 区分是否创建。 */
export interface PromoteClipLabelRebindFailure {
  ok: false;
  stage: "rebind";
  bLabelCreated: boolean;
  error: string;
  code: string | null;
  label: PromotedLabel;
  labels: AnnotationLabel[];
  labelRevision: number;
  events: AnnotationEvent[];
  eventIds: string[];
}

export type PromoteClipLabelResult =
  | PromoteClipLabelSuccess
  | PromoteClipLabelLabelFailure
  | PromoteClipLabelRebindFailure;

const kLabelId = /^[0-9a-f]{32}$/;
const kColor = /^#[0-9A-Fa-f]{6}$/;
const kMaxAiReasonBytes = 512;

function foldName(strName: string): string {
  return strName.trim().toLowerCase();
}

function hasLabelId(label: AnnotationLabel): label is PromotedLabel {
  return typeof label.label_id === "string" && kLabelId.test(label.label_id);
}

function errorCode(err: unknown): string | null {
  if (typeof err === "object" && err !== null) {
    const code = (err as { code?: unknown }).code;
    if (typeof code === "string" && code !== "") return code;
  }
  return null;
}

function errorMessage(err: unknown): string {
  if (err instanceof Error && err.message !== "") return err.message;
  if (typeof err === "string" && err !== "") return err;
  return "未知错误";
}

function validateLabelSet(value: AnnotationLabelSet): string | null {
  if (value === null || typeof value !== "object") return "标签响应不是对象";
  if (!Number.isSafeInteger(value.revision) || value.revision < 0) {
    return "标签响应缺少合法 revision";
  }
  if (!Array.isArray(value.labels)) return "标签响应缺少 labels 数组";
  return null;
}

function defaultReason(strName: string): string {
  const strReason = `提升片段标签为「${strName}」`;
  if (new TextEncoder().encode(strReason).length <= kMaxAiReasonBytes) return strReason;
  return "提升片段标签";
}

function normalizeColor(optColor: string | undefined): string | null | { error: string } {
  if (optColor === undefined) return null;
  const strColor = optColor.trim();
  if (strColor === "") return null;
  if (!kColor.test(strColor)) return { error: "颜色必须是 #RRGGBB 形式" };
  return strColor;
}

function pickPalette(vLabels: readonly AnnotationLabel[]): string {
  return kClipLabelPalette[vLabels.length % kClipLabelPalette.length];
}

/**
 * 选择新标签的颜色：调用方优先；复用停用标签时保留其有效颜色；否则用固定调色板。
 */
function chooseColor(
  optSupplied: string | null,
  optReused: AnnotationLabel | undefined,
  vLabels: readonly AnnotationLabel[],
): string {
  if (optSupplied !== null) return optSupplied;
  if (optReused !== undefined && typeof optReused.color === "string" &&
      kColor.test(optReused.color)) {
    return optReused.color;
  }
  return pickPalette(vLabels);
}

/**
 * 创建或复用项目标签，并回绑选中事件。
 *
 * @param jsOptions 客户端、租约、当前事件/修订号与要提升的片段。
 * @returns 明确区分全量成功、标签阶段失败和“标签已创建但回绑失败”的结果。
 */
export async function promoteClipLabel(
  jsOptions: PromoteClipLabelOptions,
): Promise<PromoteClipLabelResult> {
  const vEventIds = [...new Set(jsOptions.eventIds.filter(
    (strId): strId is string => typeof strId === "string" && strId !== "",
  ))];
  const labelFailure = (
    strError: string,
    strCode: string | null = null,
  ): PromoteClipLabelLabelFailure => ({
    ok: false, stage: "label", bLabelCreated: false, error: strError, code: strCode,
    eventIds: vEventIds,
  });
  const rebindFailure = (
    jsLabel: PromotedLabel,
    jsSet: AnnotationLabelSet,
    strError: string,
    strCode: string | null,
    bLabelCreated: boolean,
    vEvents: AnnotationEvent[],
  ): PromoteClipLabelRebindFailure => ({
    ok: false, stage: "rebind", bLabelCreated, error: strError, code: strCode,
    label: jsLabel, labels: jsSet.labels, labelRevision: jsSet.revision,
    events: vEvents, eventIds: vEventIds,
  });

  if (vEventIds.length === 0) return labelFailure("没有选择要提升标签的片段事件");
  const strName = typeof jsOptions.name === "string" ? jsOptions.name.trim() : "";
  if (strName === "") return labelFailure("片段标签名称不能为空");
  const optColor = normalizeColor(jsOptions.color);
  if (optColor !== null && typeof optColor === "object") {
    return labelFailure(optColor.error);
  }

  // 1) 读当前标签全量与 revision。
  let jsSet: AnnotationLabelSet;
  try {
    jsSet = await jsOptions.api.listAnnotationLabels();
  } catch (err) {
    return labelFailure(`读取标签失败：${errorMessage(err)}`, errorCode(err));
  }
  const strSetError = validateLabelSet(jsSet);
  if (strSetError !== null) return labelFailure(strSetError);

  // 2) 复用同名启用标签；否则用完整期望列表做 CAS 更新。
  const strKey = foldName(strName);
  const optMatch = jsSet.labels.find((label) => foldName(label.name) === strKey);
  let jsLabel: PromotedLabel;
  let bLabelCreated = false;
  if (optMatch !== undefined && optMatch.active && hasLabelId(optMatch)) {
    jsLabel = optMatch;
    // 复用现有标签时也同步一次标签集合：调用方可能持有过期列表。
    jsOptions.onLabelsChanged?.(jsSet);
  } else {
    const strColor = chooseColor(optColor, optMatch, jsSet.labels);
    const vDesired: AnnotationLabel[] = optMatch !== undefined && hasLabelId(optMatch)
      // 停用标签复用原 ID 重新启用，避免与同名新标签冲突。
      ? jsSet.labels.map((label) => (label === optMatch
          ? { label_id: optMatch.label_id, name: strName, color: strColor, active: true }
          : label))
      : [...jsSet.labels, { name: strName, color: strColor, active: true }];
    let jsNextSet: AnnotationLabelSet;
    try {
      jsNextSet = await jsOptions.api.putAnnotationLabels(jsSet.revision, vDesired);
    } catch (err) {
      return labelFailure(`创建/更新标签失败：${errorMessage(err)}`, errorCode(err));
    }
    const strNextError = validateLabelSet(jsNextSet);
    if (strNextError !== null) return labelFailure(strNextError);
    const optCreated = jsNextSet.labels.find(
      (label): label is PromotedLabel => foldName(label.name) === strKey && hasLabelId(label));
    if (optCreated === undefined) {
      return labelFailure("服务端未返回可用的新标签");
    }
    jsLabel = optCreated;
    jsSet = jsNextSet;
    bLabelCreated = true;
    jsOptions.onLabelsChanged?.(jsNextSet);
  }

  // 3) 回绑选中事件的 label_id / label_name，保留其它字段原样。
  const setSelected = new Set(vEventIds);
  const setExisting = new Set(jsOptions.events.map((event) => event.event_id));
  const vMissing = vEventIds.filter((strId) => !setExisting.has(strId));
  if (vMissing.length > 0) {
    return rebindFailure(
      jsLabel, jsSet, `选中的事件不在当前草稿中：${vMissing.join(", ")}`, null,
      bLabelCreated, [...jsOptions.events]);
  }
  const vNextEvents = jsOptions.events.map((event) => (setSelected.has(event.event_id)
    ? { ...event, label_id: jsLabel.label_id, label_name: jsLabel.name }
    : event));

  // 4) 有 AI 来源时走 AI 草稿保存路径，并为被回绑的 AI 来源事件带编辑理由。
  const vActiveSources = (jsOptions.aiSources ?? []).filter(
    (source) => source.state !== "REMOVED" && setExisting.has(source.event_id));
  let optReasons: Record<string, string> | undefined;
  if (vActiveSources.length > 0) {
    const strReason = (jsOptions.aiEditReason ?? "").trim() || defaultReason(jsLabel.name);
    // 后端要求草稿里每个 AI 来源都有自己的理由，才能在标签集变更后重新对齐冻结基准：
    // 被回绑的事件写提升理由，未改动的写"标签集变更、本事件未改动"。
    const strUnchangedReason =
      `标签集因提升片段标签「${jsLabel.name}」而变更，本事件未改动`;
    optReasons = {};
    for (const source of vActiveSources) {
      optReasons[source.event_id] = setSelected.has(source.event_id)
        ? strReason
        : strUnchangedReason;
    }
  }
  try {
    const jsSaved = await jsOptions.api.saveAnnotationDraft(
      jsOptions.packageId,
      jsOptions.episode,
      jsOptions.leaseToken,
      jsOptions.expectedRevision,
      vNextEvents,
      jsOptions.episodeRecord ?? null,
      optReasons,
    );
    if (!Number.isSafeInteger(jsSaved.draft_revision)) {
      return rebindFailure(
        jsLabel, jsSet, "草稿保存响应缺少合法 draft_revision", null,
        bLabelCreated, vNextEvents);
    }
    return {
      ok: true,
      stage: "done",
      bLabelCreated,
      label: jsLabel,
      labels: jsSet.labels,
      labelRevision: jsSet.revision,
      events: vNextEvents,
      draftRevision: jsSaved.draft_revision,
      eventIds: vEventIds,
    };
  } catch (err) {
    return rebindFailure(
      jsLabel, jsSet, `回绑保存失败：${errorMessage(err)}`, errorCode(err),
      bLabelCreated, vNextEvents);
  }
}
