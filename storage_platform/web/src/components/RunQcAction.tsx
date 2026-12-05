/**
 * 运行自动化质检任务（converter: lerobot-event-qc）。
 *
 * - 流程：提交 → 每 3s 轮询单任务 → 终态后失效 QC 发现缓存并通知上层重读。
 * - 幂等：ApiClient 的 createConversion 未显式给键时按请求体生成稳定键，
 *   同一包/版本/转换器重复点击只命中同一个任务。
 * - 已有任务（失败/取消/完成）后再点是新意图，必须换一次性键，否则重放只拿回旧任务。
 * - 前置闸门由服务端校验（输入必须是 HDF5 内转产生的标准化 LeRobot 版本）；
 *   被拒时原样显示服务端原因（422 qc_not_standardized），不静默失败。
 */

import { useCallback, useEffect, useState } from "react";
import { ApiClient, describeApiError } from "../api/client";
import { invalidateQcDiscovery } from "../annotation/qcDiscovery";

const kTerminalStates = new Set(["SUCCEEDED", "FAILED", "CANCELED"]);

/**
 * 任务状态的中文文案。
 *
 * @param strState 服务端任务状态。
 * @returns 已知状态的中文名；未知状态原样返回。
 */
function strStateLabel(strState: string): string {
  return ({
    QUEUED: "排队中",
    RUNNING: "运行中",
    SUCCEEDED: "已完成",
    FAILED: "失败",
    CANCELED: "已取消",
  } as Record<string, string>)[strState] ?? strState;
}

/**
 * 质检触发条：一个按钮 + 任务状态。
 *
 * Props 要点：
 * - api：当前项目作用域的客户端，同时用于失效该作用域的 QC 发现缓存。
 * - packageId / version：被质检的源包与固定输入版本。
 * - onFinished：质检完成或手动刷新后由上层重读结果，可为空。
 */
export function RunQcAction({
  api,
  packageId,
  version,
  onFinished,
}: {
  api: ApiClient;
  packageId: string;
  version: number;
  onFinished?: () => void;
}) {
  const [optTask, setOptTask] = useState<
    { strId: string; strState: string; strError: string | null } | null
  >(null);
  const [bSubmitting, setBSubmitting] = useState(false);
  const [strNote, setStrNote] = useState<string | null>(null);
  const bRunning = optTask !== null && !kTerminalStates.has(optTask.strState);

  const fnRefresh = useCallback(() => {
    invalidateQcDiscovery(api.scopeId);
    onFinished?.();
  }, [api.scopeId, onFinished]);

  const fnRun = async () => {
    setBSubmitting(true);
    setStrNote(null);
    try {
      // 首次提交用稳定键：请求体相同即同一个键，双击与网络重试不会堆出多个任务。
      // 已有任务后再点是一次新意图，必须换一次性键，否则幂等重放只拿回旧任务。
      // 与转换中心"重新转换"同一口径。
      const strRetryKey = optTask === null
        ? undefined
        : `web-qc-retry-${optTask.strId}-${Date.now().toString(36)}-${Math.random().toString(36).slice(2)}`;
      const task = await api.createConversion({
        source_package_id: packageId,
        source_version: version,
        converter: "lerobot-event-qc",
        parameters: {},
      }, strRetryKey);
      setOptTask({
        strId: task.task_id,
        strState: task.state,
        strError: task.error ?? null,
      });
      if (kTerminalStates.has(task.state)) {
        if (task.state === "SUCCEEDED") {
          setStrNote("质检已完成，正在刷新结果…");
          fnRefresh();
        } else {
          setStrNote(task.error ?? "质检任务未成功。");
        }
      } else {
        setStrNote("质检任务已提交，完成后会自动刷新结果（Worker 运行需要一些时间）。");
      }
    } catch (e) {
      setStrNote(describeApiError(e));
    } finally {
      setBSubmitting(false);
    }
  };

  // 轮询任务状态：终态即停；SUCCEEDED 时失效发现缓存并通知上层重读。
  useEffect(() => {
    if (optTask === null || kTerminalStates.has(optTask.strState)) return;
    const strId = optTask.strId;
    const timer = window.setInterval(() => {
      void (async () => {
        try {
          const task = await api.getConversion(strId);
          setOptTask((cur) =>
            cur === null || cur.strId !== strId
              ? cur
              : { strId, strState: task.state, strError: task.error ?? null });
          if (kTerminalStates.has(task.state)) {
            if (task.state === "SUCCEEDED") {
              setStrNote("质检已完成，正在刷新结果…");
              fnRefresh();
            } else {
              setStrNote(task.error ?? "质检任务未成功。");
            }
          }
        } catch {
          /* 轮询抖动：下一次再试，失败不改变"运行中"的如实状态 */
        }
      })();
    }, 3000);
    return () => window.clearInterval(timer);
  }, [optTask, api, fnRefresh]);

  return (
    <>
      <div className="row">
        <button
          className="primary"
          disabled={bSubmitting || bRunning}
          onClick={() => void fnRun()}
        >
          {bSubmitting ? "提交中…" : bRunning ? "质检运行中…" : "运行质检"}
        </button>
        <button onClick={fnRefresh} disabled={bRunning}>
          刷新结果
        </button>
        {optTask !== null && (
          <span className="muted small" role="status" aria-live="polite">
            任务 {optTask.strId.slice(0, 8)} · {strStateLabel(optTask.strState)}
            {optTask.strError ? `（${optTask.strError}）` : ""}
          </span>
        )}
      </div>
      {strNote !== null && (
        <p className="muted small" role="status">{strNote}</p>
      )}
    </>
  );
}
