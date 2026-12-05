/**
 * 传输作业队列：上传、单文件下载与整包下载的调度、状态与中断记录。
 *
 * - 最多 2 个作业并发，每个作业一个在途数据请求；整包下载内部逐文件串行。
 * - 在途作业上限 100，超出时 `submit` 直接抛错，不进入队列。
 * - 刷新会终止网络请求：刷新前的在途作业写入 sessionStorage 作为中断记录，
 *   不伪装成仍在传输。
 * - 快照每次发布整体替换，供 `useSyncExternalStore` 直接比较引用。
 * - 作业在提交时固定项目；取消与暂停都通过 `AbortController` 生效。
 */

import type { ManifestEntry, VersionInfo } from "../api/client";
import { SpApiError, seg } from "../api/client";
import { isContractId, isPositiveVersion, makeEventId } from "../annotation/model";
import { type LocalDirectory, type LocalFile, validateEntries } from "./filesystem";
import { HashWorker } from "./hash";
import { downloadBuffered, downloadToDirectory, downloadToFile, uploadFile, type ProgressCallback } from "./operations";
import { TransferTransport, type TransferScope } from "./transport";

/** 作业的对外快照；界面只读，不由外部修改。 */
export interface TransferJob {
  strId: string;
  strProject: string;
  strKind: "upload" | "download" | "download_package";
  strState: "PENDING" | "RUNNING" | "PAUSED" | "SUCCEEDED" | "FAILED" | "CANCELED";
  strSource: string;
  strTarget: string;
  strPhase: string;
  nDone: number;
  nTotal: number;
  dSpeed: number;
  strError?: string;
  strBlobId?: string;
}
/** 刷新前遗留的在途作业；只用于界面提示，不参与恢复。 */
export interface InterruptedTransfer {
  strId: string;
  strKind: TransferJob["strKind"];
  strSource: string;
  strTarget: string;
  strPhase: string;
  nDone: number;
  nTotal: number;
  strState: TransferJob["strState"];
}

const kInterruptedKey = "sp.transfers.interrupted";

/**
 * 读取上次会话遗留的中断记录。
 *
 * - 存储不可用、内容不是数组或字段类型不符时返回空数组，不抛错。
 * - 最多保留 100 条，避免异常数据把界面拖住。
 *
 * @returns 通过字段校验的中断记录。
 */
function readInterrupted(): InterruptedTransfer[] {
  try {
    if (typeof sessionStorage === "undefined") return [];
    const strRaw = sessionStorage.getItem(kInterruptedKey);
    if (!strRaw) return [];
    const vParsed: unknown = JSON.parse(strRaw);
    if (!Array.isArray(vParsed)) return [];
    return vParsed.filter((item): item is InterruptedTransfer =>
      typeof item === "object" && item !== null &&
      typeof (item as InterruptedTransfer).strId === "string" &&
      typeof (item as InterruptedTransfer).strSource === "string").slice(0, 100);
  } catch {
    return [];
  }
}

type JobOperation = (signalAbort: AbortSignal, fnProgress: ProgressCallback) => Promise<string | void>;
interface QueuedJob { job: TransferJob; fnRun?: JobOperation; controller: AbortController; bExecuting?: boolean; bResumeRequested?: boolean }

/** 传输作业队列；实例由 TransferProvider 持有，跨页面切换保持。 */
export class TransferManager {
  private m_vJobs: QueuedJob[] = [];
  private m_setListeners = new Set<() => void>();
  private m_vSnapshot: TransferJob[] = [];
  private m_nActive = 0;
  // 刷新会终止网络请求：把"刷新前的在途作业"作为中断记录保留，而不是伪装成仍在传。
  private m_vInterrupted: InterruptedTransfer[] = readInterrupted();

