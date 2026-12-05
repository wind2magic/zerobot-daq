#pragma once

/**
 * @file ai_openai_catalog.h
 * @brief OpenAI 兼容 `/models` 目录的有界 HTTPS 查询（只读，不落盘）。
 *
 * 边界：
 *   - 调用方必须先用 `ai::normalizeOpenAiBaseUrl` 把用户输入收敛到官方/具名白名单，
 *     再把规范化根传进来；本模块只负责拼 `/models` 并发起一次 GET。
 *   - API Key 只作为本次调用的内存参数存在：不写日志、不回显、不进入任何持久化路径。
 *     返回前会丢弃任何包含该 Key 的模型 ID（防上游意外回显）。
 *   - 固定 HTTPS、校验证书与主机名、禁用代理与重定向、不重试；连接前经
 *     `CURLOPT_OPENSOCKETFUNCTION` 拒绝环回/私网/链路本地/保留地址（含 IPv4-mapped）。
 *   - 上游响应按字节数、模型数、ID 长度与字符集限界；只返回校验后的精确 ID，
 *     不解析也不信任任何容量/窗口元数据。
 *   - 编译期未发现 libcurl 时返回 `kUnsupported`（由 API 层映射为 501），仍然可以
 *     完整构建发布包。
 */

#include <cstddef>
#include <cstdint>
#include <string>
#include <string_view>
#include <vector>

namespace sp::ai_catalog {

/** 上游响应正文上限（字节）；超出即失败，不截断解析。 */
inline constexpr std::size_t kMaxModelsResponseBytes = 64U * 1024U;
/** 单次最多返回的模型数；超出按上游顺序截断。 */
inline constexpr std::size_t kMaxCatalogModels = 128U;
/** 单个模型 ID 的字节上限。 */
inline constexpr std::size_t kMaxModelIdBytes = 200U;
/** API Key 的字节上限；1..512 可见 ASCII，由 API 层先做同一约束。 */
inline constexpr std::size_t kMaxApiKeyBytes = 512U;
/** 同时进行的目录查询上限；超出时快速失败，不排队。 */
inline constexpr int kMaxConcurrentFetches = 2;
/** 建连与整次请求的时间上限（毫秒）。 */
inline constexpr long kConnectTimeoutMs = 2000L;
inline constexpr long kTotalTimeoutMs = 5000L;

/** @brief 一个通过校验的模型条目。 */
struct Model {
    std::string m_strId;
};

/** @brief 目录查询结果状态；不携带任何上游原文。 */
enum class Status {
    kOk,
    kUnsupported,        // 编译期未启用 libcurl
    kInvalidInput,       // URL/Key 形状不合法（应在 API 层先被拦下）
    kBusy,               // 并发上限
    kCredentialRejected, // 上游 401/403
    kTimeout,
    kUpstreamFailure,
    kResponseTooLarge,
    kInvalidResponse,
};

struct Result {
    Status m_eStatus = Status::kInvalidInput;
    std::vector<Model> m_vModels;
};

/**
 * @brief 把规范化根拼成 `/models` URL。
 *
 * 只接受以 `https://` 开头、不含查询/片段/用户信息/反斜杠/控制字符且以 `/v1` 结尾的
 * 根；主机白名单由调用方的 `ai::normalizeOpenAiBaseUrl` 保证。
 */
bool buildModelsUrl(std::string_view vCanonicalBaseUrl, std::string &strUrl);

/** @brief 模型 ID 字符集：1..200 字节可见 ASCII，限定为常见模型名字符。 */
bool isValidModelId(std::string_view vId);

/**
 * @brief 解析 OpenAI 兼容的 `{"data":[{"id":"..."},...]}`。
 *
 * - 只接受对象 + `data` 数组；非对象条目、缺失/非法 ID、重复 ID 一律跳过。
 * - 包含 `vApiKey` 的 ID 视为上游回显，直接丢弃（纵深防御，不只依赖字段白名单）。
 * - 结果按上游顺序、最多 `kMaxCatalogModels` 条；不解析容量/窗口元数据。
 * @return 顶层形状合法返回 true；正文超限/JSON 坏/`data` 缺失返回 false。
 */
bool parseModelsBody(std::string_view vBody, std::string_view vApiKey,
                     std::vector<Model> &vModels);

/**
 * @brief 执行一次有界目录查询。
 * @param vCanonicalBaseUrl `ai::normalizeOpenAiBaseUrl` 的输出。
 * @param vApiKey           仅本次调用使用，不复制到结果、不写日志。
 */
Result fetchModels(std::string_view vCanonicalBaseUrl, std::string_view vApiKey);

}  // namespace sp::ai_catalog
