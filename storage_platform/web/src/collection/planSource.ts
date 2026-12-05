/**
 * 采集任务的主动学习计划来源（Phase 3）纯逻辑。
 *
 * 规则：
 * - `plan_ref` 必须来自已确认计划详情的权威 `.plan_ref`，页面绝不自行计算 `sha256`；
 * - 所选分组必须与任务/场景精确匹配，且 `recollection_target > 0`；
 * - 只展示单个分组目标，不把多个分组的目标相加。
 */

import {
  type CollectionTaskSource, type PlanRef, type PlanSourceGroup, num, obj, text,
} from "./model";

/** 主动学习计划编号：与现有计划 GET 同一形状（32 位小写十六进制）。 */
export function isPlanId(v: unknown): v is string {
  return typeof v === "string" && /^[a-f0-9]{32}$/.test(v);
}

/** 只读取权威计划固定引用；字段不全时返回 null，不伪造摘要。 */
export function readPlanRef(v: unknown): PlanRef | null {
  const js = obj(v);
  const strPlanId = text(js.plan_id);
  const nRevision = num(js.revision);
  const strSha = text(js.sha256);
  if (!isPlanId(strPlanId)) return null;
  if (nRevision === null || !Number.isSafeInteger(nRevision) || nRevision < 1) return null;
  if (!/^[0-9a-f]{64}$/.test(strSha)) return null;
  return { plan_id: strPlanId, revision: nRevision, sha256: strSha };
}

/** 计划固定引用的完整 JSON（仅用于展示/复制，不做摘要计算）。 */
export function planRefJson(ref: PlanRef | null | undefined): string | null {
  if (ref === null || ref === undefined) return null;
  if (!isPlanId(ref.plan_id) || !Number.isSafeInteger(ref.revision) || ref.revision < 1 ||
      !/^[0-9a-f]{64}$/.test(ref.sha256)) return null;
  return JSON.stringify({
    plan_id: ref.plan_id,
    revision: ref.revision,
    sha256: ref.sha256,
  }, null, 2);
}

/** 单个计划分组；`recollection_target` 缺失按 0 展示，不推算。 */
export function readPlanGroup(v: unknown): PlanSourceGroup | null {
  const js = obj(v);
  const strTask = text(js.task_id);
  const strScene = text(js.scene_id);
  const nTarget = num(js.recollection_target);
  if (strTask === "" || strScene === "") return null;
  return {
    task_id: strTask,
    scene_id: strScene,
    recollection_target: nTarget !== null && nTarget >= 0 ? nTarget : 0,
  };
}

/** 计划列表项（GET /v1/active-learning/plans 的 items[]）。 */
export interface PlanListItem {
  plan_id: string;
  /** 最新修订；确认版可能不同于它。 */
  revision: number | null;
  status: string;
  /** 已确认修订；0 表示尚未确认。 */
  confirmed_revision: number;
}

/** 读已确认计划列表；非法条目安全丢弃。 */
export function readPlanList(v: unknown): PlanListItem[] {
  const js = obj(v);
  const arrRaw = Array.isArray(js.items) ? js.items : [];
  const arrOut: PlanListItem[] = [];
  for (const rawItem of arrRaw) {
    const jsItem = obj(rawItem);
    const strPlanId = text(jsItem.plan_id);
    if (!isPlanId(strPlanId)) continue;
    const nRevision = num(jsItem.revision);
    const nConfirmed = num(jsItem.confirmed_revision);
    arrOut.push({
      plan_id: strPlanId,
      revision: nRevision !== null && Number.isSafeInteger(nRevision) && nRevision >= 1 ? nRevision : null,
      status: text(jsItem.status),
      confirmed_revision: nConfirmed !== null && Number.isSafeInteger(nConfirmed) && nConfirmed >= 1 ? nConfirmed : 0,
    });
  }
  return arrOut;
}

/** 计划详情（GET /v1/active-learning/plans/{id}?revision=N）的只读子集。 */
export interface PlanDetail {
  plan_id: string;
  revision: number;
  status: string;
  confirmed_revision: number;
  /** 只有已确认修订的 GET 才返回权威固定引用。 */
  plan_ref: PlanRef | null;
  groups: PlanSourceGroup[];
}

