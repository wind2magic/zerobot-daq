/**
 * 审核曲线的读取状态：按当前身份读取，身份一变立刻丢掉旧曲线。
 *
 * 三条硬约束：
 *
 * 1. **身份**：客户端作用域（端点/项目/用户）+ 路由（包/版本/集号）+ QC 固定版本 +
 *    `qc_ref.report_sha256`（没有它一律不读）+ 检查代次。任一项变化都换一个键。
 * 2. **同步遮蔽**：状态按身份键保存（`{ key, state }`）。当前键一旦与已存结果的键不同，
 *    本次渲染就给出 `loading`，**不会**先把上一集/上一份报告的曲线画出来再等 effect 清空。
 * 3. **先结构后对齐**：侧车与报告覆盖项的结构校验与预览帧时间无关；帧时间没到时先给出
 *    `unavailable`（静态展示、不画游标），帧时间迟到时只重算对齐这一步。
 *
 * 只用 `useState` / `useEffect`：与仓库既有的工作台一致，node 下的组件桩能直接跑。
 */

import { useEffect, useRef, useState } from "react";
import type { ApiClient } from "../../api/client";
import { loadCurvesForReview } from "./load";
import {
  identityKey, isStaleCurvesResult, readQcRefReportFields, resolveAlignment,
  type CurvesIdentity, type VerifiedCurves,
} from "./model";

/** 主线身份（项目由客户端作用域承担，这里给包 / 版本 / 集号）。 */
export interface CurvesRouteIdentity {
  strPackageId: string;
  nVersion: number;
  nEpisode: number;
}

/** 流转里与曲线相关的部分：QC 固定版本、报告身份与检查代次。 */
export interface CurvesFlowInput {
  bSchema2: boolean;
  jsQcRef: unknown;
  nGeneration: number | null;
  strQcPackageId: string;
  nQcVersion: number;
}

export type CurvesState =
  | { kind: "hidden" }
  | { kind: "loading" }
  | { kind: "none" }
  | { kind: "legacy" }
  | { kind: "unavailable"; strReason: string }
  | { kind: "unverified"; strReason: string }
  | { kind: "failed"; strReason: string }
  | { kind: "loaded"; verified: VerifiedCurves };

/** 稳定的"隐藏"结论对象：同一引用，避免每次渲染都换 state 依赖。 */
const kStateHidden: CurvesState = { kind: "hidden" };

/**
 * 拦截原因 → 稳定的结论对象。
 *
 * 同一条原因永远返回同一个引用：调用方把它放进 state/依赖时不会因为
 * "每次渲染都是新对象"而反复触发更新。
 */
const mBlockedStates = new Map<string, CurvesState>();
function blockedStateOf(strReason: string): CurvesState {
  let jsState = mBlockedStates.get(strReason);
  if (jsState === undefined) {
    jsState = { kind: "failed", strReason };
    mBlockedStates.set(strReason, jsState);
  }
  return jsState;
}

/** 按身份键保存的状态：键不同就一律视为没有结果。 */
interface KeyedCurvesState {
  strKey: string;
  /** 键内结果；`null` 表示这个键还没有结论（加载中）。 */
  jsResult: CurvesState | null;
}

/**
 * 从流转与路由拼出同一次读取的全部身份。
 *
 * @returns `strKey`（含作用域）与可用性说明；`strBlocked` 非空时根本不读。
 */
export function curvesIdentityOf(
  strScope: string, jsRoute: CurvesRouteIdentity, jsFlow: CurvesFlowInput,
): { strKey: string; jsIdentity: CurvesIdentity; strBlocked: string | null } {
  const jsReportRef = readQcRefReportFields(jsFlow.jsQcRef);
  const strDigest = typeof jsReportRef === "string" ? null : jsReportRef.report_sha256;
  const jsIdentity: CurvesIdentity = {
    strPackageId: jsRoute.strPackageId,
    nVersion: jsRoute.nVersion,
    nEpisode: jsRoute.nEpisode,
    strQcPackageId: jsFlow.strQcPackageId,
    nQcVersion: jsFlow.nQcVersion,
    strReportSha256: strDigest,
    nGeneration: typeof jsFlow.nGeneration === "number" ? jsFlow.nGeneration : null,
  };
  let strBlocked: string | null = null;
  if (!jsFlow.bSchema2) strBlocked = "hidden";
  else if (!jsFlow.strQcPackageId || !jsFlow.nQcVersion) strBlocked = "没有绑定固定的质检版本";
  // schema=2 但流转没绑定报告摘要：不能读——同一包/集换报告时无从发现。
  else if (typeof jsReportRef === "string") strBlocked = jsReportRef;
  // 被拦下时仍给出一个稳定键：同一身份下不会反复重读。
  const strKey = `${strScope}|${identityKey(jsIdentity)}`;
  return { strKey, jsIdentity, strBlocked };
}

/**
 * 读取本集曲线。
 *
 * @param api 客户端（固定版本清单 + 原文读取）。
 * @param strScope 客户端作用域（端点/项目/用户）；变化即视为换了身份。
 * @param jsRoute 路由身份（包 / 版本 / 集号）。
 * @param jsFlow 当前流转的曲线输入。
 * @param arrPreviewFrames 预览 `frame_timestamps_us`；`null` 表示还没读到。
 * @returns 与**当前身份**匹配的状态；键一变立即是 `loading`。
 */
