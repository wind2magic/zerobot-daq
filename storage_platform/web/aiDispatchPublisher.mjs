// 本机 Vite preview 的 AI 派发票据发布器（producer 侧，观察者模式）。
//
// 合同来自 `worker/sp_worker/ai_dispatch.py`：票据是 spool 目录下
// `<kind>-<task_id>.json` 的 0600 普通文件，JSON 恰好五个键：
//
//   {
//     "project_id": <32 lowercase hex>,
//     "task_id": <32 lowercase hex>,
//     "kind": "qc" | "annotation",
//     "claim_schema_version": 2 | 3,
//     "created_at_ms": <non-bool integer epoch milliseconds>
//   }
//
// 发布器**从不创建任务**、从不绕过后端鉴权：它只挂在 preview 的 `/v1`
// 代理上，观察浏览器发出的 `POST /v1/ai-tasks`，仅当后端**自己**以 201
// 接受了「全新」任务（`replayed === false`）时，才把票据原子写入同用户
// 0700 私有 spool。合成白名单是可选的：未设置时不做包选择门控（相信后端
// 已校验的三元组）；设置后要求请求三元组精确命中本机白名单。
//
// 失败一律 fail-closed：不重试、不扫描旧队列、不补跑、不影响转发给浏览器
// 的请求/响应。日志最多每个决策一行，且绝不包含请求/响应正文、请求头、
// 租约 token、凭据或 manifest digest。

import * as fs from "node:fs";
import { randomBytes } from "node:crypto";
import { join as pathJoin } from "node:path";

export const kDispatchEnv = Object.freeze({
  dir: "SP_AI_DISPATCH_DIR",
  projectId: "SP_AI_DISPATCH_PROJECT_ID",
  allowlist: "SP_AI_SYNTHETIC_PACKAGES_FILE",
});

/** 机器可读的稳定跳过码（日志只输出这些码，不输出值）。 */
export const kReason = Object.freeze({
  projectIdInvalid: "project-id-invalid",
  status: "status",
  replayed: "replayed",
  executionUnsupported: "execution-unsupported",
  taskIdInvalid: "task-id-invalid",
  taskKindInvalid: "task-kind-invalid",
  requestIncomplete: "request-incomplete",
  requestBodyInvalid: "request-body-invalid",
  requestIdentityInvalid: "request-identity-invalid",
  responseBodyInvalid: "response-body-invalid",
  bodyOversize: "body-oversize",
  allowlistUnreadable: "allowlist-unreadable",
  allowlistInsecure: "allowlist-insecure",
  allowlistInvalid: "allowlist-invalid",
  allowlistEmpty: "allowlist-empty",
  allowlistMiss: "allowlist-miss",
  spoolInvalid: "spool-invalid",
  ticketExists: "ticket-exists",
  ticketInvalid: "ticket-invalid",
  writeFailed: "write-failed",
  internal: "internal",
});

export const kMaxBodyBytes = 65536;
export const kMaxAllowlistBytes = 1024 * 1024;

const kMinTicketBytes = 2;
const kMaxTicketBytes = 4096;
const kTargetPath = "/v1/ai-tasks";
const kReId32 = /^[0-9a-f]{32}$/;
const kReDigest64 = /^[0-9a-f]{64}$/;

const kFlags = fs.constants;
const kNoFollow = typeof kFlags.O_NOFOLLOW === "number" ? kFlags.O_NOFOLLOW : 0;
const kCloExec = typeof kFlags.O_CLOEXEC === "number" ? kFlags.O_CLOEXEC : 0;
const kDirectory = typeof kFlags.O_DIRECTORY === "number" ? kFlags.O_DIRECTORY : 0;

function currentEuid() {
  return typeof process.geteuid === "function" ? process.geteuid() : -1;
}

function readNonEmpty(value) {
  return typeof value === "string" && value.length > 0 ? value : null;
}

function logLine(logger, message) {
  try {
    logger(message);
  } catch {
    // 日志失败绝不能影响代理或发布流程。
  }
}

function defaultLogger(message) {
  try {
    process.stderr.write(`${message}\n`);
  } catch {
    // ignore
  }
}

