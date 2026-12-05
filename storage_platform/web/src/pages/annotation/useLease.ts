/**
 * 编辑租约的领取、续租与降级。
 *
 * - 有效 TTL 取服务端 `lease_remaining_ms` 减 RTT，按单调时钟排期，不读本机墙钟。
 * - 旧服务端无该字段时固定 10s 续租，是否过期以 409 判定。
 * - 令牌只存内存并绑定 episode：切集后旧令牌失效，必须重新领取。
 * - 瞬时续租失败只提示，保留令牌与本地编辑；409 或节点被移出集群时转入只读。
 * - 规则见 docs/lerobot-annotation-design.md §4.2/§8.1。
 */

import { useCallback, useEffect, useRef, useState } from "react";

import {
  AnnotationClaim,
  AnnotationRenewResult,
  SpApiError,
  isNodeNotMemberFailure,
  kNodeNotMemberNotice,
} from "../../api/client";
import {
  kLegacyRenewIntervalMs,
  leaseDeadlines,
  leaseTick,
  parseLeaseRemaining,
  planLeaseRenewal,
  type LeaseDeadlines,
} from "../../annotation/model";

interface LeaseApi {
  claimAnnotation: (packageId: string, episode: number, strPurpose?: "annotation" | "review") => Promise<AnnotationClaim>;
  renewAnnotationLease: (
    packageId: string,
    episode: number,
    leaseToken: string,
  ) => Promise<AnnotationRenewResult>;
}

export interface LeaseDeps {
  purpose?: "annotation" | "review";
  fnHasPending: () => boolean;
  // 放弃未保存草稿前必须让用户明确确认；返回 false 表示取消重领。
  fnConfirmDiscard: () => boolean | Promise<boolean>;
  // 成功领取后由工作台重置编辑会话（事件/草稿/撤销栈/选中项等）。
  fnApplyClaim: (claim: AnnotationClaim) => void;
  fnConfirmCancelNote: () => string;
  fnSetNote: (strNote: string | null) => void;
  fnSetBusy: (bBusy: boolean) => void;
  // 提交进行中或导航冻结：拒绝重新领取（同 tick 的同步判据）。
  fnBlocked: () => boolean;
  fnOnNewLease: () => void;
}

/**
 * 维护当前 episode 的编辑租约。
 *
 * @param api 领取与续租接口。
 * @param packageId 包 ID。
 * @param episode 当前集号；变化时丢弃旧令牌。
 * @param deps 工作台回调：待提交草稿判据、丢弃确认、领取成功后的会话重置、忙态与冻结判据。
 * @returns 令牌、租约归属集号、到期时间、只读原因、续租提示与领取/清除函数。
 */
