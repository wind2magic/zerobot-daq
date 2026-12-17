/**
 * LOCAL TEST ONLY：Vite preview 的 AI 任务派发桥。
 *
 * 目的：本地隔离验收时，浏览器仍通过同源 `POST /v1/ai-tasks` 创建任务；本模块只在
 * operator 显式开启（`SP_AI_DISPATCH_DIR` + `SP_AI_DISPATCH_PROJECT_ID`）的 preview
 * 中拦截该端点，把已批准任务写入现有 Worker spool 目录，让本机 Worker 能领取。
 *
 * 默认关闭：
 *   - 未同时设置上述两个环境变量时，vite.config.ts 不安装本插件；
 *   - 不监听 dev server，只注册 `configurePreviewServer`。
 *
 * 安全边界：
 *   - 只接受浏览器同源、精确路径 `POST /v1/ai-tasks`（无 query / 尾斜杠 / 百分号别名）；
 *   - 只接受本机 Host/Origin，拒绝 Authorization；
 *   - 请求体 <= 16 KiB、JSON、无重复键；
 *   - 包版本限制是可选的：未配置 `SP_AI_SYNTHETIC_PACKAGES_FILE` 时不做包限制；
 *     配置后，包版本必须精确命中操作员本地 0600 allowlist 的
 *     `{package_id, source_version, source_manifest_digest}` 三元组，
 *     且文件缺失/为空/权限或形状不合法一律 fail closed；
 *   - 创建回执不是任务归属的依据，发布前必须用同一 Cookie/X-User-ID/X-Project-ID GET
 *     权威任务，校验项目、kind、包/版本/集/窗口/状态；
 *   - 只在本地 spool 原子发布成功后，才把上游 201 回执转给浏览器。
 *
 * 不做 provider 调用，不记录 Cookie/密钥，不跟随重定向，不重试。
 */

import { randomBytes } from "node:crypto";
import * as fs from "node:fs";
import * as http from "node:http";
import * as path from "node:path";
import { TextDecoder } from "node:util";

export const kMaxCreateBodyBytes = 16 * 1024;
const kMaxUpstreamBodyBytes = 1024 * 1024;
const kMaxAllowlistBytes = 1024 * 1024;
const kUpstreamTimeoutMs = 15 * 1000;

const kKindAnnotation = "annotation";
const kKindQc = "qc";
const kTaskKindAnnotation = "ANNOTATION_CANDIDATE";
const kTaskKindQc = "QC_ADVISORY";
const kClaimSchemaVersion2 = 2;
const kClaimSchemaVersion3 = 3;

const kDenyMessage = "本地测试派发未获授权，未创建任务";
const kVerificationFailedMessage =
  "任务已被后端受理，但派发前校验未通过，未写入本地派发记录。";
const kSpoolFailedMessage =
  "任务已被后端受理，但本地派发记录未落盘；请勿重试。";
const kUpstreamFailedMessage = "本地派发后端不可用，任务状态未确认";

const kHopByHopHeaders = new Set([
  "connection",
  "keep-alive",
  "proxy-authenticate",
  "proxy-authorization",
  "proxy-connection",
  "te",
  "trailer",
  "transfer-encoding",
  "upgrade",
  "expect",
]);

function envValue(env, strKey) {
  const value = env?.[strKey];
  return typeof value === "string" && value.trim() !== "" ? value.trim() : null;
}

/** 仅当两个 opt-in 变量都设置时才安装插件；缺一保持默认 preview 不变。 */
export function isAiLocalDispatchConfigured(env = process.env) {
  return Boolean(envValue(env, "SP_AI_DISPATCH_DIR")) &&
    Boolean(envValue(env, "SP_AI_DISPATCH_PROJECT_ID"));
}

function is32Hex(strValue) {
  return typeof strValue === "string" && /^[0-9a-f]{32}$/.test(strValue);
}

function is64Hex(strValue) {
  return typeof strValue === "string" && /^[0-9a-f]{64}$/.test(strValue);
}

function isProjectId(strValue) {
  // 与 C++ / Python consumer 的 project_id 契约一致：32 位小写十六进制。
  return is32Hex(strValue);
}

/**
 * 固定本地上游：只允许 http://127.0.0.1:<port>，无 userinfo/path/query/fragment。
 * 返回 null 表示配置无效，所有 create 一律 fail closed。
 */
