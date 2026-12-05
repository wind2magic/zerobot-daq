#pragma once

/**
 * @file lineage_probe_loopback.h
 * @brief P4 B2.2：**仅测试二进制**使用的本机回环探测夹具（header-only，无生产接线）。
 *
 * - 服务端是独立的 `LineageProbeService::Service` 实现；**注册与启动由测试调用方负责**。
 *   本文件不改 CMake、不改 src/config/proto，也不提供明文或可重定向的拨号入口。
 * - 客户端固定拨 `127.0.0.1:<port>`，只用 gRPC `SslCredentials`（完整 CA + 客户端链与私钥）；
 *   无明文回退、无覆盖主机名/凭据的开关。
 * - 双方身份都从**同一次调用**的 `AuthContext` 单独核验：对端叶证书的唯一 DNS SAN 必须与
 *   期望节点 ID 逐字节相等（严格小写回环标签），可选单个 127.0.0.1 的 IPv4 SAN（服务端方向
 *   要求存在）；不允许其它 SAN，也不看 CN、请求头、应答或证书 pinning。
 * - 本文件**不**提供 Raft 准入、激活授权或生产可用性；`AFFIRMATIVE` 只是对固定
 *   `lineage_write_v2` 探测/夹具契约的显式应答。
 * - 任何未实现/传输/应用层错误一律失败关闭（不产生肯定结论）。
 */

#include <grpcpp/grpcpp.h>
#include <grpcpp/security/credentials.h>
#include <grpcpp/security/server_credentials.h>
#include <grpc/grpc_security_constants.h>
#include <grpc/impl/channel_arg_names.h>

#include <openssl/bio.h>
#include <openssl/pem.h>
#include <openssl/x509.h>
#include <openssl/x509v3.h>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cstdint>
#include <cstring>
#include <limits>
#include <memory>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include "common/crypto.h"
#include "engine/lineage_activation_probe.h"
#include "engine.grpc.pb.h"