function requestPath(url) {
  if (typeof url !== "string") return "";
  const nQuery = url.indexOf("?");
  return nQuery < 0 ? url : url.slice(0, nQuery);
}

function toBuffer(chunk, encoding) {
  if (Buffer.isBuffer(chunk)) return chunk;
  if (typeof chunk === "string") {
    return Buffer.from(chunk, typeof encoding === "string" ? encoding : "utf8");
  }
  if (chunk instanceof Uint8Array) return Buffer.from(chunk);
  return null;
}

function parseJsonObject(buf) {
  let value;
  try {
    value = JSON.parse(buf.toString("utf8"));
  } catch {
    return null;
  }
  if (value === null || typeof value !== "object" || Array.isArray(value)) {
    return null;
  }
  return value;
}

function captureChunk(sink, chunk, encoding) {
  if (sink.oversize || sink.invalid) return;
  if (chunk === undefined || chunk === null || typeof chunk === "function") return;
  const buf = toBuffer(chunk, encoding);
  if (buf === null) {
    sink.invalid = true;
    return;
  }
  sink.bytes += buf.length;
  if (sink.bytes > kMaxBodyBytes) {
    sink.oversize = true;
    sink.chunks.length = 0;
    return;
  }
  sink.chunks.push(buf);
}

function readIdentity(body) {
  if (typeof body.package_id !== "string" || !kReId32.test(body.package_id)) {
    return null;
  }
  if (
    typeof body.source_version !== "number" ||
    !Number.isInteger(body.source_version) ||
    body.source_version <= 0
  ) {
    return null;
  }
  if (
    typeof body.source_manifest_digest !== "string" ||
    !kReDigest64.test(body.source_manifest_digest)
  ) {
    return null;
  }
  return {
    package_id: body.package_id,
    source_version: body.source_version,
    source_manifest_digest: body.source_manifest_digest,
  };
}

/**
 * 解析环境变量门控。
 *
 * `SP_AI_DISPATCH_DIR` 与 `SP_AI_DISPATCH_PROJECT_ID` 必须同时非空才启用；
 * 缺任一个都静默不启用（`reason: null`）。`SP_AI_SYNTHETIC_PACKAGES_FILE`
 * 是可选的：未设置或为空串时 `allowlistFile === null`，表示不做包选择门控。
 * `SP_AI_DISPATCH_PROJECT_ID` 非法时 fail-closed 并返回稳定原因码。
 */
export function resolveDispatchConfig(env = process.env) {
  const source = env !== null && typeof env === "object" ? env : {};
  const dir = readNonEmpty(source[kDispatchEnv.dir]);
  const projectId = readNonEmpty(source[kDispatchEnv.projectId]);
  const allowlistFile = readNonEmpty(source[kDispatchEnv.allowlist]);
  if (dir === null || projectId === null) {
    return { config: null, reason: null };
  }
  if (!kReId32.test(projectId)) {
    return { config: null, reason: kReason.projectIdInvalid };
  }
  return {
    config: Object.freeze({ spoolDir: dir, projectId, allowlistFile }),
    reason: null,
  };
}

/**
 * 每请求重读合成白名单；任何异常都返回 `ok: false`（fail-closed）。
 * 空数组合法，语义是「不接受任何任务」。
 */
