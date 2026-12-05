/**
 * 审核曲线的一次读取编排：核验报告 → 报告引用 → 固定版本清单 → 实际字节 → 结构校验。
 *
 * 每个失败点返回**带标签**的结果，调用方据标签决定展示哪一种说明：
 *
 * - `legacy`：历史报告既没有引用也没有原因 → 不读任何文件（合法形态）；
 * - `none`：报告没有引用 → 不猜路径；
 * - `unavailable`：报告给了枚举内的原因；
 * - `unverified`：文件读到了但没通过共享校验（静态展示也须标"未核对"）；
 * - `failed`：引用非法、清单/字节/摘要不符、读取失败；
 * - `loaded`：四关全过，附带对齐结论（对齐与否由帧时间单独判定）。
 *
 * 报告本身也要核验：`qc_ref.report_sha256` 是身份，固定路径条目在清单里的
 * sha/size/blob_id 必须与之一致，实际字节的 SHA-256 必须相同，超过 4MiB 不读。
 */

import type { SpApiError } from "../../api/models/common";
import {
  checkFrameAlignment, defaultSha256, findCurvesEntry, parseVerifiedCurves, parseVerifiedReport,
  readCurvesRef, readQcRefReportFields, readUnavailableReason, reportPathOf,
  unavailableReasonText,
  kReportMaxBytes, validateCurvesSidecar,
  type CurvesHasher, type CurvesIdentity, type CurvesLoadResult, type ManifestEntryView,
  type QcRefReportFields, type ReportCurvesFields,
} from "./model";

/** 页面用得到的最小 API 形状：固定版本清单与 Blob 原文（含鉴权与项目绑定头）。 */
export interface CurvesReadApi {
  getVersion(packageId: string, version: number,
             signal?: AbortSignal): Promise<{ manifest?: { entries?: ManifestEntryView[] } | null }>;
  /** 原文读取：同一套项目绑定与凭据，按 `maxBytes` 截断（超出即拒绝）。 */
  getBlobBytes(blobId: string, opt: { signal?: AbortSignal; maxBytes: number }): Promise<ArrayBuffer>;
}

function describe(err: unknown): string {
  const jsErr = err as Partial<SpApiError> | null;
  if (jsErr && typeof jsErr === "object" && typeof jsErr.message === "string" && jsErr.message) {
    return jsErr.message;
  }
  return String(err);
}

/**
 * 按当前身份读取并核验本集曲线。
 *
 * @param api 固定版本清单 + 原文读取（必须带项目绑定与凭据）。
 * @param jsIdentity 当前身份快照；请求过程中身份变化由调用方中止并丢弃。
 * @param jsQcRef 流转的 `qc_ref`（报告摘要，可选文件编号）。
 * @param arrPreviewFrames 预览 `frame_timestamps_us`；缺失只影响"是否对齐"。
 * @param opt.signal 取消信号；切集/换代次时调用方中止本请求。
 * @param opt.fnHash 摘要实现，默认 hash-wasm（与上传摘要同一实现）。
 * @returns 上述标签之一。
 */
