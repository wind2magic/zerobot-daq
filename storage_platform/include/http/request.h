#pragma once

/**
 * @file request.h
 * @brief HTTP 请求行、请求头与查询串的解析。
 *
 * 约束：
 *   - 头字段名统一小写；请求正文不在此结构内，由接入层按路由决定缓冲或流式接收。
 *   - 列表型头必须用 joinedHeader 取值，findHeader 只返回第一行。
 *   - Cookie 一次只取第一个匹配项；同名重复由调用方按 cookieCount 拒绝整个请求。
 */

#include <cstdint>
#include <map>
#include <optional>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace sp {

/** @brief 解析后的请求头与请求行。 */
struct HttpRequest {
    std::string m_strMethod;
    std::string m_strTarget;   // 原始 request-target
    std::string m_strPath;     // 已解码路径（不含查询串）
    std::string m_strQuery;    // 原始查询串
    std::string m_strVersion;  // 例如 HTTP/1.1
    std::vector<std::pair<std::string, std::string>> m_vHeaders;
    bool m_bKeepAlive = true;
    bool m_bHasBody = false;
    uint64_t m_u64ContentLength = 0;

    const std::string *findHeader(std::string_view vName) const;
    std::string headerOr(std::string_view vName, const std::string &strFallback = "") const;
    bool hasHeader(std::string_view vName) const;
    /** @brief 同名原始头的出现次数；用于"恰好一个 Authorization"等基数门禁。 */
    int headerCount(std::string_view vName) const;
    /**
     * @brief 同名请求头的合并值。
     * @return 不存在返回 nullopt，与"存在但为空"区分；存在时按出现顺序用 ", " 连接。
     *
     * - 字段合并语义见 RFC 9110 §5.3；解析结果按字段顺序保留，合并后仍是原链序。
     * - 列表型头（X-Forwarded-For 等）必须用它取值：findHeader 只返回第一行，追加式
     *   代理（如 HAProxy option forwardfor）写在后面的真实来源会被整段丢掉。
     */
    std::optional<std::string> joinedHeader(std::string_view vName) const;
    /**
     * @brief 解析查询串，重复键按出现顺序全部保留。
     * @note 取值用 queryValue，它取第一个出现的同名键；历史行为如此且被既有调用依赖，
     *       不改为取最后一个。
     */
    std::multimap<std::string, std::string> queryParams() const;
    /** @brief 取第一个同名查询参数的值。 */
    std::optional<std::string> queryValue(const std::string &strName) const;
    /**
     * @brief 取 Cookie 头中指定名称的值（RFC 6265 的 name=value 分号列表）。
     * @return 不存在返回 nullopt；格式破损失败的 Cookie 视为缺失，不抛异常。
     * @note 取的是第一个匹配项。同名出现两次时调用方必须按 cookieCount 拒绝整个请求
     *       （§3.4 会话固定防护），不能靠取值顺序消解歧义。
     */
    std::optional<std::string> cookieValue(const std::string &strName) const;
    /**
     * @brief 该名称在 Cookie 头中出现的次数，>1 表示重复、必须拒绝。
     * @note 与 cookieValue 使用同一套分号切分口径。
     */
    int cookieCount(const std::string &strName) const;
};

/** @brief 头部解析结果。 */
struct ParseOutcome {
    bool m_bComplete = false;    // 头部已完整
    bool m_bBadRequest = false;  // 协议错误
    std::string m_strError;      // 错误描述（只进日志）
    int m_nStatus = 400;         // 对应 HTTP 状态
    size_t m_nConsumed = 0;      // 头部字节数
};

/**
 * @brief 解析请求行与头部。
 * @param vBuffer 必须包含完整头部，由调用方负责找到 \r\n\r\n。
 */
ParseOutcome parseRequestHead(std::string_view vBuffer, HttpRequest &pRequest);

/** @brief 百分号解码；失败返回 false。 */
bool percentDecode(std::string_view vText, bool bPlusAsSpace, std::string &strOut);
/**
 * @brief 解码 API 路径。
 * @note 解码后只允许 [A-Za-z0-9._~/-]：API 路径全为 ASCII，拒绝其余输入以消除歧义。
 */
bool decodeApiPath(std::string_view vRawPath, std::string &strOut);

}  // namespace sp