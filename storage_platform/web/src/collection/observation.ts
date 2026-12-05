/**
 * 当前观察证据导出的纯读取工具。
 *
 * 服务端 `GET /v1/collection-tasks/{id}/observation/export?expected_state_version=N`
 * 返回固定 `schema_version=1`、`kind="observation"` 的只读 JSON；页面原样下载，
 * **不在浏览器拼装观察快照**，也不改写 counts / episodes / digest。
 */

import { num, obj, text } from "./model";

/** 观察导出固定 schema 版本。 */
export const kObservationSchemaVersion = 1;

/**
 * 是否为服务端观察导出文档。
 *
 * 只做形状闸门；不做字段裁剪或重新计算，下载的仍是服务端响应。
 */
export function isObservationExport(v: unknown): boolean {
  const js = obj(v);
  return text(js.kind) === "observation" && num(js.schema_version) === kObservationSchemaVersion;
}

/** 导出按钮闸门：能力显式开启、当前有写权限且状态版本可用。 */
export function canExportObservation(
  bEnabled: boolean,
  bWriteAllowed: boolean,
  optStateVersion: number | null,
): boolean {
  return bEnabled && bWriteAllowed && optStateVersion !== null;
}

/** 观察导出过期：任务在请求后又被改动，或服务端明确给出 stale 码。 */
export const kObservationStaleCodes: readonly string[] = [
  "state_version_conflict",
  "version_conflict",
  "observation_stale",
  "stale",
  "stale_observation",
];

/** 版本冲突类错误是否表示观察已过期。 */
export function isObservationStaleCode(strCode: string): boolean {
  return kObservationStaleCodes.includes(strCode);
}

/**
 * 迟到的观察响应是否仍指向当前任务/修订/状态版本。
 *
 * 切换任务或任务被改动后，旧响应不得下载成当前观察。
 */
export function isCurrentObservationResponse(
  current: { collection_task_id?: string; revision?: number; state_version?: number } | null,
  strTaskId: string,
  nRevision: number,
  nStateVersion: number,
): boolean {
  if (current === null) return false;
  return text(current.collection_task_id) === strTaskId &&
    num(current.revision) === nRevision &&
    num(current.state_version) === nStateVersion;
}

/** 下载文件名：`collection-observation-<task>-r<rev>-sv<version>.json`。 */
export function observationExportFileName(
  strTaskId: string,
  nRevision: number | null,
  nStateVersion: number,
): string {
  const strRev = nRevision !== null && Number.isSafeInteger(nRevision) && nRevision >= 1
    ? `r${nRevision}`
    : "runknown";
  return `collection-observation-${strTaskId}-${strRev}-sv${nStateVersion}.json`;
}

/** 观察导出过期时的可照做提示。 */
export const kObservationStaleHint =
  "观察已过期：任务已被他人改动。重新读取任务后再导出；导出的是请求时的当前状态，不是旧快照。";
