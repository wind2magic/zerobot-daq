#pragma once

/**
 * @file response.h
 * @brief HTTP 响应对象与三种载荷来源。
 *
 * 约束：
 *   - m_strBody / m_spFile / m_spChunked 三者互斥，一次响应只能有一个载荷来源。
 *   - 条件请求判定不在本层实现，见 common/range.h。
 */

#include <nlohmann/json.hpp>

#include <memory>
#include <string>
#include <utility>
#include <vector>

#include "common/fsutil.h"
#include "common/range.h"
#include "common/stream.h"
#include "http/request.h"

namespace sp {

/**
 * @brief 流式文件响应载荷：已打开的句柄 + 待发送区间。
 * @note 句柄已打开，即使文件随后被回收 unlink，本次传输仍能读完。
 */
struct FilePayload {
    ReadHandle m_handle;
    uint64_t m_u64Offset = 0;
    uint64_t m_u64Length = 0;
    // 读取保护：随响应对象一起析构，回收任务据此跳过正在传输的对象。
    std::shared_ptr<void> m_spProtection;
};

/** @brief 一次 HTTP 响应的状态、头与载荷。 */
struct Response {
    int m_nStatus = 200;
    std::vector<std::pair<std::string, std::string>> m_vHeaders;
    std::string m_strBody;
    std::shared_ptr<FilePayload> m_spFile;
    // 分块流式正文（引擎 Blob 读取）：按块拉取，整段内容不入内存。
    // 与 m_spFile / m_strBody 三者互斥；m_optChunkedLength 用于 Content-Length。
    std::shared_ptr<ChunkedBody> m_spChunked;
    std::optional<uint64_t> m_optChunkedLength;
    bool m_bHeadOnly = false;  // HEAD：与 GET 相同头部，无正文

    /** @brief 设置响应头；同名头已存在时覆盖其值。 */
    void setHeader(const std::string &strName, const std::string &strValue);
    /** @brief 取响应头值，不存在时返回 strFallback。 */
    std::string headerOr(const std::string &strName, const std::string &strFallback = "") const;
    /** @brief 构造 JSON 响应：状态码 + 紧凑 JSON 正文。 */
    static Response json(int nStatus, const nlohmann::json &jsBody);
};

// 条件请求（If-None-Match / Range / If-Range）判定由 common/range.h 提供：
// 接入层只负责取头传入，判定收敛在一处。

}  // namespace sp