export function parseUpstreamOrigin(strRaw) {
  if (typeof strRaw !== "string" || strRaw.trim() !== strRaw || strRaw === "") return null;
  let url;
  try {
    url = new URL(strRaw);
  } catch {
    return null;
  }
  if (url.protocol !== "http:") return null;
  if (url.hostname !== "127.0.0.1") return null;
  if (url.username !== "" || url.password !== "") return null;
  if (url.pathname !== "" && url.pathname !== "/") return null;
  if (url.search !== "" || url.hash !== "") return null;
  if (!/^\d{1,5}$/.test(url.port)) return null;
  const nPort = Number(url.port);
  if (!Number.isInteger(nPort) || nPort < 1 || nPort > 65535) return null;
  return { hostname: "127.0.0.1", port: nPort };
}

// ---- strict JSON（拒绝重复键，避免“校验值”与 C++ 解析值歧义） ----

function parseJsonNoDuplicates(strText) {
  let i = 0;
  const nLength = strText.length;
  const fail = () => {
    throw new SyntaxError("invalid json");
  };
  const isDigit = (strChar) => strChar >= "0" && strChar <= "9";
  const skipWs = () => {
    while (i < nLength) {
      const strChar = strText[i];
      if (strChar === " " || strChar === "\t" || strChar === "\n" || strChar === "\r") {
        i += 1;
      } else {
        break;
      }
    }
  };
  const parseString = () => {
    const nStart = i;
    i += 1;
    while (i < nLength) {
      const strChar = strText[i];
      if (strChar === "\"") {
        i += 1;
        try {
          return JSON.parse(strText.slice(nStart, i));
        } catch {
          fail();
        }
      }
      if (strChar === "\\") {
        i += 2;
        continue;
      }
      if (strChar.charCodeAt(0) < 0x20) fail();
      i += 1;
    }
    fail();
  };
  const parseValue = () => {
    skipWs();
    const strChar = strText[i];
    if (strChar === "\"") return parseString();
    if (strChar === "{") {
      i += 1;
      skipWs();
      const jsObject = Object.create(null);
      const setKeys = new Set();
      if (strText[i] === "}") {
        i += 1;
        return jsObject;
      }
      while (true) {
        skipWs();
        if (strText[i] !== "\"") fail();
        const strKey = parseString();
        if (setKeys.has(strKey)) throw new SyntaxError("duplicate json key");
        setKeys.add(strKey);
        skipWs();
        if (strText[i] !== ":") fail();
        i += 1;
        jsObject[strKey] = parseValue();
        skipWs();
        const strNext = strText[i];
        if (strNext === ",") {
          i += 1;
          continue;
        }
        if (strNext === "}") {
          i += 1;
          return jsObject;
        }
        fail();
      }
    }
    if (strChar === "[") {
      i += 1;
      skipWs();
      const vArray = [];
      if (strText[i] === "]") {
        i += 1;
        return vArray;
      }
      while (true) {
        vArray.push(parseValue());
        skipWs();
        const strNext = strText[i];
        if (strNext === ",") {
          i += 1;
          continue;
        }
        if (strNext === "]") {
          i += 1;
          return vArray;
        }
        fail();
      }
    }
    if (strText.startsWith("true", i)) {
      i += 4;
      return true;
    }
    if (strText.startsWith("false", i)) {
      i += 5;
      return false;
    }
    if (strText.startsWith("null", i)) {
      i += 4;
      return null;
    }
    if (strChar === "-" || isDigit(strChar)) {
      const nStart = i;
      if (strText[i] === "-") i += 1;
      if (strText[i] === "0") {
        i += 1;
      } else {
        if (!isDigit(strText[i])) fail();
        while (isDigit(strText[i])) i += 1;
      }
      if (strText[i] === ".") {
        i += 1;
        if (!isDigit(strText[i])) fail();
        while (isDigit(strText[i])) i += 1;
      }
      if (strText[i] === "e" || strText[i] === "E") {
        i += 1;
        if (strText[i] === "+" || strText[i] === "-") i += 1;
        if (!isDigit(strText[i])) fail();
        while (isDigit(strText[i])) i += 1;
      }
      const jsNumber = Number(strText.slice(nStart, i));
      if (!Number.isFinite(jsNumber)) fail();
      return jsNumber;
    }
    fail();
  };
  const jsValue = parseValue();
  skipWs();
  if (i !== nLength) fail();
  return jsValue;
}

/** UTF-8 严格解码 + 重复键拒绝；返回 null 表示不可用于派发。 */
export function parseStrictJsonObject(vBody) {
  if (!Buffer.isBuffer(vBody)) return null;
  let strText;
  try {
    strText = new TextDecoder("utf-8", { fatal: true }).decode(vBody);
  } catch {
    return null;
  }
  let jsValue;
  try {
    jsValue = parseJsonNoDuplicates(strText);
  } catch {
    return null;
  }
  if (jsValue === null || typeof jsValue !== "object" || Array.isArray(jsValue)) {
    return null;
  }
  return jsValue;
}