function loadSyntheticAllowlist(filePath) {
  const euid = currentEuid();
  let nFd;
  try {
    nFd = fs.openSync(
      filePath,
      kFlags.O_RDONLY | kNoFollow | kCloExec,
    );
  } catch {
    return { ok: false, reason: kReason.allowlistUnreadable };
  }
  try {
    let st;
    try {
      st = fs.fstatSync(nFd);
    } catch {
      return { ok: false, reason: kReason.allowlistUnreadable };
    }
    if (!st.isFile() || st.uid !== euid) {
      return { ok: false, reason: kReason.allowlistInsecure };
    }
    if ((st.mode & 0o077) !== 0) {
      return { ok: false, reason: kReason.allowlistInsecure };
    }
    if (st.size > kMaxAllowlistBytes) {
      return { ok: false, reason: kReason.allowlistInvalid };
    }
    let buf;
    try {
      buf = fs.readFileSync(nFd);
    } catch {
      return { ok: false, reason: kReason.allowlistUnreadable };
    }
    if (buf.length > kMaxAllowlistBytes) {
      return { ok: false, reason: kReason.allowlistInvalid };
    }
    let data;
    try {
      data = JSON.parse(buf.toString("utf8"));
    } catch {
      return { ok: false, reason: kReason.allowlistInvalid };
    }
    if (!Array.isArray(data)) {
      return { ok: false, reason: kReason.allowlistInvalid };
    }
    const items = [];
    for (const item of data) {
      if (item === null || typeof item !== "object" || Array.isArray(item)) {
        return { ok: false, reason: kReason.allowlistInvalid };
      }
      const strPackageId = item.package_id;
      const nSourceVersion = item.source_version;
      const strDigest = item.source_manifest_digest;
      if (typeof strPackageId !== "string" || !kReId32.test(strPackageId)) {
        return { ok: false, reason: kReason.allowlistInvalid };
      }
      if (
        typeof nSourceVersion !== "number" ||
        !Number.isInteger(nSourceVersion) ||
        nSourceVersion <= 0
      ) {
        return { ok: false, reason: kReason.allowlistInvalid };
      }
      if (typeof strDigest !== "string" || !kReDigest64.test(strDigest)) {
        return { ok: false, reason: kReason.allowlistInvalid };
      }
      items.push({
        package_id: strPackageId,
        source_version: nSourceVersion,
        source_manifest_digest: strDigest,
      });
    }
    return { ok: true, items };
  } finally {
    try {
      fs.closeSync(nFd);
    } catch {
      // ignore
    }
  }
}

function fsyncDir(nFd) {
  try {
    fs.fsyncSync(nFd);
  } catch {
    // 目录 fsync 失败不回滚已完成的 link；最多影响崩溃后的持久性。
  }
}

/**
 * 原子、不覆盖地写入票据：temp 文件 + `link`（EEXIST 视为已有票据）。
 * spool 目录必须已存在、属当前 euid、无 group/other 位；绝不创建或 chmod。
 */
function writeTicket(dirPath, fileName, body) {
  const euid = currentEuid();
  let nDirFd;
  try {
    nDirFd = fs.openSync(dirPath, kFlags.O_RDONLY | kDirectory | kNoFollow | kCloExec);
  } catch {
    return { ok: false, reason: kReason.spoolInvalid };
  }
  try {
    let stDir;
    try {
      stDir = fs.fstatSync(nDirFd);
    } catch {
      return { ok: false, reason: kReason.spoolInvalid };
    }
    if (!stDir.isDirectory() || stDir.uid !== euid || (stDir.mode & 0o077) !== 0) {
      return { ok: false, reason: kReason.spoolInvalid };
    }

    const strTmpPath = pathJoin(dirPath, `.publish-${randomBytes(16).toString("hex")}`);
    const strTargetPath = pathJoin(dirPath, fileName);
    let nTmpFd;
    try {
      nTmpFd = fs.openSync(
        strTmpPath,
        kFlags.O_CREAT | kFlags.O_EXCL | kFlags.O_WRONLY | kNoFollow | kCloExec,
        0o600,
      );
    } catch {
      return { ok: false, reason: kReason.writeFailed };
    }
    try {
      fs.writeFileSync(nTmpFd, body);
      fs.fsyncSync(nTmpFd);
    } catch {
      try {
        fs.closeSync(nTmpFd);
      } catch {
        // ignore
      }
      try {
        fs.unlinkSync(strTmpPath);
      } catch {
        // ignore
      }
      return { ok: false, reason: kReason.writeFailed };
    }
    try {
      fs.closeSync(nTmpFd);
    } catch {
      // ignore
    }

    let strFailure = null;
    try {
      fs.linkSync(strTmpPath, strTargetPath);
    } catch (error) {
      strFailure = error && error.code === "EEXIST"
        ? kReason.ticketExists
        : kReason.writeFailed;
    } finally {
      try {
        fs.unlinkSync(strTmpPath);
      } catch {
        // temp 可能已被外部清理；忽略。
      }
    }
    fsyncDir(nDirFd);
    if (strFailure !== null) return { ok: false, reason: strFailure };
    return { ok: true };
  } finally {
    try {
      fs.closeSync(nDirFd);
    } catch {
      // ignore
    }
  }
}

