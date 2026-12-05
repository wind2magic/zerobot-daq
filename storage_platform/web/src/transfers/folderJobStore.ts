/**
 * 文件夹级上传作业的持久化。
 *
 * - 保存作业归属、逐文件进度与建包/版本/发布幂等键，刷新后据此续传。
 * - 浏览器无法跨刷新保留 File 与目录句柄，恢复时必须由用户重新选择同一文件夹；
 *   这里只存可核对的身份信息（相对路径、大小、修改时间），不存文件内容与凭据。
 * - 纯逻辑模块，不依赖 React/DOM；存储后端以参数注入，便于 node 契约测试。
 * - 单条作业损坏只丢弃该条，健康作业的可恢复性不受影响。
 */

import type { EntryDraft, MetadataDraft, PackageKeys } from "../packages/create";
import type { FolderSelection } from "./folderUpload";
import type { ResumeStore } from "./resumeStore";
import { defaultResumeStore } from "./resumeStore";

export const kFolderJobStoreVersion = 1;
const kStorePrefix = "sp.folder.jobs.";
export const kFolderJobMaxJobs = 64;
export const kFolderJobMaxFiles = 20_000;

export interface FolderJobFile {
  strPath: string;
  nSize: number;
  nLastModified: number;
  /** 服务端上传会话 ID（创建后尽早写入，便于诊断；恢复主要靠大小/路径核对）。 */
  strUploadId?: string;
  /** 已上传完成的 Blob ID；有它就不必再次上传该文件。 */
  strBlobId?: string;
}

export type FolderJobStage = "UPLOAD" | "PUBLISH";

export interface FolderJob {
  strId: string;
  strProject: string;
  strName: string;
  arrFiles: FolderJobFile[];
  keys: PackageKeys;
  meta: MetadataDraft;
  strStage: FolderJobStage;
}

interface FolderJobEnvelope {
  nVersion: number;
  strProject: string;
  arrJobs: FolderJob[];
}

export function folderJobStoreKey(strProject: string): string {
  return kStorePrefix + strProject;
}

function isNonEmptyString(value: unknown): value is string {
  return typeof value === "string" && value.length > 0;
}

function isValidKeys(value: unknown): value is PackageKeys {
  if (typeof value !== "object" || value === null) return false;
  const js = value as Partial<PackageKeys>;
  return isNonEmptyString(js.package) && isNonEmptyString(js.version) && isNonEmptyString(js.publish);
}

function isValidMeta(value: unknown): value is MetadataDraft {
  if (typeof value !== "object" || value === null) return false;
  const js = value as Partial<MetadataDraft>;
  return typeof js.name === "string" && js.name.length > 0
    && typeof js.device === "string" && typeof js.task === "string"
    && typeof js.captured_at === "string" && Array.isArray(js.tags);
}

function isValidFile(value: unknown): value is FolderJobFile {
  if (typeof value !== "object" || value === null) return false;
  const js = value as Partial<FolderJobFile>;
  return isNonEmptyString(js.strPath)
    && Number.isSafeInteger(js.nSize) && (js.nSize ?? -1) >= 0
    && Number.isSafeInteger(js.nLastModified) && (js.nLastModified ?? -1) >= 0
    && (js.strUploadId === undefined || /^[0-9a-f]{32}$/.test(js.strUploadId))
    && (js.strBlobId === undefined || /^[0-9a-f]{32}$/.test(js.strBlobId));
}

function isValidJob(value: unknown, strProject: string): value is FolderJob {
  if (typeof value !== "object" || value === null) return false;
  const js = value as Partial<FolderJob>;
  if (!isNonEmptyString(js.strId) || js.strProject !== strProject
      || !isNonEmptyString(js.strName) || !isValidKeys(js.keys) || !isValidMeta(js.meta)
      || (js.strStage !== "UPLOAD" && js.strStage !== "PUBLISH")
      || !Array.isArray(js.arrFiles) || js.arrFiles.length === 0
      || js.arrFiles.length > kFolderJobMaxFiles
      || !js.arrFiles.every(isValidFile)) return false;
  const setPaths = new Set<string>();
  for (const item of js.arrFiles) {
    if (setPaths.has(item.strPath)) return false;
    setPaths.add(item.strPath);
  }
  if (js.strStage === "PUBLISH" && !js.arrFiles.every((item) => item.strBlobId)) return false;
  return true;
}