export async function loadCurvesForReview(
  api: CurvesReadApi,
  jsIdentity: CurvesIdentity,
  jsQcRef: unknown,
  arrPreviewFrames: readonly unknown[] | null | undefined,
  opt: { signal?: AbortSignal; fnHash?: CurvesHasher } = {},
): Promise<CurvesLoadResult> {
  const fnHash = opt.fnHash ?? defaultSha256;
  const jsReportRef = readQcRefReportFields(jsQcRef);
  if (typeof jsReportRef === "string") return { kind: "failed", strReason: jsReportRef };
  if (!jsIdentity.strQcPackageId || !jsIdentity.nQcVersion) {
    return { kind: "failed", strReason: "没有绑定固定的质检版本，不能读取曲线" };
  }

  // 1) 同一固定版本的清单：报告与曲线附件都按它核验，不跟随 latest。
  let arrEntries: ManifestEntryView[] | null | undefined;
  try {
    const jsVersion = await api.getVersion(jsIdentity.strQcPackageId, jsIdentity.nQcVersion, opt.signal);
    arrEntries = jsVersion?.manifest?.entries;
  } catch (err) {
    return { kind: "failed", strReason: `读取质检包清单失败：${describe(err)}` };
  }
  // 2) 报告必须就是流转声明的那一份。清单里能断定的（路径/角色/摘要/文件编号）
  //    先判完再读正文：声明与清单不符时连一个字节都不下载。
  const jsEntry = findReportEntry(arrEntries, jsIdentity.nEpisode);
  if (typeof jsEntry === "string") return { kind: "failed", strReason: jsEntry };
  const strEntryError = compareReportEntry(jsEntry, jsReportRef as QcRefReportFields);
  if (strEntryError !== null) return { kind: "failed", strReason: strEntryError };
  let reportBytes: ArrayBuffer;
  try {
    reportBytes = await api.getBlobBytes(jsEntry.blob_id, { signal: opt.signal, maxBytes: kReportMaxBytes });
  } catch (err) {
    return { kind: "failed", strReason: `读取本集报告失败：${describe(err)}` };
  }
  const jsReport = await parseVerifiedReport(
    { entries: arrEntries, bytes: reportBytes }, jsReportRef as QcRefReportFields, jsIdentity, fnHash);
  if (typeof jsReport === "string") return { kind: "failed", strReason: jsReport };
  const jsReportView = jsReport as ReportCurvesFields;

  // 3) 报告里的引用与不可用原因：两个字段各自判读，历史报告单独成支。
  const jsRef = readCurvesRef(jsReportView, jsIdentity.nEpisode);
  if (typeof jsRef === "string") return { kind: "failed", strReason: jsRef };
  const jsReason = readUnavailableReason(jsReportView);
  if (jsReason.kind === "invalid") return { kind: "failed", strReason: jsReason.detail };
  if (jsRef !== null && jsReason.kind === "value") {
    return { kind: "failed", strReason: "报告同时给出了曲线引用与不可用原因" };
  }
  if (jsRef === null) {
    if (jsReason.kind === "value") {
      return { kind: "unavailable", strReason: unavailableReasonText(jsReason.reason) };
    }
    // 两个字段都没有：历史报告，合法但没有曲线请求。
    return { kind: "legacy" };
  }

  // 4) 曲线条目：路径/sha/size/blob_id 与引用一致。
  const jsFound = findCurvesEntry(arrEntries, jsRef);
  if (typeof jsFound === "string") return { kind: "failed", strReason: jsFound };
  let bytes: ArrayBuffer;
  try {
    bytes = await api.getBlobBytes(jsFound.blob_id, { signal: opt.signal, maxBytes: jsRef.size });
  } catch (err) {
    return { kind: "failed", strReason: `读取曲线文件失败：${describe(err)}` };
  }
  const jsParsed = await parseVerifiedCurves(bytes, jsRef, fnHash);
  if (typeof jsParsed === "string") return { kind: "failed", strReason: jsParsed };

  // 5) 结构 + 报告覆盖项（与预览无关），再单独算对齐。
  const jsChecked = validateCurvesSidecar(jsParsed, jsIdentity, jsReportView);
  if (typeof jsChecked === "string") return { kind: "unverified", strReason: jsChecked };
  return {
    kind: "loaded",
    verified: {
      identity: jsIdentity,
      ref: jsRef,
      sidecar: jsChecked.sidecar,
      bGapsKnown: jsChecked.bGapsKnown,
      // 帧时间没到只是"未验证对齐"，交给 resolveAlignment 在迟到时补算。
      strAlignment: checkFrameAlignment(jsChecked.sidecar.t_us,
        Array.isArray(arrPreviewFrames) ? arrPreviewFrames : null),
    },
  };
}

/**
 * 清单条目与流转声明的一致性（不读正文）。
 *
 * @returns `null` 表示一致；否则返回不采信的原因。摘要/文件编号的判断只在
 *          真正要读取之前做一次便宜的比较，正文读取完成后再按字节复核。
 */
function compareReportEntry(
  jsEntry: ManifestEntryView, jsReportRef: QcRefReportFields,
): string | null {
  if (jsEntry.sha256 !== jsReportRef.report_sha256) return "本集报告摘要与流转声明不一致";
  if (jsReportRef.report_blob_id !== null && jsEntry.blob_id !== jsReportRef.report_blob_id) {
    return "本集报告的文件编号与流转声明不一致";
  }
  return null;
}

/** 固定版本清单里的本集报告条目（恰好一条、包内附件）。 */
function findReportEntry(
  arrEntries: ManifestEntryView[] | null | undefined, nEpisode: number,
): ManifestEntryView | string {
  if (!Array.isArray(arrEntries)) return "质检包清单缺少条目列表";
  const strPath = reportPathOf(nEpisode);
  const vHits = arrEntries.filter((jsEntry) => jsEntry?.path === strPath);
  if (vHits.length !== 1) return "固定版本清单里没有唯一的本集报告";
  const jsEntry = vHits[0];
  if (!jsEntry.blob_id) return "本集报告条目缺少文件编号";
  if (jsEntry.role !== "auxiliary") return "本集报告条目的角色不是包内附件";
  return jsEntry;
}