/**
 * 创建发布器；未满足门控时返回 `null`。
 *
 * @param {Record<string, string | undefined>} [env]
 * @param {{ logger?: (message: string) => void, now?: () => number }} [options]
 * @returns {{ enabled: true, config: object, configure: (proxy: any) => void } | null}
 */
export function createAiDispatchPublisher(env = process.env, options = {}) {
  const jsOptions = options !== null && typeof options === "object" ? options : {};
  const logger = typeof jsOptions.logger === "function" ? jsOptions.logger : defaultLogger;
  const nowFn = typeof jsOptions.now === "function" ? jsOptions.now : Date.now;

  const resolved = resolveDispatchConfig(env);
  if (resolved.config === null) {
    if (resolved.reason !== null) {
      logLine(logger, `ai-dispatch: disabled reason=${resolved.reason}`);
    }
    return null;
  }

  const config = resolved.config;
  const requestStates = new WeakMap();
  let bAttached = false;

  const skip = (reason) => {
    logLine(logger, `ai-dispatch: skipped reason=${reason}`);
  };

  const publish = (taskId, taskKind, requestBody) => {
    const strKind = taskKind === "ANNOTATION_CANDIDATE" ? "annotation" : "qc";
    const nSchema = strKind === "annotation"
      ? 2
      : (requestBody.qc_scope === "episode_sync" ? 3 : 2);
    let nCreatedAtMs = nowFn();
    if (
      typeof nCreatedAtMs !== "number" ||
      !Number.isInteger(nCreatedAtMs)
    ) {
      nCreatedAtMs = Date.now();
    }

    // 键按字典序插入，等价于 sort_keys=True + 紧凑分隔符。
    const jsTicket = {
      claim_schema_version: nSchema,
      created_at_ms: nCreatedAtMs,
      kind: strKind,
      project_id: config.projectId,
      task_id: taskId,
    };
    let strSerialized;
    try {
      strSerialized = JSON.stringify(jsTicket);
    } catch {
      skip(kReason.ticketInvalid);
      return;
    }
    const bufBody = Buffer.from(strSerialized, "utf8");
    if (bufBody.length < kMinTicketBytes || bufBody.length > kMaxTicketBytes) {
      skip(kReason.ticketInvalid);
      return;
    }
    const jsResult = writeTicket(
      config.spoolDir,
      `${strKind}-${taskId}.json`,
      bufBody,
    );
    if (jsResult.ok) {
      logLine(logger, `ai-dispatch: published kind=${strKind} task=${taskId}`);
      return;
    }
    skip(jsResult.reason);
  };

  const finishRequest = (state) => {
    if (state.finished) return;
    state.finished = true;
    try {
      if (state.statusCode !== 201) {
        skip(kReason.status);
        return;
      }
      if (state.oversize || state.response.oversize) {
        skip(kReason.bodyOversize);
        return;
      }
      if (!state.done) {
        skip(kReason.requestIncomplete);
        return;
      }
      if (state.invalid) {
        skip(kReason.requestBodyInvalid);
        return;
      }
      if (state.response.invalid) {
        skip(kReason.responseBodyInvalid);
        return;
      }

      const jsResponse = parseJsonObject(Buffer.concat(state.response.chunks));
      if (jsResponse === null) {
        skip(kReason.responseBodyInvalid);
        return;
      }
      if (jsResponse.replayed !== false) {
        skip(kReason.replayed);
        return;
      }
      if (jsResponse.execution_supported === false) {
        skip(kReason.executionUnsupported);
        return;
      }
      const strTaskId = jsResponse.task_id;
      if (typeof strTaskId !== "string" || !kReId32.test(strTaskId)) {
        skip(kReason.taskIdInvalid);
        return;
      }

      const jsRequest = parseJsonObject(Buffer.concat(state.chunks));
      if (jsRequest === null) {
        skip(kReason.requestBodyInvalid);
        return;
      }
      const strTaskKind = jsRequest.task_kind;
      if (strTaskKind !== "ANNOTATION_CANDIDATE" && strTaskKind !== "QC_ADVISORY") {
        skip(kReason.taskKindInvalid);
        return;
      }
      // 白名单可选：设置时才校验请求三元组；未设置时不做包选择门控，
      // 也不要求请求体携带这三个字段（后端已经校验过）。
      if (config.allowlistFile !== null) {
        const jsIdentity = readIdentity(jsRequest);
        if (jsIdentity === null) {
          skip(kReason.requestIdentityInvalid);
          return;
        }

        // 每请求重读白名单，允许操作者在 preview 运行期间更新。
        const jsAllowlist = loadSyntheticAllowlist(config.allowlistFile);
        if (!jsAllowlist.ok) {
          skip(jsAllowlist.reason);
          return;
        }
        if (jsAllowlist.items.length === 0) {
          skip(kReason.allowlistEmpty);
          return;
        }
        const bMatched = jsAllowlist.items.some((item) =>
          item.package_id === jsIdentity.package_id &&
          item.source_version === jsIdentity.source_version &&
          item.source_manifest_digest === jsIdentity.source_manifest_digest);
        if (!bMatched) {
          skip(kReason.allowlistMiss);
          return;
        }
      }

      publish(strTaskId, strTaskKind, jsRequest);
    } catch {
      skip(kReason.internal);
    }
  };

  const onProxyReq = (proxyReq, req) => {
    try {
      if (!req || req.method !== "POST") return;
      if (requestPath(req.url) !== kTargetPath) return;
      if (
        !proxyReq ||
        typeof proxyReq.write !== "function" ||
        typeof proxyReq.end !== "function"
      ) {
        return;
      }
      if (requestStates.has(req)) return;

      const state = {
        chunks: [],
        bytes: 0,
        oversize: false,
        invalid: false,
        done: false,
        statusCode: 0,
        response: { chunks: [], bytes: 0, oversize: false, invalid: false },
        finished: false,
      };
      requestStates.set(req, state);

      const fnWrite = proxyReq.write;
      const fnEnd = proxyReq.end;

      proxyReq.write = function write(chunk, encoding, callback) {
        try {
          captureChunk(state, chunk, encoding);
        } catch {
          state.invalid = true;
        }
        return fnWrite.call(this, chunk, encoding, callback);
      };

      proxyReq.end = function end(chunk, encoding, callback) {
        try {
          if (typeof chunk === "function") {
            state.done = true;
            return fnEnd.call(this, chunk);
          }
          if (typeof encoding === "function") {
            captureChunk(state, chunk, undefined);
            state.done = true;
            return fnEnd.call(this, chunk, encoding);
          }
          captureChunk(state, chunk, encoding);
          state.done = true;
        } catch {
          state.invalid = true;
        }
        return fnEnd.call(this, chunk, encoding, callback);
      };
    } catch {
      // 观察失败绝不能破坏转发。
    }
  };

  const onProxyRes = (proxyRes, req) => {
    try {
      if (!proxyRes || typeof proxyRes.on !== "function") return;
      const state = requestStates.get(req);
      if (!state || state.finished) return;
      state.statusCode = typeof proxyRes.statusCode === "number"
        ? proxyRes.statusCode
        : 0;
      proxyRes.on("data", (chunk) => {
        try {
          captureChunk(state.response, chunk, undefined);
        } catch {
          state.response.invalid = true;
        }
      });
      proxyRes.on("end", () => {
        try {
          finishRequest(state);
        } catch {
          skip(kReason.internal);
        }
      });
      proxyRes.on("error", () => {
        state.finished = true;
      });
    } catch {
      // 观察失败绝不能破坏转发。
    }
  };

  const configure = (proxy) => {
    if (bAttached) return;
    if (!proxy || typeof proxy.on !== "function") return;
    bAttached = true;
    proxy.on("proxyReq", onProxyReq);
    proxy.on("proxyRes", onProxyRes);
    // 仅在 preview 真正接线时确认；dev server 不调用 configure，故不误报。
    const strPackages = config.allowlistFile === null ? "any" : "allowlist";
    logLine(logger, `ai-dispatch: enabled packages=${strPackages}`);
  };

  return Object.freeze({
    enabled: true,
    config,
    configure,
  });
}

export default createAiDispatchPublisher;