// ---- 精确路径 ----

/**
 * 区分 exact create、create 的别名（必须拒绝）与其他子路由（如 claim，放行）。
 * query、尾斜杠、百分号编码、点段、重复斜杠都视为别名，绝不发布 ticket。
 */
export function classifyAiTaskPath(strRawUrl) {
  if (typeof strRawUrl !== "string" || strRawUrl.length === 0 ||
      strRawUrl.length > 2048 || strRawUrl.includes("#")) {
    return { kind: "alias" };
  }
  const nQuery = strRawUrl.indexOf("?");
  const strRawPath = nQuery === -1 ? strRawUrl : strRawUrl.slice(0, nQuery);
  let strNormalized;
  try {
    strNormalized = new URL(strRawPath, "http://local.invalid").pathname;
  } catch {
    return { kind: "alias" };
  }
  const setVariants = new Set([strRawPath, strNormalized]);
  let strDecoded = strNormalized;
  for (let n = 0; n < 4; n += 1) {
    try {
      strDecoded = decodeURIComponent(strDecoded);
    } catch {
      return { kind: "alias" };
    }
    setVariants.add(strDecoded);
    // 解码后的点段/反斜杠也可能被下游路由器再次规范化；先自行规范化比较。
    try {
      setVariants.add(new URL(strDecoded, "http://local.invalid").pathname);
    } catch {
      return { kind: "alias" };
    }
  }
  for (const strVariant of [...setVariants]) {
    setVariants.add(strVariant.replace(/\/+/g, "/"));
  }
  for (const strVariant of setVariants) {
    const strLower = strVariant.toLowerCase();
    if (strLower === "/v1/ai-tasks" || strLower === "/v1/ai-tasks/") {
      return strRawUrl === "/v1/ai-tasks" ? { kind: "exact" } : { kind: "alias" };
    }
  }
  for (const strVariant of setVariants) {
    const strLower = strVariant.toLowerCase();
    if (strLower.startsWith("/v1/ai-tasks") &&
        !strLower.startsWith("/v1/ai-tasks/")) {
      return { kind: "alias" };
    }
  }
  return { kind: "other" };
}

// ---- allowlist ----

/**
 * 读取操作员本地批准的不可变包版本 pin。
 * 缺失、空数组、权限/宿主/符号链接/形状任一不合法 => ok:false（fail closed）。
 */
export function readSyntheticPackages(strFile) {
  if (typeof strFile !== "string" || strFile === "") return { ok: false, pins: [] };
  const nNoFollow = typeof fs.constants.O_NOFOLLOW === "number"
    ? fs.constants.O_NOFOLLOW
    : 0;
  const nCloExec = typeof fs.constants.O_CLOEXEC === "number"
    ? fs.constants.O_CLOEXEC
    : 0;
  let nFd;
  try {
    // 用 O_NOFOLLOW 原子地拒绝符号链接，避免 lstat 后路径被替换的 TOCTOU。
    nFd = fs.openSync(strFile, fs.constants.O_RDONLY | nNoFollow | nCloExec);
  } catch {
    return { ok: false, pins: [] };
  }
  try {
    let stFile;
    try {
      stFile = fs.fstatSync(nFd);
    } catch {
      return { ok: false, pins: [] };
    }
    if (!stFile.isFile()) return { ok: false, pins: [] };
    if ((stFile.mode & 0o777) !== 0o600) return { ok: false, pins: [] };
    const nUid = typeof process.getuid === "function" ? process.getuid() : null;
    const nEuid = typeof process.geteuid === "function" ? process.geteuid() : null;
    if (nUid !== null && stFile.uid !== nUid) return { ok: false, pins: [] };
    if (nEuid !== null && stFile.uid !== nEuid) return { ok: false, pins: [] };
    if (stFile.size > kMaxAllowlistBytes) return { ok: false, pins: [] };
    let strText;
    try {
      strText = fs.readFileSync(nFd, "utf8");
    } catch {
      return { ok: false, pins: [] };
    }
    return parseSyntheticPackagesText(strText);
  } finally {
    try {
      fs.closeSync(nFd);
    } catch {
      // ignore
    }
  }
}