/**
 * 探测存储是否可写。
 *
 * 独立探针不写入作业信封：刷新后即使没有可恢复作业，也能说明存储降级。
 *
 * @param hStore 存储后端；null 视为不可用。
 * @param strProject 项目标识，用于隔离键空间。
 * @returns true 表示探测键可写可删。
 */
export function probeFolderJobStore(hStore: ResumeStore | null, strProject: string): boolean {
  if (hStore === null) return false;
  const strKey = `${folderJobStoreKey(strProject)}.probe`;
  try {
    hStore.setItem(strKey, "1");
    hStore.removeItem(strKey);
    return true;
  } catch {
    return false;
  }
}

/**
 * 读取项目的可恢复作业。
 *
 * @param hStore 存储后端；null 或读取异常返回空数组。
 * @param strProject 项目标识。
 * @returns 校验通过的作业；版本不符、信封损坏或超限的条目整批丢弃。
 */
export function readFolderJobs(
  hStore: ResumeStore | null, strProject: string,
): FolderJob[] {
  if (hStore === null) return [];
  let strRaw: string | null;
  try {
    strRaw = hStore.getItem(folderJobStoreKey(strProject));
  } catch {
    return [];
  }
  if (!strRaw) return [];
  try {
    const js = JSON.parse(strRaw) as Partial<FolderJobEnvelope>;
    if (js.nVersion !== kFolderJobStoreVersion || js.strProject !== strProject
        || !Array.isArray(js.arrJobs) || js.arrJobs.length === 0
        || js.arrJobs.length > kFolderJobMaxJobs) return [];
    // 逐条校验：单条损坏只丢弃该条作业，健康作业的可恢复性不随坏数据一起丢失。
    return js.arrJobs.filter((item) => isValidJob(item, strProject));
  } catch {
    return [];
  }
}

/**
 * 写入项目的作业列表。
 *
 * @param hStore 存储后端。
 * @param strProject 项目标识。
 * @param arrJobs 作业列表；空数组删除键。
 * @returns false 表示写入失败（配额、隐私模式）；此时上传继续，只丢失恢复能力。
 */
export function writeFolderJobs(
  hStore: ResumeStore | null, strProject: string, arrJobs: FolderJob[],
): boolean {
  if (hStore === null) return false;
  try {
    if (arrJobs.length === 0) {
      hStore.removeItem(folderJobStoreKey(strProject));
      return true;
    }
    const js: FolderJobEnvelope = {
      nVersion: kFolderJobStoreVersion,
      strProject,
      arrJobs,
    };
    hStore.setItem(folderJobStoreKey(strProject), JSON.stringify(js));
    return true;
  } catch {
    // 配额/隐私模式：恢复能力丢失，但上传本身必须继续。
    return false;
  }
}

/**
 * 清空项目的作业。
 *
 * @param hStore 存储后端；null 时无操作。
 * @param strProject 项目标识。
 */
export function clearFolderJobs(hStore: ResumeStore | null, strProject: string): void {
  try {
    hStore?.removeItem(folderJobStoreKey(strProject));
  } catch {
    // 清理失败不改变当前页面状态；下次成功写入会覆盖旧值。
  }
}

/**
 * 由文件夹选择构造上传作业。
 *
 * @param vFolders 已分组的文件夹选择。
 * @param strProject 项目标识。
 * @param optNewId 幂等键生成函数，默认 `crypto.randomUUID`；测试注入固定值。
 * @returns 每个文件夹一条作业，阶段为 `UPLOAD`，文件按路径升序。
 */
export function createFolderJobs(
  vFolders: FolderSelection[],
  strProject: string,
  optNewId: () => string = () => crypto.randomUUID(),
): FolderJob[] {
  return vFolders.map((folder) => {
    const arrFiles = folder.vFiles.map((item) => ({
      strPath: item.strPath,
      nSize: item.file.size,
      nLastModified: item.file.lastModified,
    })).sort((jsA, jsB) => jsA.strPath.localeCompare(jsB.strPath));
    return {
      strId: optNewId(),
      strProject,
      strName: folder.strName,
      arrFiles,
      keys: {
        package: optNewId(),
        version: optNewId(),
        publish: optNewId(),
      },
      meta: { name: folder.strName, device: "", task: "", captured_at: "", tags: [] },
      strStage: "UPLOAD" as const,
    };
  });
}

