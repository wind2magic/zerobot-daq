/**
 * 传输页：在途进度取本地队列，已完成上传取服务端记录。
 *
 * - 在途进度是瞬时状态，来自 TransferManager 的内存快照。
 * - 已完成上传来自 `GET /v1/uploads`，刷新、换标签页、换设备后仍在；文件夹作业只
 *   持久化已完成的 Blob 引用用于恢复去重，上传历史仍只展示后端返回的数据。
 * - 文件夹上传按作业顺序执行，每个文件夹上传完成后立即建包并发布，避免队列与包名交叉。
 * - 已中止的请求不得写回状态：切换项目后迟到的响应会把 A 项目的记录画到 B 项目上。
 */

import { useCallback, useEffect, useRef, useState, type InputHTMLAttributes } from "react";
import { ApiClient, UploadSummary } from "../api/client";
import { useAuth } from "../auth/AuthProvider";
import { CopyableId } from "../components/CopyableId";
import { useTransfers } from "../transfers/TransferProvider";
import { formatDuration, shouldShowLocalJob, uploadDisplayName } from "../transfers/history";
import { filesFromDataTransfer, groupFolderSelection, type FolderSelection } from "../transfers/folderUpload";
import type { TransferJob } from "../transfers/manager";
import {
  buildManifest, createPublishedPackage,
  type MetadataDraft,
} from "../packages/create";
import {
  clearFolderJobs, createFolderJobs, getFolderJobBytes, getFolderJobCompletedCount,
  getFolderJobEntries, markFolderJobPublishable, matchFolderSelection, readFolderJobs,
  updateFolderJobFile, writeFolderJobs, defaultResumeStore, probeFolderJobStore,
  kFolderJobMaxFiles, kFolderJobMaxJobs, type FolderJob,
} from "../transfers/folderJobStore";
import { useConfirmAction } from "../components/ConfirmDialog";

/**
 * 把字节数转成带单位的文本。
 *
 * @param nBytes 字节数。
 * @returns 保留一位小数的 B / KiB / MiB，或两位小数的 GiB。
 */
function formatBytes(nBytes: number): string {
  if (nBytes < 1024) return `${nBytes} B`;
  if (nBytes < 1024 ** 2) return `${(nBytes / 1024).toFixed(1)} KiB`;
  if (nBytes < 1024 ** 3) return `${(nBytes / 1024 ** 2).toFixed(1)} MiB`;
  return `${(nBytes / 1024 ** 3).toFixed(2)} GiB`;
}

/**
 * 把 RFC3339 文本按本地时区格式化。
 *
 * @param strIso 时间文本；空串返回 `—`，无法解析时原样返回。
 * @returns 本地时间文本。
 */
function formatTime(strIso: string): string {
  if (!strIso) return "—";
  const dt = new Date(strIso);
  return Number.isNaN(dt.getTime()) ? strIso : dt.toLocaleString();
}
/** 作业状态的中文标签。 */
const kStateLabels = { PENDING: "等待", RUNNING: "运行中", PAUSED: "已暂停", SUCCEEDED: "完成", FAILED: "失败", CANCELED: "已取消" };
/** 作业类型的中文标签。 */
const kKindLabels = { upload: "上传", download: "下载", download_package: "整包下载" };

/**
 * 渲染本地上传、传输作业表与上传记录。
 *
 * Props 要点：
 * - `project` 当前项目 ID；切换项目会中止在途记录请求并从第一页重拉。
 * - `api` 已绑定端点的客户端。
 */
