/**
 * 新建数据包页：把已完成的上传（Blob）组装成清单，建包 → 建 v1 → 写清单 → 发布。
 *
 * 约束：
 * - 上传本身只产生 Blob，不会自动建包（web/README.md）；数据包是多文件单位，需勾选文件、
 *   确定清单路径与角色、填元数据后显式发布。
 * - 只列出未并入数据包的上传；服务端也会以 blob_owned 拒绝重复建包，客户端提前过滤。
 * - 发布要求至少一个 raw 条目，由 buildManifest 与按钮禁用共同保证。
 * - 清单路径发布后不可改；失败重试复用同一组幂等键，不会重复建包。
 */

import { useCallback, useEffect, useMemo, useRef, useState, type InputHTMLAttributes } from "react";
import { useAuth } from "../auth/AuthProvider";
import { useTransferScope } from "../transfers/TransferProvider";
import { TransferTransport } from "../transfers/transport";
import { HashWorker } from "../transfers/hash";
import { uploadFile } from "../transfers/operations";
import { ApiClient, UploadSummary } from "../api/client";
import {
  buildManifest,
  createPublishedPackage,
  defaultEntryPath,
  newPackageKeys,
  type CreatePackageResult,
  type EntryDraft,
  type EntryRole,
  type MetadataDraft,
  type PackageKeys,
} from "../packages/create";

/**
 * 字节数的可读形式，按 1024 进制分级。
 *
 * @param nBytes 字节数。
 * @returns `B` / `KiB` / `MiB` / `GiB` 字符串。
 */
function formatBytes(nBytes: number): string {
  if (nBytes < 1024) return `${nBytes} B`;
  if (nBytes < 1024 ** 2) return `${(nBytes / 1024).toFixed(1)} KiB`;
  if (nBytes < 1024 ** 3) return `${(nBytes / 1024 ** 2).toFixed(1)} MiB`;
  return `${(nBytes / 1024 ** 3).toFixed(2)} GiB`;
}

/**
 * 时间显示：解析本地时区；空值与无法解析的值原样或显示破折号。
 *
 * @param strIso 服务端的 ISO 时间串。
 * @returns 本地时间字符串；空串返回 “—”，不可解析时返回原值。
 */
function formatTime(strIso: string): string {
  if (!strIso) return "—";
  const dt = new Date(strIso);
  return Number.isNaN(dt.getTime()) ? strIso : dt.toLocaleString();
}

const kRoles: EntryRole[] = ["raw", "auxiliary", "annotation"];

/**
 * 渲染上传选择、清单条目、元数据与发布四步。
 *
 * Props 要点：
 * - `api`：业务客户端；上传记录只取 COMPLETE 状态，最多 200 条。
 *
 * - 发布成功后切到结果视图，“再建一个数据包”重置选中与幂等键。
 * - 文件夹批量上传复用传输层的 uploadFile，成功的文件直接加入清单。
 */
