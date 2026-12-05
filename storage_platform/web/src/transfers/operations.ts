/**
 * 浏览器侧的上传 / 下载流程：分片续传、摘要校验、断点记录与落盘。
 *
 * 约束：
 * - 幂等键在创建上传会话前落盘；响应丢失或刷新后靠它找回同一上传。
 * - `withTransferLock` 用 Web Locks 在标签页间互斥同一目标；没有该 API 时直接执行，
 *   不做互斥。
 * - 分片与整文件都以 SHA-256 校验；服务端返回的长度或摘要不符立即失败。
 * - 下载目标已存在且内容不同时拒绝写入；提交前后各核对一次目标，不覆盖用户文件。
 */

import { SpApiError, type ManifestEntry } from "../api/client";
import { makeEventId } from "../annotation/model";
import { type LocalDirectory, type LocalFile, getTargetDirectory, isMissing } from "./filesystem";
import {
  clearResumeRecord,
  defaultResumeStore,
  readResumeValue,
  saveResumeRecord,
  type ResumeStore,
} from "./resumeStore";
import { TransferTransport, type TransferScope, retryDelayMs, waitRetry } from "./transport";
import type { FileHashes } from "./hash-core";

/** 下载断点的分段大小（字节）；一段写完才提交到磁盘，网络错误从最后一段恢复。 */
export const kDownloadBlockSize = 8 << 20;
/** 内存缓冲下载的上限（字节）；超过必须走目录或文件句柄。 */
export const kBufferedDownloadLimit = 64 << 20;

/** 注入的摘要实现；`hashWithParts` 存在时按服务端分片一并算出分片摘要。 */
export interface TransferHasher {
  hashWithParts?(blobSource: Blob, nPartSize: number, fnProgress?: (nDone: number) => void): Promise<FileHashes>;
  hash(blobSource: Blob, fnProgress?: (nDone: number) => void): Promise<string>;
  begin(): Promise<unknown>;
  update(arrData: Uint8Array): Promise<unknown>;
  finish(): Promise<string>;
}
/** 进度快照；`nDone` / `nTotal` 单位为字节。 */
export interface TransferProgress {
  strPhase: string;
  nDone: number;
  nTotal: number;
}
export type ProgressCallback = (jsProgress: TransferProgress) => void;
/** 服务端上传会话的形状；`part_size` 与 `parts` 决定续传分段。 */
export interface UploadSession {
  upload_id: string;
  blob_id: string;
  size: number;
  sha256: string;
  part_size: number;
  state: string;
  filename?: string;
  created_at?: string;
  parts?: { number: number; size: number; sha256: string }[];
}
interface UploadRecord { strKey: string; strUploadId?: string }

// 同一目标的上传 / 下载在标签页之间串行。
//
// - 有 Web Locks 时以 strKey 为锁名，signalAbort 中止排队等待。
// - 没有该 API 时直接执行：不报错，也不提供互斥。
async function withTransferLock<T>(strKey: string, signalAbort: AbortSignal, fnRun: () => Promise<T>): Promise<T> {
  if (typeof navigator !== "undefined" && navigator.locks) {
    return navigator.locks.request(strKey, { signal: signalAbort }, fnRun);
  }
  return fnRun();
}

/**
 * 上传一个文件，返回服务端 blob ID。
 *
 * - 先按服务端 `part_size` 算整文件与分片摘要；配置端点 404（旧服务端）时退化为整文件哈希。
 * - 恢复记录键取端点 / 用户 / 项目 / 大小 / 摘要的哈希，换项目不会串用别人的会话。
 * - 会话状态、分片长度、完成结果的摘要与大小均需与本地一致，否则抛错。
 *
 * @param fileSource    待上传文件。
 * @param scope         端点、用户、项目三元组，参与恢复记录键。
 * @param client        传输层。
 * @param hHash         摘要实现。
 * @param signalAbort   取消信号；等锁与读写阶段都会检查。
 * @param fnProgress    进度回调，`nDone` / `nTotal` 单位为字节。
 * @param optStore      恢复记录存储后端；默认 localStorage，null 表示不持久化。
 * @param optOnSession  会话确定后回调（含恢复找回的会话），文件夹作业据此落盘 upload_id。
 * @param optOnComplete 完成回调；在清理恢复记录之前执行。
 * @returns 服务端已标记 COMPLETE 的 blob ID。
 */
