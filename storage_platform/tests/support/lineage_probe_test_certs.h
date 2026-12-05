// 血缘激活质询（P4 B2.2）测试用证书夹具：header-only、进程内 OpenSSL 3 EVP 生成。
//
// 仅测试使用：不落地任何密钥文件、不调用外部 openssl 命令、不引入随仓库分发的 CA。每次运行
// 生成一次性自签 CA 与其签发的叶子证书（随机密钥、内存中），用于将来把「CA PEM + 叶子对」
// 组合成传输层的 ProbeTlsPem。此文件不被任何生产 TU 包含。
//
// 安全与形状：
// - CA：basicConstraints=critical,CA:TRUE；keyUsage=critical,keyCertSign,cRLSign。
// - 叶子：basicConstraints=critical,CA:FALSE；keyUsage=digitalSignature,keyEncipherment(RSA)
//   或 digitalSignature(EC)；extendedKeyUsage=serverAuth,clientAuth；可选 subjectAltName。
// - 短的当前有效期（自 now-60s 起 1 小时）；每个 CA 内唯一递增序列号；签名 SHA-256。
// - 出错一律抛 std::runtime_error，且**绝不**打印/泄露 PEM 或私钥内容。
#ifndef SP_TESTS_SUPPORT_LINEAGE_PROBE_TEST_CERTS_H
#define SP_TESTS_SUPPORT_LINEAGE_PROBE_TEST_CERTS_H

#include <cstdint>
#include <memory>
#include <stdexcept>
#include <string>
#include <string_view>

#include <openssl/asn1.h>
#include <openssl/bio.h>
#include <openssl/evp.h>
#include <openssl/pem.h>
#include <openssl/rsa.h>
#include <openssl/x509.h>
#include <openssl/x509v3.h>