namespace sp {
namespace engine {
namespace lineage_probe_fixture {

// 夹具数据沿用既有纯逻辑模型（同一套令牌/质询/交换结构）。
namespace probe = lineage_activation_probe;

/** @brief 一次探测调用的结果：交换记录（含是否已核验身份）与原始 gRPC 状态码。 */
struct ProbeCallResult {
    probe::ProbeExchange m_exchange;
    grpc::StatusCode m_eStatus = grpc::StatusCode::UNKNOWN;
};

/** @brief PEM 凭据三件套（根 CA、叶证书链、私钥）；任一为空即不可用。 */
struct ProbeTlsPem {
    std::string m_strRootCa;
    std::string m_strCertChain;
    std::string m_strPrivateKey;
};

namespace transport_detail {

/** @brief 单个 PEM 项上限：夹具证书很小，超过即视为畸形输入。 */
constexpr std::size_t kMaxPemBytes = 64 * 1024;
/** @brief 通用标识串上限（cluster/node ID、nonce、incarnation）。 */
constexpr std::size_t kMaxIdBytes = 128;
/** @brief 客户端/服务端消息上限（96 KiB 载荷之外留余量）。 */
constexpr int kMaxProbeMessageBytes = 128 * 1024;
/** @brief 截止窗口上限：避免把过大的剩余时间累加成溢出。 */
constexpr std::chrono::seconds kMaxDeadlineWindow{5};

/** @brief 非空且有界的 PEM 文本。 */
inline bool isBoundedPem(std::string_view vPem) {
    return !vPem.empty() && vPem.size() <= kMaxPemBytes;
}

/** @brief 非空且有界的标识串（只判长度；语义由各用途分别校验）。 */
inline bool isBoundedId(std::string_view vText) {
    return !vText.empty() && vText.size() <= kMaxIdBytes;
}

/**
 * @brief 严格小写回环 DNS 标签：`[a-z0-9-]`，1..63 字节，首尾非连字符。
 * @note 不做大小写或其它规范化；只用于“唯一 DNS SAN == 期望节点 ID”这一场景。
 */
inline bool isStrictLoopbackDnsLabel(std::string_view vText) {
    if (vText.empty() || vText.size() > 63) return false;
    if (vText.front() == '-' || vText.back() == '-') return false;
    for (const char ch : vText) {
        const bool bOk = (ch >= 'a' && ch <= 'z') || (ch >= '0' && ch <= '9') || ch == '-';
        if (!bOk) return false;
    }
    return true;
}

/**
 * @brief 从 PEM 解析**恰好一个** X509 证书，并确认剩余内容只有空白。
 *
 * - 只调用一次 `PEM_read_bio_X509`；不用“再读一次期望失败”来探测结尾，避免把预期失败
 *   写进 OpenSSL 错误队列（会污染后续调用方的错误判断）。
 * - 结尾检查改为扫描 BIO 剩余字节：允许空白，出现任何非空白即视为多张证书/夹带内容。
 */
inline X509 *parseSingleCertFromPem(std::string_view vPem) {
    if (!isBoundedPem(vPem)) return nullptr;
    BIO *pBio = BIO_new_mem_buf(vPem.data(), static_cast<int>(vPem.size()));
    if (pBio == nullptr) return nullptr;
    X509 *pCert = PEM_read_bio_X509(pBio, nullptr, nullptr, nullptr);
    bool bTrailingOnlyWhitespace = false;
    if (pCert != nullptr) {
        char cByte = 0;
        bool bSawContent = false;
        for (;;) {
            const int nRead = BIO_read(pBio, &cByte, 1);
            if (nRead <= 0) break;
            if (cByte != ' ' && cByte != '\t' && cByte != '\r' && cByte != '\n') {
                bSawContent = true;
                break;
            }
        }
        bTrailingOnlyWhitespace = !bSawContent;
    }
    BIO_free(pBio);
    if (pCert == nullptr || !bTrailingOnlyWhitespace) {
        if (pCert != nullptr) X509_free(pCert);
        return nullptr;
    }
    return pCert;
}

/** @brief 长度感知的字节相等（不做 NUL 截断或大小写折叠）。 */
inline bool equalsBytes(const ASN1_STRING *pAsn, std::string_view vExpected) {
    if (pAsn == nullptr) return false;
    const unsigned char *pData = ASN1_STRING_get0_data(pAsn);
    const int nLength = ASN1_STRING_length(pAsn);
    if (nLength < 0 || pData == nullptr) return false;
    if (static_cast<std::size_t>(nLength) != vExpected.size()) return false;
    return std::memcmp(pData, vExpected.data(), vExpected.size()) == 0;
}

/**
 * @brief 严格核验叶证书的 SAN。
 *
 * - 必须有且只有 1 个 DNS SAN，且与期望节点 ID 逐字节相等。
 * - 允许 0 或 1 个 IPv4 SAN，且必须是 127.0.0.1；`bRequireLoopbackIp` 为真时必须存在
 *   （客户端方向要求它；服务端方向对客户端证书**不**强制）。
 * - 其它类型（邮箱/URI/其它名）或第 2 个 IP SAN 一律拒绝。重复 SAN 扩展由
 *   `X509_get_ext_d2i` 返回空（其 -2 契约）而不进入本判断。
 */
inline bool leafMatchesExpectedNode(X509 *pCert, std::string_view vExpectedNodeId,
                                    bool bRequireLoopbackIp) {
    if (pCert == nullptr || !isStrictLoopbackDnsLabel(vExpectedNodeId)) return false;
    GENERAL_NAMES *pNames = static_cast<GENERAL_NAMES *>(
        X509_get_ext_d2i(pCert, NID_subject_alt_name, nullptr, nullptr));
    if (pNames == nullptr) return false;
    std::size_t nDnsCount = 0;
    std::size_t nIpCount = 0;
    bool bDnsMatches = false;
    bool bIpIsLoopback = false;
    const int nCount = sk_GENERAL_NAME_num(pNames);
    for (int nIndex = 0; nIndex < nCount; ++nIndex) {
        const GENERAL_NAME *pName = sk_GENERAL_NAME_value(pNames, nIndex);
        if (pName == nullptr) {
            GENERAL_NAMES_free(pNames);
            return false;
        }
        if (pName->type == GEN_DNS) {
            ++nDnsCount;
            bDnsMatches = equalsBytes(pName->d.dNSName, vExpectedNodeId);
            if (!bDnsMatches) {
                GENERAL_NAMES_free(pNames);
                return false;
            }
        } else if (pName->type == GEN_IPADD) {
            ++nIpCount;
            const ASN1_OCTET_STRING *pOctets = pName->d.iPAddress;
            if (pOctets == nullptr || ASN1_STRING_length(pOctets) != 4) {
                GENERAL_NAMES_free(pNames);
                return false;
            }
            const unsigned char *pData = ASN1_STRING_get0_data(pOctets);
            bIpIsLoopback = pData != nullptr && pData[0] == 127 && pData[1] == 0 &&
                            pData[2] == 0 && pData[3] == 1;
            if (!bIpIsLoopback) {
                GENERAL_NAMES_free(pNames);
                return false;
            }
        } else {
            GENERAL_NAMES_free(pNames);
            return false;
        }
    }
    GENERAL_NAMES_free(pNames);
    if (nDnsCount != 1 || !bDnsMatches) return false;
    if (nIpCount > 1) return false;
    if (bRequireLoopbackIp && nIpCount != 1) return false;
    return true;
}

/**
 * @brief 按 `AuthContext` 核验对端身份（同一次调用内；调用方须持有该 shared_ptr）。
 *
 * 传输必须是明确的 SSL：`transport_security_type` 单值且等于 `GRPC_SSL_TRANSPORT_SECURITY_TYPE`。
 * 叶证书取单值属性 `x509_pem_cert`（**不是**整条链），先判字节上限再复制、解析。
 *
 * @note `IsPeerAuthenticated()` 本身**不**蕴含 TLS，也不说明身份等于某个节点；它只是“对端
 *       出示了凭据”的必要条件。真正的节点身份只由下面的叶证书 SAN 决定。
 * @param pAuth 由调用方的 `auth_context()` 返回的只读上下文；必须保持其 shared_ptr 存活。
 */
inline bool peerIdentityVerified(const std::shared_ptr<const grpc::AuthContext> &pAuth,
                                 std::string_view vExpectedNodeId, bool bServerDirection) {
    if (pAuth == nullptr || !pAuth->IsPeerAuthenticated()) return false;
    // 传输类型：必须唯一且是 ssl。
    const std::vector<grpc::string_ref> vTransport =
        pAuth->FindPropertyValues(GRPC_TRANSPORT_SECURITY_TYPE_PROPERTY_NAME);
    if (vTransport.size() != 1) return false;
    if (std::string(vTransport.front().data(), vTransport.front().size()) !=
        GRPC_SSL_TRANSPORT_SECURITY_TYPE) {
        return false;
    }
    // 叶证书：单值属性、先判上限再复制。
    const std::vector<grpc::string_ref> vValues =
        pAuth->FindPropertyValues(GRPC_X509_PEM_CERT_PROPERTY_NAME);
    if (vValues.size() != 1 || !isBoundedPem(std::string_view(vValues.front().data(),
                                                             vValues.front().size()))) {
        return false;
    }
    const std::string strPem(vValues.front().data(), vValues.front().size());
    X509 *pLeaf = parseSingleCertFromPem(strPem);
    const bool bOk = leafMatchesExpectedNode(pLeaf, vExpectedNodeId, bServerDirection);
    if (pLeaf != nullptr) X509_free(pLeaf);
    return bOk;
}

/** @brief 逻辑令牌 → proto（`ProbeToken` 已保证排序唯一）。 */
inline void tokenToProto(const probe::ProbeToken &token, ::sp::rpc::LineageProbeToken *pOut) {
    pOut->set_leader_term(token.m_u64LeaderTerm);
    pOut->set_leader_epoch(token.m_u64LeaderEpoch);
    pOut->set_conf_index(token.m_u64ConfIndex);
    for (const std::string &strVoter : token.m_vVoters) pOut->add_voters(strVoter);
    for (const std::string &strLearner : token.m_vLearners) pOut->add_learners(strLearner);
}

/** @brief proto → 逻辑令牌：先判计数与**每个 ID 的字节上限**，再复制。 */
inline bool tokenFromProto(const ::sp::rpc::LineageProbeToken &token, probe::ProbeToken *pOut) {
    const std::size_t nVoters = static_cast<std::size_t>(token.voters_size());
    const std::size_t nLearners = static_cast<std::size_t>(token.learners_size());
    if (nVoters > lineage_cv13::kMaxRoleEntries ||
        nLearners > lineage_cv13::kMaxRoleEntries - nVoters) {
        return false;
    }
    for (const std::string &strId : token.voters()) {
        if (!isBoundedId(strId)) return false;  // 复制之前先判长度
    }
    for (const std::string &strId : token.learners()) {
        if (!isBoundedId(strId)) return false;
    }
    pOut->m_u64LeaderTerm = token.leader_term();
    pOut->m_u64LeaderEpoch = token.leader_epoch();
    pOut->m_u64ConfIndex = token.conf_index();
    pOut->m_vVoters.assign(token.voters().begin(), token.voters().end());
    pOut->m_vLearners.assign(token.learners().begin(), token.learners().end());
    return true;
}

/** @brief 逻辑质询 → proto。 */
inline void challengeToProto(const probe::ProbeChallenge &challenge,
                             ::sp::rpc::LineageProbeChallenge *pOut) {
    pOut->set_nonce(challenge.m_strNonce);
    pOut->set_expected_node_id(challenge.m_strExpectedNodeId);
    tokenToProto(challenge.m_token, pOut->mutable_token());
}

/** @brief proto → 逻辑质询：字符串先判上限，令牌走预算/ID 判定。 */
inline bool challengeFromProto(const ::sp::rpc::LineageProbeChallenge &challenge,
                               probe::ProbeChallenge *pOut) {
    if (!isBoundedId(challenge.nonce()) || !isBoundedId(challenge.expected_node_id())) {
        return false;
    }
    if (!challenge.has_token()) return false;
    pOut->m_strNonce = challenge.nonce();
    pOut->m_strExpectedNodeId = challenge.expected_node_id();
    return tokenFromProto(challenge.token(), &pOut->m_token);
}

/** @brief 确定性地把一个小写 hex32 改一个字符（不产生全零碰撞）。 */
inline std::string flipHexDigestForTest(std::string_view vHex32) {
    std::string strOut(vHex32);
    if (strOut.empty()) return std::string(32, '1');
    // '0' -> '1'，其余 -> '0'：结果必然与原值不同，且仍是合法小写 hex。
    strOut.front() = (strOut.front() == '0') ? '1' : '0';
    return strOut;
}

}  // namespace transport_detail

/**
 * @brief 测试用服务端凭据：完整 CA + 服务端链/私钥，且**强制校验客户端证书**。
 *
 * @return 任一输入为空/超限时返回 `nullptr`；否则返回
 *         `GRPC_SSL_REQUEST_AND_REQUIRE_CLIENT_CERTIFICATE_AND_VERIFY`。
 */
inline std::shared_ptr<grpc::ServerCredentials> makeProbeFixtureServerCredentials(
    const ProbeTlsPem &pem) {
    if (!transport_detail::isBoundedPem(pem.m_strRootCa) ||
        !transport_detail::isBoundedPem(pem.m_strCertChain) ||
        !transport_detail::isBoundedPem(pem.m_strPrivateKey)) {
        return nullptr;
    }
    grpc::SslServerCredentialsOptions options(
        GRPC_SSL_REQUEST_AND_REQUIRE_CLIENT_CERTIFICATE_AND_VERIFY);
    options.pem_root_certs = pem.m_strRootCa;
    grpc::SslServerCredentialsOptions::PemKeyCertPair pair;
    pair.private_key = pem.m_strPrivateKey;
    pair.cert_chain = pem.m_strCertChain;
    options.pem_key_cert_pairs.push_back(std::move(pair));
    return grpc::SslServerCredentials(options);
}

/**
 * @brief 夹具服务端：只在**本机回环 + 双向 TLS** 下应答固定探测契约。
 *
 * - 每个服务实例构造时生成**一个** incarnation（`randomId()`，lowercase hex32），全生命周期
 *   不变；不接受调用方指定。
 * - 身份失败（证书/传输不满足）返回 `UNAUTHENTICATED` 且**不挂任何应答字段**，便于区分
 *   “握手成功但 handler 授权失败”与“握手本身失败”。
 * - 其余校验：`header` 存在、`header.cluster_id` 与本服务参数逐字节相等、
 *   `header.node_id` 是严格小写回环标签且与**对端叶证书 DNS SAN** 相同、发送者在令牌
 *   **voters**（不含 learners；本文件不声称其为 Leader）、`header.term == token.leader_term`、
 *   `expected_node_id == 本服务节点`且在本服务名册内、nonce 为 lowercase hex32 且等于
 *   `header.request_id`、`now < header.deadline_ms <= now + 5s`（绝对 wall 时间）。
 * - 只有全部校验通过后才写入回显/节点/incarnation 并给出 `AFFIRMATIVE`；
 *   `bWrongEchoForTest` 会把回显 nonce 改一个字符（仍合法），用于负例。
 */
class ProbeFixtureService final : public ::sp::rpc::LineageProbeService::Service {
public:
    ProbeFixtureService(std::string strClusterId, std::string strNodeId,
                        bool bWrongEchoForTest = false)
        : m_strClusterId(std::move(strClusterId)),
          m_strNodeId(std::move(strNodeId)),
          m_strIncarnation(randomId()),
          m_bWrongEchoForTest(bWrongEchoForTest) {}

