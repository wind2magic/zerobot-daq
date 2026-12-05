/**
 * 一次物理交付的稳定身份（`transfer_id`）校验与生成。
 *
 * 单独成文件的原因：`taskApi` 在应用外壳启动时就要被动态加载用于能力探测，
 * 不应为了一个正则把完整的交接/回执模型一起拉进那个小 chunk。
 *
 * 形状与网关 `validateCollectionTransferId` / 引擎 `ctValidTransferId` 一致：
 * 1–64 位 ASCII 字母、数字、`-` 或 `_`，首字符必须是字母或数字。
 */

const kTransferRe = /^[A-Za-z0-9][A-Za-z0-9_-]{0,63}$/;

/**
 * 校验 transfer_id。
 *
 * @param strId 用户输入或服务端返回值。
 * @returns true 表示可作为路径段与离线目录名使用。
 */
export function isTransferId(strId: unknown): strId is string {
  return typeof strId === "string" && kTransferRe.test(strId);
}

/**
 * 生成默认 transfer_id（用户可改，也可沿用上次的）。
 *
 * 由 `crypto.randomUUID()` 去掉连字符：仍是 32 位小写十六进制，满足网关形状，
 * 也与工程里其它随机身份（幂等键、包编号）同一形态，避免多种 UUID 写法混用。
 *
 * @param fnUuid 生成 UUID 的函数；默认取 `crypto.randomUUID`。
 * @returns 32 位小写十六进制；环境无 crypto 时退回时间戳 + 随机数。
 */
export function defaultTransferId(fnUuid?: () => string): string {
  try {
    const strRaw = (fnUuid ?? (() => crypto.randomUUID()))();
    const strHex = strRaw.replace(/[^0-9a-f]/gi, "").toLowerCase();
    if (strHex.length >= 32) return strHex.slice(0, 32);
  } catch {
    // crypto 不可用（极少见）：继续走下方返回值，但仍给出合法形状。
  }
  const strTime = Date.now().toString(16).padStart(12, "0").slice(-12);
  let strRand = "";
  for (let i = 0; i < 20; i += 1) strRand += Math.floor(Math.random() * 16).toString(16);
  return `${strTime}${strRand}`.slice(0, 32);
}

/**
 * 沿用「上次的 transfer_id」：已有值合法才复用，否则新生成。
 *
 * - 这就是「新动作才换身份」的落点：同一次交接的导出、重试、刷新都复用同一个 ID，
 *   只有用户明确点「换一个新的」才替换。
 *
 * @param optPrev 上次使用的 ID（可能为空或非法）。
 * @param fnUuid 可选 UUID 生成器（测试注入）。
 * @returns 可用的 transfer_id。
 */
export function reuseOrNewTransferId(optPrev: string | null | undefined, fnUuid?: () => string): string {
  return isTransferId(optPrev) ? optPrev : defaultTransferId(fnUuid);
}