namespace sp {
namespace engine {
namespace lineage_probe_fixture {

/** @brief 一张 PEM 叶子证书与其私钥 PEM（仅供进程内测试传输使用）。 */
struct ProbeTestPemPair {
    std::string m_strCert;
    std::string m_strKey;
};

namespace detail {

// ---- 简单 RAII：OpenSSL 裸指针 + 自定义释放器（header-only 使用 unique_ptr）。 ----
struct BioDeleter {
    void operator()(BIO *pBio) const noexcept {
        if (pBio != nullptr) {
            BIO_free(pBio);
        }
    }
};
struct X509Deleter {
    void operator()(X509 *pCert) const noexcept {
        if (pCert != nullptr) {
            X509_free(pCert);
        }
    }
};
struct PkeyDeleter {
    void operator()(EVP_PKEY *pKey) const noexcept {
        if (pKey != nullptr) {
            EVP_PKEY_free(pKey);
        }
    }
};
struct X509ExtDeleter {
    void operator()(X509_EXTENSION *pExt) const noexcept {
        if (pExt != nullptr) {
            X509_EXTENSION_free(pExt);
        }
    }
};
using BioPtr = std::unique_ptr<BIO, BioDeleter>;
using X509Ptr = std::unique_ptr<X509, X509Deleter>;
using PkeyPtr = std::unique_ptr<EVP_PKEY, PkeyDeleter>;
using X509ExtPtr = std::unique_ptr<X509_EXTENSION, X509ExtDeleter>;

inline void fail(const std::string &strWhat) {
    // 只报阶段/原因；绝不附带任何 PEM、密钥或私钥正文。
    throw std::runtime_error("lineage_probe_test_certs: " + strWhat);
}

// 生成 RSA-2048 密钥：稳定的 EVP_PKEY_CTX_new_id(EVP_PKEY_RSA) + keygen 路径（兼容 OpenSSL
// 1.1.1/3，不依赖仓库未强制要求的 OpenSSL 3-only quick-keygen 接口）。
inline PkeyPtr generateRsaKey() {
    std::unique_ptr<EVP_PKEY_CTX, decltype(&EVP_PKEY_CTX_free)> upCtx(
        EVP_PKEY_CTX_new_id(EVP_PKEY_RSA, nullptr), &EVP_PKEY_CTX_free);
    if (upCtx == nullptr) {
        fail("RSA 密钥上下文分配失败");
    }
    if (EVP_PKEY_keygen_init(upCtx.get()) != 1 ||
        EVP_PKEY_CTX_set_rsa_keygen_bits(upCtx.get(), 2048) != 1) {
        fail("RSA 密钥参数设置失败");
    }
    EVP_PKEY *pKey = nullptr;
    if (EVP_PKEY_keygen(upCtx.get(), &pKey) != 1 || pKey == nullptr) {
        fail("RSA-2048 密钥生成失败");
    }
    return PkeyPtr(pKey);
}

// 添加已知 NID 的扩展（config 文本交给 OpenSSL 的 V3 解析器）。
inline void addExtensionByNid(X509 *pCert, X509 *pIssuer, int nNid, const std::string &strValue) {
    X509V3_CTX ctxV3;
    X509V3_set_ctx(&ctxV3, pIssuer, pCert, nullptr, nullptr, 0);
    X509_EXTENSION *pExt = X509V3_EXT_conf_nid(nullptr, &ctxV3, nNid, strValue.c_str());
    X509ExtPtr upExt(pExt);
    if (upExt == nullptr) {
        fail("扩展生成失败(NID " + std::to_string(nNid) + ")");
    }
    if (X509_add_ext(pCert, upExt.get(), -1) != 1) {
        fail("扩展附加失败(NID " + std::to_string(nNid) + ")");
    }
}

// 设置 subject CN；为空则**不写** CN（用于构造 CN 缺失的负例，SAN 另行可选）。
inline void setCommonName(X509 *pCert, std::string_view vCommonName) {
    X509_NAME *pName = X509_get_subject_name(pCert);
    if (pName == nullptr) {
        fail("读取 subject 失败");
    }
    if (!vCommonName.empty()) {
        const int nLen = static_cast<int>(vCommonName.size());
        if (X509_NAME_add_entry_by_txt(
                pName, "CN", MBSTRING_ASC,
                reinterpret_cast<const unsigned char *>(vCommonName.data()), nLen, -1, 0) != 1) {
            fail("设置 CN 失败");
        }
    }
}

// 写一个正的唯一序列号：ASN1_INTEGER_set_uint64（OpenSSL >=1.1.1）保留全部 64 位。
inline void setSerial(X509 *pCert, uint64_t u64Serial) {
    ASN1_INTEGER *pSerial = X509_get_serialNumber(pCert);
    if (pSerial == nullptr || ASN1_INTEGER_set_uint64(pSerial, u64Serial) != 1) {
        fail("设置序列号失败");
    }
}

// notBefore=now-60s，notAfter=now+3600s（短的当前有效期）。
inline void setShortValidity(X509 *pCert) {
    if (X509_gmtime_adj(X509_getm_notBefore(pCert), -60) == nullptr ||
        X509_gmtime_adj(X509_getm_notAfter(pCert), 3600) == nullptr) {
        fail("设置有效期失败");
    }
}

// 用给定密钥签名；失败抛错。
inline void signWith(X509 *pCert, EVP_PKEY *pKey) {
    if (X509_sign(pCert, pKey, EVP_sha256()) <= 0) {
        fail("证书签名失败");
    }
}

// 把证书/私钥 PEM 写入内存 BIO，返回字符串。
inline std::string certToPem(X509 *pCert) {
    BioPtr upBio(BIO_new(BIO_s_mem()));
    if (upBio == nullptr || PEM_write_bio_X509(upBio.get(), pCert) != 1) {
        fail("证书 PEM 编码失败");
    }
    char *pData = nullptr;
    const long nLen = BIO_get_mem_data(upBio.get(), &pData);
    if (nLen <= 0 || pData == nullptr) {
        fail("证书 PEM 读取失败");
    }
    return std::string(pData, static_cast<std::size_t>(nLen));
}

inline std::string keyToPem(EVP_PKEY *pKey) {
    BioPtr upBio(BIO_new(BIO_s_mem()));
    if (upBio == nullptr ||
        PEM_write_bio_PrivateKey(upBio.get(), pKey, nullptr, nullptr, 0, nullptr, nullptr) != 1) {
        fail("私钥 PEM 编码失败");
    }
    char *pData = nullptr;
    const long nLen = BIO_get_mem_data(upBio.get(), &pData);
    if (nLen <= 0 || pData == nullptr) {
        fail("私钥 PEM 读取失败");
    }
    return std::string(pData, static_cast<std::size_t>(nLen));
}

}  // namespace detail

/**
 * @brief 一次性自签可信 CA（内存中，随机密钥）。
 *
 * 默认构造即生成：RSA-2048 密钥、自签、basicConstraints CA:TRUE、keyUsage keyCertSign/cRLSign、
 * 短有效期与唯一序列号。不可复制；其签发计数仅在本对象生命周期内递增。
 */
class ProbeTestCa {
public:
    ProbeTestCa() {
        m_upKey = detail::generateRsaKey();

        X509 *pCert = X509_new();
        if (pCert == nullptr) {
            detail::fail("CA 证书分配失败");
        }
        m_upCert.reset(pCert);
        if (X509_set_version(pCert, 2) != 1) {
            detail::fail("CA 版本设置失败");
        }
        detail::setSerial(pCert, nextSerial());
        detail::setShortValidity(pCert);
        if (X509_set_pubkey(pCert, m_upKey.get()) != 1) {
            detail::fail("CA 公钥设置失败");
        }
        detail::setCommonName(pCert, "storage-platform-lineage-probe-test-ca");
        X509_NAME *pSubject = X509_get_subject_name(pCert);
        if (pSubject == nullptr || X509_set_issuer_name(pCert, pSubject) != 1) {
            detail::fail("CA 自签发者设置失败");
        }
        // 关键 CA 约束与用途。
        detail::addExtensionByNid(pCert, pCert, NID_basic_constraints, "critical,CA:TRUE");
        detail::addExtensionByNid(pCert, pCert, NID_key_usage, "critical,keyCertSign,cRLSign");
        detail::addExtensionByNid(pCert, pCert, NID_subject_key_identifier, "hash");
        detail::signWith(pCert, m_upKey.get());

        m_strRootPem = detail::certToPem(pCert);
    }

