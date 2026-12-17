/**
 * OpenAI Responses / Chat Completions 管理配置的客户端调用。
 *
 * 为什么单独成文件：这些端点只被管理员的 AI 设置页使用，放在 ApiClient 里会让首屏
 * 入口 chunk 承担低频页面的体积（P1-10）。ApiClient 只保留公开的 `send` 转发口，
 * 凭据、CSRF、项目绑定与请求超时仍由它统一处理。
 *
 * 与并行后端的约定：
 * - GET  `/v1/admin/ai/openai-config`
 *   → `{configured, revision, base_url, protocol, model, expected_response_model}`。
 *   未配置时 revision=0，model / expected_response_model 为 null，base_url 为官方默认根。
 * - PUT  同路径，请求体
 *   `{expected_revision, base_url, protocol, model, expected_response_model}`；Chat 另带输出配置。
 *   写请求必须带 Idempotency-Key；键是否复用由页面按用户意图决定。
 * - 模型目录查询将 API Key 作为一次性敏感请求体发给管理员接口；请求不缓存、不跟随重定向，
 *   不保存到配置。Worker 运行时密钥仍由运维在部署机用 `python -m sp_worker.ai_configure_key` 本地绑定。
 * - PUT 的响应正文未在本切片固定为同一快照，因此调用方不依赖它；成功后重新 GET
 *   读取权威 revision，避免把未约定的响应体当成当前状态。
 */

import type { RequestOptions } from "./client";

/** 管理配置端点。 */
export const kOpenAiConfigPath = "/v1/admin/ai/openai-config";
/** OpenAI 兼容模型目录查询路径。 */
export const kOpenAiModelsPath = "/v1/admin/ai/openai-models";
/** 外部协议字面量；Responses 为默认，正式项目试点使用 R4 Chat。 */
export const kOpenAiProtocol = "openai_response";
export const kOpenAiChatProtocol = "chat_completions";
export type OpenAiProtocol = typeof kOpenAiProtocol | typeof kOpenAiChatProtocol;
export const kOpenAiReasoningEfforts = ["default", "none", "low", "medium", "high"] as const;
export type OpenAiReasoningEffort = typeof kOpenAiReasoningEfforts[number];
export const kOpenAiMaxDeclaredTokens = 10_000_000;


interface OpenAiModelParameters {
  reasoning_effort?: OpenAiReasoningEffort;
  context_window_tokens?: number | null;
  max_output_window_tokens?: number | null;
}
/** 官方默认根；未配置时界面用它填充空值，服务端仍会做最终规范化。 */
export const kOfficialOpenAiBaseUrl = "https://api.openai.com/v1";
/** r4.codes 第三方网关；只接受这个精确地址，不接受等价变体。 */
export const kR4OpenAiBaseUrl = "https://api.r4.codes/v1";

export type OpenAiEndpointKind = "official" | "r4";

export interface OpenAiEndpointPreset {
  kind: OpenAiEndpointKind;
  name: string;
  base_url: string;
  third_party: boolean;
}

/** 设置页只允许的两个命名端点；不让用户输入任意 host/userinfo/port/path。 */
export const kOpenAiEndpointPresets: readonly OpenAiEndpointPreset[] = [
  {
    kind: "official",
    name: "OpenAI 官方（api.openai.com）",
    base_url: kOfficialOpenAiBaseUrl,
    third_party: false,
  },
  {
    kind: "r4",
    name: "r4.codes（第三方网关）",
    base_url: kR4OpenAiBaseUrl,
    third_party: true,
  },
];

const kBaseUrlNotice =
  `只接受两个命名端点：OpenAI 官方根 ${kOfficialOpenAiBaseUrl}，` +
  `或第三方网关 ${kR4OpenAiBaseUrl}（r4.codes 只接受精确地址）。`;

