// 局部重录只替换选中的状态；完整重录才移除已不存在的状态。
export function mergeLayoutBaselineStates(previous, current, scoped) {
  return scoped ? { ...previous, ...current } : { ...current };
}
