/**
 * 上传恢复记录的持久化边界。
 *
 * - localStorage 的失败模式（隐私模式读取抛 SecurityError、写满抛
 *   QuotaExceededError、node 契约测试环境没有该 API）一律归为"恢复信息不可用"，
 *   不算上传失败：恢复记录只是断点续传的加速信息，正确性由服务端幂等键与
 *   会话保证。
 * - 所有读写经本模块收口，失败返回 null / false，不向调用方抛出。
 * - 写入失败要清掉可能残留的半条记录，否则下次恢复会读到"有键无上传 ID"的脏状态。
 * - 存储对象以显式参数传入（默认取 localStorage），测试可传入必然失败的实现来
 *   覆盖 QuotaExceededError 分支，不需要浏览器。
 */

export interface ResumeRecord {
  strKey: string;
  strUploadId?: string;
}

export interface ResumeStore {
  getItem(strKey: string): string | null;
  setItem(strKey: string, strValue: string): void;
  removeItem(strKey: string): void;
}

/**
 * 取浏览器 localStorage。
 *
 * @returns 可用的存储对象；不可用或无该全局（node 测试）时返回 null，不抛错。
 */
export function defaultResumeStore(): ResumeStore | null {
  try {
    const hStore = (globalThis as { localStorage?: ResumeStore }).localStorage;
    return hStore ?? null;
  } catch {
    // 隐私模式可能在读取属性时就抛 SecurityError，不是返回 undefined。
    return null;
  }
}

/**
 * 读取一条恢复记录。
 *
 * @param hStore 存储对象；null 直接返回 null。
 * @param strKey 记录键。
 * @returns 原始字符串；读取失败按"没有恢复信息"处理。
 */
export function readResumeValue(hStore: ResumeStore | null, strKey: string): string | null {
  if (hStore === null) return null;
  try {
    return hStore.getItem(strKey);
  } catch {
    // 读取失败等同于"没有恢复信息"：重建上传会话即可，不阻断上传。
    return null;
  }
}

/**
 * 写入一条恢复记录。
 *
 * @param hStore 存储对象；null 直接返回 false。
 * @param strKey 记录键。
 * @param record 记录内容，按 JSON 序列化后写入。
 * @returns 是否真的写入；调用方不需要据此改变上传流程，契约测试据此断言失败被吞掉。
 */
export function saveResumeRecord(hStore: ResumeStore | null, strKey: string, record: ResumeRecord): boolean {
  if (hStore === null) return false;
  try {
    hStore.setItem(strKey, JSON.stringify(record));
    return true;
  } catch {
    // 写失败（额度/隐私模式）：清掉残留键。部分引擎可能在抛错前已写入或留下旧值，
    // 保留它会与"本次上传会话"不一致，下次恢复会拿旧键去查一个不存在的会话。
    clearResumeRecord(hStore, strKey);
    return false;
  }
}

/**
 * 删除一条恢复记录。
 *
 * @param hStore 存储对象；null 时不做任何事。
 * @param strKey 记录键。
 */
export function clearResumeRecord(hStore: ResumeStore | null, strKey: string): void {
  if (hStore === null) return;
  try {
    hStore.removeItem(strKey);
  } catch {
    // 清理失败不改变已完成的传输结果；下一次上传会用新键，旧键只占极小额度。
  }
}
