/**
 * 上传记录与服务端完成状态的合并规则（纯函数，node 契约测试直接覆盖）。
 *
 * 约束：
 * - 分工固定：服务端是“已完成上传”的权威来源（GET /v1/uploads），浏览器只保留在途作业的
 *   进度（TransferManager 的内存快照）。
 * - 本地 SUCCEEDED 行在服务端已返回同一 blob 的记录后不再渲染：同一文件不出现两行，
 *   完成历史不落在浏览器里。
 */

import type { TransferJob } from "./manager";

/**
 * 列表显示名：优先服务端保存的原始文件名，缺失时回落到上传 ID 前缀。
 *
 * @param item 含 `filename` 与 `upload_id` 的服务端记录。
 * @returns 去掉首尾空白后的文件名；为空时返回 `上传 <upload_id 前 8 位>`。
 */
export function uploadDisplayName(item: { filename: string; upload_id: string }): string {
  const strName = item.filename.trim();
  return strName || `上传 ${item.upload_id.slice(0, 8)}`;
}

/**
 * 传输耗时显示。
 *
 * - 单位：入参为秒；先四舍五入到整秒。
 * - 分级：< 60 秒显示“N 秒”，< 60 分显示“N 分 [M 秒]”，其余显示“N 小时 [M 分]”。
 * - 负数、NaN、Infinity 与缺值统一显示破折号，不抛错。
 *
 * @param nSeconds 耗时（秒）；允许 null / undefined。
 * @returns 面向界面的中文字符串。
 */
export function formatDuration(nSeconds: number | null | undefined): string {
  if (nSeconds === null || nSeconds === undefined || !Number.isFinite(nSeconds) || nSeconds < 0) {
    return "—";
  }
  const nTotal = Math.round(nSeconds);
  if (nTotal < 60) return `${nTotal} 秒`;
  const nMinutes = Math.floor(nTotal / 60);
  const nSecondsRest = nTotal % 60;
  if (nMinutes < 60) return nSecondsRest ? `${nMinutes} 分 ${nSecondsRest} 秒` : `${nMinutes} 分`;
  const nHours = Math.floor(nMinutes / 60);
  const nMinutesRest = nMinutes % 60;
  return nMinutesRest ? `${nHours} 小时 ${nMinutesRest} 分` : `${nHours} 小时`;
}

/**
 * 判断这条本地作业是否需要渲染。
 *
 * - 下载作业（非 upload）始终由本地渲染，服务端没有下载历史。
 * - 上传作业只渲染在途、失败、取消三种状态；成功上传一律由服务端记录展示，因此删除后
 *   本地行也不会重新出现。
 *
 * @param job TransferManager 的作业快照。
 * @returns true 表示列表要画这一行。
 */
export function shouldShowLocalJob(job: TransferJob): boolean {
  return job.strKind !== "upload" || job.strState !== "SUCCEEDED";
}
