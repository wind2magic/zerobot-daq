#pragma once

/**
 * @file netaddr.h
 * @brief 客户端来源地址解析，用于登录限流的 IP 维度与审计来源。
 *
 * 约束：
 *   - 只有对端地址落在 TRUSTED_PROXIES 内时才采信 X-Forwarded-For。
 *   - 从链的最右端（最近一跳可信代理写入的一端）向左走，跳过可信代理，取第一个
 *     不可信地址。
 *   - 任何解析失败都退回对端地址：未经验证的字符串不得成为限流键或审计字段。
 */

#include <string>
#include <vector>

namespace sp {

/** @brief 是否为合法 IP 字面量；不接受主机名，也不接受带端口的 "ip:port"。 */
bool isIpLiteral(const std::string &strAddr);

/**
 * @brief 把 IP 字面量规范化为唯一文本形式，非法输入返回空串。
 * @return IPv4 点分十进制或 IPv6 压缩小写形式。
 * @note 限流键与审计来源字段必须用它取值：2001:db8::1、2001:0db8::1、全展开写法、
 *       2001:DB8::1 否则会被记成互不相同的 subject，同一地址只换写法即可绕过 IP
 *       维度限流（用户名维度不受影响）。
 */
std::string canonicalizeIp(const std::string &strAddr);

/**
 * @brief 是否为合法 IP 或 CIDR。
 * @note 用于启动期校验 TRUSTED_PROXIES 的每一项，例如 "10.0.0.0/8"、"127.0.0.1"、
 *       "::1"、"::1/128"。
 */
bool isIpCidr(const std::string &strCidr);

/**
 * @brief 判断 strAddr 是否落在 strCidr 内。
 * @note IPv4 与 IPv6 各自比较，不做跨族映射匹配："::ffff:10.1.2.3" 不会命中
 *       "10.0.0.0/8"，宁可保守地不信任。
 */
bool ipInCidr(const std::string &strAddr, const std::string &strCidr);

/**
 * @brief 解析真实客户端地址。
 * @param strForwardedFor X-Forwarded-For 原文，可为空、可含空白与多个逗号分隔项。
 * @return 对端不可信、链为空或遇到非法项时返回对端地址。
 */
std::string resolveClientIp(const std::string &strPeer, const std::string &strForwardedFor,
                            const std::vector<std::string> &vTrustedProxies);

}  // namespace sp
