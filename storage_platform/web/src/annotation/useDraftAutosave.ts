/**
 * 草稿自动保存（docs/lerobot-annotation-design.md §4.2、§7）。
 *
 * - 停止编辑约 800ms 后保存；持续编辑时每 5s 强制保存一次，避免整段改动只留在内存。
 * - 提交前必须等待最后一次保存确认；保存失败则拒绝提交。
 * - 网络断开时保留内存中的待保存事件并允许手动重试。
 * - 离开页面前提示未确认保存；失败、编辑中、保存中三种状态都算未确认。
 * - 草稿 PUT 带 expected_revision，服务端原子比较后递增；修订号不符返回
 *   draft_conflict，租约失效返回 lease_conflict，两者都是 409 但处置不同。
 */

import { useCallback, useEffect, useRef, useState } from "react";
import type { AnnotationEpisodeRecord, AnnotationEvent } from "../api/client";
import { SpApiError } from "../api/client";

// 保存状态机（§7 要求界面区分这些状态）。
export type SaveState =
  | "idle" // 无待保存改动
  | "dirty" // 有改动，等待防抖到期
  | "saving"
  | "saved"
  | "failed"; // 保存失败（网络/冲突），保留待保存内容

// 一次保存的完整草稿（§11.1）：事件列表 + episode 记录（instruction/outcome/failures）。
export interface DraftPayload {
  events: AnnotationEvent[];
  episode: AnnotationEpisodeRecord | null;
}

const kDebounceMs = 800;
// 周期兜底：拖动区间时每个 pointermove 都 markDirty，防抖被不断重置，保存可能永不发生。
// 距上次"标记待保存"超过该上限就强制保存一次：防抖负责停手后快存，上限负责别拖太久。
const kMaxDirtyMs = 5000;
// 周期检查间隔：保证上限到期后尽快触发，而不依赖下一次编辑。
const kMaxDirtyCheckMs = 1000;

export interface DraftSaver {
  state: SaveState;
  error: string | null;
  revision: number;
  savedAt: string | null;
  // 事件或 episode 记录变化时调用（编辑中）。
  markDirty: (events: AnnotationEvent[], episode?: AnnotationEpisodeRecord | null) => void;
  // 立即保存并等待结果（提交前调用）；返回最新修订号或抛错。
  flush: () => Promise<number>;
  // 保存失败后手动重试（§7：网络断开保留待保存事件并允许重试）。
  retry: () => void;
  // 有未确认保存时为 true（离开页面前提示用）。
  hasPending: boolean;
  // 重置（重新领取/episode 切换后丢弃旧状态）。
  reset: (revision: number, savedAt?: string | null) => void;
}

/**
 * 草稿自动保存：防抖、串行化、会话代际与离开守卫。
 *
 * @param fnSave 实际保存动作；入参为事件列表、episode 记录与期望修订号。
 * @param optOnConflict 409 回调，第二个参数是服务端错误码。调用方须据此区分：
 *   draft_conflict 表示草稿修订号被别人推进（本标签页失去编辑权）；
 *   lease_conflict 表示租约过期或被接管（多为编辑太久未续租）。
 *   两者都是 409，但提示与处置不同，不能笼统报"草稿修订号冲突"。
 * @returns 状态、修订号与保存入口；hasPending 为真时不得离开页面。
 */
