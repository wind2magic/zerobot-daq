/**
 * 文件摘要的 worker 客户端。
 *
 * - 摘要计算放在 `hash.worker.ts`，主线程不读文件字节，避免大文件卡住渲染。
 * - 每次调用都会覆盖 `onmessage`/`onerror`，同一实例只能串行使用。
 * - `AbortSignal` 触发时关闭 worker，在途请求以 `AbortError` 拒绝。
 */

import type { FileHashes } from "./hash-core";

export class HashWorker {
  private m_hWorker = new Worker(new URL("./hash.worker.ts", import.meta.url), { type: "module" });
  private m_nId = 0;
  private m_fnReject?: (errReason: unknown) => void;
  private m_fnAbort: () => void;

  constructor(private m_signal: AbortSignal) {
    this.m_fnAbort = () => this.close();
    m_signal.addEventListener("abort", this.m_fnAbort, { once: true });
  }

  private request<T = string>(strCommand: string, jsData: object = {}, fnProgress?: (nDone: number) => void): Promise<T> {
    this.m_signal.throwIfAborted();
    const nId = ++this.m_nId;
    return new Promise((fnResolve, fnReject) => {
      this.m_fnReject = fnReject;
      this.m_hWorker.onmessage = (evtMessage) => {
        if (evtMessage.data.nId !== nId) return;
        if (evtMessage.data.nDone !== undefined) {
          fnProgress?.(evtMessage.data.nDone);
        } else {
          this.m_fnReject = undefined;
          if (evtMessage.data.strError) fnReject(new Error(evtMessage.data.strError));
          else fnResolve(evtMessage.data.strResult);
        }
      };
      this.m_hWorker.onerror = () => {
        this.m_fnReject = undefined;
        fnReject(new Error("文件校验线程失败"));
      };
      this.m_hWorker.postMessage({ nId, strCommand, ...jsData });
    });
  }

  /**
   * 计算整块数据的 SHA-256。
   *
   * @param blobSource 待摘要的数据；worker 内分块读取。
   * @param fnProgress 已处理字节数的进度回调。
   * @returns 小写十六进制摘要。
   */
  hash(blobSource: Blob, fnProgress?: (nDone: number) => void): Promise<string> {
    return this.request("blob", { blobSource }, fnProgress);
  }
  /**
   * 计算整文件摘要与分片摘要。
   *
   * @param blobSource 待摘要的文件或数据块。
   * @param nPartSize  分片大小（字节）。
   * @param fnProgress 已处理字节数的进度回调。
   * @returns 整文件摘要与按分片切分的摘要表。
   */
  hashWithParts(blobSource: Blob, nPartSize: number, fnProgress?: (nDone: number) => void): Promise<FileHashes> {
    return this.request("fileParts", { blobSource, nPartSize }, fnProgress);
  }
  /** 开始一段增量摘要，返回当前上下文结果。 */
  begin(): Promise<string> { return this.request("begin"); }
  /**
   * 追加一段数据到增量摘要。
   *
   * @param arrData 追加的字节；同一会话内按调用顺序拼接。
   * @returns 追加后的上下文摘要。
   */
  update(arrData: Uint8Array): Promise<string> {
    return this.request("update", { arrData });
  }
  /** 结束增量摘要，返回最终摘要。 */
  finish(): Promise<string> { return this.request("finish"); }
  /** 终止 worker 并以 `AbortError` 拒绝在途请求；重复调用无副作用。 */
  close(): void {
    this.m_hWorker.terminate();
    this.m_fnReject?.(new DOMException("已取消", "AbortError"));
    this.m_fnReject = undefined;
    this.m_signal.removeEventListener("abort", this.m_fnAbort);
  }
}