function parseSyntheticPackagesText(strText) {
  let vParsed;
  try {
    vParsed = JSON.parse(strText);
  } catch {
    return { ok: false, pins: [] };
  }
  if (!Array.isArray(vParsed)) return { ok: false, pins: [] };
  const vPins = [];
  for (const jsItem of vParsed) {
    if (jsItem === null || typeof jsItem !== "object" || Array.isArray(jsItem)) {
      return { ok: false, pins: [] };
    }
    const vKeys = Object.keys(jsItem);
    if (vKeys.length !== 3 ||
        !vKeys.every((strKey) =>
          strKey === "package_id" || strKey === "source_version" ||
          strKey === "source_manifest_digest")) {
      return { ok: false, pins: [] };
    }
    const { package_id: strPackageId, source_version: nSourceVersion,
            source_manifest_digest: strDigest } = jsItem;
    if (!is32Hex(strPackageId) ||
        !Number.isSafeInteger(nSourceVersion) || nSourceVersion <= 0 ||
        !is64Hex(strDigest)) {
      return { ok: false, pins: [] };
    }
    vPins.push({
      package_id: strPackageId,
      source_version: nSourceVersion,
      source_manifest_digest: strDigest,
    });
  }
  return { ok: true, pins: vPins };
}

function matchesPin(vPins, jsRequest) {
  return vPins.some((pin) =>
    pin.package_id === jsRequest.packageId &&
    pin.source_version === jsRequest.sourceVersion &&
    pin.source_manifest_digest === jsRequest.sourceManifestDigest);
}

// ---- 请求解析 ----

/**
 * 宽松失败统一返回 null；调用方按 403 拒绝且不转发。
 * 只接受两个 task_kind；qc_scope 仅允许 QC_ADVISORY + "episode_sync"。
 */
export function decodeCreateRequest(vBody) {
  const jsBody = parseStrictJsonObject(vBody);
  if (jsBody === null) return null;
  const strPackageId = jsBody.package_id;
  const nSourceVersion = jsBody.source_version;
  const strDigest = jsBody.source_manifest_digest;
  const nEpisodeIndex = jsBody.episode_index;
  const nStartUs = jsBody.start_us;
  const nEndUs = jsBody.end_us;
  const strTaskKind = jsBody.task_kind;
  if (!is32Hex(strPackageId)) return null;
  if (!Number.isSafeInteger(nSourceVersion) || nSourceVersion <= 0) return null;
  if (!is64Hex(strDigest)) return null;
  if (!Number.isSafeInteger(nEpisodeIndex) || nEpisodeIndex < 0) return null;
  if (!Number.isSafeInteger(nStartUs) || nStartUs < 0) return null;
  if (!Number.isSafeInteger(nEndUs) || nEndUs <= nStartUs) return null;
  if (jsBody.outbound_consent !== true) return null;
  const bHasQcScope = Object.prototype.hasOwnProperty.call(jsBody, "qc_scope");
  let strKind;
  let nClaimSchemaVersion = kClaimSchemaVersion2;
  if (strTaskKind === kTaskKindAnnotation) {
    if (bHasQcScope) return null;
    strKind = kKindAnnotation;
  } else if (strTaskKind === kTaskKindQc) {
    if (bHasQcScope) {
      if (jsBody.qc_scope !== "episode_sync") return null;
      nClaimSchemaVersion = kClaimSchemaVersion3;
    }
    strKind = kKindQc;
  } else {
    return null;
  }
  return {
    packageId: strPackageId,
    sourceVersion: nSourceVersion,
    sourceManifestDigest: strDigest,
    episodeIndex: nEpisodeIndex,
    startUs: nStartUs,
    endUs: nEndUs,
    taskKind: strTaskKind,
    kind: strKind,
    qcScope: bHasQcScope ? "episode_sync" : null,
    claimSchemaVersion: nClaimSchemaVersion,
  };
}

// ---- 浏览器请求门 ----

function singleHeader(vValue) {
  return typeof vValue === "string" ? vValue : null;
}

function isLoopbackRemote(strAddress) {
  if (typeof strAddress !== "string" || strAddress === "") return true;
  return strAddress === "::1" || /^127\./.test(strAddress) ||
    /^::ffff:127\./.test(strAddress);
}

function parsePreviewHost(strHost, nExpectedPort) {
  if (typeof strHost !== "string" || !Number.isInteger(nExpectedPort)) return null;
  const match = /^(localhost|127\.0\.0\.1):(\d{1,5})$/.exec(strHost);
  if (match === null) return null;
  const nPort = Number(match[2]);
  if (!Number.isInteger(nPort) || nPort !== nExpectedPort) return null;
  return { host: `${match[1]}:${nPort}`, origin: `http://${match[1]}:${nPort}` };
}

/**
 * 只在精确 create 上使用：同源浏览器、只允许 localhost/127.0.0.1:preview-port。
 * 返回 {ok:true, host, origin} 或 {ok:false}。
 */