  subscribe = (fnListener: () => void): (() => void) => {
    this.m_setListeners.add(fnListener);
    return () => { this.m_setListeners.delete(fnListener); };
  };
  getSnapshot = (): TransferJob[] => this.m_vSnapshot;
  getInterruptedSnapshot = (): InterruptedTransfer[] => this.m_vInterrupted;
  clearInterrupted = (): void => {
    this.m_vInterrupted = [];
    try {
      if (typeof sessionStorage !== "undefined") sessionStorage.removeItem(kInterruptedKey);
    } catch {
      // 隐私模式/配额异常：仅丢失本地中断标记，不影响当前传输。
    }
    this.m_setListeners.forEach((fnListener) => fnListener());
  };
  private persistInterrupted(): void {
    try {
      if (typeof sessionStorage === "undefined") return;
      const vActive = this.m_vJobs
        .map(({ job }) => job)
        .filter((job) => ["PENDING", "RUNNING", "PAUSED"].includes(job.strState))
        .map((job) => ({
          strId: job.strId, strKind: job.strKind, strSource: job.strSource,
          strTarget: job.strTarget, strPhase: job.strPhase, nDone: job.nDone,
          nTotal: job.nTotal, strState: job.strState,
        }));
      if (vActive.length === 0) sessionStorage.removeItem(kInterruptedKey);
      else sessionStorage.setItem(kInterruptedKey, JSON.stringify(vActive));
    } catch {
      // 持久化失败不应影响传输本身。
    }
  }
  private publish(): void {
    this.m_vSnapshot = this.m_vJobs.map(({ job }) => ({ ...job }));
    this.persistInterrupted();
    this.m_setListeners.forEach((fnListener) => fnListener());
  }

  /**
   * 新建作业并入队。
   *
   * - 在途作业达到 100 时抛错，不进入队列。
   * - 已结束的作业只保留最近 200 条，其余丢弃。
   *
   * @param strKind 作业类型。
   * @param strProject 提交时的项目，作业期间不随账号切换变化。
   * @param strSource 来源展示名。
   * @param strTarget 目标展示名。
   * @param fnRun 作业主体，接收取消信号与进度回调。
   * @returns 新作业 ID。
   */
  private submit(strKind: TransferJob["strKind"], strProject: string, strSource: string, strTarget: string, fnRun: JobOperation): string {
    if (this.m_vJobs.filter(({ job }) => ["PENDING", "RUNNING", "PAUSED"].includes(job.strState)).length >= 100) {
      throw new Error("传输队列已满，请等待已有作业完成。");
    }
    const setRecent = new Set(this.m_vJobs.filter(({ job }) => !["PENDING", "RUNNING", "PAUSED"].includes(job.strState)).slice(-200));
    this.m_vJobs = this.m_vJobs.filter((item) => ["PENDING", "RUNNING", "PAUSED"].includes(item.job.strState) || item.bExecuting || setRecent.has(item));
    const strId = makeEventId();
    this.m_vJobs.push({ job: { strId, strKind, strProject, strSource, strTarget,
      strState: "PENDING", strPhase: "等待", nDone: 0, nTotal: 0, dSpeed: 0 },
      fnRun, controller: new AbortController() });
    this.publish();
    this.pump();
    return strId;
  }

  /** 从队列取 PENDING 作业启动，直到并发数到 2 或队列为空。 */
  private pump(): void {
    // 每个浏览器最多两个作业，每作业一个在途数据请求；整包内部逐文件执行。
    while (this.m_nActive < 2) {
      const item = this.m_vJobs.find(({ job }) => job.strState === "PENDING");
      if (!item) return;
      item.job.strState = "RUNNING";
      item.bExecuting = true;
      this.m_nActive += 1;
      this.publish();
      void this.execute(item);
    }
  }

  /**
   * 执行单个作业并回写终态。
   *
   * - 进度节流到 200 毫秒一次；阶段切换与完成时必发。
   * - 暂停已置位的作业不再被改判为 CANCELED 或 FAILED。
   * - 结束前若收到恢复或重试请求，重建控制器并把作业放回 PENDING。
   *
   * @param item 队列条目。
   */
  private async execute(item: QueuedJob): Promise<void> {
    item.bExecuting = true;
    let tpLast = performance.now();
    let nLastDone = 0;
    let strLastPhase = "";
    const fnProgress: ProgressCallback = ({ strPhase, nDone, nTotal }) => {
      if (item.controller.signal.aborted) return;
      const tpNow = performance.now();
      const bPhaseChanged = strLastPhase !== strPhase;
      if (bPhaseChanged) { tpLast = tpNow; nLastDone = nDone; strLastPhase = strPhase; }
      item.job.strPhase = strPhase;
      item.job.nDone = nDone;
      item.job.nTotal = nTotal;
      if (bPhaseChanged || tpNow - tpLast >= 200 || nDone === nTotal) {
        item.job.dSpeed = strPhase.endsWith("上传") || strPhase.endsWith("下载")
          ? Math.max(0, (nDone - nLastDone) * 1000 / Math.max(1, tpNow - tpLast)) : 0;
        tpLast = tpNow;
        nLastDone = nDone;
        this.publish();
      }
    };
    try {
      item.controller.signal.throwIfAborted();
      const strResult = await item.fnRun!(item.controller.signal, fnProgress);
      item.controller.signal.throwIfAborted();
      item.job.strBlobId = strResult || undefined;
      item.job.strState = "SUCCEEDED";
      item.job.strPhase = "完成";
      item.fnRun = undefined;
    } catch (errJob) {
      if (item.job.strState !== "PAUSED") {
        item.job.strState = item.controller.signal.aborted ? "CANCELED" : "FAILED";
      }
      item.job.strError = item.controller.signal.aborted ? undefined : errJob instanceof Error ? errJob.message : String(errJob);
    } finally {
      item.bExecuting = false;
      if (item.bResumeRequested && ["PAUSED", "CANCELED"].includes(item.job.strState)) {
        item.bResumeRequested = false;
        item.controller = new AbortController();
        item.job.strState = "PENDING";
      }
      item.job.dSpeed = 0;
      this.m_nActive -= 1;
      this.publish();
      this.pump();
    }
  }