    ProbeTestCa(const ProbeTestCa &) = delete;
    ProbeTestCa &operator=(const ProbeTestCa &) = delete;
    ProbeTestCa(ProbeTestCa &&) = delete;
    ProbeTestCa &operator=(ProbeTestCa &&) = delete;
    ~ProbeTestCa() = default;

    /** @brief 受信任 CA 的 PEM 正文。 */
    const std::string &rootPem() const { return m_strRootPem; }

    /**
     * @brief 用本 CA 签发一张叶子证书（新随机 RSA-2048 密钥）。
     * @param vCommonName  subject CN；为空则不写 CN（便于构造 CN 缺失负例）。
     * @param vSubjectAltName  SAN 的 OpenSSL config 值（如 `DNS:node-a,IP:127.0.0.1`）；为空则不写 SAN。
     * @return 叶子证书 PEM 与其私钥 PEM。
     */
    ProbeTestPemPair issueLeaf(std::string_view vCommonName, std::string_view vSubjectAltName) {
        detail::PkeyPtr upLeafKey = detail::generateRsaKey();

        X509 *pCert = X509_new();
        if (pCert == nullptr) {
            detail::fail("叶子证书分配失败");
        }
        detail::X509Ptr upLeaf(pCert);
        if (X509_set_version(pCert, 2) != 1) {
            detail::fail("叶子版本设置失败");
        }
        detail::setSerial(pCert, nextSerial());
        detail::setShortValidity(pCert);
        if (X509_set_pubkey(pCert, upLeafKey.get()) != 1) {
            detail::fail("叶子公钥设置失败");
        }
        detail::setCommonName(pCert, vCommonName);
        X509_NAME *pIssuer = X509_get_subject_name(m_upCert.get());
        if (pIssuer == nullptr || X509_set_issuer_name(pCert, pIssuer) != 1) {
            detail::fail("叶子签发者设置失败");
        }
        // 叶子：非 CA、用于 TLS 的 serverAuth + clientAuth、可选 SAN。
        detail::addExtensionByNid(pCert, m_upCert.get(), NID_basic_constraints, "critical,CA:FALSE");
        detail::addExtensionByNid(pCert, m_upCert.get(), NID_key_usage,
                                  "critical,digitalSignature,keyEncipherment");
        detail::addExtensionByNid(pCert, m_upCert.get(), NID_ext_key_usage,
                                  "serverAuth,clientAuth");
        if (!vSubjectAltName.empty()) {
            detail::addExtensionByNid(pCert, m_upCert.get(), NID_subject_alt_name,
                                      std::string(vSubjectAltName));
        }
        detail::signWith(pCert, m_upKey.get());

        ProbeTestPemPair pair;
        pair.m_strCert = detail::certToPem(pCert);
        pair.m_strKey = detail::keyToPem(upLeafKey.get());
        return pair;
    }

private:
    // 每 CA 唯一递增序列号（从 1 起；CA 自身占 1，叶子从 2 递增）。
    uint64_t nextSerial() { return ++m_u64SerialCounter; }

    std::string m_strRootPem;
    detail::PkeyPtr m_upKey;
    detail::X509Ptr m_upCert;
    uint64_t m_u64SerialCounter = 0;
};

}  // namespace lineage_probe_fixture
}  // namespace engine
}  // namespace sp

#endif  // SP_TESTS_SUPPORT_LINEAGE_PROBE_TEST_CERTS_H