function inspectBrowserRequest(req, nPreviewPort, strProjectId) {
  if (!isLoopbackRemote(req.socket?.remoteAddress)) return { ok: false };
  const strHost = singleHeader(req.headers.host);
  const parsedHost = parsePreviewHost(strHost, nPreviewPort);
  if (parsedHost === null) return { ok: false };
  const strOrigin = singleHeader(req.headers.origin);
  if (strOrigin !== parsedHost.origin) return { ok: false };
  if (Object.prototype.hasOwnProperty.call(req.headers, "authorization")) {
    return { ok: false };
  }
  const strCookie = singleHeader(req.headers.cookie);
  if (strCookie === null || strCookie.trim() === "") return { ok: false };
  const strProjectHeader = singleHeader(req.headers["x-project-id"]);
  if (strProjectHeader !== strProjectId) return { ok: false };
  return { ok: true, host: parsedHost.host, origin: parsedHost.origin };
}

function isJsonContentType(strValue) {
  if (typeof strValue !== "string") return false;
  return strValue.split(";")[0].trim().toLowerCase() === "application/json";
}

// ---- HTTP 转发 ----

function forwardHeaders(vHeaders, bWithBody) {
  const jsOut = {};
  for (const [strKey, vValue] of Object.entries(vHeaders ?? {})) {
    if (vValue === undefined) continue;
    const strLower = strKey.toLowerCase();
    if (kHopByHopHeaders.has(strLower)) continue;
    if (strLower === "content-length") continue;
    if (!bWithBody && (strLower === "content-type" || strLower === "content-encoding")) {
      continue;
    }
    jsOut[strKey] = vValue;
  }
  return jsOut;
}

function requestUpstream(jsOptions) {
  const { origin, method, requestPath, headers, body = null, timeoutMs = kUpstreamTimeoutMs } =
    jsOptions;
  return new Promise((resolve) => {
    let req;
    try {
      req = http.request({
        protocol: "http:",
        hostname: origin.hostname,
        port: origin.port,
        method,
        path: requestPath,
        headers,
        agent: false,
      }, (res) => {
        const vChunks = [];
        let nTotal = 0;
        let bTooLarge = false;
        res.on("data", (chunk) => {
          nTotal += chunk.length;
          if (nTotal > kMaxUpstreamBodyBytes) {
            bTooLarge = true;
            vChunks.length = 0;
          } else if (!bTooLarge) {
            vChunks.push(chunk);
          }
        });
        res.on("end", () => {
          resolve({
            ok: true,
            status: Number(res.statusCode) || 0,
            headers: res.headers,
            body: Buffer.concat(vChunks),
            tooLarge: bTooLarge,
          });
        });
        res.on("error", () => resolve({ ok: false }));
        res.on("aborted", () => resolve({ ok: false }));
      });
    } catch {
      resolve({ ok: false });
      return;
    }
    req.setTimeout(timeoutMs, () => {
      req.destroy(new Error("upstream timeout"));
    });
    req.on("error", () => resolve({ ok: false }));
    if (body === null) req.end();
    else req.end(body);
  });
}

function inspectCreateReceipt(nStatus, vBody, strProjectId) {
  if (nStatus !== 201) return { kind: "relay" };
  const jsBody = parseStrictJsonObject(vBody);
  if (jsBody === null) return { kind: "relay" };
  if (Object.prototype.hasOwnProperty.call(jsBody, "project_id") &&
      jsBody.project_id !== strProjectId) {
    return { kind: "verification_failed" };
  }
  if (jsBody.admission !== "production" ||
      jsBody.execution_supported !== true ||
      jsBody.replayed !== false ||
      jsBody.state !== "QUEUED" ||
      !is32Hex(jsBody.task_id) ||
      !is32Hex(jsBody.window_id)) {
    return { kind: "relay" };
  }
  return {
    kind: "publishable",
    taskId: jsBody.task_id,
    windowId: jsBody.window_id,
    state: jsBody.state,
  };
}

function verifyAuthoritativeTask(vBody, strProjectId, jsRequest, jsCreate) {
  const jsTask = parseStrictJsonObject(vBody);
  if (jsTask === null) return false;
  return jsTask.project_id === strProjectId &&
    jsTask.kind === jsRequest.taskKind &&
    jsTask.task_id === jsCreate.taskId &&
    jsTask.window_id === jsCreate.windowId &&
    jsTask.source_package_id === jsRequest.packageId &&
    jsTask.source_version === jsRequest.sourceVersion &&
    jsTask.episode_id === String(jsRequest.episodeIndex) &&
    jsTask.start_us === jsRequest.startUs &&
    jsTask.end_us === jsRequest.endUs &&
    jsTask.state === jsCreate.state;
}