/**
 * 两个命名端点之一；未配置/空值按官方默认处理，其他地址返回 null。
 *
 * @param strRaw 服务端返回的 base_url 或表单值。
 * @returns 命名端点；不属于两个命名端点时为 null。
 */
export function classifyOpenAiBaseUrl(strRaw: string | null | undefined): OpenAiEndpointKind | null {
  if (strRaw === null || strRaw === undefined || strRaw.trim() === "") return "official";
  try {
    return normalizeOpenAiBaseUrl(strRaw) === kR4OpenAiBaseUrl ? "r4" : "official";
  } catch {
    return null;
  }
}

/**
 * 取命名端点的规范地址。
 *
 * @param strKind 命名端点。
 * @returns 规范地址。
 */
export function openAiEndpointPreset(strKind: OpenAiEndpointKind): OpenAiEndpointPreset {
  const preset = kOpenAiEndpointPresets.find((item) => item.kind === strKind);
  if (preset === undefined) throw new TypeError("未知的 AI 命名端点");
  return preset;
}

/** GET 返回的管理视图；不含任何密钥值。 */
export interface OpenAiConfigSnapshot extends OpenAiModelParameters {
  configured: boolean;
  revision: number;
  base_url: string | null;
  protocol: OpenAiProtocol;
  model: string | null;
  expected_response_model: string | null;
  activation_sha256?: string | null;
  output_mode?: string | null;
  chat_token_field?: string | null;
}

/** 一次性模型目录查询结果。 */
export interface OpenAiModelCatalog {
  models: Array<{ id: string }>;
}

/** PUT 请求体。 */
export interface OpenAiConfigInput extends OpenAiModelParameters {
  expected_revision: number;
  base_url: string;
  protocol: OpenAiProtocol;
  model: string;
  expected_response_model: string;
  output_mode?: "prompt_json";
  chat_token_field?: "max_tokens";
}

/** 本适配器实际用到的客户端能力：只转发请求。 */
export type RequestSender = {
  send<T>(strMethod: string, strPath: string, jsOptions?: RequestOptions): Promise<T>;
};

/**
 * 规范化 base_url。
 *
 * - 官方：接受官方根及等价写法（主机大小写、空/斜杠根、`/v1`/`/v1/`、显式 :443），
 *   归一成 `https://api.openai.com/v1`。这与后端允许的官方等价写法一致。
 * - r4.codes：只接受精确的 `https://api.r4.codes/v1`；末尾 `/`、端口、大小写、
 *   userinfo、查询/片段或其它路径一律拒绝，避免把变体当成另一个配置。
 * - 其它任意主机/路径不在本设置页范围内，直接拒绝。
 *
 * @param strRaw 用户输入或服务端值。
 * @returns 两个命名端点之一的规范地址。
 * @throws TypeError 输入不是可接受的命名端点。
 */
