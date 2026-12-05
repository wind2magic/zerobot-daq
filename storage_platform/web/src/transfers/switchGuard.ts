/**
 * 端点切换前的可见提示：切换会取消在途传输。
 *
 * 切换端点或账号会取消在途传输（理由见 App.tsx 的 TransferProvider 调用点与
 * activity.ts）。取消不能静默，所以设置面板在端点确实改变且仍有在途作业时先用
 * 这条文案提示，并要求用户再点一次确认。
 *
 * - 端点 `trim()` 后相同则视为未改变，不提示。
 * - 没有在途作业时不提示，避免纯配置调整也要二次确认。
 * - 纯函数，不依赖 React；node 契约测试可直接驱动，与 navGuard 同一做法。
 */

/**
 * 计算端点切换的确认文案。
 *
 * @param strNext 用户输入的新端点地址，比较前会 `trim()`。
 * @param strCurrent 当前生效的端点地址。
 * @param nActive 当前端点进行中的传输数；非正数视为没有在途作业。
 * @returns 需要二次确认时返回提示文案，否则返回 null。
 */
export function endpointSwitchWarning(
  strNext: string,
  strCurrent: string,
  nActive: number,
): string | null {
  // 只是补空格/重开面板（trim 后相同）：连接没有变化，不提示。
  if (strNext.trim() === strCurrent.trim()) return null;
  // 没有在途作业：切换不会丢失任何东西，直接放行。
  if (!(nActive > 0)) return null;
  const nShown = Math.max(1, Math.floor(nActive));
  return (
    `切换 API 端点会取消当前连接上 ${nShown} 个进行中的传输。` +
    "已上传分片与下载临时文件会保留，可在新端点重新发起。"
  );
}