export function CreatePackagePage({ api }: { api: ApiClient }) {
  const [vUploads, setVUploads] = useState<UploadSummary[]>([]);
  const [bLoading, setBLoading] = useState(true);
  const [strLoadError, setStrLoadError] = useState<string | null>(null);
  const [mapSelected, setMapSelected] = useState<Record<string, EntryDraft>>({});
  const [draftMeta, setDraftMeta] = useState<MetadataDraft>({
    name: "", device: "", task: "", captured_at: "", tags: [{ key: "", value: "" }],
  });
  const [keys, setKeys] = useState<PackageKeys>(() => newPackageKeys());
  const [bSubmitting, setBSubmitting] = useState(false);
  const [strStep, setStrStep] = useState<string | null>(null);
  const [strError, setStrError] = useState<string | null>(null);
  const [result, setResult] = useState<CreatePackageResult | null>(null);
  // 直接从文件夹上传：文件经传输层上传为 Blob，随后以相对路径加入同一数据包清单。
  const [bFolderBusy, setBFolderBusy] = useState(false);
  const [strFolderNote, setStrFolderNote] = useState<string | null>(null);
  const refFolder = useRef<HTMLInputElement>(null);
  const auth = useAuth();
  const { getScope } = useTransferScope();

  const loadUploads = useCallback(async (signal?: AbortSignal) => {
    setBLoading(true);
    setStrLoadError(null);
    try {
      const page = await api.listUploads({ state: "COMPLETE", limit: 200, signal });
      if (signal?.aborted) return;
      setVUploads(page.items);
    } catch (errLoad) {
      if (signal?.aborted) return;
      setStrLoadError(errLoad instanceof Error ? errLoad.message : String(errLoad));
    } finally {
      if (!signal?.aborted) setBLoading(false);
    }
  }, [api]);

  useEffect(() => {
    const hAbort = new AbortController();
    void loadUploads(hAbort.signal);
    return () => hAbort.abort();
  }, [loadUploads]);

  // 已并入数据包的文件不再出现在"可组装"列表里：上传侧对它们只能看历史，不能再次
  // 建包（服务端会以 blob_owned 拒绝，客户端提前过滤避免误导）。
  const vAvailable = useMemo(() => vUploads.filter((item) => item.package_id === null), [vUploads]);
  const vEntries = useMemo(() => Object.values(mapSelected), [mapSelected]);
  const bHasRaw = vEntries.some((item) => item.role === "raw");

  const toggleUpload = (item: UploadSummary) => {
    setMapSelected((mapPrevious) => {
      if (Object.prototype.hasOwnProperty.call(mapPrevious, item.upload_id)) {
        const mapNext = { ...mapPrevious };
        delete mapNext[item.upload_id];
        return mapNext;
      }
      return {
        ...mapPrevious,
        [item.upload_id]: {
          path: defaultEntryPath(item.filename, item.blob_id),
          role: "raw",
          blob_id: item.blob_id,
        },
      };
    });
  };

  const updateEntry = (strUploadId: string, patch: Partial<EntryDraft>) => {
    setMapSelected((mapPrevious) => ({
      ...mapPrevious,
      [strUploadId]: { ...mapPrevious[strUploadId], ...patch },
    }));
  };

  const updateTag = (nIndex: number, strKey: "key" | "value", strValue: string) => {
    setDraftMeta((metaPrevious) => ({
      ...metaPrevious,
      tags: metaPrevious.tags.map((item, nAt) => (nAt === nIndex ? { ...item, [strKey]: strValue } : item)),
    }));
  };

  const uploadFolder = async (vFiles: File[]) => {
    const strProject = auth.session?.current_project_id;
    if (!strProject) {
      setStrError("会话尚未选择项目，请先选择项目再上传。");
      return;
    }
    const scope = getScope(strProject);
    const hAbort = new AbortController();
    const hHash = new HashWorker(hAbort.signal);
    const hTransport = new TransferTransport(scope, hAbort.signal);
    setBFolderBusy(true);
    setStrError(null);
    let nDone = 0;
    try {
      for (const fileSource of vFiles) {
        setStrFolderNote(`上传 ${nDone + 1}/${vFiles.length}：${fileSource.name}`);
        const strBlobId = await uploadFile(
          fileSource, scope, hTransport, hHash, hAbort.signal,
          ({ nDone: nPartDone, nTotal: nPartTotal }) => {
            if (nPartTotal > 0) {
              setStrFolderNote(`上传 ${fileSource.name} ${Math.round((nPartDone / nPartTotal) * 100)}%`
                + `（${nDone + 1}/${vFiles.length}）`);
            }
          });
        const strPath = (fileSource as File & { webkitRelativePath?: string }).webkitRelativePath
          || fileSource.name;
        setMapSelected((mapPrevious) => ({
          ...mapPrevious,
          [strBlobId]: { path: strPath, role: "raw", blob_id: strBlobId },
        }));
        nDone += 1;
      }
      setStrFolderNote(`已上传 ${nDone} 个文件并加入清单`);
    } catch (errUpload) {
      setStrError(errUpload instanceof Error ? errUpload.message : String(errUpload));
    } finally {
      setBFolderBusy(false);
    }
  };

  const submit = async () => {
    const built = buildManifest(draftMeta, vEntries);
    if ("error" in built) {
      setStrError(built.error);
      return;
    }
    setBSubmitting(true);
    setStrError(null);
    setStrStep("创建数据包");
    try {
      const resCreated = await createPublishedPackage(api, built.manifest, keys, setStrStep);
      setResult(resCreated);
      setStrStep(null);
    } catch (errSubmit) {
      setStrError(errSubmit instanceof Error ? errSubmit.message : String(errSubmit));
      setStrStep(null);
    } finally {
      setBSubmitting(false);
    }
  };

  const startAnother = () => {
    setResult(null);
    setMapSelected({});
    setKeys(newPackageKeys());
    setStrError(null);
    setStrStep(null);
  };

  if (result !== null) {
    return <div className="page">
      <div className="page-head">
        <h1>新建数据包</h1>
        <p className="lede">数据包已发布，首页计数、数据包列表与标注工作台现在都能看到它。</p>
      </div>
      <section className="card">
        <h2>发布成功</h2>
        <table className="list">
          <tbody>
            <tr><th>数据包</th><td className="mono">{result.package_id}</td></tr>
            <tr><th>版本</th><td>v{result.version}</td></tr>
            <tr><th>清单摘要</th><td className="mono">{result.manifest_digest}</td></tr>
            <tr><th>发布时间</th><td>{formatTime(result.published_at)}</td></tr>
          </tbody>
        </table>
        <p>
          <a href={`#/package/${result.package_id}`}>查看数据包详情 →</a>{" "}
          <a href="#/packages">返回数据包列表</a>
        </p>
        <button onClick={startAnother}>再建一个数据包</button>
      </section>
    </div>;
  }

  return <div className="page">
    <div className="page-head">
      <h1>新建数据包</h1>
      <p className="lede">
        选择已上传的文件，指定清单路径与角色，填写元数据后发布。一个数据包可以包含多个文件
        （例如同一 episode 的 mcap/hdf5/mp4）；发布要求至少一个 <code>raw</code> 条目。
      </p>
    </div>

    <section className="card">
      <h2>从文件夹批量上传</h2>
      <p className="muted">
        选择采集文件夹：其中的文件按相对路径全部上传，并作为 <code>raw</code> 条目加入
        同一个数据包清单（多个录制数据放在一个包里）。
      </p>
      <div className="row">
        <input
          ref={refFolder}
          type="file"
          multiple
          disabled={bFolderBusy}
          aria-label="选择要上传的文件夹"
          {...({ webkitdirectory: "true", directory: "true" } as InputHTMLAttributes<HTMLInputElement>)}
          onChange={(evtChange) => {
            const vFiles = evtChange.target.files ? Array.from(evtChange.target.files) : [];
            evtChange.target.value = "";
            if (vFiles.length > 0) void uploadFolder(vFiles);
          }}
        />
        {bFolderBusy && <span className="muted" role="status">{strFolderNote ?? "上传中…"}</span>}
      </div>
      {!bFolderBusy && strFolderNote && <p className="muted">{strFolderNote}</p>}
    </section>

    <section className="card">
      <h2>1. 选择已上传文件</h2>
      {strLoadError && <p className="error" role="alert">读取上传记录失败：{strLoadError}{" "}
        <button onClick={() => void loadUploads()} disabled={bLoading}>重试</button></p>}
      {bLoading && <p className="muted">正在读取上传记录…</p>}
      {!bLoading && !strLoadError && vUploads.length === 0 && <p className="muted">
        还没有已完成的上传。<a href="#/transfers">去传输页上传文件 →</a>
      </p>}
      {vAvailable.length > 0 && <table className="list">
        <thead><tr><th></th><th>文件</th><th>大小</th><th>上传时间</th><th>Blob ID</th></tr></thead>
        <tbody>
          {vAvailable.map((item) => <tr key={item.upload_id}>
            <td>
              <input type="checkbox" aria-label={`选择 ${item.filename || item.upload_id}`}
                checked={Object.prototype.hasOwnProperty.call(mapSelected, item.upload_id)}
                onChange={() => toggleUpload(item)} />
            </td>
            <td>{item.filename || `上传 ${item.upload_id.slice(0, 8)}`}</td>
            <td>{formatBytes(item.size)}</td>
            <td>{formatTime(item.created_at)}</td>
            <td className="mono small">{item.blob_id}</td>
          </tr>)}
        </tbody>
      </table>}
      {vUploads.length > 0 && vAvailable.length === 0 && <p className="muted">
        所有已完成的上传都已并入数据包；请到<a href="#/packages">数据包</a>页面管理。
      </p>}
      {vUploads.length >= 200 && <p className="muted">仅列出最近 200 条上传记录。</p>}
    </section>

    {vEntries.length > 0 && <section className="card">
      <h2>2. 清单条目</h2>
      <p className="muted">路径是 Manifest 内的相对路径（例：<code>raw/episode_386.mcap</code>），
        发布后不可修改；同一份清单内不能重复，也不能同时出现文件与其后代路径。</p>
      <table className="list">
        <thead><tr><th>清单路径</th><th>角色</th><th>Blob ID</th><th>操作</th></tr></thead>
        <tbody>
          {Object.entries(mapSelected).map(([strUploadId, item]) => <tr key={strUploadId}>
            <td><input value={item.path} aria-label="清单路径"
              onChange={(evtChange) => updateEntry(strUploadId, { path: evtChange.target.value })} /></td>
            <td><select value={item.role} aria-label="条目角色"
              onChange={(evtChange) => updateEntry(strUploadId, { role: evtChange.target.value as EntryRole })}>
              {kRoles.map((strRole) => <option key={strRole} value={strRole}>{strRole}</option>)}
            </select></td>
            <td className="mono small">{item.blob_id}</td>
            <td><button onClick={() => setMapSelected((mapPrevious) => {
              const mapNext = { ...mapPrevious };
              delete mapNext[strUploadId];
              return mapNext;
            })}>移除</button></td>
          </tr>)}
        </tbody>
      </table>
      {!bHasRaw && <p className="error" role="alert">发布要求至少一个 raw 条目。</p>}
    </section>}

    <section className="card">
      <h2>3. 元数据</h2>
      <div className="filters">
        <label>数据包名称
          <input value={draftMeta.name} placeholder="episode_386"
            onChange={(evtChange) => setDraftMeta((meta) => ({ ...meta, name: evtChange.target.value }))} />
        </label>
        <label>设备
          <input value={draftMeta.device} placeholder="robot-01"
            onChange={(evtChange) => setDraftMeta((meta) => ({ ...meta, device: evtChange.target.value }))} />
        </label>
        <label>任务
          <input value={draftMeta.task} placeholder="capture-001"
            onChange={(evtChange) => setDraftMeta((meta) => ({ ...meta, task: evtChange.target.value }))} />
        </label>
        <label>采集时间
          <input value={draftMeta.captured_at} placeholder="2026-09-24T03:00:00Z"
            onChange={(evtChange) => setDraftMeta((meta) => ({ ...meta, captured_at: evtChange.target.value }))} />
        </label>
      </div>
      <h3>标签</h3>
      {draftMeta.tags.map((item, nIndex) => <div className="filters" key={nIndex}>
        <label>键
          <input value={item.key} placeholder="scene" aria-label={`标签键 ${nIndex + 1}`}
            onChange={(evtChange) => updateTag(nIndex, "key", evtChange.target.value)} />
        </label>
        <label>值
          <input value={item.value} placeholder="warehouse" aria-label={`标签值 ${nIndex + 1}`}
            onChange={(evtChange) => updateTag(nIndex, "value", evtChange.target.value)} />
        </label>
        <button onClick={() => setDraftMeta((meta) => ({
          ...meta, tags: meta.tags.filter((_, nAt) => nAt !== nIndex),
        }))}>删除</button>
      </div>)}
      <button onClick={() => setDraftMeta((meta) => ({ ...meta, tags: [...meta.tags, { key: "", value: "" }] }))}>
        添加标签
      </button>
    </section>

    <section className="card">
      <h2>4. 发布</h2>
      <p className="muted">发布会自动创建数据包与 v1 版本并写入清单；失败重试会复用同一组
        幂等键，不会重复建包。</p>
      {strError && <p className="error" role="alert">发布失败：{strError}</p>}
      {strStep && <p className="muted" role="status">正在{strStep}…</p>}
      <button onClick={() => void submit()} disabled={bSubmitting || vEntries.length === 0 || !bHasRaw}>
        {bSubmitting ? "发布中…" : "创建并发布数据包"}
      </button>
    </section>
  </div>;
}
