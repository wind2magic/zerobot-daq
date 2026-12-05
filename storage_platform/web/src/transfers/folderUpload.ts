/**
 * 文件夹选择到数据包分组的转换。
 *
 * - 浏览器只给出扁平 `FileList`，顶层目录名是唯一的分组依据。
 * - 每个顶层文件夹对应一个数据包，文件夹名即包名；包内保留相对路径。
 * - 没有相对路径的文件不参与文件夹上传。
 */

export interface FolderFile {
  file: File;
  /** 相对所属文件夹的路径，例如 `meta/info.json`。 */
  strPath: string;
}

export interface FolderSelection {
  strName: string;
  vFiles: FolderFile[];
}

/**
 * 按 `webkitRelativePath` 的顶层目录分组。
 *
 * @param vFiles 选择器给出的文件列表。
 * @returns 按包名升序的分组；顶层不是目录、或目录内没有文件的条目被丢弃。
 */
export function groupFolderSelection(vFiles: File[]): FolderSelection[] {
  const mapFolders = new Map<string, FolderFile[]>();
  for (const file of vFiles) {
    const strRel = (file.webkitRelativePath || "").replace(/^\/+/, "");
    const vParts = strRel.split("/").filter(Boolean);
    if (vParts.length < 2) continue; // 顶层必须是一个文件夹 + 至少一个文件
    const strFolder = vParts[0];
    const strPath = vParts.slice(1).join("/");
    if (!strPath) continue;
    const vList = mapFolders.get(strFolder) ?? [];
    vList.push({ file, strPath });
    mapFolders.set(strFolder, vList);
  }
  return [...mapFolders.entries()]
    .sort(([strA], [strB]) => strA.localeCompare(strB))
    .map(([strName, vFiles]) => ({ strName, vFiles }));
}

/** 拖拽得到的 File 没有 webkitRelativePath；补一个只读投影，复用同一分组逻辑。 */
function withRelativePath(file: File, strPath: string): File {
  try {
    Object.defineProperty(file, "webkitRelativePath", {
      value: strPath, configurable: true, enumerable: true,
    });
  } catch {
    // 个别浏览器拒绝改写：该文件仍可上传，但不会参与文件夹分组。
  }
  return file;
}

async function readDirectoryEntries(
  entry: FileSystemDirectoryEntry, strPrefix: string, vOut: File[],
): Promise<void> {
  const reader = entry.createReader();
  while (true) {
    const vBatch = await new Promise<FileSystemEntry[]>((resolve, reject) => {
      reader.readEntries(resolve, reject);
    });
    if (vBatch.length === 0) break;
    for (const child of vBatch) {
      const strPath = `${strPrefix}${child.name}`;
      if (child.isFile) {
        const file = await new Promise<File>((resolve, reject) => {
          (child as FileSystemFileEntry).file(resolve, reject);
        });
        vOut.push(withRelativePath(file, strPath));
      } else if (child.isDirectory) {
        await readDirectoryEntries(child as FileSystemDirectoryEntry, `${strPath}/`, vOut);
      }
    }
  }
}

/**
 * 把拖入的条目展开为带相对路径的文件。
 *
 * @param vItems `DataTransferItem` 列表；非目录条目被忽略。
 * @returns 扁平文件列表，`webkitRelativePath` 已补齐，可直接交给分组逻辑。
 */
export async function filesFromDataTransfer(
  vItems: DataTransferItem[],
): Promise<File[]> {
  const vOut: File[] = [];
  for (const item of vItems) {
    const entry = item.webkitGetAsEntry?.();
    if (!entry) continue;
    if (entry.isDirectory) {
      await readDirectoryEntries(entry as FileSystemDirectoryEntry, `${entry.name}/`, vOut);
    }
  }
  return vOut;
}