// ---- spool ----

function inspectSpoolDir(strDir) {
  let stDir;
  try {
    stDir = fs.lstatSync(strDir);
  } catch {
    return false;
  }
  if (!stDir.isDirectory() || stDir.isSymbolicLink()) return false;
  if ((stDir.mode & 0o777) !== 0o700) return false;
  const nUid = typeof process.getuid === "function" ? process.getuid() : null;
  const nEuid = typeof process.geteuid === "function" ? process.geteuid() : null;
  if (nUid !== null && stDir.uid !== nUid) return false;
  if (nEuid !== null && stDir.uid !== nEuid) return false;
  return true;
}

function buildTicket(jsRecord) {
  // 顺序与字段名是和 Python consumer 对齐的线上契约，不要随意重排。
  return Buffer.from(JSON.stringify({
    project_id: jsRecord.projectId,
    task_id: jsRecord.taskId,
    kind: jsRecord.kind,
    claim_schema_version: jsRecord.claimSchemaVersion,
    created_at_ms: jsRecord.createdAtMs,
    package_id: jsRecord.packageId,
    source_version: jsRecord.sourceVersion,
    source_manifest_digest: jsRecord.sourceManifestDigest,
    episode_index: jsRecord.episodeIndex,
    start_us: jsRecord.startUs,
    end_us: jsRecord.endUs,
    window_id: jsRecord.windowId,
  }), "utf8");
}

/**
 * 原子发布：同目录 0600 临时文件 + fsync + link（no-replace）+ 可选目录 fsync。
 * 绝不扫描/读取已有 queued task；目标名已存在时 link 以 EEXIST 失败，返回 false。
 */
export function publishDispatch(strDir, jsRecord) {
  if (!inspectSpoolDir(strDir)) return false;
  if (!is32Hex(jsRecord.taskId) ||
      (jsRecord.kind !== kKindAnnotation && jsRecord.kind !== kKindQc) ||
      !Number.isSafeInteger(jsRecord.createdAtMs) ||
      !is32Hex(jsRecord.windowId)) {
    return false;
  }
  const vPayload = buildTicket(jsRecord);
  if (vPayload.length > 4096) return false;
  const strFinal = path.join(strDir, `${jsRecord.kind}-${jsRecord.taskId}.json`);
  const strTmp = path.join(
    strDir, `.tmp-${process.pid}-${randomBytes(8).toString("hex")}`);
  let nFd;
  try {
    nFd = fs.openSync(
      strTmp,
      fs.constants.O_CREAT | fs.constants.O_EXCL | fs.constants.O_WRONLY,
      0o600);
    fs.fchmodSync(nFd, 0o600);
    let nOffset = 0;
    while (nOffset < vPayload.length) {
      nOffset += fs.writeSync(nFd, vPayload, nOffset, vPayload.length - nOffset);
    }
    fs.fsyncSync(nFd);
    fs.closeSync(nFd);
    nFd = undefined;
    try {
      fs.linkSync(strTmp, strFinal);
    } catch (err) {
      // EEXIST 表示已存在同名 ticket；no-replace，绝不覆盖或读取。
      try {
        fs.unlinkSync(strTmp);
      } catch {
        // ignore
      }
      return false;
    }
    try {
      fs.unlinkSync(strTmp);
    } catch {
      // link 已成功，temp 残留不影响最终 ticket；下次扫描不会匹配临时名。
    }
    try {
      const nDirFd = fs.openSync(strDir, "r");
      try {
        fs.fsyncSync(nDirFd);
      } finally {
        fs.closeSync(nDirFd);
      }
    } catch {
      // 目录 fsync 是可选强化；平台不支持时不影响已完成的 link。
    }
    return true;
  } catch {
    if (nFd !== undefined) {
      try {
        fs.closeSync(nFd);
      } catch {
        // ignore
      }
    }
    try {
      fs.unlinkSync(strTmp);
    } catch {
      // ignore
    }
    return false;
  }
}

// ---- response ----

function sendError(res, nStatus, strCode, strMessage) {
  if (res.headersSent || res.writableEnded || res.destroyed) return;
  const vBody = Buffer.from(JSON.stringify({
    error: { code: strCode, message: strMessage },
  }), "utf8");
  res.statusCode = nStatus;
  res.setHeader("content-type", "application/json; charset=utf-8");
  res.setHeader("cache-control", "no-store");
  res.setHeader("content-length", String(vBody.length));
  res.end(vBody);
}

