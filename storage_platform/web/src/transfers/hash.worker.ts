/**
 * 摘要计算 Worker。
 *
 * - 协议：主线程发 `{ nId, strCommand, ... }`，本线程用同一 nId 回
 *   `{ nId, nDone }`（进度）或 `{ nId, strResult }` / `{ nId, strError }`。
 * - strCommand 取 fileParts、blob、begin、update、finish；后三者用于跨块流式上传。
 * - 哈希在本线程执行，主线程只收发消息，大文件计算不阻塞界面。
 * - 未 begin 就 update / finish 直接回错误，不隐式初始化。
 */

import { createSHA256, type IHasher } from "hash-wasm";
import { hashBlob, hashFileParts, type FileHashes } from "./hash-core";

let hHash: IHasher | undefined;
self.onmessage = async (evtMessage: MessageEvent) => {
  const { nId, strCommand, blobSource, arrData, nPartSize } = evtMessage.data;
  try {
    let strResult: string | FileHashes = "";
    if (strCommand === "fileParts") {
      strResult = await hashFileParts(blobSource, nPartSize, (nDone) => self.postMessage({ nId, nDone }));
    } else if (strCommand === "blob") {
      strResult = await hashBlob(blobSource, (nDone) => self.postMessage({ nId, nDone }));
    } else if (strCommand === "begin") {
      hHash = await createSHA256();
      hHash.init();
    } else if (strCommand === "update") {
      if (!hHash) throw new Error("摘要尚未初始化");
      hHash.update(new Uint8Array(arrData));
    } else if (strCommand === "finish") {
      if (!hHash) throw new Error("摘要尚未初始化");
      strResult = hHash.digest("hex");
      hHash = undefined;
    } else {
      throw new Error("未知摘要操作");
    }
    self.postMessage({ nId, strResult });
  } catch (errHash) {
    self.postMessage({ nId, strError: String(errHash) });
  }
};
