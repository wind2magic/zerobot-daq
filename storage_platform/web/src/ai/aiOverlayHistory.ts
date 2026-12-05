/**
 * AI 本地 overlay 的已知/当前集合状态机。
 *
 * `known` 是 tombstone：只要 undo/redo 历史还可能恢复某个 AI event_id，就必须继续
 * 认识它；`current` 只表示当前 events 里仍可见的 AI 盒子。租约丢失时只清空 current，
 * 保留 known；只有历史栈被清空（claim/切集/只读重载）时才 reset 两者。
 */

export interface AiOverlayHistory {
  known: ReadonlySet<string>;
  current: ReadonlySet<string>;
}

export function emptyAiOverlayHistory(): AiOverlayHistory {
  return { known: new Set<string>(), current: new Set<string>() };
}

export function addAiOverlayIds(
  history: AiOverlayHistory,
  ids: Iterable<string>,
): AiOverlayHistory {
  const known = new Set(history.known);
  const current = new Set(history.current);
  for (const strId of ids) {
    known.add(strId);
    current.add(strId);
  }
  return { known, current };
}

export function syncAiOverlayIds(
  history: AiOverlayHistory,
  events: readonly { event_id: string }[],
): { history: AiOverlayHistory; removed: string[] } {
  const current = new Set<string>();
  for (const event of events) {
    if (history.known.has(event.event_id)) current.add(event.event_id);
  }
  const removed = [...history.current].filter((strId) => !current.has(strId));
  return { history: { known: history.known, current }, removed };
}

/** 租约丢失：只隐藏当前 overlay，保留 tombstone 供 undo/redo 识别。 */
export function clearCurrentAiOverlay(history: AiOverlayHistory): AiOverlayHistory {
  return { known: history.known, current: new Set<string>() };
}

/** 历史栈已清空（claim/切集/只读重载）：可安全丢弃 tombstone。 */
export function resetAiOverlayHistory(): AiOverlayHistory {
  return emptyAiOverlayHistory();
}