export async function uploadFile(fileSource: File, scope: TransferScope, client: TransferTransport,
  hHash: TransferHasher, signalAbort: AbortSignal, fnProgress: ProgressCallback,
  // 注入点：让“写入失败”在 node 契约测试下可确定性覆盖。
  optStore: ResumeStore | null = defaultResumeStore(),
  // 文件夹作业据此把 upload_id 落盘。
  optOnSession?: (strUploadId: string) => void,
  optOnComplete?: (strBlobId: string) => void): Promise<string> {
  const fnHashProgress = (nDone: number) => fnProgress({ strPhase: "校验源文件", nDone, nTotal: fileSource.size });
  let hashes: FileHashes | undefined;
  if (hHash.hashWithParts) {
    let nPartSize: number | undefined;
    try {
      const options = await client.json<{ part_size: number }>("/v1/uploads/options");
      if (!Number.isSafeInteger(options.part_size) || options.part_size < (1 << 20) || options.part_size > (1 << 30)) {
        throw new Error("服务端分片配置非法");
      }
      nPartSize = options.part_size;
    } catch (errOptions) {
      // 旧服务端没有可选配置端点；其它失败保留错误，避免掩盖鉴权或网络问题。
      if (!(errOptions instanceof SpApiError) || errOptions.status !== 404) throw errOptions;
    }
    if (nPartSize !== undefined) hashes = await hHash.hashWithParts(fileSource, nPartSize, fnHashProgress);
  }
  const strDigest = hashes?.strDigest ?? await hHash.hash(fileSource, fnHashProgress);
  const strStoreKey = "sp.transfer.upload." + await hHash.hash(new Blob([
    JSON.stringify([scope.strEndpoint, scope.strUserId, scope.strProject, fileSource.size, strDigest]),
  ]));
  return withTransferLock(strStoreKey, signalAbort,
    () => uploadHashedFile(fileSource, client, hHash, signalAbort, fnProgress, strDigest,
      strStoreKey, optStore, hashes, optOnSession, optOnComplete));
}

