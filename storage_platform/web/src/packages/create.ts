/**
 * 「新建数据包」的纯逻辑：把已上传的 Blob 组装成 Manifest，走完建包与发布。
 *
 * - 与后端契约（docs/api.md）一致，不依赖 DOM；node 契约测试用假客户端直接驱动。
 * - 四步的幂等键由调用方在一次提交内复用：重试必须落到同一个包/版本，否则一次
 *   失败重试就会产生重复包；只有新建另一个包才换一组键。
 */

import { SpApiError } from "../api/models/common";

/** 清单条目的角色；发布要求至少一条 raw。 */
export type EntryRole = "raw" | "auxiliary" | "annotation";

/** 清单条目草稿；blob_id 为已上传 Blob 的 32 位小写十六进制 ID。 */
export interface EntryDraft {
  path: string;
  role: EntryRole;
  blob_id: string;
}

/** 一个标签键值对，键在提交前去空白并查重。 */
export interface TagDraft {
  key: string;
  value: string;
}

export interface MetadataDraft {
  /** 可选展示名：数据包列表以它作为「文件夹名」（metadata.name）。 */
  name: string;
  device: string;
  task: string;
  captured_at: string;  // RFC3339 文本，可留空
  tags: TagDraft[];
}

export interface ManifestBody {
  metadata: Record<string, unknown>;
  entries: { path: string; role: string; blob_id: string }[];
}

export interface PackageKeys {
  package: string;
  version: string;
  publish: string;
}

export type CreateStep = "创建数据包" | "创建版本" | "写入清单" | "发布";

export interface PackageWriteClient {
  createPackage(idempotencyKey: string): Promise<{ package_id: string }>;
  createVersion(packageId: string, expectedParentVersion: number,
                opts: { note?: string }, idempotencyKey: string): Promise<{ version: number }>;
  setManifest(packageId: string, version: number, manifest: ManifestBody): Promise<{ manifest_digest: string }>;
  publishVersion(packageId: string, version: number, manifestDigest: string,
                 idempotencyKey: string): Promise<{ published_at?: string }>;
  getVersion(packageId: string, version: number): Promise<{
    state: string; manifest?: unknown; manifest_digest?: string | null; published_at?: string | null;
  }>;
}

export interface CreatePackageResult {
  package_id: string;
  version: number;
  manifest_digest: string;
  published_at: string;
}

const kEncoder = new TextEncoder();

/**
 * 生成默认清单路径 `raw/<文件名>`。
 *
 * - 文件名中的分隔符与控制字符替换为 `_`，避免把非法路径规则带进默认值。
 * - 服务端拒绝绝对路径、反斜杠、冒号与控制字符。
 * - 文件名为空时退回 `blob-<ID 前 8 位>`。
 *
 * @param strFilename 客户端展示文件名，可为空串。
 * @param strBlobId 已上传 Blob 的 ID。
 * @returns 以 `raw/` 开头的清单路径。
 */
export function defaultEntryPath(strFilename: string, strBlobId: string): string {
  const strClean = strFilename
    .replace(/[\\/:]+/g, "_")
    .replace(/[\u0000-\u001f\u007f]/g, "")
    .trim();
  const strBase = strClean || `blob-${strBlobId.slice(0, 8)}`;
  return `raw/${strBase}`;
}

/**
 * 校验单条清单路径。
 *
 * @param strPath 待校验路径。
 * @returns 首个不合规原因；合规时返回 null。
 */
function validatePath(strPath: string): string | null {
  if (!strPath) return "清单路径不能为空";
  if (kEncoder.encode(strPath).length > 1024) return `清单路径超过 1024 字节：${strPath}`;
  if (strPath.startsWith("/")) return `清单路径必须是相对路径：${strPath}`;
  if (strPath.endsWith("/")) return `清单路径不能以 / 结尾：${strPath}`;
  if (strPath.includes("\\")) return `清单路径不能包含反斜杠：${strPath}`;
  if (strPath.includes(":")) return `清单路径不能包含冒号：${strPath}`;
  for (const ch of strPath) {
    const nCode = ch.codePointAt(0) ?? 0;
    if (nCode < 0x20 || nCode === 0x7f) return `清单路径包含控制字符：${strPath}`;
  }
  if (strPath.split("/").some((strSegment) => strSegment === "" || strSegment === "." || strSegment === "..")) {
    return `清单路径包含空段或 . / ..：${strPath}`;
  }
  return null;
}

