/**
 * 播放头时钟：一个工作台的当前播放位置。
 *
 * - 每个工作台各持一份实例，工作台之间不共享进度。
 * - 更新只通知通过 `subscribe` 注册的订阅者，值未变化时不通知。
 * - 位置单位为微秒，写入前取整并钳制到 ≥ 0；非有限值被忽略。
 */

/**
 * 创建播放头时钟。
 *
 * @returns 含 `getSnapshot`、`subscribe`、`set` 的稳定对象，可直接交给
 *          `useSyncExternalStore`。
 */
export function createPlayhead() {
  let nCurrentUs = 0;
  const setListeners = new Set<() => void>();
  return {
    getSnapshot: () => nCurrentUs,
    subscribe: (fnListener: () => void) => {
      setListeners.add(fnListener);
      return () => { setListeners.delete(fnListener); };
    },
    set: (nUs: number) => {
      if (!Number.isFinite(nUs)) return;
      const nNext = Math.max(0, Math.round(nUs));
      if (nNext === nCurrentUs) return;
      nCurrentUs = nNext;
      for (const fnListener of [...setListeners]) fnListener();
    },
  };
}

export type Playhead = ReturnType<typeof createPlayhead>;