function relayUpstream(res, jsUpstream) {
  if (!jsUpstream.ok || jsUpstream.tooLarge) {
    sendError(res, 502, "ai_dispatch_upstream_unavailable", kUpstreamFailedMessage);
    return;
  }
  const vBody = jsUpstream.body;
  res.statusCode = jsUpstream.status;
  for (const [strKey, vValue] of Object.entries(jsUpstream.headers ?? {})) {
    if (vValue === undefined) continue;
    const strLower = strKey.toLowerCase();
    if (kHopByHopHeaders.has(strLower) || strLower === "content-length") continue;
    try {
      res.setHeader(strKey, vValue);
    } catch {
      // 非法/重复的 hop-by-hop 头直接跳过，不影响正文。
    }
  }
  res.setHeader("cache-control", "no-store");
  res.setHeader("content-length", String(vBody.length));
  res.end(vBody);
}

function readRequestBody(req) {
  return new Promise((resolve) => {
    const vChunks = [];
    let nTotal = 0;
    let bTooLarge = false;
    req.on("data", (chunk) => {
      nTotal += chunk.length;
      if (nTotal > kMaxCreateBodyBytes) {
        bTooLarge = true;
        vChunks.length = 0;
      } else if (!bTooLarge) {
        vChunks.push(chunk);
      }
    });
    req.on("end", () => {
      if (bTooLarge) resolve({ ok: false, tooLarge: true });
      else resolve({ ok: true, body: Buffer.concat(vChunks) });
    });
    req.on("error", () => resolve({ ok: false, tooLarge: false }));
  });
}

// ---- middleware / plugin ----

/**
 * 建立 preview 中间件。所有配置在构造时冻结；配置了 allowlist 时每个请求重新读取。
 * options:
 *   - env: 环境变量对象（默认 process.env）
 *   - now: 返回毫秒时间戳（测试可注入）
 *   - previewPort: 覆盖期望端口；默认取 req.socket.localPort
 */