/**
 * 提交前校验清单条目。
 *
 * - 服务端仍会再校验一遍；这里只为把错误提前到用户输入处。
 * - 路径长度上限 1024 字节，按 UTF-8 计。
 *
 * @param vEntries 待提交的条目草稿。
 * @returns 首个不合规原因；合规时返回 null。
 */
export function validateEntries(vEntries: EntryDraft[]): string | null {
  if (vEntries.length === 0) return "至少选择一个已上传文件";
  if (!vEntries.some((item) => item.role === "raw")) return "发布要求至少一个 raw 条目";
  for (const item of vEntries) {
    const strPathError = validatePath(item.path);
    if (strPathError !== null) return strPathError;
    if (!/^[0-9a-f]{32}$/.test(item.blob_id)) return `Blob ID 非法：${item.blob_id}`;
  }
  for (let nIndex = 0; nIndex < vEntries.length; nIndex += 1) {
    for (let nOther = nIndex + 1; nOther < vEntries.length; nOther += 1) {
      const strA = vEntries[nIndex].path;
      const strB = vEntries[nOther].path;
      if (strA === strB) return `清单路径重复：${strA}`;
      if (strB.startsWith(`${strA}/`) || strA.startsWith(`${strB}/`)) {
        return `清单路径与后代冲突：${strA} 与 ${strB}`;
      }
    }
  }
  return null;
}

/**
 * 校验元数据并归一。
 *
 * - 采集时间接受任意可解析时间，统一转成 UTC（RFC3339 Z）。
 * - 标签键去空白后查重：重复键会静默覆盖，用户无法察觉，因此直接报错。
 *
 * @param draft 页面收集的元数据草稿。
 * @returns 归一后的 `metadata`，或首个错误原因。
 */
export function normalizeMetadata(draft: MetadataDraft): { metadata: Record<string, unknown> } | { error: string } {
  const metadata: Record<string, unknown> = {};
  const strName = draft.name.trim();
  if (strName) metadata.name = strName;
  const strDevice = draft.device.trim();
  const strTask = draft.task.trim();
  if (strDevice) metadata.device = strDevice;
  if (strTask) metadata.task = strTask;
  const strCaptured = draft.captured_at.trim();
  if (strCaptured) {
    const dt = new Date(strCaptured);
    if (Number.isNaN(dt.getTime())) return { error: `采集时间不是合法时间：${strCaptured}` };
    metadata.captured_at = dt.toISOString();
  }
  const mapTags: Record<string, string> = {};
  for (const item of draft.tags) {
    const strKey = item.key.trim();
    if (!strKey) continue;  // 空键行视为未填写
    if (Object.prototype.hasOwnProperty.call(mapTags, strKey)) return { error: `标签键重复：${strKey}` };
    mapTags[strKey] = item.value;
  }
  if (Object.keys(mapTags).length > 0) metadata.tags = mapTags;
  return { metadata };
}

/**
 * 组装 Manifest：先校验条目，再归一元数据。
 *
 * @param draft 元数据草稿。
 * @param vEntries 条目草稿。
 * @returns 完整 Manifest，或首个错误原因。
 */
export function buildManifest(draft: MetadataDraft, vEntries: EntryDraft[]):
  { manifest: ManifestBody } | { error: string } {
  const strEntryError = validateEntries(vEntries);
  if (strEntryError !== null) return { error: strEntryError };
  const normalized = normalizeMetadata(draft);
  if ("error" in normalized) return normalized;
  return {
    manifest: {
      metadata: normalized.metadata,
      entries: vEntries.map((item) => ({ path: item.path, role: item.role, blob_id: item.blob_id })),
    },
  };
}

