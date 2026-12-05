/**
 * 幂等键与路径段编码。
 *
 * - 幂等键由业务输入派生：同一意图重复提交（双击、手动重试）落到同一个键，
 *   服务端返回原任务；输入变化即落到新键创建新任务（§4.2）。
 * - 不用 `crypto.randomUUID()`：它只在安全上下文（HTTPS/localhost）可用，
 *   内网明文 HTTP 部署下直接抛错。
 * - 路径段编码不能代替上层校验：`encodeURIComponent("..")` 仍是 `..`。
 */

/**
 * 把值序列化成键序稳定的 JSON，供幂等键派生使用。
 *
 * - 对象里值为 `undefined` 的键被丢弃；数组元素保持原序。
 *
 * @param v 可 JSON 化的值。
 * @returns 同一输入恒定输出的 JSON 文本。
 */
function stableStringify(v: unknown): string {
  if (v === null || typeof v !== "object") return JSON.stringify(v) ?? "null";
  if (Array.isArray(v)) return `[${v.map(stableStringify).join(",")}]`;
  const entries = Object.entries(v as Record<string, unknown>)
    .filter(([, value]) => value !== undefined)
    .sort(([a], [b]) => (a < b ? -1 : a > b ? 1 : 0));
  return `{${entries.map(([k, val]) => `${JSON.stringify(k)}:${stableStringify(val)}`).join(",")}}`;
}

/**
 * 由业务输入派生转换任务的幂等键。
 *
 * @param body 转换请求体；键序不影响结果。
 * @returns `web-conv-` 前缀加 16 位十六进制摘要。
 */
export function stableConversionKey(body: object): string {
  return `web-conv-${fnv1a64Hex(stableStringify(body))}`;
}

/**
 * 计算 64 位 FNV-1a 摘要。
 *
 * - 非加密用途，只要求稳定且碰撞概率可忽略。
 * - 逐 UTF-16 码元取值，不是 UTF-8 字节；结果只对同一实现可复现。
 *
 * @param strText 待摘要的文本。
 * @returns 补零到 16 位的十六进制串。
 */
function fnv1a64Hex(strText: string): string {
  let h = 0xcbf29ce484222325n;
  const prime = 0x100000001b3n;
  const mask = (1n << 64n) - 1n;
  for (let i = 0; i < strText.length; i += 1) {
    h ^= BigInt(strText.charCodeAt(i));
    h = (h * prime) & mask;
  }
  return h.toString(16).padStart(16, "0");
}

/**
 * 对动态 URL 路径段做百分号编码（设计 §8.3）。
 *
 * - 所有客户端的动态段都经此编码：契约 ID 是 32 位小写十六进制，版本与集号是整数，
 *   编码对合法值恒等。
 * - 越界输入至少不会拼出路径穿越段；但 `..` 编码后仍是 `..`，编码不能代替上层校验。
 * - 导出给不经 `ApiClient` 的调用点（如 transfers/manager.ts 直接拼 URL）复用。
 *
 * @param v 路径段；数字按十进制文本处理。
 * @returns 可直接拼进 URL 路径的字符串。
 */
export function seg(v: string | number): string {
  return encodeURIComponent(String(v));
}