  /**
   * 取消作业；已结束的作业忽略。
   *
   * @param strId 作业 ID。
   */
  cancel(strId: string): void {
    const item = this.m_vJobs.find(({ job }) => job.strId === strId);
    if (!item || !["PENDING", "RUNNING", "PAUSED"].includes(item.job.strState)) return;
    item.bResumeRequested = false;
    item.controller.abort();
    item.job.strState = "CANCELED";
    this.publish();
  }
  /**
   * 暂停作业。
   *
   * - 先置 PAUSED 再中止请求，执行端才不会把这次中止记成 FAILED。
   *
   * @param strId 作业 ID。
   */
  pause(strId: string): void {
    const item = this.m_vJobs.find(({ job }) => job.strId === strId);
    if (!item || !["PENDING", "RUNNING"].includes(item.job.strState)) return;
    item.bResumeRequested = false;
    item.job.strState = "PAUSED";
    item.job.strPhase = "已暂停";
    item.job.dSpeed = 0;
    item.controller.abort();
    this.publish();
  }
  /**
   * 从暂停处继续。
   *
   * - 作业仍在执行时只置恢复标记，由 execute 的 finally 重新入队。
   * - 没有作业主体的条目无法恢复，直接忽略。
   *
   * @param strId 作业 ID。
   */
  resume(strId: string): void {
    const item = this.m_vJobs.find(({ job }) => job.strId === strId);
    if (!item || item.job.strState !== "PAUSED" || !item.fnRun) return;
    if (item.bExecuting) {
      item.bResumeRequested = true;
      return;
    }
    item.controller = new AbortController();
    item.job.strState = "PENDING";
    this.publish();
    this.pump();
  }
  /** 取消全部作业；已结束的忽略。 */
  cancelAll(): void { this.m_vJobs.forEach(({ job }) => this.cancel(job.strId)); }
  /**
   * 重试失败或已取消的作业。
   *
   * - 作业仍在执行时只置恢复标记，由 execute 的 finally 重新入队。
   * - 只接受 FAILED 与 CANCELED，其它状态直接忽略。
   *
   * @param strId 作业 ID。
   */
  retry(strId: string): void {
    const item = this.m_vJobs.find(({ job }) => job.strId === strId);
    if (!item || !item.fnRun || !["FAILED", "CANCELED"].includes(item.job.strState)) return;
    if (item.bExecuting) {
      item.bResumeRequested = true;
      return;
    }
    item.controller = new AbortController();
    item.job.strState = "PENDING";
    item.job.strError = undefined;
    this.publish();
    this.pump();
  }

  /**
   * 入队一个文件上传。
   *
   * @param fileSource 选中的文件。
   * @param scope 端点、用户与项目作用域。
   * @param optSource 来源展示名，缺省用文件名。
   * @param optOnSession 拿到服务端会话 ID 时回调，便于刷新后查回。
   * @param optOnComplete 完成时回调，参数为 Blob ID。
   * @returns 作业 ID。
   */
  upload(fileSource: File, scope: TransferScope, optSource?: string,
         optOnSession?: (strUploadId: string) => void,
         optOnComplete?: (strBlobId: string) => void): string {
    return this.submit("upload", scope.strProject, optSource || fileSource.name, "服务端 Blob", async (signalAbort, fnProgress) => {
      const hHash = new HashWorker(signalAbort);
      try {
        return await uploadFile(fileSource, scope, new TransferTransport(scope, signalAbort),
          hHash, signalAbort, fnProgress, undefined, optOnSession, optOnComplete);
      } finally { hHash.close(); }
    });
  }