// 摘要已算好的上传主体：恢复会话、逐分片续传、提交完成。
//
// - 会话查询 404 / 410 视为过期，丢弃恢复记录；创建失败同样最多重建两次。
// - 已存在的分片只核对长度，不重读内容；长度不符说明源文件变了，停止而非覆盖。
async function uploadHashedFile(fileSource: File, client: TransferTransport,
  hHash: TransferHasher, signalAbort: AbortSignal, fnProgress: ProgressCallback, strDigest: string,
  strStoreKey: string, hStore: ResumeStore | null,
  hashes?: FileHashes, optOnSession?: (strUploadId: string) => void,
  optOnComplete?: (strBlobId: string) => void): Promise<string> {
  let record: UploadRecord | undefined;
  try { record = JSON.parse(readResumeValue(hStore, strStoreKey) ?? "null") ?? undefined; } catch { /* 损坏的恢复信息需重建。 */ }
  if (!record || typeof record.strKey !== "string" || !/^web-upload-[0-9a-f-]+$/.test(record.strKey) ||
      (record.strUploadId !== undefined && !/^[0-9a-f]{32}$/.test(record.strUploadId))) record = undefined;
  let session: UploadSession | undefined;
  if (record?.strUploadId) {
    try { session = await client.json(`/v1/uploads/${record.strUploadId}`); }
    catch (errResume) {
      if (!(errResume instanceof SpApiError) || ![404, 410].includes(errResume.status)) throw errResume;
      record = undefined;
    }
  }
  for (let nAttempt = 0; !session && nAttempt < 2; nAttempt += 1) {
    record ??= { strKey: `web-upload-${makeEventId()}` };
    // 创建前持久化幂等键，响应丢失或刷新后才能安全找回同一上传。
    // 写失败（隐私模式 / 额度已满）不得中断上传：恢复信息只是加速项，正确性由幂等键
    // 请求头与服务端会话保证；写失败时 helper 会清掉残留键，避免下次读到半条记录。
    saveResumeRecord(hStore, strStoreKey, record);
    try {
      // filename 是展示元数据（不参与寻址/摘要）：服务端的 GET /v1/uploads 列表靠它
      // 回显"哪个文件"；旧服务端忽略未知字段，不传也能工作。
      session = await client.json<UploadSession>("/v1/uploads", "POST",
        { size: fileSource.size, sha256: strDigest, filename: fileSource.name },
        { "Idempotency-Key": record.strKey });
      record.strUploadId = session.upload_id;
      saveResumeRecord(hStore, strStoreKey, record);
      session = await client.json<UploadSession>(`/v1/uploads/${session.upload_id}`);
    } catch (errCreate) {
      if (!(errCreate instanceof SpApiError) || ![404, 410].includes(errCreate.status)) throw errCreate;
      record = undefined;
      session = undefined;
    }
  }
  if (!session || !Number.isSafeInteger(session.part_size) || session.part_size <= 0 ||
    session.size !== fileSource.size || session.sha256 !== strDigest) throw new Error("上传会话与本地文件不一致");
  optOnSession?.(session.upload_id);
  let nDone = 0;
  if (session.state !== "COMPLETE") {
    const mapParts = new Map((session.parts ?? []).map((part) => [part.number, part]));
    for (let nOffset = 0, nPart = 0; nOffset < fileSource.size; nOffset += session.part_size, nPart += 1) {
      signalAbort.throwIfAborted();
      const blobPart = fileSource.slice(nOffset, nOffset + session.part_size);
      const partExisting = mapParts.get(nPart);
      // 续传先查已上传分片、再决定是否哈希：否则已存在的分片也会被完整重读重算，
      // 大文件续传等于把整个文件再读一次。本地内容与上传会话的绑定由上面的整文件
      // 摘要校验保证；这里只核对长度，长度不符说明源文件已变化，停止而不覆盖。
      if (partExisting) {
        if (partExisting.size !== blobPart.size) {
          throw new Error("源文件已变化或服务端分片不一致，已停止续传");
        }
      } else {
        // 配置在哈希与建会话之间可能变化；旧会话也可能使用不同分片大小。
        const strPartDigest = hashes?.nPartSize === session.part_size
          ? hashes.vPartDigests[nPart] : await hHash.hash(blobPart);
        const resPart = await client.request(`/v1/uploads/${session.upload_id}/parts/${nPart}`, {
          method: "PUT", body: blobPart, headers: { "X-Content-SHA256": strPartDigest, "Content-Type": "application/octet-stream" },
        });
        await resPart.body?.cancel();
      }
      nDone += blobPart.size;
      fnProgress({ strPhase: "上传", nDone, nTotal: fileSource.size });
    }
    const result = await client.json<{ blob_id: string; size: number; sha256: string; state: string }>(
      `/v1/uploads/${session.upload_id}/complete`, "POST", {});
    if (result.size !== fileSource.size || result.sha256 !== strDigest || result.state !== "COMPLETE") {
      throw new Error("服务端完成结果与源文件不一致");
    }
    session.blob_id = result.blob_id;
  }
  // 先写文件夹作业的完成状态，再清理恢复记录；批次其它文件仍可能失败或被刷新中断。
  optOnComplete?.(session.blob_id);
  clearResumeRecord(hStore, strStoreKey);
  fnProgress({ strPhase: "完成", nDone: fileSource.size, nTotal: fileSource.size });
  return session.blob_id;
}

interface BlobMetadata { nSize: number; strDigest: string; strEtag: string }

