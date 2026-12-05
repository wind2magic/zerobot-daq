/**
 * @file netaddr.cpp
 * @brief IP 字面量与 CIDR 的解析、比较，以及客户端来源地址的归一。
 *
 * 约束：
 *   - 所有地址先展开到 16 字节布局再逐位比较；IPv4 以 ::ffff:a.b.c.d 存放。
 *   - 跨族比较一律判为不匹配，不把 IPv4 地址当成 IPv6 前缀参与计算。
 *   - 限流键与审计字段只接受 canonicalizeIp 的输出。
 */

#include "common/netaddr.h"

#include <arpa/inet.h>

#include <algorithm>
#include <array>
#include <cstddef>
#include <cstring>

namespace sp {
namespace {

constexpr size_t kAddrBytes = 16;

// 把 IP 字面量展开到可逐位比较的 16 字节布局。
//
// - IPv4 写成 ::ffff:a.b.c.d，与 inet_pton 识别到的 IPv4-mapped 形式一致。
// - nFamily 单独保留族信息，避免跨族比较时把整段前缀当通配。
// - 入参长度上限 45 字节，即 IPv6 的最长文本写法。
bool parseIp(const std::string &strAddr, std::array<unsigned char, kAddrBytes> &arrBytes,
             int &nFamily) {
    if (strAddr.empty() || strAddr.size() > 45) {
        return false;
    }
    in_addr addrIpv4{};
    if (inet_pton(AF_INET, strAddr.c_str(), &addrIpv4) == 1) {
        arrBytes.fill(0);
        arrBytes[10] = 0xff;
        arrBytes[11] = 0xff;
        std::memcpy(arrBytes.data() + 12, &addrIpv4, 4);
        nFamily = AF_INET;
        return true;
    }
    in6_addr addrIpv6{};
    if (inet_pton(AF_INET6, strAddr.c_str(), &addrIpv6) == 1) {
        std::memcpy(arrBytes.data(), &addrIpv6, kAddrBytes);
        nFamily = AF_INET6;
        return true;
    }
    return false;
}

// 解析 CIDR 为网络地址与前缀位数。
//
// - 无斜杠按族取满长（/32 或 /128），单个地址等价于单主机前缀。
// - 前缀位数只接受 1-3 位十进制且不超过族位宽，越界即失败。
bool parseCidr(const std::string &strCidr, std::array<unsigned char, kAddrBytes> &arrNet,
               int &nFamily, int &nBits) {
    const size_t nSlash = strCidr.find('/');
    const std::string strAddr = nSlash == std::string::npos ? strCidr : strCidr.substr(0, nSlash);
    if (!parseIp(strAddr, arrNet, nFamily)) {
        return false;
    }
    const int nFamilyBits = nFamily == AF_INET ? 32 : 128;
    if (nSlash == std::string::npos) {
        nBits = nFamilyBits;
        return true;
    }
    const std::string strLen = strCidr.substr(nSlash + 1);
    if (strLen.empty() || strLen.size() > 3) {
        return false;
    }
    int nValue = 0;
    for (const char ch : strLen) {
        if (ch < '0' || ch > '9') {
            return false;  // 不用 std::stoi：不引入异常路径
        }
        nValue = nValue * 10 + (ch - '0');
    }
    if (nValue > nFamilyBits) {
        return false;
    }
    nBits = nValue;
    return true;
}

// IPv4 的地址位在规范化布局里从第 96 位开始，IPv6 从第 0 位开始。
size_t bitOffsetOf(int nFamily) { return nFamily == AF_INET ? 12 * 8 : 0; }

// 逐位比较地址与前 nBits 位前缀，任意一位不同即不匹配。
bool prefixMatches(const std::array<unsigned char, kAddrBytes> &arrAddr,
                   const std::array<unsigned char, kAddrBytes> &arrNet, size_t nOffsetBits,
                   int nBits) {
    for (int nBit = 0; nBit < nBits; ++nBit) {
        const size_t nAbsBit = nOffsetBits + static_cast<size_t>(nBit);
        const size_t nIndex = nAbsBit / 8;
        const int nShift = 7 - static_cast<int>(nAbsBit % 8);
        const unsigned char u8Mask = static_cast<unsigned char>(1U << nShift);
        if ((arrAddr[nIndex] & u8Mask) != (arrNet[nIndex] & u8Mask)) {
            return false;
        }
    }
    return true;
}

// 去掉首尾空格与制表符；全空白输入返回空串。
std::string trimAscii(const std::string &strValue) {
    const size_t nFirst = strValue.find_first_not_of(" \t");
    if (nFirst == std::string::npos) {
        return std::string();
    }
    const size_t nLast = strValue.find_last_not_of(" \t");
    return strValue.substr(nFirst, nLast - nFirst + 1);
}

}  // namespace

bool isIpLiteral(const std::string &strAddr) {
    std::array<unsigned char, kAddrBytes> arrBytes{};
    int nFamily = 0;
    return parseIp(strAddr, arrBytes, nFamily);
}

bool isIpCidr(const std::string &strCidr) {
    std::array<unsigned char, kAddrBytes> arrNet{};
    int nFamily = 0;
    int nBits = 0;
    return parseCidr(strCidr, arrNet, nFamily, nBits);
}

bool ipInCidr(const std::string &strAddr, const std::string &strCidr) {
    std::array<unsigned char, kAddrBytes> arrAddr{};
    std::array<unsigned char, kAddrBytes> arrNet{};
    int nFamilyAddr = 0;
    int nFamilyNet = 0;
    int nBits = 0;
    if (!parseIp(strAddr, arrAddr, nFamilyAddr) || !parseCidr(strCidr, arrNet, nFamilyNet, nBits)) {
        return false;
    }
    if (nFamilyAddr != nFamilyNet) {
        return false;
    }
    return prefixMatches(arrAddr, arrNet, bitOffsetOf(nFamilyNet), nBits);
}

// 把地址改写成唯一文本形式，非法输入返回空串。
//
// - IPv4 用点分十进制，IPv6 用压缩形式并小写，同一地址的不同写法归一为同一串。
// - 限流键与审计字段必须用它；各写法各自成桶时，客户端轮换写法即可绕过 IP 维度限流。
std::string canonicalizeIp(const std::string &strAddr) {
    std::array<unsigned char, kAddrBytes> arrBytes{};
    int nFamily = 0;
    if (!parseIp(strAddr, arrBytes, nFamily)) {
        return std::string();
    }
    char arrText[INET6_ADDRSTRLEN] = {0};
    if (nFamily == AF_INET) {
        in_addr addrIpv4{};
        std::memcpy(&addrIpv4, arrBytes.data() + 12, sizeof(addrIpv4));
        if (inet_ntop(AF_INET, &addrIpv4, arrText, sizeof(arrText)) == nullptr) {
            return std::string();
        }
    } else {
        in6_addr addrIpv6{};
        std::memcpy(&addrIpv6, arrBytes.data(), kAddrBytes);
        if (inet_ntop(AF_INET6, &addrIpv6, arrText, sizeof(arrText)) == nullptr) {
            return std::string();
        }
    }
    return std::string(arrText);
}

std::string resolveClientIp(const std::string &strPeer, const std::string &strForwardedFor,
                            const std::vector<std::string> &vTrustedProxies) {
    const auto bTrusted = [&](const std::string &strAddr) {
        return std::any_of(vTrustedProxies.begin(), vTrustedProxies.end(),
                           [&](const std::string &strCidr) { return ipInCidr(strAddr, strCidr); });
    };
    std::vector<std::string> vChain;
    size_t nStart = 0;
    while (nStart < strForwardedFor.size()) {
        const size_t nComma = strForwardedFor.find(',', nStart);
        const std::string strEntry = trimAscii(strForwardedFor.substr(
            nStart, nComma == std::string::npos ? std::string::npos : nComma - nStart));
        if (!strEntry.empty()) {
            vChain.push_back(strEntry);
        }
        if (nComma == std::string::npos) {
            break;
        }
        nStart = nComma + 1;
    }
    // 从 X-Forwarded-For 的右端逐跳向左回溯，起点是对端地址。
    //
    // - 当前地址可信才继续取左一跳；遇到不可信地址、非法项或链耗尽即停。
    // - 对端地址不是合法 IP 字面量（如 "unknown"）时返回空串，调用方跳过 IP 维度，
    //   这样不会把所有无法解析的连接并进同一个限流桶。
    // - 每一跳都经 canonicalizeIp 归一；限流键与审计来源只认这一种写法。
    std::string strClient = canonicalizeIp(trimAscii(strPeer));
    if (strClient.empty()) {
        return std::string();
    }
    for (auto it = vChain.rbegin(); it != vChain.rend(); ++it) {
        if (!bTrusted(strClient)) {
            break;  // 不可信即停
        }
        const std::string strHop = canonicalizeIp(*it);
        if (strHop.empty()) {
            break;  // 非法项即停：未验证的字符串绝不成为来源
        }
        strClient = strHop;
    }
    return strClient;
}

}  // namespace sp