export function createAiLocalDispatchMiddleware(options = {}) {
  const jsEnv = options.env ?? process.env;
  const strSpoolDir = envValue(jsEnv, "SP_AI_DISPATCH_DIR");
  const strProjectId = envValue(jsEnv, "SP_AI_DISPATCH_PROJECT_ID");
  const strPackagesFile = envValue(jsEnv, "SP_AI_SYNTHETIC_PACKAGES_FILE");
  const strUpstreamRaw = envValue(jsEnv, "SP_API_ORIGIN") || "http://127.0.0.1:18080";
  const jsUpstream = parseUpstreamOrigin(strUpstreamRaw);
  const fnNow = typeof options.now === "function" ? options.now : Date.now;
  const nPortOverride = Number.isInteger(options.previewPort) ? options.previewPort : null;

  async function handleCreate(req, res, nPreviewPort) {
    if (jsUpstream === null || strSpoolDir === null || !isProjectId(strProjectId)) {
      sendError(res, 503, "ai_dispatch_misconfigured",
        "本地测试派发配置无效，未创建任务");
      return;
    }
    const jsBrowser = inspectBrowserRequest(req, nPreviewPort, strProjectId);
    if (!jsBrowser.ok) {
      sendError(res, 403, "ai_dispatch_denied", kDenyMessage);
      return;
    }
    if (!isJsonContentType(req.headers["content-type"])) {
      sendError(res, 415, "ai_dispatch_unsupported_media_type",
        "本地测试派发只接受 application/json");
      return;
    }
    const strLength = singleHeader(req.headers["content-length"]);
    if (strLength !== null) {
      if (!/^\d+$/.test(strLength)) {
        sendError(res, 400, "ai_dispatch_denied", kDenyMessage);
        return;
      }
      if (Number(strLength) > kMaxCreateBodyBytes) {
        req.resume();
        sendError(res, 413, "ai_dispatch_payload_too_large",
          "本地测试派发请求正文超过 16 KiB");
        return;
      }
    }
    const jsBody = await readRequestBody(req);
    if (!jsBody.ok) {
      if (jsBody.tooLarge) {
        sendError(res, 413, "ai_dispatch_payload_too_large",
          "本地测试派发请求正文超过 16 KiB");
      } else {
        sendError(res, 400, "ai_dispatch_denied", kDenyMessage);
      }
      return;
    }
    const jsRequest = decodeCreateRequest(jsBody.body);
    if (jsRequest === null) {
      sendError(res, 403, "ai_dispatch_denied", kDenyMessage);
      return;
    }
    // 白名单是可选的：未配置 SP_AI_SYNTHETIC_PACKAGES_FILE 时不做包限制，只要后端接受的
    // 是全新任务就发布；配置后必须精确命中 pin，缺失/空/不安全一律 fail closed。
    if (strPackagesFile !== null) {
      const jsAllowlist = readSyntheticPackages(strPackagesFile);
      if (!jsAllowlist.ok || !matchesPin(jsAllowlist.pins, jsRequest)) {
        sendError(res, 403, "ai_dispatch_denied", kDenyMessage);
        return;
      }
    }

    const jsCreated = await requestUpstream({
      origin: jsUpstream,
      method: "POST",
      requestPath: "/v1/ai-tasks",
      headers: {
        ...forwardHeaders(req.headers, true),
        "accept-encoding": "identity",
        "content-length": String(jsBody.body.length),
      },
      body: jsBody.body,
    });
    if (!jsCreated.ok || jsCreated.tooLarge) {
      sendError(res, 502, "ai_dispatch_upstream_unavailable", kUpstreamFailedMessage);
      return;
    }
    const jsReceipt = inspectCreateReceipt(
      jsCreated.status, jsCreated.body, strProjectId);
    if (jsReceipt.kind === "relay") {
      relayUpstream(res, jsCreated);
      return;
    }
    if (jsReceipt.kind === "verification_failed") {
      sendError(res, 503, "ai_dispatch_verification_failed", kVerificationFailedMessage);
      return;
    }

    // 回执不是权威：用同一浏览器身份读取任务归属、kind、窗口、状态。
    const jsRead = await requestUpstream({
      origin: jsUpstream,
      method: "GET",
      requestPath: `/v1/ai-tasks/${jsReceipt.taskId}`,
      headers: {
        ...forwardHeaders(req.headers, false),
        "accept-encoding": "identity",
      },
    });
    if (!jsRead.ok || jsRead.tooLarge || jsRead.status !== 200 ||
        !verifyAuthoritativeTask(jsRead.body, strProjectId, jsRequest, jsReceipt)) {
      sendError(res, 503, "ai_dispatch_verification_failed", kVerificationFailedMessage);
      return;
    }

    const nCreatedAtMs = Math.floor(Number(fnNow()));
    if (!Number.isSafeInteger(nCreatedAtMs) || nCreatedAtMs < 0) {
      sendError(res, 503, "ai_dispatch_spool_failed", kSpoolFailedMessage);
      return;
    }
    const bPublished = publishDispatch(strSpoolDir, {
      projectId: strProjectId,
      taskId: jsReceipt.taskId,
      kind: jsRequest.kind,
      claimSchemaVersion: jsRequest.claimSchemaVersion,
      createdAtMs: nCreatedAtMs,
      packageId: jsRequest.packageId,
      sourceVersion: jsRequest.sourceVersion,
      sourceManifestDigest: jsRequest.sourceManifestDigest,
      episodeIndex: jsRequest.episodeIndex,
      startUs: jsRequest.startUs,
      endUs: jsRequest.endUs,
      windowId: jsReceipt.windowId,
    });
    if (!bPublished) {
      sendError(res, 503, "ai_dispatch_spool_failed", kSpoolFailedMessage);
      return;
    }
    relayUpstream(res, jsCreated);
  }

  return function aiLocalDispatchMiddleware(req, res, next) {
    const strUrl = typeof req.url === "string" ? req.url : "";
    const jsPath = classifyAiTaskPath(strUrl);
    if (req.method === "POST" && jsPath.kind === "alias") {
      sendError(res, 403, "ai_dispatch_denied", kDenyMessage);
      return;
    }
    if (req.method !== "POST" || jsPath.kind !== "exact") {
      next();
      return;
    }
    const nPreviewPort = nPortOverride ??
      (Number.isInteger(req.socket?.localPort) ? req.socket.localPort : null);
    handleCreate(req, res, nPreviewPort).catch(() => {
      sendError(res, 502, "ai_dispatch_upstream_unavailable", kUpstreamFailedMessage);
    });
  };
}

/**
 * Vite 插件：只在 preview 安装；不注册 dev server。
 * 调用方负责仅在 isAiLocalDispatchConfigured(env) 为真时加入 plugins。
 */
export function createAiLocalDispatchPlugin(options = {}) {
  const fnMiddleware = createAiLocalDispatchMiddleware(options);
  return {
    name: "sp-ai-local-dispatch",
    configurePreviewServer(server) {
      // 该 hook 在 Vite 内置 CORS/Host/Proxy 之前执行，因此能先于代理拦截 create。
      server.middlewares.use(fnMiddleware);
    },
  };
}