// 取 blob 的权威元数据，任何不一致都直接失败。
//
// - HEAD 同时校验 Content-Length、X-Content-SHA256 与 ETag（ETag 必须是摘要的带引号形式）。
// - 清单给了 size / sha256 时还要与之相符；之后的分段请求靠 ETag 判改写。
async function readMetadata(client: TransferTransport, entry: ManifestEntry): Promise<BlobMetadata> {
  const resHead = await client.request(`/v1/blobs/${entry.blob_id}`, { method: "HEAD" });
  const strLength = resHead.headers.get("Content-Length");
  const nSize = Number(strLength);
  const strDigest = resHead.headers.get("X-Content-SHA256") ?? "";
  const strEtag = resHead.headers.get("ETag") ?? "";
  if (strLength === null || !Number.isSafeInteger(nSize) || nSize < 0 || !/^[0-9a-f]{64}$/.test(strDigest) ||
      strEtag !== `"${strDigest}"` || (entry.size !== undefined && entry.size !== nSize) ||
      (entry.sha256 !== undefined && entry.sha256 !== strDigest)) throw new Error("Blob 元数据或清单校验不一致");
  return { nSize, strDigest, strEtag };
}

// 从 nOffset 起读完整剩余正文，按 1 MiB 切片交给 fnChunk。
//
// - 一个连续请求覆盖整段，不把每个本地断点段拆成独立 GET。
// - 必须收到 206，且 Content-Range、ETag 与 HEAD 一致；否则丢弃响应并报错，避免续传拼错内容。
// - 收到长度不足、超出声明长度或取消信号时抛错；退出前一律 cancel 释放读取器。
async function readStream(client: TransferTransport, strBlobId: string, meta: BlobMetadata,
  nOffset: number, signalAbort: AbortSignal, fnChunk: (arrData: Uint8Array) => Promise<void>): Promise<void> {
  if (nOffset === meta.nSize) return;
  const resStream = await client.request(`/v1/blobs/${strBlobId}`, {
    headers: { Range: `bytes=${nOffset}-`, "If-Range": meta.strEtag },
  });
  if (resStream.status !== 206 || resStream.headers.get("Content-Range") !== `bytes ${nOffset}-${meta.nSize - 1}/${meta.nSize}` ||
    resStream.headers.get("ETag") !== meta.strEtag || !resStream.body) {
    await resStream.body?.cancel();
    throw new Error("下载范围或 ETag 不一致，已停止续传");
  }
  const hReader = resStream.body.getReader();
  let nReceived = nOffset;
  // 作业取消必须覆盖**响应头之后**的正文读取：`client.request` 在返回响应时已解除
  // 自己的 abort 转发，若网络停在 `reader.read()`，仅标记 UI 取消并不会释放连接。
  // 这里把取消信号直接接到 reader.cancel()，读取结束（含异常）后再清理监听。
  const fnAbortRead = () => {
    void hReader.cancel(signalAbort.reason).catch(() => undefined);
  };
  if (signalAbort.aborted) fnAbortRead();
  else signalAbort.addEventListener("abort", fnAbortRead, { once: true });
  try {
    while (true) {
      signalAbort.throwIfAborted();
      const resRead = await hReader.read();
      signalAbort.throwIfAborted();
      if (resRead.done) break;
      if (nReceived + resRead.value.length > meta.nSize) throw new Error("下载正文超过声明长度");
      for (let nSlice = 0; nSlice < resRead.value.length; nSlice += 1 << 20) {
        signalAbort.throwIfAborted();
        const arrSlice = resRead.value.subarray(nSlice, nSlice + (1 << 20));
        await fnChunk(arrSlice);
        nReceived += arrSlice.length;
      }
    }
    if (nReceived !== meta.nSize) throw new Error("下载正文不完整");
  } finally {
    signalAbort.removeEventListener("abort", fnAbortRead);
    // 不等待底层 cancel：某些实现的 cancel promise 可能永不 settle（或与第一次
    // abort 触发的 cancel 共用同一个挂起 promise）。取消已经发起，读取循环也已退出，
    // 清理若继续 await 会把已取消的执行和它的并发位无限期挂住。
    void hReader.cancel().catch(() => undefined);
    try {
      hReader.releaseLock();
    } catch {
      // 读取仍未 settle 时不能 releaseLock；交给流自身回收，绝不为清理再等待。
    }
  }
}