  /**
   * 入队一个单文件下载。
   *
   * - 条目不合法时在入队前抛错，不产生作业。
   * - 有目录句柄写目录，有文件句柄写文件；都没有时交给浏览器下载。
   * - 浏览器下载用的对象 URL 在 60 秒后释放。
   *
   * @param entry 清单条目。
   * @param scope 端点、用户与项目作用域。
   * @param hDir 目标目录句柄，可选。
   * @param hFile 目标文件句柄，可选。
   */
  download(entry: ManifestEntry, scope: TransferScope, hDir?: LocalDirectory, hFile?: LocalFile): void {
    validateEntries([entry]);
    this.submit("download", scope.strProject, entry.path, hDir?.name ?? hFile?.name ?? "浏览器下载", async (signalAbort, fnProgress) => {
      const hHash = new HashWorker(signalAbort);
      const client = new TransferTransport(scope, signalAbort);
      try {
        if (hDir) await downloadToDirectory(client, entry, hDir, scope, hHash, signalAbort, fnProgress);
        else if (hFile) await downloadToFile(client, entry, hFile, hHash, signalAbort, fnProgress);
        else {
          const blobResult = await downloadBuffered(client, entry, hHash, signalAbort, fnProgress);
          signalAbort.throwIfAborted();
          const strUrl = URL.createObjectURL(blobResult);
          const elLink = document.createElement("a");
          elLink.href = strUrl;
          elLink.download = entry.path.split("/").pop()!;
          elLink.click();
          setTimeout(() => URL.revokeObjectURL(strUrl), 60000);
        }
      } finally { hHash.close(); }
    });
  }

  /**
   * 入队一个整包下载。
   *
   * - 包 ID 与版本会拼进 URL 路径段，非法值在入队前抛错，不发出请求。
   * - 每个版本写入 `<包ID>-v<版本>` 子目录，避免不同版本互相覆盖。
   * - 版本没有清单、账号无权下载（403）时作业失败并给出对应文案。
   *
   * @param strPackageId 包 ID，32 位小写十六进制。
   * @param nVersion 版本号，正整数。
   * @param scope 端点、用户与项目作用域。
   * @param hRoot 目标根目录句柄。
   */
  downloadPackage(strPackageId: string, nVersion: number, scope: TransferScope, hRoot: LocalDirectory): void {
    // 包 ID/版本会拼进 URL 路径段：非法值不得发出请求。编码不能代替校验——
    // `encodeURIComponent('..')` 仍是 `..`，非法 ID 必须在这里直接拒绝（§8.3）。
    if (!isContractId(strPackageId)) {
      throw new Error("数据包 ID 非法（应为 32 位小写十六进制），未发起下载");
    }
    if (!isPositiveVersion(nVersion)) {
      throw new Error("版本号非法（应为正整数），未发起下载");
    }
    this.submit("download_package", scope.strProject, `${strPackageId} v${nVersion}`, hRoot.name, async (signalAbort, fnProgress) => {
      const client = new TransferTransport(scope, signalAbort);
      const hHash = new HashWorker(signalAbort);
      try {
        const info = await client.json<VersionInfo>(
          `/v1/packages/${seg(strPackageId)}/versions/${seg(nVersion)}`);
        if (!info.manifest || !Array.isArray(info.manifest.entries)) throw new Error("此版本没有可下载的清单");
        const vEntries = info.manifest.entries;
        validateEntries(vEntries);
        // 单版本目录隔离，避免不同包版本互相覆盖。
        const hDir = await hRoot.getDirectoryHandle(`${strPackageId}-v${nVersion}`, { create: true });
        for (let nIndex = 0; nIndex < vEntries.length; nIndex += 1) {
          signalAbort.throwIfAborted();
          await downloadToDirectory(client, vEntries[nIndex], hDir, scope, hHash, signalAbort,
            (jsProgress) => fnProgress({ ...jsProgress, strPhase: `${nIndex + 1}/${vEntries.length} ${jsProgress.strPhase}` }));
        }
      } catch (errPackage) {
        if (errPackage instanceof SpApiError && errPackage.status === 403) throw new Error("当前账号无权下载此版本");
        throw errPackage;
      } finally { hHash.close(); }
    });
  }
}
