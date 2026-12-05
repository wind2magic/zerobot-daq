/**
 * 质量流程的轮询状态源。
 *
 * - 先查能力；未启用时不发 `getQuality` 请求，状态与错误一并清空。
 * - 每 5000 毫秒轮询一次；参数变化或组件卸载会让在途响应作废。
 * - 用单调递增的 generation 丢弃过期响应，避免慢请求覆盖新结果。
 */

import { useCallback, useEffect, useRef, useState } from "react";
import { ApiClient, describeApiError } from "../api/client";
import type { QualityFlow } from "../api/workflow";

/**
 * 订阅指定包/集的质量流程状态。
 *
 * - 参数变化时先清空旧状态再拉取，避免读到上一个包的流程。
 *
 * @param api 已绑定端点的客户端。
 * @param strPackage 包 ID。
 * @param nEpisode 集号。
 * @returns `bEnabled` 为 null 表示能力尚未查到；`refresh` 立即重拉；`accept` 写入
 *          外部推送的结果并使在途轮询失效。
 */
export function useQualityFlow(api: ApiClient, strPackage: string, nEpisode: number) {
  const [bEnabled, setBEnabled] = useState<boolean | null>(null);
  const [jsFlow, setJsFlow] = useState<QualityFlow | null>(null);
  const [strError, setStrError] = useState<string | null>(null);
  const nGeneration = useRef(0);
  // 客户端存进 ref：api 会随会话刷新重建，但它不是"要重拉数据"的信号。
  // 把 api 放进 refresh 的依赖会让权限刷新把这里的轮询重置并立刻重跑，
  // 403 → 刷新权限 → 新 api → 立刻重探 → 403 形成零间隔死循环（画面闪烁的成因）。
  const apiRef = useRef(api);
  apiRef.current = api;
  // 能力被服务端拒绝（403 forbidden）即视为终态：本次会话不再探测。
  // 403 表示"当前用户没有该能力"，重试不会改变结果。
  const bCapabilityDeniedRef = useRef(false);
  const refresh = useCallback(async () => {
    if (bCapabilityDeniedRef.current) return;
    // 每次拉取领一个序号；响应到达时序号已变，说明被新请求或卸载取代。
    const nCurrent = ++nGeneration.current;
    try {
      const jsCapability = await apiRef.current.qualityCapability();
      if (nCurrent !== nGeneration.current) return;
      setBEnabled(jsCapability.enabled);
      if (!jsCapability.enabled) { setJsFlow(null); setStrError(null); return; }
      const jsCurrent = await apiRef.current.getQuality(strPackage, nEpisode);
      if (nCurrent !== nGeneration.current) return;
      setJsFlow(jsCurrent); setStrError(null);
    } catch (err) {
      if (nCurrent !== nGeneration.current) return;
      // 403 是终态：记下并停轮询，不再每 5 秒重打一次被拒的接口。
      if ((err as { status?: number })?.status === 403) bCapabilityDeniedRef.current = true;
      setStrError(describeApiError(err));
    }
  }, [strPackage, nEpisode]);
  useEffect(() => {
    setBEnabled(null); setJsFlow(null); setStrError(null);
    void refresh();
    // 能力已判死时不再起轮询定时器。
    if (bCapabilityDeniedRef.current) return;
    const nTimer = window.setInterval(() => {
      if (bCapabilityDeniedRef.current) { window.clearInterval(nTimer); return; }
      void refresh();
    }, 5000);
    return () => { ++nGeneration.current; window.clearInterval(nTimer); };
  }, [refresh]);
  // 推送结果优先；同时推进 generation，避免随后的轮询把旧值写回。
  const accept = useCallback((jsNext: QualityFlow) => { ++nGeneration.current; setJsFlow(jsNext); }, []);
  return { bEnabled, jsFlow, strError, refresh, accept };
}
