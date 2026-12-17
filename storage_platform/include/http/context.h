#pragma once

/**
 * @file context.h
 * @brief 单次请求的上下文、请求体接收方式与流式正文读取。
 *
 * 约束：
 *   - 认证信息只来自服务端校验结果，业务处理器不读用户/会话表。
 *   - 请求体超过 BODY_MEMORY_LIMIT 时溢写到临时文件，内存占用保持有界（§9.1）。
 *   - 溢写文件必须在请求结束时删除，见 discardBodySpill。
 */

#include <cstdint>
#include <filesystem>
#include <fstream>
#include <limits>
#include <map>
#include <optional>
#include <string>

#include "common/auth_types.h"
#include "common/error.h"
#include "common/jsonutil.h"
#include "http/request.h"
#include "http/response.h"

namespace sp {
namespace fs = std::filesystem;

/**
 * @brief 流式请求体读取器，由接入层实现。
 * @note 只允许顺序读取，不缓存完整正文。
 */
class BodyReader {
public:
    virtual ~BodyReader() = default;
    /** @brief 读取至多 nSize 字节；返回 0 表示请求体已结束。 */
    virtual size_t read(char *pBuffer, size_t nSize) = 0;
    /** @brief 尚未读取的正文字节数。 */
    virtual uint64_t remaining() const = 0;
};

/** @brief 请求体的接收方式：无正文、内存缓冲（可溢写）、流式。 */
enum class BodyMode { kNone, kBuffered, kStreamed };

struct Route;

// CV48 QC Worker heartbeat body is intentionally tiny. The route declares this limit and
// the pre-auth validator below enforces it before any session/no-touch read.
inline constexpr std::size_t kQcWorkerHeartbeatMaxCapabilityBytes = 16 * 1024;
// The entire heartbeat POST body is bounded to 16 KiB (not payload + envelope).
inline constexpr std::size_t kQcWorkerHeartbeatMaxBodyBytes = 16 * 1024;

/**
 * @brief 单次请求的完整上下文。
 * @note 认证信息只来自服务端校验结果。
 */
struct RequestContext {
    HttpRequest m_request;
    const Route *m_pRoute = nullptr;
    std::map<std::string, std::string> m_mapPathParams;
    std::string m_strRequestId;
    std::string m_strClientAddress;  // 对端地址（连接来源，含端口，供审计展示）
    std::string m_strPeerIp;         // 原始 TCP 对端 IP（不含端口，不能由代理头覆盖）
    // 客户端来源：对端可信时取 X-Forwarded-For 链上第一个不可信地址，否则等于
    // 对端地址。登录限流的 IP 维度与审计字段用它；为空时回退 m_strClientAddress。
    std::string m_strClientIp;
    std::string m_strRouteName;  // 指标标签用路由模板
    // kBuffered 路由的请求体：不超过 BODY_MEMORY_LIMIT 时全量在内存；
    // 超过部分溢写到 m_pathBodySpill 临时文件，内存占用保持有界（设计文档 §9.1）。
    std::string m_strBody;
    bool m_bBodySpilled = false;
    std::optional<Json> m_optQcWorkerHeartbeatBody;
    fs::path m_pathBodySpill;
    BodyReader *m_pBodyReader = nullptr;  // kStreamed 路由的请求体
    std::string m_strProjectId;
    bool m_bCanWrite = false;
    std::string m_strTokenFingerprint;
    // 旧项目 Token 在 shadow 窗口认证成功（认证层置位，§3.3）。弃用响应头必须在最终响应
    // 整理阶段统一附着：业务处理报错会整体替换 Response，认证阶段直接写头会随错误响应
    // 一起丢掉。认证未成功不置位，也不附头。
    bool m_bLegacyTokenShadow = false;
    // 浏览器 Cookie 已过期（§3.4）：最终响应整理阶段附 Max-Age=0 清除头，但不得覆盖当前
    // handler 已设置的同名 Set-Cookie（例如重新登录成功后的新会话）。
    bool m_bExpiredCookie = false;
    // ---- 用户会话认证结果（docs/ui-username-password-auth-design.md §4.7）----
    // 认证成功后由认证层填充；业务处理器据此判断身份与范围，不再读用户/会话表。
    bool m_bWebSession = false;
    // 会话类别：browser / program（仅 m_bWebSession 时有意义）。
    std::string m_strSessionKind;
    // Cookie 会话（浏览器）需要 CSRF；程序会话不需要。
    bool m_bCookieSession = false;
    // Cookie 写请求已通过 CSRF 校验（认证层置位，供审计）。
    bool m_bCsrfVerified = false;
    // 已解析的会话详情（user/project/scope/CSRF 摘要等）。
    WebSessionInfo m_infoSession;
    Response m_resResponse;
    bool m_bBodyConsumed = false;
    // 已取得的并发许可类别：0 无、1 上传、2 下载；由管线在请求结束时释放。
    int m_nPermitKind = 0;

