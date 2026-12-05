/**
 * AI 运行外发确认的共享门控（纯 React 逻辑，不联网/不持久化）。
 *
 * 背景：确认对话框打开期间，调用方可能切换 episode、刷新 ready、换模型/端点、
 * 卸载运行入口，或用户重复点击。确认完成后必须只对“点击时看到并确认的同一 scope”
 * 调用一次下游运行入口；任何身份/就绪/回调变化都 fail closed，不发送到新 scope。
 *
 * 约定：
 * - `consent_scope_id` + `frozen_revision` 由调用方提供，必须能标识本次冻结输入；
 *   host/model/modalities/range 一并冻结并传给回调。
 * - 回调收到 `Object.freeze` 的 scope；调用方据此绑定授权，不能重新读取可变 props。
 * - 共享 hook 只调用注入的 `onAuthorizeRun`；本模块不发起请求、不保存状态。
 */

import { useEffect, useRef, useState, type ReactNode } from "react";
import { useConfirmAction, type ConfirmOptions } from "../components/ConfirmDialog";

/** 一次外发授权的最小冻结身份。 */
export interface AiConsentScope {
  consent_scope_id: string;
  frozen_revision: string;
  host: string;
  model: string;
  modalities: readonly string[];
  range: { start_us: number; end_us: number };
}

export type AiConsentReadiness<TScope extends AiConsentScope> =
  | { kind: "checking" }
  | { kind: "not_ready"; reason: string }
  | { kind: "ready"; profile: TScope };

/** 比较基础 scope 身份；调用方可追加 submission/round/digest 等字段。 */
export function sameAiConsentScope(a: AiConsentScope, b: AiConsentScope): boolean {
  return a.consent_scope_id === b.consent_scope_id &&
    a.frozen_revision === b.frozen_revision &&
    a.host === b.host &&
    a.model === b.model &&
    a.range.start_us === b.range.start_us &&
    a.range.end_us === b.range.end_us &&
    a.modalities.length === b.modalities.length &&
    a.modalities.every((value, index) => value === b.modalities[index]);
}

/** 冻结 scope；嵌套 modalities/range 也冻结，回调不能改写确认时的身份。 */
export function freezeAiConsentScope<TScope extends AiConsentScope>(
  scope: TScope,
): Readonly<TScope> {
  return Object.freeze({
    ...scope,
    modalities: Object.freeze([...scope.modalities]),
    range: Object.freeze({ ...scope.range }),
  }) as Readonly<TScope>;
}

export interface AiRunConsentInput<TScope extends AiConsentScope> {
  readiness: AiConsentReadiness<TScope>;
  onAuthorizeRun?: (scope: Readonly<TScope>) => void;
  /** 仅 idle（无其它在途状态）时允许发起确认。 */
  bIdle: boolean;
  fnBuildConfirm: (scope: Readonly<TScope>) => ConfirmOptions;
  fnSameScope: (a: Readonly<TScope>, b: Readonly<TScope>) => boolean;
  strChangedMessage?: string;
}

export interface AiRunConsentResult {
  elConfirm: ReactNode;
  bInFlight: boolean;
  consentError: string | null;
  requestConsent: () => Promise<void>;
  clearConsentError: () => void;
}

const kDefaultChangedMessage =
  "运行条件在确认期间已变化（scope/端点/模型/范围/冻结 revision/就绪状态或运行入口）；" +
  "请重新确认当前 scope。";

/**
 * 包装一次显式外发确认。
 *
 * - 重复点击/在途确认直接用 `inFlightRef` 同步拦截，不打开第二个对话框。
 * - 确认返回后重新读取最新 props；只有 scope、ready、idle 与回调身份都与点击时
 *   完全一致才调用一次 `onAuthorizeRun`，否则只显示错误并保持不发送。
 * - 卸载后不写状态、不调用回调。
 */
export function useGatedRunConsent<TScope extends AiConsentScope>(
  jsInput: AiRunConsentInput<TScope>,
): AiRunConsentResult {
  const { elConfirm, request: requestConfirm } = useConfirmAction();
  const [bInFlight, setBInFlight] = useState(false);
  const [consentError, setConsentError] = useState<string | null>(null);
  const inFlightRef = useRef(false);
  const aliveRef = useRef(true);
  const latestRef = useRef(jsInput);
  latestRef.current = jsInput;

  useEffect(() => {
    aliveRef.current = true;
    return () => {
      aliveRef.current = false;
    };
  }, []);

  const clearConsentError = () => setConsentError(null);

  const requestConsent = async (): Promise<void> => {
    if (inFlightRef.current) return;
    const jsCurrent = latestRef.current;
    if (!jsCurrent.bIdle || jsCurrent.readiness.kind !== "ready" ||
        jsCurrent.onAuthorizeRun === undefined) {
      return;
    }
    const jsCapturedScope = freezeAiConsentScope(jsCurrent.readiness.profile);
    const fnCapturedCallback = jsCurrent.onAuthorizeRun;
    inFlightRef.current = true;
    setBInFlight(true);
    setConsentError(null);
    try {
      const bConfirmed = await requestConfirm(jsCurrent.fnBuildConfirm(jsCapturedScope));
      if (!bConfirmed || !aliveRef.current) return;
      const jsNow = latestRef.current;
      const bStillCurrent = jsNow.bIdle &&
        jsNow.readiness.kind === "ready" &&
        jsNow.onAuthorizeRun === fnCapturedCallback &&
        jsNow.fnSameScope(jsNow.readiness.profile, jsCapturedScope);
      if (!bStillCurrent) {
        setConsentError(jsNow.strChangedMessage ?? kDefaultChangedMessage);
        return;
      }
      fnCapturedCallback(jsCapturedScope);
    } catch (err) {
      if (aliveRef.current) {
        setConsentError(err instanceof Error ? err.message : "无法打开运行确认。");
      }
    } finally {
      inFlightRef.current = false;
      if (aliveRef.current) setBInFlight(false);
    }
  };

  return { elConfirm, bInFlight, consentError, requestConsent, clearConsentError };
}
