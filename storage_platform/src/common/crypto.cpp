/**
 * @file crypto.cpp
 * @brief SHA-256、Argon2id、随机标识与 Base64URL 编解码。
 *
 * 约束：
 *   - 口令只走 Argon2id（64 MiB、t=3、p=1、32 字节输出）；未编译该支持时保存口令抛错。
 *   - 随机标识只取自 RAND_bytes，失败即抛异常，不回落到时间戳或计数器。
 *   - 审计字段里的用户名只保留摘要的前 8 个十六进制字符。
 */

#include "common/crypto.h"

#include <openssl/crypto.h>
#include <openssl/evp.h>
#include <openssl/rand.h>

#include <array>
#include <cstdio>
#include <cstring>
#include <fstream>
#include <memory>
#include <stdexcept>

#if defined(SP_HAVE_ARGON2)
// 部署环境常有 libargon2 运行库但缺少开发头文件；此处直接声明所用符号
// （ABI 与上游 argon2.h 一致），避免为一个头文件阻断账号登录。
extern "C" {
int argon2id_hash_encoded(const uint32_t u32TimeCost, const uint32_t u32MemoryCost,
                          const uint32_t u32Parallelism, const void *pPassword,
                          const size_t nPasswordLength, const void *pSalt,
                          const size_t nSaltLength, const size_t nHashLength, char *szEncoded,
                          const size_t nEncodedLength);
int argon2id_verify(const char *szEncoded, const void *pPassword, const size_t nPasswordLength);
size_t argon2_encodedlen(uint32_t u32TimeCost, uint32_t u32MemoryCost, uint32_t u32Parallelism,
                         uint32_t u32SaltLength, uint32_t u32HashLength, int eType);
}
#endif

