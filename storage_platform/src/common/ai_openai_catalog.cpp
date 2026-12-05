/**
 * @file ai_openai_catalog.cpp
 * @brief OpenAI 兼容 `/models` 的有界 HTTPS 查询实现。
 *
 * 安全边界见头文件。这里额外记录两点实现约束：
 *   - 任何异常路径都只返回稳定状态码，不复制上游正文/curl 错误文本到调用方。
 *   - 连接前的地址校验放在 libcurl opensocket 回调里，因此 DNS 解析结果在真正
 *     connect(2) 之前就被检查；拒绝时返回 CURL_SOCKET_BAD，传输直接失败。
 */

#include "common/ai_openai_catalog.h"

#include <atomic>
#include <cstring>
#include <limits>
#include <mutex>
#include <set>

#include "common/jsonutil.h"

#ifdef SP_HAVE_LIBCURL
#include <arpa/inet.h>
#include <netinet/in.h>
#include <sys/socket.h>

#include <curl/curl.h>
#include <openssl/crypto.h>
#endif

namespace sp::ai_catalog {
namespace {

bool isSafeUrlText(std::string_view vText) {
    for (unsigned char byValue : vText) {
        if (byValue <= 0x20 || byValue == 0x7F) return false;
    }
    return true;
}

bool isKeyShape(std::string_view vKey) {
    if (vKey.empty() || vKey.size() > kMaxApiKeyBytes) return false;
    for (unsigned char byValue : vKey) {
        if (byValue < 0x21 || byValue > 0x7E) return false;
    }
    return true;
}

#ifdef SP_HAVE_LIBCURL

std::once_flag g_onceCurl;
CURLcode g_eCurlInit = CURLE_OK;

void ensureCurlInitialized() {
    std::call_once(g_onceCurl, []() {
        g_eCurlInit = curl_global_init(CURL_GLOBAL_DEFAULT);
    });
}

std::atomic<int> g_nInFlight{0};

class InFlightGuard {
public:
    InFlightGuard() {
        int nCurrent = g_nInFlight.load(std::memory_order_relaxed);
        while (nCurrent < kMaxConcurrentFetches) {
            if (g_nInFlight.compare_exchange_weak(nCurrent, nCurrent + 1,
                                                  std::memory_order_acq_rel)) {
                m_bHeld = true;
                return;
            }
        }
    }
    ~InFlightGuard() {
        if (m_bHeld) g_nInFlight.fetch_sub(1, std::memory_order_acq_rel);
    }
    InFlightGuard(const InFlightGuard &) = delete;
    InFlightGuard &operator=(const InFlightGuard &) = delete;