export function useDraftAutosave(
  fnSave: (events: AnnotationEvent[], episode: AnnotationEpisodeRecord | null,
           expectedRevision: number) => Promise<{ draft_revision: number; saved_at: string }>,
  optOnConflict: (message: string, strCode: string) => void,
): DraftSaver {
  const [state, setState] = useState<SaveState>("idle");
  const [error, setError] = useState<string | null>(null);
  const [revision, setRevision] = useState(0);
  const [savedAt, setSavedAt] = useState<string | null>(null);
  // 待保存的最新草稿与"已提交给服务端"的草稿：两者不同才需要保存。
  const pendingRef = useRef<DraftPayload | null>(null);
  const revRef = useRef(0);
  const savingRef = useRef(false);
  // 最近一次保存是否失败（网络或冲突）。不能只看 pendingRef：冲突路径曾清空 pending，
  // flush 因此误判为成功、导航守卫静默放行。用显式标记保证任何一次失败都让 flush
  // 抛错，直到一次成功保存把标记清掉。
  const failedRef = useRef(false);
  const timerRef = useRef<number | null>(null);
  // 当前待保存批次"首次被标记为脏"的时刻（ms）。用于周期兜底强制保存；每次
  // 保存成功清空 pending 时归零，避免把不同批次混在一个窗口里计时。
  const dirtySinceRef = useRef<number | null>(null);
  // 保存串行化：防抖到期与手动 flush 可能同时触发，必须排队而不是并发 PUT
  // （并发 PUT 用同一 expected_revision 会被服务端判 draft_conflict）。
  const queueRef = useRef<Promise<void>>(Promise.resolve());
  // 会话代际：reset（重领 / 切换 episode / 卸载）时递增。异步保存任务在入队时捕获
  // 代际，任务开始前与写入任何 ref、React 状态、回调之前都重新校验，旧队列任务不得
  // 读取或改写新会话的 pending、revision 与状态。
  const nSessionRef = useRef(0);

  const clearTimer = () => {
    if (timerRef.current !== null) {
      window.clearTimeout(timerRef.current);
      timerRef.current = null;
    }
  };

  const reset = useCallback((nRevision: number, strSavedAt: string | null = null) => {
    clearTimer();
    // 会话代际递增：作废所有在途/排队中的旧保存任务与旧 flush 等待者。
    nSessionRef.current += 1;
    pendingRef.current = null;
    failedRef.current = false;
    dirtySinceRef.current = null;
    // 同步复位 saving：代际已作废旧任务，旧任务的 finally 因代际不符不会清它。
    // 留着 true 会让 watchdog 永久跳过、beforeunload 误报未确认保存、后续保存被误判为进行中。
    savingRef.current = false;
    revRef.current = nRevision;
    setRevision(nRevision);
    setSavedAt(strSavedAt);
    setState("idle");
    setError(null);
  }, []);

  // 单次保存任务的执行体。nSession 为入队时捕获的会话代际；函数内每次副作用前校验。
  const doSave = useCallback(async (nSession: number): Promise<void> => {
    // 任务开始前校验代际：旧会话的排队任务直接跳过，不读取新会话的 pending。
    if (nSession !== nSessionRef.current) return;
    const payload = pendingRef.current;
    if (payload === null) return;
    savingRef.current = true;
    setState("saving");
    try {
      const res = await fnSave(payload.events, payload.episode, revRef.current);
      // 请求返回后校验代际：期间会话已切换（重领/换集）时，旧响应不得改写新会话状态。
      if (nSession !== nSessionRef.current) return;
      revRef.current = res.draft_revision;
      setRevision(res.draft_revision);
      setSavedAt(res.saved_at);
      // 一次成功保存清掉失败标记：后续冲突/网络失败会重新置真。
      failedRef.current = false;
      // 保存期间又发生编辑：保留 pending，继续下一轮保存。
      if (pendingRef.current === payload) {
        pendingRef.current = null;
        dirtySinceRef.current = null;
        setState("saved");
        setError(null);
      } else {
        setState("dirty");
      }
    } catch (e) {
      // 失败路径同样先校验代际：旧会话的失败（含 409）不得置失败标记、不得调用
      // optOnConflict 去影响新会话。
      if (nSession !== nSessionRef.current) return;
      const bConflict = e instanceof SpApiError && e.status === 409;
      const strMessage = e instanceof Error ? e.message : String(e);
      setState("failed");
      setError(strMessage);
      // 任何失败（网络或冲突）都显式置失败标记：flush 据此抛错，导航守卫因此要求
      // 用户确认，绝不静默离开。成功的保存会清掉它。
      failedRef.current = true;
      // 失败后停用周期兜底：否则 watchdog 会每 1s 重试一次形成风暴。重试交给
      // 下一次编辑（markDirty 重新计时）、手动"重试保存"或提交前的 flush（§7）。
      dirtySinceRef.current = null;
      // 409 的两种码都不自动重试（只会拿到同一冲突，形成风暴），但把 code 传给
      // 调用方，由它给出正确提示与处置。保留 pending，使 hasPending 仍为真、
      // 离开页面仍会确认。
      if (bConflict) {
        optOnConflict(strMessage, e instanceof SpApiError ? e.code : "");
      }
      // 冲突与非冲突失败都保留 pending：网络恢复后的编辑/flush 或重新领取后的重试
      // 才有内容可送达（§7）。
    } finally {
      // 只有仍属当前会话时才复位 saving 标记：旧会话的 finally 不得清掉新会话中
      // 正在进行的保存的 saving 状态。
      if (nSession === nSessionRef.current) {
        savingRef.current = false;
      }
    }
  }, [fnSave, optOnConflict]);

  const enqueue = useCallback(
    (fnTask: () => Promise<void>): Promise<void> => {
      const next = queueRef.current.then(fnTask, fnTask);
      queueRef.current = next.catch(() => undefined);
      return next;
    },
    [],
  );

  const markDirty = useCallback(
    (events: AnnotationEvent[], episode: AnnotationEpisodeRecord | null = null) => {
      // 事件与 episode 记录分别变化：合并进同一 payload，避免一方覆盖另一方。
      pendingRef.current = { events, episode };
      const tpNow = Date.now();
      if (dirtySinceRef.current === null) dirtySinceRef.current = tpNow;
      setState("dirty");
      clearTimer();
      // 入队时捕获当前会话代际：任务执行时再取会让旧任务读到新会话，必须在此固定。
      const nSession = nSessionRef.current;
      timerRef.current = window.setTimeout(() => {
        timerRef.current = null;
        void enqueue(() => doSave(nSession));
      }, kDebounceMs);
    },
    [doSave, enqueue],
  );

  const flush = useCallback(async (): Promise<number> => {
    clearTimer();
    // flush 绑定会话代际：入队时捕获，等待期间会话变化则明确失败，绝不把新会话的
    // revision 当成旧 flush 的结果。
    const nSession = nSessionRef.current;
    // 收敛循环：一次 doSave 只覆盖它开始时的 pending 快照。若 await 期间又 markDirty
    // 产生新 pending，单次 enqueue 会在新编辑未保存时返回，flush 就把"仍有未保存内容"
    // 误报成"已保存"。这里持续保存到本代际 pending 清空或失败，每轮按对象身份判断收敛。
    for (;;) {
      const payload = pendingRef.current;
      if (payload === null && !failedRef.current) break;
      await enqueue(() => doSave(nSession));
      if (nSession !== nSessionRef.current) {
        throw new Error("编辑会话已切换，草稿保存结果不适用于当前页面");
      }
      // 失败标记由任意一次失败置真、由成功清除；抛给调用方，避免"提交了未保存的草稿"。
      if (failedRef.current) {
        throw new Error("草稿尚未保存成功，无法提交");
      }
      // 等待期间没有新编辑即收敛；只有 markDirty 产生了新的 pending（不同对象身份）
      // 才继续下一轮，不提前返回成功，也不空转。
      const after = pendingRef.current;
      if (after === null || after === payload) break;
    }
    return revRef.current;
  }, [doSave, enqueue]);

  // 手动重试：仅在仍有待保存内容时重跑一次保存。网络失败与冲突失败都保留 pending，
  // 因此这里能把内存中的编辑重新送达服务端（冲突后通常先重新领取，reset 会清 pending）。
  const retry = useCallback(() => {
    if (pendingRef.current === null) return;
    clearTimer();
    const nSession = nSessionRef.current;
    void enqueue(() => doSave(nSession));
  }, [doSave, enqueue]);

  // 卸载时失效会话代际：在途保存任务的迟到响应不得再触碰本实例状态或调用 optOnConflict。
  // - 用 [] 依赖的独立 effect，保证只在真正卸载时递增。
  // - 挂在 watchdog effect 上会在领取轮换令牌时触发清理而误废保存：其依赖 doSave
  //   随 fnSave 变化，fnSave 又依赖 leaseToken。
  useEffect(() => () => {
    nSessionRef.current += 1;
  }, []);

  // 页面卸载守卫（§7：离开页面前提示未确认保存）+ 周期兜底强制保存。
  useEffect(() => {
    const onBeforeUnload = (e: BeforeUnloadEvent) => {
      if (failedRef.current || pendingRef.current !== null || savingRef.current) {
        e.preventDefault();
        e.returnValue = "";
      }
    };
    window.addEventListener("beforeunload", onBeforeUnload);
    // 周期兜底：持续编辑（markDirty 反复重置防抖）时，距首次变脏超过上限就强制
    // 保存一次，避免长时间编辑中途崩溃/断网丢掉整段改动。
    const watchdog = window.setInterval(() => {
      if (pendingRef.current === null || savingRef.current) return;
      const tpSince = dirtySinceRef.current;
      if (tpSince !== null && Date.now() - tpSince >= kMaxDirtyMs) {
        clearTimer();
        // 入队时捕获会话代际（同 markDirty）：任务执行时若会话已切换则跳过。
        const nSession = nSessionRef.current;
        void enqueue(() => doSave(nSession));
      }
    }, kMaxDirtyCheckMs);
    return () => {
      window.removeEventListener("beforeunload", onBeforeUnload);
      window.clearInterval(watchdog);
      clearTimer();
    };
  }, [doSave, enqueue]);

  return {
    state,
    error,
    revision,
    savedAt,
    markDirty,
    flush,
    retry,
    // 失败（网络/冲突）时即使状态机短暂回落到其他态，也要算作"未确认保存"，
    // 这样离开页面前一定会提示。
    hasPending: failedRef.current || state === "dirty" || state === "saving" || state === "failed",
    reset,
  };
}
