/**
 * File System Access 的最小封装：目录 / 文件句柄、路径校验与写入。
 *
 * 约束：
 * - 整包下载需 HTTPS 下的 Chrome 或 Edge；不支持时抛错由调用方转成界面提示。
 * - 清单路径在落盘前必须过 `splitSafePath`：拒绝空段、`.`、`..`、Windows 保留字符与
 *   设备名、尾随点或空格、内部临时前缀 `.sp-transfer-`。
 * - 路径冲突按小写比较，大小写不同的同名文件或文件 / 目录同名都算冲突。
 */

import type { ManifestEntry } from "../api/client";

// DOM 类型尚未包含所有 File System Access 接口；这里只声明客户端实际使用的能力。

/** 写入句柄：`close` 落盘，`abort` 丢弃未完成的内容。 */
export interface LocalWritable {
  write(data: Uint8Array | Blob | string): Promise<void>;
  close(): Promise<void>;
  abort(): Promise<void>;
}
export interface LocalFile {
  name: string;
  getFile(): Promise<File>;
  isSameEntry(other: LocalFile): Promise<boolean>;
  createWritable(options?: { keepExistingData?: boolean; mode?: "exclusive" }): Promise<LocalWritable>;
}
export interface LocalDirectory {
  name: string;
  getDirectoryHandle(strName: string, jsOptions?: { create?: boolean }): Promise<LocalDirectory>;
  getFileHandle(strName: string, jsOptions?: { create?: boolean }): Promise<LocalFile>;
  removeEntry(strName: string, jsOptions?: { recursive?: boolean }): Promise<void>;
}

interface FilePickerWindow extends Window {
  showDirectoryPicker?: (jsOptions: { mode: "readwrite" }) => Promise<LocalDirectory>;
  showSaveFilePicker?: (jsOptions: { suggestedName: string }) => Promise<LocalFile>;
}

/** 目录选择器是否可用；false 表示当前浏览器不支持目录写入。 */
export function supportsDirectoryDownload(): boolean {
  return typeof (window as FilePickerWindow).showDirectoryPicker === "function";
}

/** 单文件保存选择器是否可用。 */
export function supportsFileDownload(): boolean {
  return typeof (window as FilePickerWindow).showSaveFilePicker === "function";
}

/**
 * 让用户选择整包下载的目标目录。
 *
 * @returns 以读写模式打开的目录句柄。
 * @throws Error 选择器不可用时抛出中文提示，调用方直接展示。
 */
export function pickDirectory(): Promise<LocalDirectory> {
  const fnPicker = (window as FilePickerWindow).showDirectoryPicker;
  if (!fnPicker) throw new Error("整包下载需要 HTTPS 下的 Chrome 或 Edge，请使用支持的浏览器。");
  return fnPicker.call(window, { mode: "readwrite" });
}

/**
 * 让用户选择单文件下载的目标文件。
 *
 * @param strName 建议文件名，仅作为选择器默认值。
 * @returns 目标文件句柄。
 * @throws Error 选择器不可用时抛出。
 */
export function pickSaveFile(strName: string): Promise<LocalFile> {
  const fnPicker = (window as FilePickerWindow).showSaveFilePicker;
  if (!fnPicker) throw new Error("此浏览器不支持直接写入文件");
  return fnPicker.call(window, { suggestedName: strName });
}

/**
 * 把清单路径拆成段，并拒绝不可安全落盘的路径。
 *
 * - 拒绝：空段、`.`、`..`、Windows 保留字符与控制字符、尾随点或空格、保留设备名
 *   （con / prn / aux / nul / com1-9 / lpt1-9）、内部临时前缀 `.sp-transfer-`。
 * - 只做校验，不做规范化；返回的段保持原始大小写。
 *
 * @param strPath 清单中的相对路径，以 `/` 分隔。
 * @returns 路径段数组。
 * @throws Error 任一段不合法；错误信息带原路径。
 */
export function splitSafePath(strPath: string): string[] {
  const vParts = strPath.split("/");
  if (vParts.some((strPart) => !strPart || strPart === "." || strPart === ".." ||
    /[\\<>:"|?*\u0000-\u001f]/.test(strPart) || /[. ]$/.test(strPart) ||
    /^(con|prn|aux|nul|com[1-9]|lpt[1-9])(?:\.|$)/i.test(strPart) || /^\.sp-transfer-/i.test(strPart))) {
    throw new Error(`清单包含不安全或不兼容的路径：${strPath}`);
  }
  return vParts;
}

/**
 * 校验整份清单：路径安全、大小写无关的重名与文件 / 目录冲突、blob 标识格式。
 *
 * - 冲突判定统一转小写：`A.txt` 与 `a.txt` 视为同一路径。
 * - 每个条目的上级目录都会登记，因此“某文件与另一条目的上级目录同名”也会被拒。
 * - 只读校验，不改动入参；不检查服务端是否存在这些 blob。
 *
 * @param vEntries 清单条目；`blob_id` 必须是 32 位小写十六进制。
 * @throws Error 路径不合法、路径冲突或 blob 标识不合法。
 */
export function validateEntries(vEntries: ManifestEntry[]): void {
  const setFiles = new Set<string>();
  const setDirs = new Set<string>();
  for (const entry of vEntries) {
    const vParts = splitSafePath(entry.path);
    const strPath = vParts.join("/").toLowerCase();
    if (setFiles.has(strPath) || setDirs.has(strPath)) throw new Error(`清单路径冲突：${entry.path}`);
    for (let nIndex = 1; nIndex < vParts.length; nIndex += 1) {
      const strDir = vParts.slice(0, nIndex).join("/").toLowerCase();
      if (setFiles.has(strDir)) throw new Error(`清单文件与目录冲突：${entry.path}`);
      setDirs.add(strDir);
    }
    if (!/^[0-9a-f]{32}$/.test(entry.blob_id)) throw new Error("清单 Blob 标识不合法");
    setFiles.add(strPath);
  }
}

/**
 * 在根目录下按清单路径取出目标文件所在的目录句柄。
 *
 * - 逐级 `getDirectoryHandle(..., { create: true })`，缺失的上级目录会被创建。
 * - 只创建目录，不创建文件；文件名原样返回，交给调用方 `getFileHandle`。
 *
 * @param hRoot   用户选定的根目录句柄。
 * @param strPath 清单中的相对路径。
 * @returns 目标目录句柄与文件名。
 * @throws Error 路径不合法（经 `splitSafePath`）。
 */
export async function getTargetDirectory(hRoot: LocalDirectory, strPath: string): Promise<{ hDir: LocalDirectory; strName: string }> {
  const vParts = splitSafePath(strPath);
  let hDir = hRoot;
  for (const strPart of vParts.slice(0, -1)) hDir = await hDir.getDirectoryHandle(strPart, { create: true });
  return { hDir, strName: vParts[vParts.length - 1] };
}

/**
 * 判断错误是否为“目标不存在”。
 *
 * @param errReason 捕获到的任意值。
 * @returns 仅 `DOMException` 且 `name === "NotFoundError"` 时为 true；其他错误一律 false。
 */
export function isMissing(errReason: unknown): boolean {
  return errReason instanceof DOMException && errReason.name === "NotFoundError";
}