    /** @brief 进入 handler 的次数（原子；用于判别未实现/传输失败）。 */
    std::size_t requestCount() const { return m_nEntered.load(std::memory_order_acquire); }

    grpc::Status Probe(grpc::ServerContext *pContext,
                       const ::sp::rpc::LineageProbeRequest *pRequest,
                       ::sp::rpc::LineageProbeResponse *pResponse) override {
        m_nEntered.fetch_add(1, std::memory_order_acq_rel);
        if (pContext == nullptr || pRequest == nullptr || pResponse == nullptr) {
            return grpc::Status(grpc::StatusCode::INVALID_ARGUMENT, "bad_request");
        }
        if (!transport_detail::isBoundedId(m_strClusterId) ||
            !transport_detail::isBoundedId(m_strNodeId)) {
            // 服务配置本身不合规：不是对端的问题，也不给应答。
            return grpc::Status(grpc::StatusCode::FAILED_PRECONDITION, "bad_service_config");
        }
        // 1) 对端身份：只用于与 header.node_id 的关系，故期望值取自 header。
        const ::sp::rpc::RequestHeader &header = pRequest->header();
        if (!transport_detail::isBoundedId(header.node_id()) ||
            !transport_detail::isStrictLoopbackDnsLabel(header.node_id())) {
            // 缺 header 或 ID 形状不合法：属于请求形状问题。
            return grpc::Status(grpc::StatusCode::INVALID_ARGUMENT, "bad_header");
        }
        // 保持 shared_ptr 存活，直到本函数结束（auth_context 在调用期间有效）。
        const std::shared_ptr<const grpc::AuthContext> spAuth = pContext->auth_context();
        if (!transport_detail::peerIdentityVerified(spAuth, header.node_id(),
                                                    /*bServerDirection=*/false)) {
            return grpc::Status(grpc::StatusCode::UNAUTHENTICATED, "peer_identity");
        }
        // 2) 输入形状：先判计数/字节上限，再复制。
        if (!pRequest->has_challenge()) {
            return grpc::Status(grpc::StatusCode::INVALID_ARGUMENT, "no_challenge");
        }
        probe::ProbeChallenge challenge;
        if (!transport_detail::challengeFromProto(pRequest->challenge(), &challenge)) {
            return grpc::Status(grpc::StatusCode::INVALID_ARGUMENT, "bad_challenge");
        }
        // 3) 语义校验：任一失败返回错误状态。回显只在通过后写。
        if (header.cluster_id() != m_strClusterId) {
            return grpc::Status(grpc::StatusCode::PERMISSION_DENIED, "wrong_cluster");
        }
        if (!probe::detail::isLowerHex32(challenge.m_strNonce) ||
            header.request_id() != challenge.m_strNonce) {
            return grpc::Status(grpc::StatusCode::INVALID_ARGUMENT, "bad_nonce");
        }
        if (challenge.m_strExpectedNodeId != m_strNodeId) {
            return grpc::Status(grpc::StatusCode::INVALID_ARGUMENT, "wrong_expected_node");
        }
        if (!probe::detail::isUsableToken(challenge.m_token)) {
            return grpc::Status(grpc::StatusCode::INVALID_ARGUMENT, "bad_token");
        }
        std::vector<std::string> vRoster;
        if (!probe::detail::participantRoster(challenge.m_token, &vRoster) ||
            !probe::detail::isWellFormedExpected(challenge, vRoster)) {
            return grpc::Status(grpc::StatusCode::INVALID_ARGUMENT, "bad_challenge_binding");
        }
        // 发送者必须是 token 的 **voter**（learner 不算）。本文件不据此声称领导权。
        if (std::find(challenge.m_token.m_vVoters.begin(), challenge.m_token.m_vVoters.end(),
                      header.node_id()) == challenge.m_token.m_vVoters.end()) {
            return grpc::Status(grpc::StatusCode::PERMISSION_DENIED, "caller_not_voter");
        }
        if (header.term() != challenge.m_token.m_u64LeaderTerm) {
            return grpc::Status(grpc::StatusCode::INVALID_ARGUMENT, "term_mismatch");
        }
        // 4) 绝对 wall 截止：必须 now < deadline <= now + 5s（不猜客户端单调时钟）。
        const auto tpNow = std::chrono::system_clock::now();
        const int64_t i64NowMs = std::chrono::duration_cast<std::chrono::milliseconds>(
                                     tpNow.time_since_epoch())
                                     .count();
        const int64_t i64WindowMs = transport_detail::kMaxDeadlineWindow.count() * 1000;
        if (header.deadline_ms() <= i64NowMs) {
            return grpc::Status(grpc::StatusCode::DEADLINE_EXCEEDED, "expired");
        }
        if (header.deadline_ms() > i64NowMs + i64WindowMs) {
            return grpc::Status(grpc::StatusCode::INVALID_ARGUMENT, "deadline_too_far");
        }
        if (pContext->IsCancelled()) {
            return grpc::Status(grpc::StatusCode::CANCELLED, "cancelled");
        }
        // 5) 全部通过：此时才写回显/节点/incarnation 与肯定结论。
        ::sp::rpc::LineageProbeChallenge echo = pRequest->challenge();
        if (m_bWrongEchoForTest) {
            echo.set_nonce(transport_detail::flipHexDigestForTest(challenge.m_strNonce));
        }
        *pResponse->mutable_challenge() = echo;
        pResponse->set_responder_node_id(m_strNodeId);
        pResponse->set_responder_incarnation(m_strIncarnation);
        pResponse->set_verdict(::sp::rpc::LineageProbeResponse::AFFIRMATIVE);
        return grpc::Status::OK;
    }

private:
    std::string m_strClusterId;
    std::string m_strNodeId;
    std::string m_strIncarnation;
    bool m_bWrongEchoForTest = false;
    std::atomic<std::size_t> m_nEntered{0};
};

/**
 * @brief 夹具客户端：拨 127.0.0.1:port，双向 TLS，单次一元调用。
 *
 * - 只用 `SslCredentials`（CA + 客户端链/私钥齐全），无明文回退与目标覆盖。
 * - 所有输入（端口、PEM、ID、令牌、nonce、期望节点）在**任何复制之前**先判上限/形状。
 * - 截止：调用方给 common steady 截止，要求剩余 ∈ (0, 5s]；在**发起 unary 之前**采样一次剩余
 *   时间，同时用于 gRPC 截止与 `header.deadline_ms`（无符号溢出检查）。整段响应解码后再核对
 *   单调截止，已过期则不给肯定。
 * - `m_bExpectedPeerIdentityVerified` 只在“RPC 成功 + 叶证书 SAN 相符 + 未过期”后置真。
 * - 保留原始 RPC 状态码（含服务端 SAN 不符等真实应答）；只有在没有按时得到结果时才用本地合成的
 *   `DEADLINE_EXCEEDED`。
 */
inline ProbeCallResult callProbeFixture(
    uint16_t u16Port, const ProbeTlsPem &pem, std::string_view vClusterId,
    std::string_view vCallerId, std::string_view vExpectedNodeId,
    const probe::ProbeToken &token, std::chrono::steady_clock::time_point tpDeadline) {
    ProbeCallResult result;
    // ---- 1) 纯输入校验（不复制任何载荷）----
    if (u16Port == 0) {
        result.m_eStatus = grpc::StatusCode::INVALID_ARGUMENT;
        return result;
    }
    if (!transport_detail::isBoundedPem(pem.m_strRootCa) ||
        !transport_detail::isBoundedPem(pem.m_strCertChain) ||
        !transport_detail::isBoundedPem(pem.m_strPrivateKey) ||
        !transport_detail::isBoundedId(vClusterId) || !transport_detail::isBoundedId(vCallerId) ||
        !transport_detail::isStrictLoopbackDnsLabel(vExpectedNodeId)) {
        result.m_eStatus = grpc::StatusCode::INVALID_ARGUMENT;
        return result;
    }
    if (!probe::detail::isUsableToken(token)) {
        result.m_eStatus = grpc::StatusCode::INVALID_ARGUMENT;
        return result;
    }
    std::vector<std::string> vRoster;
    if (!probe::detail::participantRoster(token, &vRoster)) {
        result.m_eStatus = grpc::StatusCode::INVALID_ARGUMENT;
        return result;
    }
    // 期望节点必须在名册内（学习侧仍须服务端证明自己是期望节点）。
    if (std::find(vRoster.begin(), vRoster.end(), std::string(vExpectedNodeId)) ==
        vRoster.end()) {
        result.m_eStatus = grpc::StatusCode::INVALID_ARGUMENT;
        return result;
    }
    // 调用者必须是 token 的 voter（不是 learner）；持续检查在服务端。
    if (std::find(token.m_vVoters.begin(), token.m_vVoters.end(), std::string(vCallerId)) ==
        token.m_vVoters.end()) {
        result.m_eStatus = grpc::StatusCode::INVALID_ARGUMENT;
        return result;
    }
    // ---- 2) 现在才生成 nonce 并复制期望值 ----
    probe::ProbeChallenge expected;
    expected.m_strNonce = randomId();
    expected.m_strExpectedNodeId = std::string(vExpectedNodeId);
    expected.m_token = token;
    result.m_exchange.m_expected = expected;
    if (!probe::detail::isLowerHex32(expected.m_strNonce) ||
        !probe::detail::isWellFormedExpected(expected, vRoster)) {
        result.m_eStatus = grpc::StatusCode::INTERNAL;  // 本地生成器异常：失败关闭
        return result;
    }
    // ---- 3) 截止预检（静止窗口，不累加到溢出）----
    const auto tpNow0 = std::chrono::steady_clock::now();
    if (tpDeadline <= tpNow0 || tpDeadline > tpNow0 + transport_detail::kMaxDeadlineWindow) {
        result.m_eStatus = grpc::StatusCode::DEADLINE_EXCEEDED;
        return result;
    }
    const auto i64WindowMs = transport_detail::kMaxDeadlineWindow.count() * 1000;
    const auto i64PreMs =
        std::chrono::duration_cast<std::chrono::milliseconds>(tpDeadline - tpNow0).count();
    if (i64PreMs <= 0 || i64PreMs > i64WindowMs) {
        result.m_eStatus = grpc::StatusCode::DEADLINE_EXCEEDED;
        return result;
    }
    // ---- 4) 建立通道与请求（固定回环目标、SslCredentials）----
    const std::string strTarget = "127.0.0.1:" + std::to_string(static_cast<int>(u16Port));
    grpc::SslCredentialsOptions sslOptions;
    sslOptions.pem_root_certs = pem.m_strRootCa;
    sslOptions.pem_cert_chain = pem.m_strCertChain;
    sslOptions.pem_private_key = pem.m_strPrivateKey;
    grpc::ChannelArguments args;
    args.SetInt(GRPC_ARG_ENABLE_HTTP_PROXY, 0);  // 不允许环境中的代理改变回环拨号。
    args.SetMaxReceiveMessageSize(transport_detail::kMaxProbeMessageBytes);
    args.SetMaxSendMessageSize(transport_detail::kMaxProbeMessageBytes);
    std::shared_ptr<grpc::Channel> pChannel =
        grpc::CreateCustomChannel(strTarget, grpc::SslCredentials(sslOptions), args);
    if (pChannel == nullptr) {
        result.m_eStatus = grpc::StatusCode::UNAVAILABLE;
        return result;
    }
    std::unique_ptr<::sp::rpc::LineageProbeService::Stub> upStub =
        ::sp::rpc::LineageProbeService::NewStub(pChannel);
    if (upStub == nullptr) {
        result.m_eStatus = grpc::StatusCode::UNAVAILABLE;
        return result;
    }
    ::sp::rpc::LineageProbeRequest request;
    request.mutable_header()->set_cluster_id(std::string(vClusterId));
    request.mutable_header()->set_node_id(std::string(vCallerId));
    request.mutable_header()->set_term(token.m_u64LeaderTerm);
    request.mutable_header()->set_request_id(expected.m_strNonce);
    transport_detail::challengeToProto(expected, request.mutable_challenge());
    // ---- 5) 紧邻 unary 再采样一次剩余时间：gRPC 截止与 wall 截止同源 ----
    const auto tpNow1 = std::chrono::steady_clock::now();
    if (tpDeadline <= tpNow1) {
        result.m_eStatus = grpc::StatusCode::DEADLINE_EXCEEDED;
        return result;
    }
    const auto i64RemainingMs =
        std::chrono::duration_cast<std::chrono::milliseconds>(tpDeadline - tpNow1).count();
    if (i64RemainingMs <= 0 || i64RemainingMs > i64WindowMs) {
        result.m_eStatus = grpc::StatusCode::DEADLINE_EXCEEDED;
        return result;
    }
    const int64_t i64WallNowMs = std::chrono::duration_cast<std::chrono::milliseconds>(
                                     std::chrono::system_clock::now().time_since_epoch())
                                     .count();
    // 无符号/有符号溢出与回绕：只接受严格递增且在 5s 窗口内的绝对时间。
    if (i64WallNowMs > std::numeric_limits<int64_t>::max() - i64RemainingMs) {
        result.m_eStatus = grpc::StatusCode::INTERNAL;
        return result;
    }
    request.mutable_header()->set_deadline_ms(i64WallNowMs + i64RemainingMs);
    ::sp::rpc::LineageProbeResponse response;
    grpc::ClientContext context;
    context.set_deadline(std::chrono::system_clock::now() +
                         std::chrono::milliseconds(i64RemainingMs));
    const grpc::Status status = upStub->Probe(&context, request, &response);
    result.m_eStatus = status.error_code();  // 真实应答码一律保留
    if (!status.ok()) {
        // 未实现/传输/应用错误：不读 auth、不给结论（也不合成新码）。
        return result;
    }
    // ---- 6) 身份：客户端要求**期望应答者**证书，且必须带 127.0.0.1 的 IPv4 SAN ----
    const std::shared_ptr<const grpc::AuthContext> spAuth = context.auth_context();
    if (!transport_detail::peerIdentityVerified(spAuth, expected.m_strExpectedNodeId,
                                                /*bServerDirection=*/true)) {
        // 服务端 SAN 不符：保留 RPC 真实 OK 之外的状态语义，不置身份已验。
        return result;
    }
    // ---- 7) 严格解码应答 ----
    if (response.verdict() != ::sp::rpc::LineageProbeResponse::AFFIRMATIVE ||
        response.responder_node_id() != expected.m_strExpectedNodeId ||
        response.responder_incarnation().size() != 32 || !response.has_challenge()) {
        return result;
    }
    probe::ProbeChallenge echoed;
    if (!transport_detail::challengeFromProto(response.challenge(), &echoed) ||
        !probe::detail::sameChallenge(echoed, expected)) {
        return result;  // 回显不一致（含错 nonce 钩子）
    }
    if (!probe::detail::isLowerHex32(response.responder_incarnation())) {
        return result;
    }
    probe::ProbeResponse decoded;
    decoded.m_eVerdict = probe::ProbeVerdict::kAffirmative;
    decoded.m_challenge = echoed;
    decoded.m_strResponderNodeId = response.responder_node_id();
    decoded.m_strResponderIncarnation = response.responder_incarnation();
    // ---- 8) 完整解码后再核对单调截止，才发布结论 ----
    if (std::chrono::steady_clock::now() >= tpDeadline) {
        result.m_eStatus = grpc::StatusCode::DEADLINE_EXCEEDED;
        return result;
    }
    result.m_exchange.m_optResponse = std::move(decoded);
    result.m_exchange.m_bExpectedPeerIdentityVerified = true;  // 仅在此处置真
    return result;
}

}  // namespace lineage_probe_fixture
}  // namespace engine
}  // namespace sp