namespace sp {
namespace {

constexpr char kHexDigits[] = "0123456789abcdef";
constexpr char kB64Url[] = "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789-_";

// Argon2id 策略参数（设计文档 §3.3）：内存 64 MiB、迭代 3、并行度 1、输出 32 字节。
constexpr uint32_t kArgonTimeCost = 3;
constexpr uint32_t kArgonMemoryKiB = 64 * 1024;
constexpr uint32_t kArgonParallelism = 1;
constexpr size_t kArgonSaltBytes = 16;
constexpr size_t kArgonHashBytes = 32;

#if defined(SP_HAVE_ARGON2)
// 用给定盐计算 PHC 编码的 Argon2id 哈希，失败返回空串。
//
// - 随机盐与确定性盐两条路径共用，策略参数只在这一处维护。
std::string argon2HashWithSalt(const std::string &strPassword,
                               const unsigned char *pSalt) {
    const size_t nEncoded = argon2_encodedlen(kArgonTimeCost, kArgonMemoryKiB,
                                              kArgonParallelism, kArgonSaltBytes,
                                              kArgonHashBytes, /*Argon2_id=*/2);
    std::string strOut(nEncoded, '\0');
    const int nResult = argon2id_hash_encoded(
        kArgonTimeCost, kArgonMemoryKiB, kArgonParallelism, strPassword.data(),
        strPassword.size(), pSalt, kArgonSaltBytes, kArgonHashBytes, strOut.data(),
        strOut.size());
    if (nResult != 0) {
        return std::string();
    }
    // 定长缓冲可能含尾部 NUL；PHC 字符串以 NUL 结束。
    const size_t nEnd = strOut.find('\0');
    if (nEnd != std::string::npos) {
        strOut.resize(nEnd);
    }
    return strOut;
}
#endif

// 创建并初始化 SHA-256 上下文，失败即抛异常。
//
// - 不返回未初始化的指针：调用方拿到的一定是可用的上下文。
EVP_MD_CTX *newContext() {
    EVP_MD_CTX *pCtx = EVP_MD_CTX_new();
    if (pCtx == nullptr || EVP_DigestInit_ex(pCtx, EVP_sha256(), nullptr) != 1) {
        EVP_MD_CTX_free(pCtx);
        throw std::runtime_error("SHA-256 初始化失败");
    }
    return pCtx;
}

}  // namespace

Sha256::Sha256() : m_pCtx(newContext()) {}

Sha256::~Sha256() { EVP_MD_CTX_free(static_cast<EVP_MD_CTX *>(m_pCtx)); }

Sha256::Sha256(Sha256 &&other) noexcept : m_pCtx(other.m_pCtx) { other.m_pCtx = nullptr; }

Sha256 &Sha256::operator=(Sha256 &&other) noexcept {
    if (this != &other) {
        EVP_MD_CTX_free(static_cast<EVP_MD_CTX *>(m_pCtx));
        m_pCtx = other.m_pCtx;
        other.m_pCtx = nullptr;
    }
    return *this;
}

void Sha256::update(std::string_view vData) { update(vData.data(), vData.size()); }

void Sha256::update(const char *szData, size_t nSize) {
    if (nSize == 0) {
        return;
    }
    auto *pCtx = static_cast<EVP_MD_CTX *>(m_pCtx);
    if (pCtx == nullptr || EVP_DigestUpdate(pCtx, szData, nSize) != 1) {
        throw std::runtime_error("SHA-256 计算失败");
    }
}

std::string Sha256::hex() {
    auto *pCtx = static_cast<EVP_MD_CTX *>(m_pCtx);
    if (pCtx == nullptr) {
        throw std::runtime_error("SHA-256 状态已失效");
    }
    unsigned char arrDigest[EVP_MAX_MD_SIZE];
    unsigned int uLength = 0;
    if (EVP_DigestFinal_ex(pCtx, arrDigest, &uLength) != 1) {
        throw std::runtime_error("SHA-256 收尾失败");
    }
    std::string strOut = hexEncode(arrDigest, uLength);
    // 复位上下文，同一对象可以继续处理下一段内容。
    if (EVP_DigestInit_ex(pCtx, EVP_sha256(), nullptr) != 1) {
        throw std::runtime_error("SHA-256 复位失败");
    }
    return strOut;
}

std::string hexEncode(const unsigned char *pData, size_t nSize) {
    std::string strOut;
    strOut.reserve(nSize * 2);
    for (size_t nIndex = 0; nIndex < nSize; ++nIndex) {
        strOut.push_back(kHexDigits[pData[nIndex] >> 4]);
        strOut.push_back(kHexDigits[pData[nIndex] & 0x0F]);
    }
    return strOut;
}

std::string sha256Hex(std::string_view vData) {
    Sha256 hash;
    hash.update(vData);
    return hash.hex();
}

bool isHexSha256(std::string_view vText) {
    if (vText.size() != 64) {
        return false;
    }
    for (char cChar : vText) {
        const bool bDigit = cChar >= '0' && cChar <= '9';
        const bool bLower = cChar >= 'a' && cChar <= 'f';
        if (!bDigit && !bLower) {
            return false;
        }
    }
    return true;
}

std::string sha256FileHex(const std::string &strPath) {
    std::ifstream hIn(strPath, std::ios::binary);
    if (!hIn) {
        throw std::runtime_error("无法读取文件: " + strPath);
    }
    Sha256 hash;
    std::array<char, 1 << 20> arrBuffer{};
    while (hIn) {
        hIn.read(arrBuffer.data(), static_cast<std::streamsize>(arrBuffer.size()));
        const auto nCount = hIn.gcount();
        if (nCount > 0) {
            hash.update(arrBuffer.data(), static_cast<size_t>(nCount));
        }
    }
    if (!hIn.eof()) {
        throw std::runtime_error("读取文件失败: " + strPath);
    }
    return hash.hex();
}

std::string randomId() {
    unsigned char arrBytes[16];
    if (RAND_bytes(arrBytes, sizeof(arrBytes)) != 1) {
        throw std::runtime_error("随机数生成失败");
    }
    return hexEncode(arrBytes, sizeof(arrBytes));
}

std::string randomToken() {
    unsigned char arrBytes[32];
    if (RAND_bytes(arrBytes, sizeof(arrBytes)) != 1) {
        throw std::runtime_error("随机数生成失败");
    }
    return hexEncode(arrBytes, sizeof(arrBytes));
}

std::string randomSessionToken() {
    unsigned char arrBytes[64];
    if (RAND_bytes(arrBytes, sizeof(arrBytes)) != 1) {
        throw std::runtime_error("随机数生成失败");
    }
    return hexEncode(arrBytes, sizeof(arrBytes));
}

std::string randomCsrfToken() {
    unsigned char arrBytes[32];
    if (RAND_bytes(arrBytes, sizeof(arrBytes)) != 1) {
        throw std::runtime_error("随机数生成失败");
    }
    return hexEncode(arrBytes, sizeof(arrBytes));
}

std::string tokenDigest(std::string_view vPlaintext) { return sha256Hex(vPlaintext); }

std::string shortFingerprint(std::string_view vDigest) {
    std::string strOut(vDigest.substr(0, 8));
    return strOut;
}

std::string usernameFingerprint(std::string_view vNormalizedUsername) {
    // 先摘要再截断：审计里不得出现用户名原文的任何前缀（见 crypto.h 的说明）。
    return shortFingerprint(tokenDigest(vNormalizedUsername));
}

std::string base64UrlEncode(std::string_view vRaw) {
    std::string strOut;
    strOut.reserve(((vRaw.size() + 2) / 3) * 4);
    size_t nIndex = 0;
    while (nIndex + 3 <= vRaw.size()) {
        const uint32_t uChunk = (static_cast<uint32_t>(static_cast<unsigned char>(vRaw[nIndex])) << 16) |
                               (static_cast<uint32_t>(static_cast<unsigned char>(vRaw[nIndex + 1])) << 8) |
                               static_cast<uint32_t>(static_cast<unsigned char>(vRaw[nIndex + 2]));
        strOut.push_back(kB64Url[(uChunk >> 18) & 0x3F]);
        strOut.push_back(kB64Url[(uChunk >> 12) & 0x3F]);
        strOut.push_back(kB64Url[(uChunk >> 6) & 0x3F]);
        strOut.push_back(kB64Url[uChunk & 0x3F]);
        nIndex += 3;
    }
    const size_t nRest = vRaw.size() - nIndex;
    if (nRest == 1) {
        const uint32_t uChunk = static_cast<uint32_t>(static_cast<unsigned char>(vRaw[nIndex])) << 16;
        strOut.push_back(kB64Url[(uChunk >> 18) & 0x3F]);
        strOut.push_back(kB64Url[(uChunk >> 12) & 0x3F]);
    } else if (nRest == 2) {
        const uint32_t uChunk = (static_cast<uint32_t>(static_cast<unsigned char>(vRaw[nIndex])) << 16) |
                               (static_cast<uint32_t>(static_cast<unsigned char>(vRaw[nIndex + 1])) << 8);
        strOut.push_back(kB64Url[(uChunk >> 18) & 0x3F]);
        strOut.push_back(kB64Url[(uChunk >> 12) & 0x3F]);
        strOut.push_back(kB64Url[(uChunk >> 6) & 0x3F]);
    }
    return strOut;
}

bool base64UrlDecode(std::string_view vText, std::string &strOut) {
    auto fnValue = [](char cChar) -> int {
        if (cChar >= 'A' && cChar <= 'Z') return cChar - 'A';
        if (cChar >= 'a' && cChar <= 'z') return cChar - 'a' + 26;
        if (cChar >= '0' && cChar <= '9') return cChar - '0' + 52;
        if (cChar == '-') return 62;
        if (cChar == '_') return 63;
        return -1;
    };
    strOut.clear();
    strOut.reserve(vText.size() / 4 * 3 + 3);
    uint32_t uBuffer = 0;
    int nBits = 0;
    for (char cChar : vText) {
        const int nValue = fnValue(cChar);
        if (nValue < 0) {
            return false;
        }
        uBuffer = (uBuffer << 6) | static_cast<uint32_t>(nValue);
        nBits += 6;
        if (nBits >= 8) {
            nBits -= 8;
            strOut.push_back(static_cast<char>((uBuffer >> nBits) & 0xFF));
        }
    }
    return true;
}

bool argon2Available() {
#if defined(SP_HAVE_ARGON2)
    return true;
#else
    return false;
#endif
}

std::string passwordHash(const std::string &strPassword) {
#if defined(SP_HAVE_ARGON2)
    unsigned char arrSalt[kArgonSaltBytes];
    if (RAND_bytes(arrSalt, sizeof(arrSalt)) != 1) {
        throw std::runtime_error("随机数生成失败");
    }
    return argon2HashWithSalt(strPassword, arrSalt);
#else
    (void)strPassword;
    throw std::runtime_error(
        "未编译 Argon2id 支持（缺少 libargon2），拒绝以低强度算法保存密码");
#endif
}

std::string passwordHashDeterministic(const std::string &strPassword,
                                      const std::string &strSaltMaterial) {
#if defined(SP_HAVE_ARGON2)
    // 盐 = SHA-256(材料) 的前 16 字节，同一材料恒得同一盐。
    //
    // - 同一口令因此恒得同一 PHC 串，重放同一次操作不会产生第二个哈希。
    // - 材料由调用方保证每次操作唯一（在线入口取 admin_op_id）。
    const std::string strDigest = sha256Hex(strSaltMaterial);
    unsigned char arrSalt[kArgonSaltBytes];
    for (size_t nIndex = 0; nIndex < kArgonSaltBytes; ++nIndex) {
        const std::string strByte = strDigest.substr(nIndex * 2, 2);
        arrSalt[nIndex] = static_cast<unsigned char>(std::stoul(strByte, nullptr, 16));
    }
    return argon2HashWithSalt(strPassword, arrSalt);
#else
    (void)strPassword;
    (void)strSaltMaterial;
    throw std::runtime_error(
        "未编译 Argon2id 支持（缺少 libargon2），拒绝以低强度算法保存密码");
#endif
}

bool passwordVerify(const std::string &strHash, const std::string &strPassword) {
#if defined(SP_HAVE_ARGON2)
    if (strHash.empty()) {
        return false;
    }
    return argon2id_verify(strHash.c_str(), strPassword.data(), strPassword.size()) == 0;
#else
    (void)strHash;
    (void)strPassword;
    return false;
#endif
}

bool passwordNeedsRehash(const std::string &strHash) {
#if defined(SP_HAVE_ARGON2)
    // PHC 格式：$argon2id$v=19$m=65536,t=3,p=1$...
    //
    // - 内存或迭代次数低于当前策略即判为需要重哈希；解析失败同样返回 true。
    const std::string strPrefix = "$argon2id$";
    if (!strHash.starts_with(strPrefix)) {
        return true;
    }
    const size_t nParams = strHash.find("m=");
    if (nParams == std::string::npos) {
        return true;
    }
    uint32_t u32Memory = 0;
    uint32_t u32Time = 0;
    if (std::sscanf(strHash.c_str() + nParams, "m=%u,t=%u", &u32Memory, &u32Time) != 2) {
        return true;
    }
    return u32Memory < kArgonMemoryKiB || u32Time < kArgonTimeCost;
#else
    (void)strHash;
    return false;
#endif
}

}  // namespace sp