    /** @brief 是否携带请求体（内存或溢写文件）。 */
    bool bodyPresent() const { return m_bBodySpilled || !m_strBody.empty(); }

    /** @brief 实收正文长度；溢写时取临时文件大小。 */
    std::size_t bodyByteLength() const {
        if (!m_bBodySpilled) return m_strBody.size();
        std::error_code resEc;
        const auto u64Size = fs::file_size(m_pathBodySpill, resEc);
        return resEc ? std::numeric_limits<std::size_t>::max()
                     : static_cast<std::size_t>(u64Size);
    }

    /**
     * @brief 解析请求体 JSON。
     * @throws err::internal：溢写文件不可读。
     * @note 溢写时从临时文件流式解析，不再整包载入内存。
     */
    Json parseBodyJson(const std::string &strWhat) const {
        if (!m_bBodySpilled) {
            return parseJsonStrict(m_strBody, strWhat);
        }
        std::ifstream inStream(m_pathBodySpill, std::ios::binary);
        if (!inStream) {
            throw err::internal("请求体临时文件不可读");
        }
        return parseJsonStrictStream(inStream, strWhat);
    }

    /** @brief 删除溢写临时文件并复位状态；幂等。 */
    void discardBodySpill() {
        if (m_bBodySpilled) {
            std::error_code resEc;
            fs::remove(m_pathBodySpill, resEc);
            m_bBodySpilled = false;
            m_pathBodySpill.clear();
        }
    }

    /**
     * @brief 取查询参数。
     * @throws err::invalidRequest（400）：查询串无法解析。
     */
    std::multimap<std::string, std::string> queryParams() const { return m_request.queryParams(); }
};

inline Json validateQcWorkerHeartbeatBody(RequestContext &ctxRequest) {
    if (ctxRequest.m_optQcWorkerHeartbeatBody.has_value()) {
        return *ctxRequest.m_optQcWorkerHeartbeatBody;
    }
    if (ctxRequest.bodyByteLength() > kQcWorkerHeartbeatMaxBodyBytes) {
        throw err::invalidRequest("QC Worker 心跳正文超过 16 KiB");
    }
    Json jsBody = ctxRequest.parseBodyJson("QC Worker 心跳正文");
    if (!jsBody.is_object() || jsBody.size() != 1 ||
        !jsBody.contains("capabilities") || !jsBody["capabilities"].is_object()) {
        throw err::invalidRequest("QC Worker 心跳正文只允许 capabilities 对象");
    }
    if (dumpJson(jsBody["capabilities"]).size() > kQcWorkerHeartbeatMaxCapabilityBytes) {
        throw err::invalidRequest("QC Worker 心跳能力声明超过 16 KiB");
    }
    ctxRequest.m_optQcWorkerHeartbeatBody = jsBody;
    return jsBody;
}

}  // namespace sp
