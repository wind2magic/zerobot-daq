/**
 * 工作队列页（标注 / 审核入口）共用的逐项探测并发池。
 *
 * 约束：
 * - 一页 50 个包逐包请求 annotation status 与版本清单；并发 4 路，兼顾服务端瞬时压力
 *   与串行等待时长，口径与数据包列表标注子栏一致。
 * - 条目经 `shift` 消费，单个 worker 内串行；`fnItem` 的异常不捕获，直接向调用方抛出。
 */

/**
 * 以固定并发上限对每个条目执行一次异步操作，全部完成后返回。
 *
 * - 实际并发为 `min(nConcurrency, vItems.length)`，下限 1；空列表立即返回。
 * - 不重试、不吞错；某个条目抛错时其余 worker 仍在执行手上的条目。
 *
 * @param vItems       待处理条目；只读，不修改调用方数组。
 * @param nConcurrency 并发上限（路）。
 * @param fnItem       单条目处理函数；同一 worker 内串行调用。
 * @returns 全部条目处理完成后 resolve。
 */
export async function runPool<T>(
  vItems: readonly T[],
  nConcurrency: number,
  fnItem: (item: T) => Promise<void>,
): Promise<void> {
  const vQueue = [...vItems];
  const fnWorker = async (): Promise<void> => {
    for (;;) {
      const item = vQueue.shift();
      if (item === undefined) return;
      await fnItem(item);
    }
  };
  const nWorkers = Math.max(1, Math.min(nConcurrency, vQueue.length));
  await Promise.all(Array.from({ length: nWorkers }, fnWorker));
}