/**
 * 把小文件整段读进内存并校验，返回 Blob。
 *
 * - 上限 `kBufferedDownloadLimit`（64 MiB），超过直接报错；大文件走目录或文件句柄，
 *   内存不随文件增长。
 * - 完成后比对 SHA-256，不一致抛出，不返回部分内容。
 *
 * @param client      传输层。
 * @param entry       清单条目，提供 blob_id 与可选 size / sha256。
 * @param hHash       摘要实现；begin / update / finish 全流程使用。
 * @param signalAbort 取消信号。
 * @param fnProgress  进度回调，单位为字节。
 * @returns 校验通过的 Blob。
 */
export async function downloadBuffered(client: TransferTransport, entry: ManifestEntry, hHash: TransferHasher,
  signalAbort: AbortSignal, fnProgress: ProgressCallback): Promise<Blob> {
  const meta = await readMetadata(client, entry);
  if (meta.nSize > kBufferedDownloadLimit) throw new Error("此浏览器仅支持 64 MiB 以内单文件下载；大文件请使用 HTTPS 下的 Chrome 或 Edge。");
  const vChunks: ArrayBuffer[] = [];
  await hHash.begin();
  let nDone = 0;
  await readStream(client, entry.blob_id, meta, 0, signalAbort, async (arrData) => {
    await hHash.update(arrData);
    vChunks.push(new Uint8Array(arrData).buffer);
    nDone += arrData.length;
    fnProgress({ strPhase: "下载", nDone, nTotal: meta.nSize });
  });
  if (await hHash.finish() !== meta.strDigest) throw new Error("下载 SHA-256 校验失败");
  return new Blob(vChunks);
}

/**
 * 下载到用户选定的单个文件句柄，边写边校验。
 *
 * - 以 `mode: "exclusive"` 打开句柄，避免覆盖已有文件。
 * - 校验失败、取消或写入异常都走 `abort()`，不留下半成品；成功才 `close()` 落盘。
 *
 * @param client      传输层。
 * @param entry       清单条目。
 * @param hTarget     目标文件句柄。
 * @param hHash       摘要实现。
 * @param signalAbort 取消信号。
 * @param fnProgress  进度回调，单位为字节。
 * @returns 校验并落盘完成后 resolve。
 */
export async function downloadToFile(client: TransferTransport, entry: ManifestEntry, hTarget: LocalFile,
  hHash: TransferHasher, signalAbort: AbortSignal, fnProgress: ProgressCallback): Promise<void> {
  const meta = await readMetadata(client, entry);
  const hWritable = await hTarget.createWritable({ mode: "exclusive" });
  try {
    await hHash.begin();
    let nDone = 0;
    await readStream(client, entry.blob_id, meta, 0, signalAbort, async (arrData) => {
      await hHash.update(arrData);
      await hWritable.write(arrData);
      nDone += arrData.length;
      fnProgress({ strPhase: "下载", nDone, nTotal: meta.nSize });
    });
    if (await hHash.finish() !== meta.strDigest) throw new Error("下载 SHA-256 校验失败");
    signalAbort.throwIfAborted();
    await hWritable.close();
  } catch (errWrite) {
    await hWritable.abort().catch(() => undefined);
    throw errWrite;
  }
}

/**
 * 下载到目录句柄，支持断点续传与目标已存在的判定。
 *
 * - 锁名 `sp.transfer.target.<根目录名>/<路径>`，同一目标在标签页之间串行。
 * - 锁名转小写：大小写不敏感的文件系统会把两种写法指向同一文件。
 *
 * @param client      传输层。
 * @param entry       清单条目。
 * @param hRoot       用户选定的根目录句柄。
 * @param scope       端点 / 用户 / 项目，参与断点缓存目录的命名。
 * @param hHash       摘要实现。
 * @param signalAbort 取消信号。
 * @param fnProgress  进度回调，单位为字节。
 * @returns 校验并提交完成后 resolve。
 */
export async function downloadToDirectory(client: TransferTransport, entry: ManifestEntry, hRoot: LocalDirectory,
  scope: TransferScope, hHash: TransferHasher, signalAbort: AbortSignal, fnProgress: ProgressCallback): Promise<void> {
  return withTransferLock(`sp.transfer.target.${hRoot.name}/${entry.path}`.toLowerCase(), signalAbort,
    () => downloadDirectoryUnlocked(client, entry, hRoot, scope, hHash, signalAbort, fnProgress));
}