/** 读计划详情；缺失 plan_ref 的草稿/未确认版本仍可展示，但不能作为来源。 */
export function readPlanDetail(v: unknown): PlanDetail | null {
  const js = obj(v);
  const strPlanId = text(js.plan_id);
  const nRevision = num(js.revision);
  const nConfirmed = num(js.confirmed_revision);
  if (!isPlanId(strPlanId) || nRevision === null ||
      !Number.isSafeInteger(nRevision) || nRevision < 1) return null;
  const arrGroupsRaw = Array.isArray(js.groups) ? js.groups : [];
  const arrGroups: PlanSourceGroup[] = [];
  for (const rawGroup of arrGroupsRaw) {
    const group = readPlanGroup(rawGroup);
    if (group !== null) arrGroups.push(group);
  }
  return {
    plan_id: strPlanId,
    revision: nRevision,
    status: text(js.status),
    confirmed_revision: nConfirmed !== null && Number.isSafeInteger(nConfirmed) && nConfirmed >= 1 ? nConfirmed : 0,
    plan_ref: readPlanRef(js.plan_ref),
    groups: arrGroups,
  };
}

/** 读取任务详情里的来源；`group` 与历史 `group_ref` 都兼容。 */
export function readTaskSource(v: unknown): CollectionTaskSource | null {
  const js = obj(v);
  const strKind = text(js.kind);
  if (strKind === "") return null;
  const planRef = readPlanRef(js.plan_ref);
  const jsGroup = obj(js.group);
  const group = Object.keys(jsGroup).length > 0 ? readPlanGroup(jsGroup) : readPlanGroup(js.group_ref);
  return { kind: strKind, plan_ref: planRef, group };
}

/** 页面选中的来源：权威 plan_ref + 单个真实分组。 */
export interface PlanSourceSelection {
  plan_ref: PlanRef;
  group: PlanSourceGroup;
}

/** 从计划详情选择分组；plan_ref 缺失时不可选。 */
export function selectionFromPlanGroup(detail: PlanDetail, group: PlanSourceGroup): PlanSourceSelection | null {
  if (detail.plan_ref === null) return null;
  return { plan_ref: detail.plan_ref, group };
}

/**
 * 客户端引导校验：与当前任务/场景精确匹配且复采目标为正。
 * 服务端仍会按已确认计划重新解析并裁决。
 */
export function validatePlanSourceSelection(
  selection: PlanSourceSelection,
  strTaskId: string,
  strSceneId: string,
): { ok: boolean; error: string } {
  if (!isPlanId(selection.plan_ref.plan_id) || selection.plan_ref.revision < 1 ||
      !/^[0-9a-f]{64}$/.test(selection.plan_ref.sha256)) {
    return { ok: false, error: "计划固定引用不完整；请重新读取已确认计划详情。" };
  }
  const strTask = strTaskId.trim();
  const strScene = strSceneId.trim();
  if (selection.group.task_id !== strTask || selection.group.scene_id !== strScene) {
    return {
      ok: false,
      error: `所选分组是 ${selection.group.task_id} / ${selection.group.scene_id}，与当前任务 / 场景不一致。`,
    };
  }
  if (!Number.isSafeInteger(selection.group.recollection_target) ||
      selection.group.recollection_target <= 0) {
    return { ok: false, error: "所选分组的复采目标必须为正整数；不能使用 0 目标分组。" };
  }
  return { ok: true, error: "" };
}

/** 创建任务请求体里的 source；只含 kind + 权威 plan_ref，不携带本地选择的分组。 */
export function taskSourceFromSelection(selection: PlanSourceSelection): CollectionTaskSource | null {
  const ref = selection.plan_ref;
  if (!isPlanId(ref.plan_id) || ref.revision < 1 || !/^[0-9a-f]{64}$/.test(ref.sha256)) return null;
  return {
    kind: "active_learning",
    plan_ref: { plan_id: ref.plan_id, revision: ref.revision, sha256: ref.sha256 },
  };
}
