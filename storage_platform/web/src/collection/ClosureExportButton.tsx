/**
 * 历史结项证据导出按钮（懒加载）。
 *
 * `GET /v1/collection-tasks/{id}/closures/{closure_id}/export` 是只读 JSON 下载；
 * 这里只负责触发与错误提示，不改变任务状态，也不表示设备停止。
 */

import { useRef, useState } from "react";
import { ApiClient, describeApiError, SpApiError } from "../api/client";
import { isClosureId } from "./revisions";
import { CollectionTaskApi } from "./taskApi";
import styles from "../pages/collectionTask.module.css";

function describeFailure(err: unknown): string {
  if (err instanceof SpApiError) return `${err.status} ${err.code}：${err.message}`;
  return describeApiError(err);
}

/** 下载服务端导出的 JSON；只做序列化，不改变内容。 */
function downloadJson(jsValue: unknown, strFileName: string) {
  const strText = `${JSON.stringify(jsValue, null, 2)}\n`;
  const blob = new Blob([strText], { type: "application/json;charset=utf-8" });
  const strUrl = URL.createObjectURL(blob);
  const elLink = document.createElement("a");
  elLink.href = strUrl;
  elLink.download = strFileName;
  document.body.appendChild(elLink);
  elLink.click();
  elLink.remove();
  window.setTimeout(() => URL.revokeObjectURL(strUrl), 0);
}

export interface ClosureExportButtonProps {
  api: ApiClient;
  strTaskId: string;
  strClosureId: string;
}

/** 单个结项记录的 JSON 导出；closure_id 形状非法时不提供按钮。 */
export function ClosureExportButton({ api, strTaskId, strClosureId }: ClosureExportButtonProps) {
  const [bBusy, setBBusy] = useState(false);
  const [strError, setStrError] = useState<string | null>(null);
  const bBusyRef = useRef(false);
  if (!isClosureId(strClosureId)) return null;

  const exportOne = async () => {
    if (bBusyRef.current) return;
    bBusyRef.current = true;
    setBBusy(true);
    setStrError(null);
    try {
      const jsRaw = await new CollectionTaskApi(api).exportClosure(strTaskId, strClosureId);
      downloadJson(jsRaw, `collection-task-${strTaskId}-closure-${strClosureId}.json`);
    } catch (err) {
      setStrError(describeFailure(err));
    } finally {
      bBusyRef.current = false;
      setBBusy(false);
    }
  };

  return (
    <span className={styles.revisionExport}>
      <button type="button" disabled={bBusy} onClick={() => void exportOne()}>
        {bBusy ? "导出中…" : "导出结项 JSON"}
      </button>
      {strError !== null && <span className={styles.fieldError} role="alert">{strError}</span>}
    </span>
  );
}

export default ClosureExportButton;