export interface FolderMatch {
  bOk: boolean;
  strError?: string;
}

/**
 * 核对重新选择的文件夹能否续传旧作业。
 *
 * 任一项不一致都拒绝恢复，不能把另一份数据静默套进旧清单。
 *
 * @param jsJob 已持久化的作业。
 * @param folder 用户重新选择的同层文件夹。
 * @returns 通过时为 `bOk: true`；否则带第一条不一致说明。
 */
export function matchFolderSelection(
  jsJob: FolderJob, folder: FolderSelection,
): FolderMatch {
  if (folder.strName !== jsJob.strName) {
    return { bOk: false, strError: `文件夹名不一致：需要「${jsJob.strName}」，实际「${folder.strName}」` };
  }
  if (folder.vFiles.length !== jsJob.arrFiles.length) {
    return { bOk: false, strError:
      `文件数量不一致：需要 ${jsJob.arrFiles.length} 个，实际 ${folder.vFiles.length} 个` };
  }
  const mapSelected = new Map(folder.vFiles.map((item) => [item.strPath, item.file]));
  for (const jsFile of jsJob.arrFiles) {
    const file = mapSelected.get(jsFile.strPath);
    if (!file) return { bOk: false, strError: `缺少文件：${jsFile.strPath}` };
    if (file.size !== jsFile.nSize) {
      return { bOk: false, strError:
        `文件大小已变化：${jsFile.strPath}（需要 ${jsFile.nSize}，实际 ${file.size}）` };
    }
    if (jsFile.nLastModified > 0 && file.lastModified > 0
        && file.lastModified !== jsFile.nLastModified) {
      return { bOk: false, strError:
        `文件修改时间已变化：${jsFile.strPath}。为避免把另一份数据套进旧清单，请取消作业后重新开始` };
    }
  }
  return { bOk: true };
}

/**
 * 改写单个文件的进度字段。
 *
 * @param jsJob 原作业，不修改。
 * @param strPath 文件在包内的相对路径。
 * @param patch 需要覆盖的字段，例如上传会话 ID 或 Blob ID。
 * @returns 新作业；路径不存在时原样返回副本。
 */
export function updateFolderJobFile(
  jsJob: FolderJob, strPath: string, patch: Partial<FolderJobFile>,
): FolderJob {
  return {
    ...jsJob,
    arrFiles: jsJob.arrFiles.map((item) =>
      item.strPath === strPath ? { ...item, ...patch } : item),
  };
}

/**
 * 标记作业进入发布阶段。
 *
 * @param jsJob 原作业，不修改。
 * @returns 阶段为 `PUBLISH` 的新作业；调用方须保证所有文件都有 Blob ID。
 */
export function markFolderJobPublishable(jsJob: FolderJob): FolderJob {
  return { ...jsJob, strStage: "PUBLISH" };
}

/**
 * 把作业转成建包清单。
 *
 * @param jsJob 已上传完成的作业。
 * @returns 逐文件条目，role 固定为 `raw`。
 * @throws 仍有文件缺少 Blob ID 时抛出，消息带未完成数量。
 */
export function getFolderJobEntries(jsJob: FolderJob): EntryDraft[] {
  const vMissing = jsJob.arrFiles.filter((item) => !item.strBlobId);
  if (vMissing.length > 0) {
    throw new Error(`还有 ${vMissing.length} 个文件未完成上传，不能发布`);
  }
  return jsJob.arrFiles.map((item) => ({
    path: item.strPath,
    role: "raw" as const,
    blob_id: item.strBlobId!,
  }));
}

/**
 * 作业的文件总字节数。
 *
 * @param jsJob 作业。
 * @returns 所有文件声明大小之和（字节），与已完成上传的比例无关。
 */
export function getFolderJobBytes(jsJob: FolderJob): number {
  return jsJob.arrFiles.reduce((nSum, item) => nSum + item.nSize, 0);
}

/**
 * 已完成上传的文件数。
 *
 * @param jsJob 作业。
 * @returns 带 Blob ID 的文件数；上传会话建立但未完成的不计入。
 */
export function getFolderJobCompletedCount(jsJob: FolderJob): number {
  return jsJob.arrFiles.filter((item) => item.strBlobId).length;
}

export { defaultResumeStore };