    bool held() const { return m_bHeld; }

private:
    bool m_bHeld = false;
};

bool isPublicIpv4(const unsigned char *pAddr) {
    const unsigned char byA = pAddr[0];
    const unsigned char byB = pAddr[1];
    if (byA == 0 || byA == 10 || byA == 127) return false;             // 本机/私网/环回
    if (byA == 100 && byB >= 64 && byB <= 127) return false;           // CGNAT
    if (byA == 169 && byB == 254) return false;                        // 链路本地
    if (byA == 172 && byB >= 16 && byB <= 31) return false;            // 私网
    if (byA == 192 && byB == 0) return false;                          // 保留/文档
    if (byA == 192 && byB == 88) return false;                         // 6to4 中继保留
    if (byA == 192 && byB == 168) return false;                        // 私网
    if (byA == 198 && (byB == 18 || byB == 19)) return false;          // 基准测试
    if (byA == 198 && byB == 51) return false;                         // 文档
    if (byA == 203 && byB == 0) return false;                          // 文档
    if (byA >= 224) return false;                                      // 组播/保留/广播
    return true;
}

bool isPublicIpv6(const unsigned char *pAddr) {
    static const unsigned char kZero[16] = {0};
    if (std::memcmp(pAddr, kZero, 16) == 0) return false;  // ::
    bool bLoopback = true;
    for (int nIndex = 0; nIndex < 15; ++nIndex) {
        if (pAddr[nIndex] != 0) {
            bLoopback = false;
            break;
        }
    }
    if (bLoopback && pAddr[15] == 1) return false;  // ::1
    if ((pAddr[0] & 0xFEU) == 0xFCU) return false;  // fc00::/7
    if (pAddr[0] == 0xFEU && (pAddr[1] & 0xC0U) == 0x80U) return false;  // fe80::/10
    if (pAddr[0] == 0xFFU) return false;  // ff00::/8

    // ::ffff:a.b.c.d（IPv4-mapped）：按 IPv4 私网规则再判一次。
    bool bV4Mapped = true;
    for (int nIndex = 0; nIndex < 10; ++nIndex) {
        if (pAddr[nIndex] != 0) {
            bV4Mapped = false;
            break;
        }
    }
    if (bV4Mapped && pAddr[10] == 0xFFU && pAddr[11] == 0xFFU) {
        return isPublicIpv4(pAddr + 12);
    }

    // 只允许全球单播 2000::/3；IPv4-compatible（::/96）、NAT64（64:ff9b::/96）、
    // ULA、链路本地、组播等其余形式一律拒绝。
    if ((pAddr[0] & 0xE0U) != 0x20U) return false;

    // 2001:db8::/32 文档地址。
    if (pAddr[0] == 0x20U && pAddr[1] == 0x01U && pAddr[2] == 0x0DU && pAddr[3] == 0xB8U) {
        return false;
    }
    // 2002::/16（6to4）与 2001::/32（Teredo）可能内嵌私网 IPv4，一律不放行。
    if (pAddr[0] == 0x20U && pAddr[1] == 0x02U) return false;
    if (pAddr[0] == 0x20U && pAddr[1] == 0x01U && pAddr[2] == 0x00U && pAddr[3] == 0x00U) {
        return false;
    }
    return true;
}

bool isPublicSockaddr(const struct curl_sockaddr *pAddr) {
    if (pAddr == nullptr) return false;
    if (pAddr->family == AF_INET) {
        if (pAddr->addrlen < sizeof(struct sockaddr_in)) return false;
        const auto *pIn = reinterpret_cast<const struct sockaddr_in *>(&pAddr->addr);
        return isPublicIpv4(reinterpret_cast<const unsigned char *>(&pIn->sin_addr));
    }
    if (pAddr->family == AF_INET6) {
        if (pAddr->addrlen < sizeof(struct sockaddr_in6)) return false;
        const auto *pIn6 = reinterpret_cast<const struct sockaddr_in6 *>(&pAddr->addr);
        return isPublicIpv6(reinterpret_cast<const unsigned char *>(&pIn6->sin6_addr));
    }
    return false;
}

curl_socket_t openSocketRejectPrivate(void *, curlsocktype purpose,
                                      struct curl_sockaddr *pAddr) {
    if (purpose == CURLSOCKTYPE_IPCXN && !isPublicSockaddr(pAddr)) {
        return CURL_SOCKET_BAD;
    }
    if (pAddr == nullptr) return CURL_SOCKET_BAD;
    return ::socket(pAddr->family, pAddr->socktype, pAddr->protocol);
}

struct WriteContext {
    std::string m_strBody;
    bool m_bOverflow = false;
};

size_t writeBounded(char *pData, size_t nSize, size_t nCount, void *pUser) {
    if (nSize != 0 && nCount > (std::numeric_limits<std::size_t>::max() / nSize)) {
        static_cast<WriteContext *>(pUser)->m_bOverflow = true;
        return 0;
    }
    const size_t nBytes = nSize * nCount;
    auto *pContext = static_cast<WriteContext *>(pUser);
    if (nBytes > kMaxModelsResponseBytes ||
        pContext->m_strBody.size() > kMaxModelsResponseBytes - nBytes) {
        pContext->m_bOverflow = true;
        return 0;
    }
    pContext->m_strBody.append(pData, nBytes);
    return nBytes;
}

#endif  // SP_HAVE_LIBCURL

}  // namespace

bool isValidModelId(std::string_view vId) {
    if (vId.empty() || vId.size() > kMaxModelIdBytes) return false;
    for (unsigned char byValue : vId) {
        const bool bAllowed =
            (byValue >= 'A' && byValue <= 'Z') ||
            (byValue >= 'a' && byValue <= 'z') ||
            (byValue >= '0' && byValue <= '9') ||
            byValue == '.' || byValue == '_' || byValue == '-' || byValue == ':' ||
            byValue == '/' || byValue == '@' || byValue == '+';
        if (!bAllowed) return false;
    }
    return true;
}

bool buildModelsUrl(std::string_view vCanonicalBaseUrl, std::string &strUrl) {
    strUrl.clear();
    if (vCanonicalBaseUrl.size() < 8 || vCanonicalBaseUrl.size() > 256) return false;
    if (vCanonicalBaseUrl.substr(0, 8) != "https://") return false;
    if (!isSafeUrlText(vCanonicalBaseUrl)) return false;
    if (vCanonicalBaseUrl.find('@') != std::string_view::npos ||
        vCanonicalBaseUrl.find('?') != std::string_view::npos ||
        vCanonicalBaseUrl.find('#') != std::string_view::npos ||
        vCanonicalBaseUrl.find('\\') != std::string_view::npos) {
        return false;
    }
    if (!vCanonicalBaseUrl.ends_with("/v1")) return false;
    strUrl.assign(vCanonicalBaseUrl);
    strUrl.append("/models");
    return true;
}

bool parseModelsBody(std::string_view vBody, std::string_view vApiKey,
                     std::vector<Model> &vModels) {
    vModels.clear();
    if (vBody.empty() || vBody.size() > kMaxModelsResponseBytes) return false;

    Json jsBody;
    try {
        jsBody = parseJsonStrict(vBody, "模型目录响应");
    } catch (const std::exception &) {
        return false;
    }
    if (!jsBody.is_object()) return false;
    const auto iterData = jsBody.find("data");
    if (iterData == jsBody.end() || !iterData->is_array()) return false;

    std::set<std::string> setSeen;
    for (const Json &jsEntry : *iterData) {
        if (vModels.size() >= kMaxCatalogModels) break;
        if (!jsEntry.is_object()) continue;
        const auto iterId = jsEntry.find("id");
        if (iterId == jsEntry.end() || !iterId->is_string()) continue;
        const std::string strId = iterId->get<std::string>();
        if (!isValidModelId(strId)) continue;
        // 上游回显 Key 是可疑响应；宁可少一个模型，也不能把凭据带出接口。
        if (!vApiKey.empty() && strId.find(vApiKey) != std::string::npos) continue;
        if (!setSeen.insert(strId).second) continue;
        vModels.push_back(Model{strId});
    }
    return true;
}

Result fetchModels(std::string_view vCanonicalBaseUrl, std::string_view vApiKey) {
    Result resResult;
    std::string strUrl;
    if (!buildModelsUrl(vCanonicalBaseUrl, strUrl) || !isKeyShape(vApiKey)) {
        resResult.m_eStatus = Status::kInvalidInput;
        return resResult;
    }

#ifndef SP_HAVE_LIBCURL
    resResult.m_eStatus = Status::kUnsupported;
    return resResult;
#else
    ensureCurlInitialized();
    if (g_eCurlInit != CURLE_OK) {
        resResult.m_eStatus = Status::kUpstreamFailure;
        return resResult;
    }
    InFlightGuard guardInFlight;
    if (!guardInFlight.held()) {
        resResult.m_eStatus = Status::kBusy;
        return resResult;
    }

    CURL *pCurl = curl_easy_init();
    if (pCurl == nullptr) {
        resResult.m_eStatus = Status::kUpstreamFailure;
        return resResult;
    }

    std::string strAuthorization = "Authorization: Bearer ";
    strAuthorization.append(vApiKey);
    struct curl_slist *pHeaders = nullptr;
    pHeaders = curl_slist_append(pHeaders, strAuthorization.c_str());
    pHeaders = curl_slist_append(pHeaders, "Accept: application/json");
    pHeaders = curl_slist_append(pHeaders, "Accept-Encoding: identity");
    WriteContext ctxWrite;

    curl_easy_setopt(pCurl, CURLOPT_URL, strUrl.c_str());
    curl_easy_setopt(pCurl, CURLOPT_PROTOCOLS_STR, "https");
    curl_easy_setopt(pCurl, CURLOPT_REDIR_PROTOCOLS_STR, "https");
    curl_easy_setopt(pCurl, CURLOPT_FOLLOWLOCATION, 0L);
    curl_easy_setopt(pCurl, CURLOPT_MAXREDIRS, 0L);
    // 空 proxy 覆盖 `http_proxy` 等环境变量；该接口不允许经过任何中间代理。
    curl_easy_setopt(pCurl, CURLOPT_PROXY, "");
    curl_easy_setopt(pCurl, CURLOPT_NOSIGNAL, 1L);
    curl_easy_setopt(pCurl, CURLOPT_SSL_VERIFYPEER, 1L);
    curl_easy_setopt(pCurl, CURLOPT_SSL_VERIFYHOST, 2L);
    curl_easy_setopt(pCurl, CURLOPT_CONNECTTIMEOUT_MS, kConnectTimeoutMs);
    curl_easy_setopt(pCurl, CURLOPT_TIMEOUT_MS, kTotalTimeoutMs);
    curl_easy_setopt(pCurl, CURLOPT_OPENSOCKETFUNCTION, openSocketRejectPrivate);
    curl_easy_setopt(pCurl, CURLOPT_WRITEFUNCTION, writeBounded);
    curl_easy_setopt(pCurl, CURLOPT_WRITEDATA, &ctxWrite);
    curl_easy_setopt(pCurl, CURLOPT_HTTPHEADER, pHeaders);
    curl_easy_setopt(pCurl, CURLOPT_USERAGENT, "storage-platform-ai-catalog/1");
    curl_easy_setopt(pCurl, CURLOPT_HTTPGET, 1L);

    const CURLcode ePerform = curl_easy_perform(pCurl);
    long nCode = 0;
    curl_easy_getinfo(pCurl, CURLINFO_RESPONSE_CODE, &nCode);

    curl_slist_free_all(pHeaders);
    curl_easy_cleanup(pCurl);

    // 清掉内存里的 Authorization 副本；curl 的 slist 已释放，无法再逐字节擦除。
    OPENSSL_cleanse(strAuthorization.data(), strAuthorization.size());
    strAuthorization.clear();

    if (ePerform == CURLE_OPERATION_TIMEDOUT) {
        resResult.m_eStatus = Status::kTimeout;
        return resResult;
    }
    if (ePerform == CURLE_WRITE_ERROR && ctxWrite.m_bOverflow) {
        resResult.m_eStatus = Status::kResponseTooLarge;
        return resResult;
    }
    if (ePerform != CURLE_OK) {
        resResult.m_eStatus = Status::kUpstreamFailure;
        return resResult;
    }
    if (nCode == 401 || nCode == 403) {
        resResult.m_eStatus = Status::kCredentialRejected;
        return resResult;
    }
    if (nCode < 200 || nCode > 299) {
        resResult.m_eStatus = Status::kUpstreamFailure;
        return resResult;
    }
    if (!parseModelsBody(ctxWrite.m_strBody, vApiKey, resResult.m_vModels)) {
        resResult.m_eStatus = Status::kInvalidResponse;
        return resResult;
    }
    resResult.m_eStatus = Status::kOk;
    return resResult;
#endif
}

}  // namespace sp::ai_catalog