/**
 * 生成一次提交用的幂等键。
 *
 * - `crypto.getRandomValues` 在非安全上下文（http://<内网 IP>）也可用，不依赖
 *   `randomUUID`。
 *
 * @param strPrefix 键前缀，用于区分建包、建版本与发布。
 * @returns 前缀加 32 位十六进制随机串。
 */
export function makeIdempotencyKey(strPrefix: string): string {
  const arrBytes = new Uint8Array(16);
  crypto.getRandomValues(arrBytes);
  return `${strPrefix}-${Array.from(arrBytes, (nByte) => nByte.toString(16).padStart(2, "0")).join("")}`;
}

/**
 * 生成一组新建数据包的幂等键。
 *
 * @returns 建包、建版本与发布三个键，同一次提交内复用。
 */
export function newPackageKeys(): PackageKeys {
  return {
    package: makeIdempotencyKey("web-pkg"),
    version: makeIdempotencyKey("web-ver"),
    publish: makeIdempotencyKey("web-pub"),
  };
}

/**
 * 把值序列化成键序稳定的 JSON，用于比较两份 Manifest 是否相同。
 *
 * @param jsValue 任意可 JSON 化的值。
 * @returns 同一输入恒定输出的 JSON 文本。
 */
function canonicalValue(jsValue: unknown): string {
  if (Array.isArray(jsValue)) return `[${jsValue.map(canonicalValue).join(",")}]`;
  if (jsValue !== null && typeof jsValue === "object") {
    const jsObject = jsValue as Record<string, unknown>;
    return `{${Object.keys(jsObject).sort().map((strKey) =>
      `${JSON.stringify(strKey)}:${canonicalValue(jsObject[strKey])}`).join(",")}}`;
  }
  return JSON.stringify(jsValue);
}

/**
 * 建包 → 建 v1（expected_parent_version=0）→ 写整份 Manifest → 发布。
 *
 * - 任一步失败即抛出，错误由页面展示；幂等键在调用方保存，重试时复用。
 * - 写清单返回 409 invalid_state 时先回读版本：确认已发布且清单内容一致才算成功，
 *   用于吸收「发布响应丢失」后的重试。
 *
 * @param client 后端写接口；测试可传假实现。
 * @param manifest 完整 Manifest。
 * @param keys 本次提交的幂等键。
 * @param fnStep 可选进度回调，按步骤名通知界面。
 * @returns 包 ID、版本号、清单摘要与发布时间。
 */
export async function createPublishedPackage(client: PackageWriteClient, manifest: ManifestBody,
                                             keys: PackageKeys,
                                             fnStep?: (step: CreateStep) => void): Promise<CreatePackageResult> {
  fnStep?.("创建数据包");
  const created = await client.createPackage(keys.package);
  fnStep?.("创建版本");
  const version = await client.createVersion(created.package_id, 0, {}, keys.version);
  fnStep?.("写入清单");
  let written: { manifest_digest: string };
  try {
    written = await client.setManifest(created.package_id, version.version, manifest);
  } catch (errManifest) {
    if (!(errManifest instanceof SpApiError) || errManifest.status !== 409 ||
        errManifest.code !== "invalid_state") throw errManifest;
    // 发布响应可能丢失；只有实际已发布且清单完全相同时，才能确认本次提交成功。
    const current = await client.getVersion(created.package_id, version.version);
    if (current.state !== "PUBLISHED" || !current.manifest_digest ||
        canonicalValue(current.manifest) !== canonicalValue(manifest)) throw errManifest;
    return { package_id: created.package_id, version: version.version,
      manifest_digest: current.manifest_digest, published_at: current.published_at ?? "" };
  }
  fnStep?.("发布");
  const published = await client.publishVersion(created.package_id, version.version,
                                                written.manifest_digest, keys.publish);
  return {
    package_id: created.package_id,
    version: version.version,
    manifest_digest: written.manifest_digest,
    published_at: published.published_at ?? "",
  };
}