export function useReviewCurves(
  api: ApiClient,
  strScope: string,
  jsRoute: CurvesRouteIdentity,
  jsFlow: CurvesFlowInput,
  arrPreviewFrames: readonly number[] | null,
): CurvesState {
  const { strKey, jsIdentity, strBlocked } = curvesIdentityOf(strScope, jsRoute, jsFlow);
  // 被拦下时**渲染期**就给出结论，effect 不再 setState：
  // 旧实现把每次渲染新建的 blocked 状态对象放进 effect 依赖，effect 里又 setState，
  // 于是 `setState → 重渲染 → 新对象 → effect 再跑` 无限循环（schema=2 但缺 qc_ref
  // 或固定版本时整页卡死）。结论对象现在按"拦下原因"缓存，引用稳定。
  const jsBlockedState: CurvesState | null = strBlocked === null ? null
    : strBlocked === "hidden" ? kStateHidden : blockedStateOf(strBlocked);
  // 首次渲染就把"被拦下"的结论写进 state：否则会先闪一帧 `loading` 再变 `failed`
  // （mount 期状态种类抖动，界面上表现为"正在读取…"一闪）。
  const [jsKeyed, setJsKeyed] = useState<KeyedCurvesState>(() => ({
    strKey, jsResult: jsBlockedState,
  }));
  // 键在渲染期写进 ref：异步回调只与"最新一次渲染的键"比较，不和自己的闭包比。
  const strKeyRef = useRef(strKey);
  strKeyRef.current = strKey;

  // 当前键的结论（渲染期计算）：被拦下的键直接是结论，不走 effect。
  const jsCurrent = jsKeyed.strKey === strKey ? jsKeyed.jsResult : null;

  useEffect(() => {
    // 被拦下时不读任何东西、也不 setState：结论已在渲染期给出。
    // 提前返回即"无净化动作"，effect 也不会因 blocked 的引用变化而重跑
    //（blocked 不在依赖里，只由渲染期决定输出）。
    if (strBlocked !== null) return;
    const controller = new AbortController();
    const strStarted = strKey;
    let bAlive = true;
    const fnStale = () => !bAlive || controller.signal.aborted
      || isStaleCurvesResult(strStarted, strKeyRef.current);
    // 换键先立结论：该键此前没有结果，本次读取一律从"加载中"开始。
    setJsKeyed({ strKey, jsResult: null });
    void loadCurvesForReview(api, jsIdentity, jsFlow.jsQcRef,
      Array.isArray(arrPreviewFrames) ? arrPreviewFrames : null, { signal: controller.signal })
      .then((jsResult) => {
        if (fnStale()) return;
        if (jsResult.kind === "loaded") setJsKeyed({ strKey, jsResult: { kind: "loaded", verified: jsResult.verified } });
        else if (jsResult.kind === "none" || jsResult.kind === "legacy") {
          setJsKeyed({ strKey, jsResult: { kind: jsResult.kind } });
        } else setJsKeyed({ strKey, jsResult: { kind: jsResult.kind, strReason: jsResult.strReason } });
      })
      .catch((err) => {
        if (fnStale()) return;
        setJsKeyed({ strKey, jsResult: { kind: "failed", strReason: `读取曲线失败：${String(err)}` } });
      });
    return () => { bAlive = false; controller.abort(); };
    // 身份通过键参与依赖；jsIdentity/jsFlow 的字段已进键。
    // `jsBlockedState` 不在依赖里：拦下时 effect 本就不做事，它只由渲染期决定输出。
    // eslint-disable-next-line react-hooks/exhaustive-deps
  }, [api, strBlocked, strKey]);

  // 帧时间迟到时只重算对齐（不重读文件、不重新请求）。对齐结果按身份键一并保存，
  // 换集/换报告后自然失效，不会把上一份的对齐结论带过来。
  const [jsAligned, setJsAligned] = useState<{ strKey: string; verified: VerifiedCurves } | null>(null);
  const jsVerified = jsAligned !== null && jsAligned.strKey === strKey
    ? jsAligned.verified : (jsCurrent?.kind === "loaded" ? jsCurrent.verified : null);
  useEffect(() => {
    if (jsKeyed.strKey !== strKey || jsCurrent?.kind !== "loaded") return;
    if (!Array.isArray(arrPreviewFrames)) return;
    const jsNext = resolveAlignment(jsCurrent.verified, arrPreviewFrames);
    if (jsNext === jsCurrent.verified) return;
    if (isStaleCurvesResult(strKey, strKeyRef.current)) return;
    setJsAligned({ strKey, verified: jsNext });
    // 只依赖帧时间与当前结果：身份变化走主读取 effect。
    // eslint-disable-next-line react-hooks/exhaustive-deps
  }, [strKey, arrPreviewFrames, jsCurrent]);

  if (jsBlockedState !== null) return jsBlockedState;
  // 键不匹配或本键还没有结论（刚换集/换报告，effect 还没跑）：同步给出加载态，
  // 上一集/上一份报告的曲线一帧都不会画出来。
  if (jsCurrent === null) return { kind: "loading" };
  if (jsCurrent.kind === "loaded" && jsVerified !== null) {
    return { kind: "loaded", verified: jsVerified };
  }
  return jsCurrent;
}