export function useLease(
  api: LeaseApi,
  packageId: string,
  episode: number,
  deps: LeaseDeps,
) {
  // 令牌只在内存；到期时间用于界面提示。leaseEpisode 记录令牌归属的 episode——
  // 切换 episode 后旧令牌立即失效，必须重新领取，不能拿它写新一集。
  const [leaseToken, setLeaseToken] = useState<string | null>(null);
  const [leaseEpisode, setLeaseEpisode] = useState<number | null>(null);
  const [leaseExpiresAt, setLeaseExpiresAt] = useState<string | null>(null);
  const [readOnlyReason, setReadOnlyReason] = useState<string | null>(null);
  // 续租节奏由服务端剩余租约（lease_remaining_ms 减 RTT）与单调时钟决定（§8.1）：
  // - 新服务端：每次成功响应后用重算的单调截止安排 TTL/3 续租，上限 30s。
  // - 旧服务端（无字段）：固定 10s 兼容，不从 expires_at 与本机墙钟推 TTL。
  // renewDeadlinesRef 存单调截止，state 只用于展示；bExactLease 为真才显示精确剩余。
  const renewDeadlinesRef = useRef<LeaseDeadlines>({
    nRenewAtMs: Number.POSITIVE_INFINITY, nExpireAtMs: Number.POSITIVE_INFINITY });
  // 续租间隔另存 ref：续租 effect 从 ref 读取，避免把 state 计入依赖导致每次间隔变化
  // 都重建定时器、作废在途响应。state 只用于展示。
  const renewIntervalRef = useRef(kLegacyRenewIntervalMs);
  const [renewIntervalMs, setRenewIntervalMs] = useState(kLegacyRenewIntervalMs);
  const [bExactLease, setBExactLease] = useState(false);
  // 剩余秒数只用于展示：续租成功只改 ref，界面会停在旧秒数，因此用 state 加 1s tick
  // 驱动；null 表示不可展示（无租约，或旧服务端没有剩余字段）。
  const [optLeaseRemainSec, setLeaseRemainSec] = useState<number | null>(null);
  // §7：续租瞬时失败（网络/服务端抖动）只提示，不清令牌、不丢本地未保存编辑。
  const [leaseWarning, setLeaseWarning] = useState<string | null>(null);
  const [holder, setHolder] = useState<{ display_name?: string; expires_at?: string } | null>(null);
  // 回调集合每次渲染都会重建；用 ref 取最新值，避免把对象计入依赖导致续租定时器被反复重建。
  const depsRef = useRef(deps);
  depsRef.current = deps;
  const claimLockRef = useRef(false);
  const scopeRef = useRef({ packageId, episode, api });
  if (scopeRef.current.packageId !== packageId || scopeRef.current.episode !== episode || scopeRef.current.api !== api) {
    scopeRef.current = { packageId, episode, api };
  }

  useEffect(() => () => { scopeRef.current = { ...scopeRef.current }; }, []);

  const bHasLease = leaseToken !== null && leaseEpisode === episode;

  // 应用一次成功的 claim/renew 计划：把单调截止与续租间隔落到 ref/state（§8.1）。
  const applyLeasePlan = useCallback(
    (jsRemaining: ReturnType<typeof parseLeaseRemaining>, nRttMs: number) => {
      const plan = planLeaseRenewal(jsRemaining, nRttMs);
      const deadlines = leaseDeadlines(performance.now(), plan);
      renewDeadlinesRef.current = deadlines;
      renewIntervalRef.current = plan.nIntervalMs;
      setRenewIntervalMs(plan.nIntervalMs);
      setBExactLease(plan.bExact);
      return plan;
    },
    [],
  );

  // 清空令牌与展示状态。传 strReason 时同时转入只读并展示原因。
  const clearLease = useCallback((strReason?: string) => {
    setLeaseToken(null);
    setLeaseEpisode(null);
    setLeaseExpiresAt(null);
    setLeaseWarning(null);
    setLeaseRemainSec(null);
    setBExactLease(false);
    renewDeadlinesRef.current = {
      nRenewAtMs: Number.POSITIVE_INFINITY, nExpireAtMs: Number.POSITIVE_INFINITY };
    renewIntervalRef.current = kLegacyRenewIntervalMs;
    setRenewIntervalMs(kLegacyRenewIntervalMs);
    if (strReason !== undefined) {
      setReadOnlyReason(strReason);
    }
  }, []);

  // 切换 episode/版本：丢弃旧令牌与单调截止。旧令牌绝不能带到新一集。
  useEffect(() => {
    setLeaseToken(null);
    setLeaseEpisode(null);
    setLeaseExpiresAt(null);
    setLeaseWarning(null);
    setLeaseRemainSec(null);
    setBExactLease(false);
    renewDeadlinesRef.current = {
      nRenewAtMs: Number.POSITIVE_INFINITY, nExpireAtMs: Number.POSITIVE_INFINITY };
    renewIntervalRef.current = kLegacyRenewIntervalMs;
    setRenewIntervalMs(kLegacyRenewIntervalMs);
  }, [packageId, episode]);

  const doClaim = useCallback(async () => {
    const d = depsRef.current;
    if (bHasLease) return; // 已持有当前集编辑权时不重复领取，重领会轮换令牌
    // 提交在途或导航冻结期间不得重新领取：重领会 reset 掉 pending 与租约，使在途提交的
    // revision 失效。同步判据，能拦住同一 tick 的调用。
    if (d.fnBlocked() || claimLockRef.current) return;
    claimLockRef.current = true;
    const scope = scopeRef.current;
    try {
    // 放弃未保存草稿前必须让用户明确确认：草稿冲突（409）后本地仍留着未保存编辑，
    // 此时重领会 reset 掉 pending 并用服务端旧草稿覆盖页面，不确认就是静默丢弃。
    if (d.fnHasPending()) {
      if (!await d.fnConfirmDiscard()) {
        d.fnSetNote(d.fnConfirmCancelNote());
        return;
      }
    }
    if (scopeRef.current !== scope || depsRef.current.fnBlocked()) return;
    d.fnSetBusy(true);
    d.fnSetNote(null);
    setReadOnlyReason(null);
    setHolder(null);
    // RTT 用 performance.now（单调）测量：从请求发出到收到响应。剩余租约保守取
    // remaining-RTT，避免把网络往返当成仍有编辑权（§8.1）。
    const tpSent = performance.now();
    try {
      const claim = await api.claimAnnotation(packageId, episode, deps.purpose);
      if (scopeRef.current !== scope) return;
      const nRtt = performance.now() - tpSent;
      setLeaseToken(claim.lease_token);
      setLeaseEpisode(episode);
      setLeaseExpiresAt(claim.expires_at);
      d.fnOnNewLease();
      // 按服务端 lease_remaining_ms 规划续租：字段缺失视为旧服务端，固定 10s；字段存在
      // 但非法是协议错误，抛出而不降级（§8.1）。
      applyLeasePlan(parseLeaseRemaining(claim), nRtt);
      setLeaseWarning(null);
      d.fnApplyClaim(claim);
    } catch (e) {
      if (scopeRef.current !== scope) return;
      if (e instanceof SpApiError && e.code === "lease_conflict") {
        const h = (e.details?.holder ?? {}) as { display_name?: string; expires_at?: string };
        setHolder(h);
        setReadOnlyReason(
          `该 episode 已被 ${h.display_name ?? "其他用户"} 领取` +
            (h.expires_at ? `（租约至 ${h.expires_at}）` : "") +
            "。你可以在租约到期后重新领取。",
        );
      } else {
        d.fnSetNote(`领取失败：${e instanceof Error ? e.message : String(e)}`);
      }
    } finally {
      d.fnSetBusy(false);
    }
    } finally {
      claimLockRef.current = false;
    }
  }, [api, applyLeasePlan, bHasLease, episode, packageId]);

  // 续租按单调截止安排，不用 setInterval 固定周期：后台标签页的定时器会被节流或停摆，
  // 固定周期在唤醒后要么漏续租，要么补跑积压定时器形成风暴。这里用 setTimeout 递归，
  // 每次成功响应后用剩余减 RTT 重算截止，再排下一次。
  // - 剩余减 RTT ≤ 0：视为已到期，停止编辑并提示重领，不每秒循环。
  // - 旧服务端（无 lease_remaining_ms）：固定 10s，靠 409 判定过期。
  // - 409：租约丢失（过期或被接管），转只读；其它失败保留令牌与本地编辑，限频重试。
  // - 后台唤醒（visibilitychange）先核验单调截止，到点只续租一次，不补跑积压。
  useEffect(() => {
    if (!bHasLease || leaseToken === null) return;
    let alive = true;
    let hTimer: number | null = null;
    const strLease = leaseToken;
    const schedule = (nDelayMs: number) => {
      if (hTimer !== null) window.clearTimeout(hTimer);
      hTimer = window.setTimeout(() => void renew(), Math.max(0, nDelayMs));
    };
    const renew = async (): Promise<void> => {
      if (!alive) return;
      // 后台唤醒/迟到触发：先核验单调截止，逾期的租约不再续租，直接转只读。
      const tick = leaseTick(performance.now(), renewDeadlinesRef.current);
      if (tick === "expired") {
        clearLease("租约已到期，未能及时续租。草稿仍保留在本地；重新领取后可继续编辑。");
        return;
      }
      const tpSent = performance.now();
      try {
        const res = await api.renewAnnotationLease(packageId, episode, strLease);
        if (!alive) return;
        const nRtt = performance.now() - tpSent;
        setLeaseExpiresAt(res.expires_at);
        const plan = applyLeasePlan(parseLeaseRemaining(res), nRtt);
        setLeaseWarning(null);
        // 下一次只按新的单调截止排一次，不补跑期间错过的周期。
        schedule(plan.nIntervalMs);
      } catch (e) {
        if (!alive) return;
        if (e instanceof SpApiError && e.status === 409) {
          clearLease("租约已丢失（可能过期或被其他用户接管）。请重新领取。");
          return;
        }
        if (isNodeNotMemberFailure(e)) {
          // 终态：本节点已被移出集群成员，续租不会成功。继续排程只会无限重试同一个 5xx，
          // 因此停止自动续租并给出可读提示；本地编辑与令牌保留，节点重新加入后可继续。
          setLeaseWarning(kNodeNotMemberNotice);
          return;
        }
        setLeaseWarning("续租失败（网络或服务端瞬时故障），已保留本地编辑，将自动重试。");
        // 瞬时失败：仍按当前间隔限频重试，避免密集请求风暴。
        schedule(renewIntervalRef.current);
      }
    };
    // 首次按当前间隔排程（领取时已把截止设为 now+interval）。
    schedule(renewIntervalRef.current);
    // 后台唤醒：立即核验一次（到点就续租一次或停止），不等待自然到期。
    const onVisible = () => {
      if (document.visibilityState === "visible") {
        const tick = leaseTick(performance.now(), renewDeadlinesRef.current);
        if (tick !== "idle") void renew();
      }
    };
    document.addEventListener("visibilitychange", onVisible);
    return () => {
      alive = false;
      if (hTimer !== null) window.clearTimeout(hTimer);
      document.removeEventListener("visibilitychange", onVisible);
    };
  }, [api, applyLeasePlan, bHasLease, clearLease, episode, leaseToken, packageId]);

  // 剩余秒数的展示刷新（1s tick）：续租只改 ref 的单调截止，渲染期读 ref 不触发重渲染，
  // 秒数会冻住。这里只驱动展示，不参与续租调度。
  useEffect(() => {
    if (!bHasLease || !bExactLease) {
      setLeaseRemainSec(null);
      return;
    }
    const tick = () => {
      const nExpireAt = renewDeadlinesRef.current.nExpireAtMs;
      setLeaseRemainSec(Number.isFinite(nExpireAt)
        ? Math.max(0, Math.ceil((nExpireAt - performance.now()) / 1000))
        : null);
    };
    tick();
    const hTimer = window.setInterval(tick, 1000);
    return () => window.clearInterval(hTimer);
  }, [bHasLease, bExactLease]);

  return {
    leaseToken,
    leaseEpisode,
    leaseExpiresAt,
    bHasLease,
    readOnlyReason,
    setReadOnlyReason,
    holder,
    setHolder,
    leaseWarning,
    optLeaseRemainSec,
    renewIntervalMs,
    bExactLease,
    doClaim,
    clearLease,
  };
}