// 目录下载主体：分段落盘到临时缓存目录，整体校验后提交为目标文件。
//
// - 缓存目录名 `.sp-transfer-<哈希>`，哈希含端点 / 用户 / 项目 / blob / 路径 / 元数据，
//   换来源不会复用别人的断点。
// - 目标已存在且摘要一致视为已完成；已存在但内容不同直接拒绝，只有上次留下的空占位
//   文件可以继续写入。
// - 每段写完即提交，网络错误从最后一段恢复，最多 5 次退避重试；取消、磁盘错误与服务端
//   错误不重试。
// - 提交前写 target-created 标记，拿到写锁后再核对句柄与大小，不覆盖用户期间创建的文件。
async function downloadDirectoryUnlocked(client: TransferTransport, entry: ManifestEntry, hRoot: LocalDirectory,
  scope: TransferScope, hHash: TransferHasher, signalAbort: AbortSignal, fnProgress: ProgressCallback): Promise<void> {
  const meta = await readMetadata(client, entry);
  const { hDir, strName } = await getTargetDirectory(hRoot, entry.path);
  const strCacheName = ".sp-transfer-" + await hHash.hash(new Blob([
    JSON.stringify([scope.strEndpoint, scope.strUserId, scope.strProject, entry.blob_id, entry.path, meta]),
  ]));
  let bPlaceholder = false;
  try {
    const hOldCache = await hDir.getDirectoryHandle(strCacheName);
    const fileMarker = await (await hOldCache.getFileHandle("target-created")).getFile();
    bPlaceholder = await fileMarker.text() === meta.strDigest;
  } catch (errMarker) { if (!isMissing(errMarker)) throw errMarker; }
  try {
    const hExisting = await hDir.getFileHandle(strName);
    const fileExisting = await hExisting.getFile();
    if (fileExisting.size === meta.nSize && await hHash.hash(fileExisting) === meta.strDigest) {
      await hDir.removeEntry(strCacheName, { recursive: true }).catch(() => undefined);
      fnProgress({ strPhase: "已存在且校验通过", nDone: meta.nSize, nTotal: meta.nSize });
      return;
    }
    if (!(bPlaceholder && fileExisting.size === 0 && meta.nSize > 0)) {
      throw new Error(`目标文件已存在且内容不同：${entry.path}，请选择其它目录。`);
    }
  } catch (errExisting) {
    if (!isMissing(errExisting)) throw errExisting;
  }
  const hCache = await hDir.getDirectoryHandle(strCacheName, { create: true });
  // 每段独立提交到磁盘；连续 GET 的网络错误从最后已提交段恢复。
  for (let nAttempt = 0; ; nAttempt += 1) {
    let nOffset = 0;
    let nIndex = 0;
    while (nOffset < meta.nSize) {
      signalAbort.throwIfAborted();
      try {
        const fileChunk = await (await hCache.getFileHandle(String(nIndex))).getFile();
        const nExpected = Math.min(kDownloadBlockSize, meta.nSize - nOffset);
        if (fileChunk.size !== nExpected) break;
        nOffset += nExpected;
        nIndex += 1;
      } catch (errChunk) { if (isMissing(errChunk)) break; throw errChunk; }
    }
    fnProgress({ strPhase: "下载", nDone: nOffset, nTotal: meta.nSize });
    if (nOffset === meta.nSize) break;
    let arrSegment = new Uint8Array(Math.min(kDownloadBlockSize, meta.nSize - nOffset));
    let nFilled = 0;
    let bDiskError = false;
    try {
      await readStream(client, entry.blob_id, meta, nOffset, signalAbort, async (arrData) => {
        let nSource = 0;
        while (nSource < arrData.length) {
          const nCopy = Math.min(arrSegment.length - nFilled, arrData.length - nSource);
          arrSegment.set(arrData.subarray(nSource, nSource + nCopy), nFilled);
          nSource += nCopy;
          nFilled += nCopy;
          if (nFilled === arrSegment.length) {
            let hChunkWriter;
            try {
              hChunkWriter = await (await hCache.getFileHandle(String(nIndex), { create: true })).createWritable();
              await hChunkWriter.write(arrSegment);
              signalAbort.throwIfAborted();
              await hChunkWriter.close();
            } catch (errChunk) {
              bDiskError = true;
              await hChunkWriter?.abort().catch(() => undefined);
              throw errChunk;
            }
            nOffset += nFilled;
            nIndex += 1;
            nFilled = 0;
            arrSegment = new Uint8Array(Math.min(kDownloadBlockSize, meta.nSize - nOffset));
          }
          fnProgress({ strPhase: "下载", nDone: nOffset + nFilled, nTotal: meta.nSize });
        }
      });
      break;
    } catch (errRead) {
      if (signalAbort.aborted || bDiskError || errRead instanceof SpApiError || nAttempt >= 5) throw errRead;
      await waitRetry(retryDelayMs(nAttempt), signalAbort);
    }
  }
  // 网络下载可能持续很久；提交前重新检查，不能覆盖期间由用户创建的文件。
  try {
    const fileExisting = await (await hDir.getFileHandle(strName)).getFile();
    if (!(bPlaceholder && fileExisting.size === 0 && meta.nSize > 0)) {
      throw new Error(`目标文件在下载期间出现：${entry.path}，请选择其它目录。`);
    }
  } catch (errExisting) { if (!isMissing(errExisting)) throw errExisting; }
  const hMarker = await (await hCache.getFileHandle("target-created", { create: true })).createWritable();
  try { await hMarker.write(meta.strDigest); await hMarker.close(); }
  catch (errMarker) { await hMarker.abort().catch(() => undefined); throw errMarker; }
  const hTarget = await hDir.getFileHandle(strName, { create: true });
  // create:true 可能返回刚出现的同名文件。取得排他写锁后核对实际句柄，失败只 abort，
  // 绝不按路径删目标；浏览器使用临时写入流，abort 保留原文件字节。
  const hWritable = await hTarget.createWritable({ keepExistingData: true, mode: "exclusive" });
  try {
    const fileTarget = await hTarget.getFile();
    if (fileTarget.size !== 0) {
      throw new Error(`目标文件在下载期间出现：${entry.path}，请选择其它目录。`);
    }
    await hHash.begin();
    for (let nOffset = 0, nIndex = 0; nOffset < meta.nSize; nOffset += kDownloadBlockSize, nIndex += 1) {
      const fileChunk = await (await hCache.getFileHandle(String(nIndex))).getFile();
      for (let nSlice = 0; nSlice < fileChunk.size; nSlice += 1 << 20) {
        signalAbort.throwIfAborted();
        const arrData = new Uint8Array(await fileChunk.slice(nSlice, nSlice + (1 << 20)).arrayBuffer());
        await hHash.update(arrData);
        await hWritable.write(arrData);
        fnProgress({ strPhase: "校验并写入", nDone: nOffset + nSlice + arrData.length, nTotal: meta.nSize });
      }
    }
    if (await hHash.finish() !== meta.strDigest) {
      await hDir.removeEntry(strCacheName, { recursive: true });
      throw new Error("下载 SHA-256 校验失败，已丢弃损坏的断点");
    }
    signalAbort.throwIfAborted();
    const hCurrent = await hDir.getFileHandle(strName);
    const fileCurrent = await hTarget.getFile();
    if (!(await hTarget.isSameEntry(hCurrent)) || fileCurrent.size !== fileTarget.size ||
        fileCurrent.lastModified !== fileTarget.lastModified) {
      throw new Error(`目标文件在写入期间发生变化：${entry.path}，请选择其它目录。`);
    }
    await hWritable.close();
  } catch (errWrite) {
    await hWritable.abort().catch(() => undefined);
    throw errWrite;
  }
  // 清理失败不改变已校验提交的下载结果。
  await hDir.removeEntry(strCacheName, { recursive: true }).catch(() => undefined);
}
