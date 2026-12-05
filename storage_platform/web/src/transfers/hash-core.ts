/**
 * 上传前的 SHA-256 计算。
 *
 * - 增量摘要按 kHashBlockSize 逐块读取，任一时刻只持有一个块；
 *   整文件 arrayBuffer + subtle.digest 会在大文件上耗尽内存。
 * - 分片边界必须与上传分片一致，否则服务端按分片校验会判失败。
 * - 进度回调的入参是已读取字节数，不是已算完的分片数。
 */

import { createSHA256 } from "hash-wasm";

// 单次读取块大小（字节，1 MiB）；也是进度回调的粒度。
export const kHashBlockSize = 1 << 20;

export interface FileHashes { strDigest: string; vPartDigests: string[]; nPartSize: number }

/**
 * 同时计算整文件摘要与逐分片摘要。
 *
 * @param blobSource 待摘要内容；按切片读取，不整体载入内存。
 * @param nPartSize 分片大小（字节），必须是正安全整数；与上传分片一致。
 * @param fnProgress 可选进度回调，入参为已读取字节数。
 * @returns 整文件十六进制摘要、按下标顺序的分片摘要、分片大小。
 * @throws Error 分片大小非正或非安全整数。
 */

export async function hashFileParts(blobSource: Blob, nPartSize: number,
  fnProgress?: (nDone: number) => void): Promise<FileHashes> {
  if (!Number.isSafeInteger(nPartSize) || nPartSize <= 0) throw new Error("分片大小非法");
  const hWhole = await createSHA256();
  const hPart = await createSHA256();
  hWhole.init();
  hPart.init();
  const vPartDigests: string[] = [];
  let nInPart = 0;
  for (let nOffset = 0; nOffset < blobSource.size;) {
    const nLength = Math.min(kHashBlockSize, nPartSize - nInPart, blobSource.size - nOffset);
    const arrData = new Uint8Array(await blobSource.slice(nOffset, nOffset + nLength).arrayBuffer());
    hWhole.update(arrData);
    hPart.update(arrData);
    nOffset += nLength;
    nInPart += nLength;
    if (nInPart === nPartSize || nOffset === blobSource.size) {
      vPartDigests.push(hPart.digest("hex"));
      hPart.init();
      nInPart = 0;
    }
    fnProgress?.(nOffset);
  }
  return { strDigest: hWhole.digest("hex"), vPartDigests, nPartSize };
}

/**
 * 计算整文件摘要，只保留一个读取块常驻。
 *
 * @param blobSource 待摘要内容。
 * @param fnProgress 可选进度回调，入参为已读取字节数。
 * @returns 小写十六进制 SHA-256。
 */
export async function hashBlob(blobSource: Blob, fnProgress?: (nDone: number) => void): Promise<string> {
  const hHash = await createSHA256();
  hHash.init();
  for (let nOffset = 0; nOffset < blobSource.size; nOffset += kHashBlockSize) {
    hHash.update(new Uint8Array(await blobSource.slice(nOffset, nOffset + kHashBlockSize).arrayBuffer()));
    fnProgress?.(Math.min(blobSource.size, nOffset + kHashBlockSize));
  }
  return hHash.digest("hex");
}