export function normalizeOpenAiBaseUrl(strRaw: string): string {
  if (typeof strRaw !== "string") {
    throw new TypeError(`base_url 必须是字符串。${kBaseUrlNotice}`);
  }
  const strBaseUrl = strRaw.trim();
  if (strBaseUrl === "") {
    throw new TypeError(`base_url 不能为空。${kBaseUrlNotice}`);
  }
  // r4.codes 是命名第三方端点，只认精确地址；先于通用 URL 解析判断，
  // 这样末尾 /、端口、大小写等变体会得到明确拒绝，而不是被归一成另一个地址。
  if (strBaseUrl === kR4OpenAiBaseUrl) return kR4OpenAiBaseUrl;

  let hUrl: URL;
  try {
    hUrl = new URL(strBaseUrl);
  } catch {
    throw new TypeError(`base_url 不是可解析的地址。${kBaseUrlNotice}`);
  }
  if (hUrl.hostname.toLowerCase() === "api.r4.codes") {
    throw new TypeError(
      `r4.codes 只接受精确的 ${kR4OpenAiBaseUrl}；` +
      "不接受末尾 /、端口、大小写、userinfo、查询/片段或其它路径。",
    );
  }
  if (hUrl.protocol !== "https:") {
    throw new TypeError(`base_url 必须使用 HTTPS。${kBaseUrlNotice}`);
  }
  if (hUrl.username !== "" || hUrl.password !== "") {
    throw new TypeError(`base_url 不能包含凭据。${kBaseUrlNotice}`);
  }
  if (hUrl.hostname.toLowerCase() !== "api.openai.com") {
    throw new TypeError(`base_url 主机不是批准的命名端点。${kBaseUrlNotice}`);
  }
  // URL 会把显式 :443 归一成空端口；其它端口仍会保留，必须拒绝。
  if (hUrl.port !== "") {
    throw new TypeError(`base_url 端口只能是 443 或省略。${kBaseUrlNotice}`);
  }
  // URL 也会把空的 ":" 端口归一掉；显式空端口仍是变体，按后端口径拒绝。
  const optAuthority = /^[a-z][a-z0-9+.-]*:\/\/([^/?#]*)(?:[/?#]|$)/i.exec(strBaseUrl);
  if (optAuthority !== null && optAuthority[1].endsWith(":")) {
    throw new TypeError(`base_url 端口不能为空。${kBaseUrlNotice}`);
  }
  // 显式空 query/fragment（例如结尾的 "?"）也按后端口径拒绝，不能因 URL 规范化而放过。
  if (strBaseUrl.includes("?") || strBaseUrl.includes("#") ||
      hUrl.search !== "" || hUrl.hash !== "") {
    throw new TypeError(`base_url 不能包含查询或片段。${kBaseUrlNotice}`);
  }
  // 后端允许官方空/斜杠根与 /v1、/v1/ 等价写法；界面统一归一成官方 /v1。
  // 用原始路径判断，不能只看 URL.pathname：WHATWG URL 会把 `/v1/..`、`/foo/..`
  // 归一成 `/`，从而把后端会拒绝的路径悄悄放进官方根。
  const nScheme = strBaseUrl.indexOf("://");
  const strAfterScheme = nScheme >= 0 ? strBaseUrl.slice(nScheme + 3) : strBaseUrl;
  const nPathStart = strAfterScheme.indexOf("/");
  const strRawPath = nPathStart < 0 ? "" : strAfterScheme.slice(nPathStart);
  if (strRawPath !== "" && strRawPath !== "/" && strRawPath !== "/v1" &&
      strRawPath !== "/v1/") {
    throw new TypeError(`base_url 路径只能是根或 /v1。${kBaseUrlNotice}`);
  }
  return kOfficialOpenAiBaseUrl;
}

/**
 * 规范化并校验写入意图。
 *
 * - 去掉首尾空白；当前页面仅为 R4 提供 Chat 生产配置。
 * - 响应模型留空时显式填成同一个 model，避免服务端在“缺失”和“同名”之间猜测。
 * - base_url 归一成官方根；等价写法不会作为另一个端点发送。
 *
 * @param jsInput 页面提交的原始输入。
 * @returns 可直接发送的请求体。
 * @throws TypeError 输入不满足本地最低约束。
 */
export function normalizeOpenAiConfigInput(jsInput: OpenAiConfigInput): OpenAiConfigInput {
  if (!Number.isSafeInteger(jsInput.expected_revision) || jsInput.expected_revision < 0) {
    throw new TypeError("expected_revision 必须是非负整数");
  }
  if (jsInput.protocol !== kOpenAiProtocol && jsInput.protocol !== kOpenAiChatProtocol) {
    throw new TypeError("请选择 Responses 或 Chat Completions");
  }
  const strBaseUrl = normalizeOpenAiBaseUrl(jsInput.base_url);
  const strModel = jsInput.model.trim();
  if (strModel === "") throw new TypeError("model 不能为空");
  const strExpected = jsInput.expected_response_model.trim() || strModel;
  const effort = jsInput.reasoning_effort;
  const context = jsInput.context_window_tokens;
  const output = jsInput.max_output_window_tokens;
  if (effort !== undefined && !kOpenAiReasoningEfforts.includes(effort)) {
    throw new TypeError("思考等级无效。");
  }
  for (const value of [context, output]) {
    if (value != null && (!Number.isSafeInteger(value) || value <= 0 || value > kOpenAiMaxDeclaredTokens)) {
      throw new TypeError("模型窗口须为 1–10000000 的整数，或留空。");
    }
  }
  if (context != null && output != null && output > context) {
    throw new TypeError("最大输出窗口不能超过上下文长度。");
  }
  const config: OpenAiConfigInput = {
    expected_revision: jsInput.expected_revision,
    base_url: strBaseUrl,
    protocol: jsInput.protocol,
    model: strModel,
    expected_response_model: strExpected,
    ...(effort !== undefined ? { reasoning_effort: effort } : {}),
    ...(context !== undefined ? { context_window_tokens: context } : {}),
    ...(output !== undefined ? { max_output_window_tokens: output } : {}),
  };
  if (jsInput.protocol === kOpenAiChatProtocol) {
    if (strBaseUrl !== kR4OpenAiBaseUrl) throw new TypeError("当前 Chat protocol 只支持 r4.codes。");
    return { ...config, output_mode: "prompt_json", chat_token_field: "max_tokens" };
  }
  return config;
}

/**
 * 管理员 AI 配置端点。
 *
 * Props 要点：
 * - `api` 必须已绑定当前会话；管理员身份由页面与接口层复核。
 * - 只调用公开的 `send`，不直接发 fetch，CSRF 与超时仍由 ApiClient 统一处理。
 */
export class OpenAiConfigApi {
  constructor(private readonly api: RequestSender) {}

  /** 读取当前配置；未配置时返回 revision=0 的快照。 */
  getConfig(signal?: AbortSignal): Promise<OpenAiConfigSnapshot> {
    return this.api.send("GET", kOpenAiConfigPath, { signal });
  }

  /**
   * 查询当前端点可用的模型；API Key 只进入此敏感请求，不进入配置保存。
   */
  listModels(
    strBaseUrl: string,
    strApiKey: string,
    signal?: AbortSignal,
  ): Promise<OpenAiModelCatalog> {
    let strCanonicalBaseUrl: string;
    try {
      strCanonicalBaseUrl = normalizeOpenAiBaseUrl(strBaseUrl);
    } catch (err) {
      return Promise.reject(err);
    }
    if (strApiKey.length < 1 || strApiKey.length > 512 || /[^\x21-\x7e]/.test(strApiKey)) {
      return Promise.reject(new TypeError("API Key 必须是 1–512 个可见 ASCII 字符"));
    }
    return this.api.send("POST", kOpenAiModelsPath, {
      json: { base_url: strCanonicalBaseUrl, api_key: strApiKey },
      signal,
      sensitive: true,
    });
  }


  /**
   * 保存配置。
   *
   * @param jsInput 页面输入。
   * @param strIdempotencyKey 本次用户意图的幂等键；由页面明确生成/复用。
   * @param signal 可取消信号。
   * @returns 原始响应；调用方成功后重新 GET，不假定响应正文形状。
   */
  saveConfig(
    jsInput: OpenAiConfigInput,
    strIdempotencyKey: string,
    signal?: AbortSignal,
  ): Promise<unknown> {
    if (strIdempotencyKey.trim() === "") {
      return Promise.reject(new TypeError("Idempotency-Key 不能为空"));
    }
    let jsBody: OpenAiConfigInput;
    try {
      jsBody = normalizeOpenAiConfigInput(jsInput);
    } catch (err) {
      return Promise.reject(err);
    }
    return this.api.send("PUT", kOpenAiConfigPath, {
      json: jsBody,
      idempotencyKey: strIdempotencyKey,
      signal,
    });
  }
}