export function TransfersPage({ project: strProject, api }: { project: string; api: ApiClient }) {
  const { manager, getScope, vJobs, vInterrupted, clearInterrupted } = useTransfers();
  const { session } = useAuth();
  const [strNote, setNote] = useState<string | null>(null);
  // 上传与建包需要项目写权限和 data.manage；缺权限在入口处说明，不等 403。
  const bCanWrite = (session?.projects.find((item) => item.project_id === strProject)?.can_write ?? false)
    && api.hasPermission("data.manage");

  // —— 服务端上传记录（唯一数据源）——
  const [vHistory, setVHistory] = useState<UploadSummary[]>([]);
  const [strNextCursor, setStrNextCursor] = useState<string | null>(null);
  const [bHistoryLoading, setBHistoryLoading] = useState(false);
  const [strHistoryError, setStrHistoryError] = useState<string | null>(null);
  // 删除是上传侧唯一能操作实际文件的入口：未并入数据包的可删，已归属的只能去数据包
  // 页面删。二次确认避免误删。
  const [strConfirmDelete, setStrConfirmDelete] = useState<string | null>(null);
  const [strDeleteBusy, setStrDeleteBusy] = useState<string | null>(null);
  // 文件夹上传：每个文件夹上传完即建包并发布；多个文件夹顺序执行，避免队列与包名交叉。
  const [bFolderBusy, setBFolderBusy] = useState(false);
  const [bFolderDragOver, setBFolderDragOver] = useState(false);
  const [strFolderStatus, setStrFolderStatus] = useState<string | null>(null);
  const [vCreatedPackages, setVCreatedPackages] = useState<{ name: string; packageId: string }[]>([]);
  // 文件夹作业从选择那一刻起持久化；刷新后必须重选同一文件夹才能继续。
  const [arrFolderJobs, setArrFolderJobs] = useState<FolderJob[]>(
    () => readFolderJobs(defaultResumeStore(), strProject));
  // 回调先同步推进 ref，再发布 React 状态；并发渲染中的旧快照不得回退已落盘进度。
  // 后续写入统一由 fnPersistJobs（或显式取消）同时更新 ref 与 state。
  const refFolderJobs = useRef<FolderJob[]>(arrFolderJobs);
  const refSelections = useRef(new Map<string, FolderSelection>());
  const refUploadLock = useRef(false);
  const refPublishLock = useRef(false);
  const [bPublishBusy, setBPublishBusy] = useState(false);
  const [strPublishError, setPublishError] = useState<string | null>(null);
  const refCreatedCount = useRef(0);
  const [bJobStoreUnavailable, setJobStoreUnavailable] = useState(
    () => !probeFolderJobStore(defaultResumeStore(), strProject));
  const { elConfirm, request: requestConfirm } = useConfirmAction();
  const jsActiveJob = arrFolderJobs[0] ?? null;
  const bFolderPublishStage = jsActiveJob?.strStage === "PUBLISH";

  /**
   * 读取一页上传记录。
   *
   * - 已中止的请求不得再写状态：切换项目后迟到的响应会把 A 项目的记录画到 B 项目上。
   *
   * @param strCursor 游标；null 表示第一页。
   * @param bAppend 追加到现有列表还是替换。
   * @param signal 取消信号；中止后不更新状态。
   */
  const loadHistory = useCallback(async (strCursor: string | null, bAppend: boolean,
                                            signal?: AbortSignal) => {
    if (!bCanWrite) return;
    setBHistoryLoading(true);
    setStrHistoryError(null);
    try {
      const page = await api.listUploads({ state: "COMPLETE", limit: 50, cursor: strCursor ?? undefined, signal });
      // 已中止的请求不得再写入状态：切换项目后迟到的响应会把 A 项目的记录画到 B 项目上。
      if (signal?.aborted) return;
      setVHistory((vPrevious) => (bAppend ? [...vPrevious, ...page.items] : page.items));
      setStrNextCursor(page.next_cursor);
    } catch (errLoad) {
      if (signal?.aborted) return;
      setStrHistoryError(errLoad instanceof Error ? errLoad.message : String(errLoad));
    } finally {
      if (!signal?.aborted) setBHistoryLoading(false);
    }
  }, [api, bCanWrite]);

  /**
   * 删除一条未归属数据包的上传，并从列表移除。
   *
   * @param item 待删除的上传记录。
   */
  const removeUpload = async (item: UploadSummary) => {
    setStrDeleteBusy(item.upload_id);
    setStrHistoryError(null);
    try {
      await api.deleteUpload(item.upload_id);
      setVHistory((vPrevious) => vPrevious.filter((row) => row.upload_id !== item.upload_id));
      setStrConfirmDelete(null);
    } catch (errDelete) {
      setStrHistoryError(errDelete instanceof Error ? errDelete.message : String(errDelete));
    } finally {
      setStrDeleteBusy(null);
    }
  };

  // 进入页面/切换项目（api 身份变化）时从第一页重拉；离开时中止在途请求。
  useEffect(() => {
    const hAbort = new AbortController();
    setVHistory([]);
    setStrNextCursor(null);
    void loadHistory(null, false, hAbort.signal);
    return () => hAbort.abort();
  }, [loadHistory]);

  // 上传成功后重拉：完成记录必须由服务端返回后才出现在界面，绝不靠本地作业列表留存。
  const nSucceededUploads = vJobs.filter((job) => job.strKind === "upload" && job.strState === "SUCCEEDED").length;
  useEffect(() => {
    if (nSucceededUploads === 0) return;
    const hAbort = new AbortController();
    void loadHistory(null, false, hAbort.signal);
    return () => hAbort.abort();
  }, [nSucceededUploads, loadHistory]);

  // 成功的上传一律由服务端记录展示；本地只渲染在途/失败/取消的作业与下载。
  const vLocalRows = vJobs.filter((job) => shouldShowLocalJob(job));

  /**
   * 等待一批作业全部落到终态。
   *
   * - 任一作业被移出队列时直接拒绝，避免建包拿到不完整的文件集合。
   *
   * @param vIds 作业 ID 列表。
   * @returns 与入参顺序一致的终态快照。
   */
  const waitForJobs = (vIds: string[]): Promise<TransferJob[]> => {
    return new Promise((resolve, reject) => {
      const check = () => {
        const vSnap = manager.getSnapshot();
        const vRows = vIds.map((id) => vSnap.find((job) => job.strId === id));
        if (vRows.some((job) => job === undefined)) {
          cleanup();
          reject(new Error("传输作业已从队列移除，无法完成本次建包"));
          return;
        }
        if (vRows.every((job) => ["SUCCEEDED", "FAILED", "CANCELED"].includes(job!.strState))) {
          cleanup();
          resolve(vRows as TransferJob[]);
        }
      };
      const hUnsubscribe = manager.subscribe(check);
      const cleanup = () => hUnsubscribe();
      check();
    });
  };

  // 启动时若存在未完成作业：UPLOAD 阶段提示重选文件夹，PUBLISH 阶段直接恢复发布单。
  useEffect(() => {
    const job = refFolderJobs.current[0];
    if (!job) return;
    setStrFolderStatus(job.strStage === "PUBLISH"
      ? `已恢复待发布数据包「${job.strName}」：文件已上传，请确认清单与元数据后发布。`
      : `上次文件夹上传未完成：「${job.strName}」` +
        `（${getFolderJobCompletedCount(job)}/${job.arrFiles.length} 个文件已完成）。` +
        "请重新选择同一文件夹以核对并继续；浏览器无法跨刷新保留文件句柄。");
    // 只在页面挂载时读取一次；后续状态由上传/发布流程维护。
    // eslint-disable-next-line react-hooks/exhaustive-deps
  }, []);

  /**
   * 持久化文件夹作业，并同步内存与界面状态。
   *
   * - 写入失败时把存储不可用标记置起，作业本身仍在内存里继续。
   *
   * @param vNext 新的作业列表。
   */
  const fnPersistJobs = (vNext: FolderJob[]): void => {
    refFolderJobs.current = vNext;
    setArrFolderJobs(vNext);
    const bOk = writeFolderJobs(defaultResumeStore(), strProject, vNext);
    setJobStoreUnavailable(!bOk);
  };

  /**
   * 用新状态替换队首（正在处理的）作业。
   *
   * @param jsNext 队首作业的新状态。
   */
  const fnReplaceActive = (jsNext: FolderJob): void => {
    fnPersistJobs(refFolderJobs.current.map((jsJob, nIndex) =>
      nIndex === 0 ? jsNext : jsJob));
  };

  /**
   * 等待传输队列腾出空间。
   *
   * - 每秒轮询 10 次，最多等 1200 次（约 2 分钟），超时抛错。
   *
   * @param nNeed 本次要提交的作业数。
   */
  const waitForQueueRoom = async (nNeed: number): Promise<void> => {
    for (let nTries = 0; nTries < 1200; nTries += 1) {
      const nActive = manager.getSnapshot()
        .filter((job) => ["PENDING", "RUNNING", "PAUSED"].includes(job.strState)).length;
      if (nActive + nNeed <= 100) return;
      await new Promise((fnResolve) => window.setTimeout(fnResolve, 100));
    }
    throw new Error("传输队列已满（100 个活动作业），请先完成或取消部分作业。");
  };

  /**
   * 上传队首文件夹作业里还没有 Blob 的文件。
   *
   * - 每批 20 个文件，等整批落到终态后再决定是否继续。
   * - 重新选择的文件夹缺少某个文件时直接失败，不静默跳过。
   * - 全部上传完成后把作业转为 PUBLISH 阶段，等待用户确认清单与元数据。
   */
  const fnUploadActiveJob = async (): Promise<void> => {
    const job = refFolderJobs.current[0];
    if (!job || job.strStage !== "UPLOAD") return;
    const folder = refSelections.current.get(job.strId);
    if (!folder) {
      setStrFolderStatus(`请重新选择文件夹「${job.strName}」以继续上传。`);
      return;
    }
    if (refUploadLock.current) return;
    refUploadLock.current = true;
    const scope = getScope(strProject);
    const mapSelected = new Map(folder.vFiles.map((item) => [item.strPath, item.file]));
    setBFolderBusy(true);
    setNote(null);
    setStrFolderStatus(`正在上传 ${job.strName}（已完成 ${
      getFolderJobCompletedCount(job)}/${job.arrFiles.length}）…`);
    try {
      const kBatch = 20;
      const vPending = job.arrFiles.filter((item) => !item.strBlobId);
      for (let nStart = 0; nStart < vPending.length; nStart += kBatch) {
        const vBatch = vPending.slice(nStart, nStart + kBatch);
        await waitForQueueRoom(vBatch.length);
        const mapJobPath = new Map<string, string>();
        const mapUploadIds = new Map<string, string>();
        const arrJobIds: string[] = [];
        for (const jsFile of vBatch) {
          const file = mapSelected.get(jsFile.strPath);
          if (!file) throw new Error(`重新选择的文件夹缺少文件：${jsFile.strPath}`);
          const strJobId = manager.upload(file, scope, `${job.strName}/${jsFile.strPath}`,
            (strUploadId) => {
              mapUploadIds.set(jsFile.strPath, strUploadId);
              const jsCurrent = refFolderJobs.current.find((item) => item.strId === job.strId);
              if (jsCurrent) fnReplaceActive(updateFolderJobFile(jsCurrent, jsFile.strPath, { strUploadId }));
            },
            (strBlobId) => {
              const jsCurrent = refFolderJobs.current.find((item) => item.strId === job.strId);
              if (jsCurrent) fnReplaceActive(updateFolderJobFile(jsCurrent, jsFile.strPath, { strBlobId }));
            });
          mapJobPath.set(strJobId, jsFile.strPath);
          arrJobIds.push(strJobId);
        }
        const vJobs = await waitForJobs(arrJobIds);
        const vFailed = vJobs.filter((jsItem) => jsItem.strState !== "SUCCEEDED");
        if (vFailed.length > 0) {
          const strReason = vFailed.map((jsItem) =>
            `${mapJobPath.get(jsItem.strId)}: ${jsItem.strError || jsItem.strState}`).join("；");
          throw new Error(`文件夹 ${job.strName} 有 ${vFailed.length} 个文件上传失败：${strReason}`);
        }
        const mapBlobIds = new Map<string, string>();
        for (const jsItem of vJobs) {
          const strPath = mapJobPath.get(jsItem.strId);
          if (strPath && jsItem.strBlobId) mapBlobIds.set(strPath, jsItem.strBlobId);
        }
        // 以 ref 里的最新作业为基线：批次之间可能有 upload_id 回调或取消操作。
        let jsLatest = refFolderJobs.current.find((jsItem) => jsItem.strId === job.strId) ?? job;
        for (const [strPath, strUploadId] of mapUploadIds) {
          jsLatest = updateFolderJobFile(jsLatest, strPath, { strUploadId });
        }
        for (const [strPath, strBlobId] of mapBlobIds) {
          jsLatest = updateFolderJobFile(jsLatest, strPath, { strBlobId });
        }
        fnReplaceActive(jsLatest);
        setStrFolderStatus(`正在上传 ${job.strName}（已完成 ${
          getFolderJobCompletedCount(jsLatest)}/${jsLatest.arrFiles.length}）…`);
      }
      const jsCurrent = refFolderJobs.current.find((jsItem) => jsItem.strId === job.strId);
      if (!jsCurrent) return; // 作业已被取消
      const jsReady = markFolderJobPublishable(jsCurrent);
      fnReplaceActive(jsReady);
      setStrFolderStatus(
        `「${job.strName}」${jsReady.arrFiles.length} 个文件已上传。请确认清单与元数据后发布；` +
        "发布会立即固化为不可修改版本。",
      );
    } catch (errUpload) {
      setNote(errUpload instanceof Error ? errUpload.message : String(errUpload));
      setStrFolderStatus(`「${job.strName}」上传未完成，可重新选择同一文件夹后继续。`);
    } finally {
      refUploadLock.current = false;
      setBFolderBusy(false);
    }
  };

  /**
   * 处理队列里的下一个文件夹作业。
   *
   * - 队首处于 PUBLISH 阶段或尚未重新选择文件夹时只给提示，不自动推进。
   */
  const fnContinueFolderQueue = async (): Promise<void> => {
    const job = refFolderJobs.current[0];
    if (!job) {
      setBFolderBusy(false);
      setStrFolderStatus(null);
      return;
    }
    if (job.strStage === "PUBLISH") {
      setBFolderBusy(false);
      setStrFolderStatus(`请先发布或取消「${job.strName}」，再开始下一个文件夹。`);
      return;
    }
    if (!refSelections.current.has(job.strId)) {
      setBFolderBusy(false);
      setStrFolderStatus(`请重新选择文件夹「${job.strName}」以继续上传。`);
      return;
    }
    await fnUploadActiveJob();
  };

  /**
   * 受理用户选择的文件夹，恢复或新建作业。
   *
   * - 有未完成作业时只接受与之匹配的文件夹；路径、大小或修改时间不一致会拒绝恢复，
   *   避免把另一份数据套进旧清单。
   * - 无未完成作业时按文件夹建作业，一次最多 `kFolderJobMaxJobs` 个、每个最多
   *   `kFolderJobMaxFiles` 个文件。
   *
   * @param vInput 选择器或拖拽得到的文件列表。
   */
  const submitFolders = async (vInput: FileList | File[] | null) => {
    if (!vInput || bFolderBusy) return;
    const vFolders = groupFolderSelection(Array.from(vInput));
    if (vFolders.length === 0) {
      setNote("没有识别到文件夹；请选择文件夹而不是单个文件。");
      return;
    }
    const job = refFolderJobs.current[0];
    if (job) {
      if (job.strStage === "PUBLISH") {
        setNote(`请先发布或取消待发布数据包「${job.strName}」。`);
        return;
      }
      const optFolder = vFolders.find((item) => item.strName === job.strName)
        ?? (vFolders.length === 1 ? vFolders[0] : undefined);
      if (!optFolder) {
        setNote(`当前待恢复的是文件夹「${job.strName}」；一次只能恢复一个。`);
        return;
      }
      const jsMatch = matchFolderSelection(job, optFolder);
      if (!jsMatch.bOk) {
        setNote(jsMatch.strError ?? "所选文件夹与上次作业不一致，未恢复。");
        return;
      }
      refSelections.current.set(job.strId, optFolder);
      // 若用户一次重选了多个后续文件夹，把能对上的也预先绑定；发布完当前作业后
      // 可以继续下一个，不必再次选择。对不上的保持等待重选。
      for (const jsOther of refFolderJobs.current.slice(1)) {
        if (refSelections.current.has(jsOther.strId)) continue;
        const optOther = vFolders.find((item) => item.strName === jsOther.strName);
        if (optOther && matchFolderSelection(jsOther, optOther).bOk) {
          refSelections.current.set(jsOther.strId, optOther);
        }
      }
      await fnUploadActiveJob();
      return;
    }
    if (vFolders.length > kFolderJobMaxJobs) {
      setNote(`一次最多恢复 ${kFolderJobMaxJobs} 个文件夹作业。`);
      return;
    }
    const optOverflow = vFolders.find((item) => item.vFiles.length > kFolderJobMaxFiles);
    if (optOverflow) {
      setNote(`文件夹「${optOverflow.strName}」文件过多（上限 ${kFolderJobMaxFiles} 个）。`);
      return;
    }
    const vJobs = createFolderJobs(vFolders, strProject);
    vJobs.forEach((jsJob, nIndex) => refSelections.current.set(jsJob.strId, vFolders[nIndex]));
    refCreatedCount.current = 0;
    setVCreatedPackages([]);
    setPublishError(null);
    fnPersistJobs(vJobs);
    setStrFolderStatus(`已记录 ${vJobs.length} 个文件夹作业；从「${vJobs[0].strName}」开始上传。`);
    await fnUploadActiveJob();
  };

  /**
   * 发布队首作业对应的数据包。
   *
   * - 幂等键随作业保存，重试落到同一个包与版本。
   * - 发布成功后移出队列，并继续处理下一个文件夹作业。
   */
  const publishActiveJob = async () => {
    const job = refFolderJobs.current[0];
    if (!job || job.strStage !== "PUBLISH" || bPublishBusy || refPublishLock.current) return;
    refPublishLock.current = true;
    let vEntries;
    try { vEntries = getFolderJobEntries(job); }
    catch (errEntries) {
      refPublishLock.current = false;
      setPublishError(errEntries instanceof Error ? errEntries.message : String(errEntries));
      return;
    }
    const built = buildManifest(job.meta, vEntries);
    if ("error" in built) {
      refPublishLock.current = false;
      setPublishError(built.error);
      return;
    }
    setBPublishBusy(true);
    setPublishError(null);
    try {
      const result = await createPublishedPackage(api, built.manifest, job.keys);
      const jsCreated = { name: job.strName, packageId: result.package_id };
      refCreatedCount.current += 1;
      setVCreatedPackages((vPrev) => [...vPrev, jsCreated]);
      refSelections.current.delete(job.strId);
      const vRemaining = refFolderJobs.current.slice(1);
      fnPersistJobs(vRemaining);
      if (vRemaining.length === 0) {
        setStrFolderStatus(null);
        setNote(`已创建 ${refCreatedCount.current} 个数据包。`);
        setBFolderBusy(false);
      } else {
        setStrFolderStatus(vRemaining[0].strStage === "PUBLISH"
          ? `请发布已上传完成的「${vRemaining[0].strName}」。`
          : `请重新选择文件夹「${vRemaining[0].strName}」以继续上传。`);
        await fnContinueFolderQueue();
      }
    } catch (errPublish) {
      setPublishError(errPublish instanceof Error ? errPublish.message : String(errPublish));
    } finally {
      refPublishLock.current = false;
      setBPublishBusy(false);
    }
  };

  /**
   * 放弃整个文件夹作业，需用户确认。
   *
   * - 上传进行中时不做放弃，先让用户在传输作业里取消相关文件。
   * - 已上传的 Blob 留在服务端，可在「新建数据包」页重新组装。
   */
  const cancelActiveJob = async () => {
    const job = refFolderJobs.current[0];
    if (!job) return;
    if (bFolderBusy) {
      setNote("上传进行中：请先在传输作业里取消相关文件，再放弃整个文件夹作业。");
      return;
    }
    const bConfirmed = await requestConfirm({
      strTitle: "放弃整个文件夹作业？",
      strMessage: job.strStage === "PUBLISH"
        ? <p>「{job.strName}」的文件已上传但尚未发布；放弃后这些 Blob 会保留在服务端，可在「新建数据包」页重新组装。</p>
        : <p>放弃后需要重新选择文件夹并从头开始；已上传完成的文件仍可在上传记录中查看。</p>,
      strConfirmLabel: "放弃作业",
      strCancelLabel: "保留",
      bDanger: true,
      arrDetails: [
        { strLabel: "文件夹", strValue: job.strName },
        { strLabel: "文件", strValue: `${getFolderJobCompletedCount(job)}/${job.arrFiles.length} 已上传` },
        { strLabel: "排队文件夹", strValue: `${refFolderJobs.current.length} 个` },
      ],
    });
    if (!bConfirmed) return;
    clearFolderJobs(defaultResumeStore(), strProject);
    refSelections.current.clear();
    refFolderJobs.current = [];
    setArrFolderJobs([]);
    setBFolderBusy(false);
    setStrFolderStatus(null);
    setPublishError(null);
    setNote("已放弃文件夹作业；未发布的上传文件仍保留在服务端。");
  };

  /**
   * 修改队首作业的元数据草稿；只在 PUBLISH 阶段生效。
   *
   * @param patch 要覆盖的字段。
   */
  const updateActiveMeta = (patch: Partial<MetadataDraft>) => {
    const job = refFolderJobs.current[0];
    if (!job || job.strStage !== "PUBLISH") return;
    fnReplaceActive({ ...job, meta: { ...job.meta, ...patch } });
  };

  /**
   * 处理文件夹拖拽放下。
   *
   * - 无写权限、上传中或处于发布阶段时忽略，不读取 dataTransfer。
   *
   * @param evtDrop 拖拽事件。
   */
  const handleFolderDrop = async (evtDrop: React.DragEvent<HTMLLabelElement>) => {
    evtDrop.preventDefault();
    setBFolderDragOver(false);
    if (!bCanWrite || bFolderBusy || bFolderPublishStage) return;
    try {
      const vFiles = await filesFromDataTransfer(Array.from(evtDrop.dataTransfer.items));
      await submitFolders(vFiles);
    } catch (errDrop) {
      setNote(errDrop instanceof Error ? errDrop.message : String(errDrop));
    }
  };

  return <div className="page">
    <div className="page-head">
      <h1>传输</h1>
      <p className="lede">浏览器直接上传与下载，支持校验、断点恢复、进度与取消。</p>
    </div>
    {vInterrupted.length > 0 && (
      <p className="banner" role="status">
        上次刷新中断了 {vInterrupted.length} 个传输；浏览器无法在刷新后自动续传。
        <button onClick={clearInterrupted}>知道了</button>
      </p>
    )}
    <section className="card">
      <h2>本地上传</h2>
      {bJobStoreUnavailable && <p className="banner" role="status">
        浏览器存储不可用：本次文件夹作业刷新后无法恢复；当前上传仍会继续。
        已上传文件可在「新建数据包」中手工组包，请在离开页面前完成发布。
      </p>}
      <label
        className={"folder-picker" + (bFolderBusy || bFolderPublishStage ? " busy" : "") +
          (bFolderDragOver ? " drag-over" : "") + (!bCanWrite ? " disabled" : "")}
        onDragOver={(evtDrag) => {
          evtDrag.preventDefault();
          if (bCanWrite && !bFolderBusy && !bFolderPublishStage) setBFolderDragOver(true);
        }}
        onDragLeave={() => setBFolderDragOver(false)}
        onDrop={(evtDrop) => void handleFolderDrop(evtDrop)}
      >
        <input
          type="file"
          className="folder-picker-input"
          multiple
          disabled={!bCanWrite || bFolderBusy || bFolderPublishStage}
          aria-label="选择要上传的文件夹（可多选）"
          {...({ webkitdirectory: "true", directory: "true" } as InputHTMLAttributes<HTMLInputElement>)}
          onChange={(evtChange) => {
            void submitFolders(evtChange.target.files);
            evtChange.target.value = "";
          }}
        />
        <span className="folder-picker-icon" aria-hidden="true">
          <svg width="20" height="20" viewBox="0 0 20 20" fill="none"
            stroke="currentColor" strokeWidth="1.5" strokeLinejoin="round">
            <path d="M2.5 5.5h5l1.6 2h8.4v8.5h-15V5.5Z" />
            <path d="M2.5 7.5h15" />
          </svg>
        </span>
        <span className="folder-picker-copy">
          <span className="folder-picker-title">
            {bFolderBusy
              ? "正在上传…"
              : bFolderPublishStage
                ? "请先发布或取消待发布数据包"
                : jsActiveJob
                  ? `重新选择文件夹「${jsActiveJob.strName}」以恢复`
                  : "选择文件夹"}
          </span>
        </span>
      </label>
      {strFolderStatus && <p className="muted" role="status">{strFolderStatus}</p>}
      {jsActiveJob && jsActiveJob.strStage === "UPLOAD" && (
        <section className="card folder-review" aria-label="待恢复文件夹作业">
          <h3>未完成的文件夹作业：{jsActiveJob.strName}</h3>
          <p className="muted">
            已完成 {getFolderJobCompletedCount(jsActiveJob)}/{jsActiveJob.arrFiles.length} 个文件
            · {formatBytes(getFolderJobBytes(jsActiveJob))} ·
            选择的仍是上次那份数据时才会恢复。
          </p>
          <p className="muted small">
            浏览器无法跨刷新保留文件夹授权，请用上方选择器重新选择同一文件夹；
            路径、大小或修改时间不一致会拒绝恢复，避免把另一份数据套进旧清单。
          </p>
          <div className="row">
            <button className="primary" disabled={bFolderBusy || !refSelections.current.has(jsActiveJob.strId)}
              onClick={() => void fnUploadActiveJob()}>
              {bFolderBusy ? "上传中…" : "继续上传"}
            </button>
            <button disabled={bFolderBusy} onClick={() => void cancelActiveJob()}>放弃作业</button>
          </div>
        </section>
      )}
      {jsActiveJob && jsActiveJob.strStage === "PUBLISH" && (
        <section className="card folder-review" aria-label="待发布数据包审核">
          <h3>发布前确认：{jsActiveJob.strName}</h3>
          <p className="muted">
            {jsActiveJob.arrFiles.length} 个文件 · {formatBytes(getFolderJobBytes(jsActiveJob))} ·
            全部以 <code>raw</code> 加入清单。发布会立即固化为不可修改版本。
          </p>
          <div className="filters">
            <label>数据包名称
              <input value={jsActiveJob.meta.name} onChange={(e) => updateActiveMeta({ name: e.target.value })} />
            </label>
            <label>设备
              <input value={jsActiveJob.meta.device} placeholder="robot-01"
                onChange={(e) => updateActiveMeta({ device: e.target.value })} />
            </label>
            <label>任务
              <input value={jsActiveJob.meta.task} placeholder="capture-001"
                onChange={(e) => updateActiveMeta({ task: e.target.value })} />
            </label>
            <label>采集时间
              <input value={jsActiveJob.meta.captured_at} placeholder="2026-09-24T03:00:00Z"
                onChange={(e) => updateActiveMeta({ captured_at: e.target.value })} />
            </label>
          </div>
          <p className="muted small">
            建议至少填写设备与任务：数据包列表按它们检索，发布后元数据不可修改；
            变更清单或角色请取消后到「新建数据包」页组装。
          </p>
          {strPublishError && <p className="error" role="alert">发布失败：{strPublishError}</p>}
          <div className="row">
            <button className="primary" disabled={bPublishBusy} onClick={() => void publishActiveJob()}>
              {bPublishBusy ? "发布中…" : "确认发布数据包"}
            </button>
            <button disabled={bPublishBusy} onClick={() => void cancelActiveJob()}>取消发布</button>
          </div>
        </section>
      )}
      {vCreatedPackages.length > 0 && (
        <ul className="folder-created" aria-label="已创建的数据包">
          {vCreatedPackages.map((item) => (
            <li key={item.packageId}>
              <span className="state succeeded">已发布</span>{" "}
              <a href={`#/package/${item.packageId}`}>{item.name}</a>
              <span className="muted small mono"> {item.packageId.slice(0, 8)}</span>
            </li>
          ))}
        </ul>
      )}
      {!bCanWrite && <p className="muted">当前项目只读或没有数据管理权限，无法上传/建包。</p>}
      {strNote && <p role="status" className="muted">{strNote}</p>}
      {elConfirm}
    </section>
    <section className="card">
      <h2>传输作业</h2>
      <div className="table-scroll">
      <table className="list transfer-jobs-table">
        <thead><tr>
          <th className="col-file">文件 / 项目</th>
          <th className="col-type">类型</th>
          <th className="col-state">状态</th>
          <th className="col-progress">进度</th>
          <th className="col-speed">速度 / 剩余</th>
          <th className="col-result">结果 / 错误</th>
          <th className="col-actions">操作</th>
        </tr></thead>
        <tbody>
          {vLocalRows.length === 0 && <tr><td colSpan={7} className="muted">暂无在途作业；数据包详情页可发起下载。</td></tr>}
          {vLocalRows.map((job) => {
            const nProgress = job.nTotal ? Math.floor(job.nDone * 100 / job.nTotal) : job.strState === "SUCCEEDED" ? 100 : 0;
            const nSeconds = job.dSpeed > 0 ? Math.ceil((job.nTotal - job.nDone) / job.dSpeed) : null;
            return <tr key={job.strId}>
              <td className="col-file"><div>{job.strSource}</div><div className="muted small mono">{job.strProject}</div><div className="muted small">→ {job.strTarget}</div>
                {/* 640px 下的二级行：承载被隐藏的"类型 / 速度剩余"列内容；
                    宽屏 display:none，读屏只读原列，不重复。 */}
                <span className="transfer-sub muted small">
                  {kKindLabels[job.strKind]}
                  {" · "}{job.dSpeed > 0 ? `${formatBytes(job.dSpeed)}/s` : "—"}
                  {" · 剩余 "}{nSeconds !== null ? `${nSeconds} 秒` : "—"}
                </span>
              </td>
              <td className="col-type">{kKindLabels[job.strKind]}</td>
              <td className="col-state"><span className={`state ${job.strState.toLowerCase()}`}>{kStateLabels[job.strState]}</span><div className="muted small">{job.strPhase}</div></td>
              <td className="col-progress num"><progress max={100} value={nProgress} aria-label={`${job.strSource}进度`} /><div className="muted small">{nProgress}%（{formatBytes(job.nDone)} / {formatBytes(job.nTotal)}）</div></td>
              <td className="col-speed num">{job.dSpeed > 0 ? `${formatBytes(job.dSpeed)}/s` : "—"}<div className="muted small">{nSeconds !== null ? `${nSeconds} 秒` : "—"}</div></td>
              <td className="col-result">{job.strError && <span className="error">{job.strError}</span>}{job.strBlobId && <CopyableId label="Blob ID：" value={job.strBlobId} />}</td>
              <td className="col-actions">{["PENDING", "RUNNING"].includes(job.strState) && <button onClick={() => manager.pause(job.strId)}>暂停</button>}
                {job.strState === "PAUSED" && <button onClick={() => manager.resume(job.strId)}>继续</button>}
                {["PENDING", "RUNNING", "PAUSED"].includes(job.strState)
                ? <button onClick={() => manager.cancel(job.strId)}>取消</button>
                : ["FAILED", "CANCELED"].includes(job.strState)
                  ? <button onClick={() => manager.retry(job.strId)}>重试</button> : null}</td>
            </tr>;
          })}
        </tbody>
      </table>
      </div>
    </section>
    {bCanWrite && <section className="card">
      <h2>上传记录</h2>
      <p className="muted">已完成的文件来自服务端记录，刷新或重新打开页面后仍然可见（不依赖浏览器缓存）。
        需要把它们组成数据包？<a href="#/packages/new">新建数据包 →</a></p>
      {strHistoryError && <p className="error" role="alert">读取上传记录失败：{strHistoryError}{" "}
        <button onClick={() => void loadHistory(null, false)} disabled={bHistoryLoading}>重试</button></p>}
      <div className="table-scroll">
      <table className="list upload-history-table">
        <thead><tr>
          <th className="col-file">文件 / 项目</th>
          <th className="col-type">类型</th>
          <th className="col-uploader">上传者</th>
          <th className="col-duration">耗时</th>
          <th className="col-state">状态</th>
          <th className="col-progress">进度</th>
          <th className="col-result">结果 / 错误</th>
          <th className="col-actions">操作</th>
        </tr></thead>
        <tbody>
          {bHistoryLoading && vHistory.length === 0 && <tr><td colSpan={8} className="muted">正在读取上传记录…</td></tr>}
          {!bHistoryLoading && !strHistoryError && vHistory.length === 0 &&
            <tr><td colSpan={8} className="muted">暂无已完成的上传记录。</td></tr>}
          {vHistory.map((item) => <tr key={item.upload_id}>
            <td className="col-file"><div>{uploadDisplayName(item)}</div><div className="muted small mono">{strProject}</div><div className="muted small">{formatTime(item.created_at)}</div>
              {/* 640px 下的二级行：承载被隐藏的"类型 / 上传者 / 耗时"列内容；
                  宽屏 display:none，读屏只读原列，不重复。 */}
              <span className="transfer-sub muted small">
                上传 · {item.uploaded_by_name || "—"} · 耗时 {formatDuration(item.duration_seconds)}
              </span>
            </td>
            <td className="col-type">上传</td>
            <td className="col-uploader">{item.uploaded_by_name || "—"}</td>
            <td className="col-duration num">{formatDuration(item.duration_seconds)}</td>
            <td className="col-state"><span className="state succeeded">完成</span><div className="muted small">服务端记录</div></td>
            <td className="col-progress num"><progress max={100} value={100} aria-label={`${uploadDisplayName(item)}进度`} /><div className="muted small">100%（{formatBytes(item.size)}）</div></td>
            <td className="col-result">
              <CopyableId label="Blob ID：" value={item.blob_id} />
              {item.package_id !== null && <div className="muted small">已并入数据包{" "}
                <a href={`#/package/${item.package_id}`}>{item.package_id.slice(0, 8)}</a>
                {item.package_version !== null ? ` · v${item.package_version}` : ""}</div>}
            </td>
            <td className="col-actions">{item.package_id !== null
              ? <span className="muted small">数据包内删除</span>
              : strConfirmDelete === item.upload_id
                ? <>
                    <span className="error small">确认删除？</span>{" "}
                    <button onClick={() => void removeUpload(item)} disabled={strDeleteBusy === item.upload_id}>
                      {strDeleteBusy === item.upload_id ? "删除中…" : "确认"}</button>{" "}
                    <button onClick={() => setStrConfirmDelete(null)}>取消</button>
                  </>
                : <button onClick={() => setStrConfirmDelete(item.upload_id)}>删除</button>}</td>
          </tr>)}
        </tbody>
      </table>
      </div>
      <p>
        <button onClick={() => void loadHistory(null, false)} disabled={bHistoryLoading}>刷新记录</button>{" "}
        {strNextCursor && <button onClick={() => void loadHistory(strNextCursor, true)} disabled={bHistoryLoading}>加载更多</button>}
      </p>
    </section>}
  </div>;
}
