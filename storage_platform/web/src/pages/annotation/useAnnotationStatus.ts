/**
 * 标注能力与准备状态的取数 Hook。
 *
 * - 切换包或版本时先清空状态，避免新请求未返回时沿用旧数据渲染。
 * - 用递增序号丢弃过期响应，旧请求不得覆盖当前工作台。
 * - 准备状态处于 QUEUED / RUNNING 时每 3000 毫秒轮询，到终态停止。
 */

import { useCallback, useEffect, useRef, useState } from "react";

import { AnnotationStatus, SpApiError } from "../../api/client";

/**
 * 订阅指定包/版本的标注能力状态。
 *
 * - 加载失败时只写错误文案，不抛异常；410 单独提示版本已删除。
 *
 * @param api 只需提供 `getAnnotationStatus`。
 * @param packageId 包 ID。
 * @param version 版本号。
 * @returns 当前状态、错误文案、状态写入器、重载函数与 READY 标志。
 */
export function useAnnotationStatus(
  api: {
    getAnnotationStatus: (packageId: string, version: number) => Promise<AnnotationStatus>;
  },
  packageId: string,
  version: number,
) {
  const [status, setStatus] = useState<AnnotationStatus | null>(null);
  const [error, setError] = useState<string | null>(null);
  // 状态请求代际：切换包/版本或轮询时，旧响应不得覆盖当前工作台。
  const statusSeqRef = useRef(0);

  const loadStatus = useCallback(async () => {
    const nSeq = ++statusSeqRef.current;
    try {
      const next = await api.getAnnotationStatus(packageId, version);
      if (nSeq !== statusSeqRef.current) return null;
      setStatus(next);
      setError(null);
      return next;
    } catch (e) {
      if (nSeq !== statusSeqRef.current) return null;
      setError(
        e instanceof SpApiError
          ? e.status === 410
            ? "指定版本已删除"
            : `${e.status} ${e.code}: ${e.message}`
          : String(e),
      );
      return null;
    }
  }, [api, packageId, version]);

  useEffect(() => {
    void loadStatus();
  }, [loadStatus]);

  useEffect(() => {
    // 先清掉上一包/版本的能力，避免新请求未返回时沿用旧数据渲染。
    setStatus(null);
  }, [api, packageId, version]);

  // 准备进行中/失败后重试：轮询状态直到终态（§3.1 状态机）。
  useEffect(() => {
    const strPrep = status?.preparation?.state;
    if (strPrep !== "QUEUED" && strPrep !== "RUNNING") return;
    const timer = setInterval(() => void loadStatus(), 3000);
    return () => clearInterval(timer);
  }, [loadStatus, status?.preparation?.state]);

  const bReady = status?.preparation?.state === "READY";
  return { status, error, setError, loadStatus, bReady };
}
