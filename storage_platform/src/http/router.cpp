/**
 * @file router.cpp
 * @brief 按路径段匹配路由，并给出 405 所需的方法集合。
 *
 * 约束：
 *   - 路由按注册顺序线性匹配，先注册者优先；`{name}` 段匹配任意单个非空段。
 *   - 路径命中而方法不符时置 bMethodMismatch，上层据此返回 405 而不是 404。
 *   - match 返回的指针指向内部 vector，注册新路由（add）后可失效，调用方不得跨 add 持有。
 *   - add 拒绝没有 name 的路由：抛 std::invalid_argument，在启动装配期即失败。
 */

#include "http/router.h"

#include <algorithm>
#include <stdexcept>

namespace sp {
namespace {

// 按 '/' 切段，忽略首尾与连续分隔符；空路径返回空列表。
std::vector<std::string> splitSegments(const std::string &strPath) {
    std::vector<std::string> vSegments;
    size_t nStart = 0;
    while (nStart < strPath.size()) {
        if (strPath[nStart] == '/') {
            ++nStart;
            continue;
        }
        const size_t nEnd = strPath.find('/', nStart);
        vSegments.push_back(strPath.substr(nStart, nEnd == std::string::npos
                                                        ? std::string::npos
                                                        : nEnd - nStart));
        if (nEnd == std::string::npos) {
            break;
        }
        nStart = nEnd + 1;
    }
    return vSegments;
}

// 长度至少 2 且首尾为花括号的段视为参数；`{}` 也算参数，键为空串。
bool isParameter(const std::string &strSegment) {
    return strSegment.size() >= 2 && strSegment.front() == '{' && strSegment.back() == '}';
}

// 逐段比对，参数段按下标写入 mapParams。
//
// - 段数不等直接失败，不做前缀或通配匹配。
// - 字面段不等时立即返回，mapParams 可能残留已写入的参数，调用方须只用返回 true 的结果。
bool matches(const Route &pRoute, const std::vector<std::string> &vSegments,
             std::map<std::string, std::string> &mapParams) {
    if (pRoute.m_vSegments.size() != vSegments.size()) {
        return false;
    }
    mapParams.clear();
    for (size_t nIndex = 0; nIndex < vSegments.size(); ++nIndex) {
        const std::string &strExpected = pRoute.m_vSegments[nIndex];
        if (isParameter(strExpected)) {
            mapParams[strExpected.substr(1, strExpected.size() - 2)] = vSegments[nIndex];
            continue;
        }
        if (strExpected != vSegments[nIndex]) {
            return false;
        }
    }
    return true;
}

}  // namespace

void Router::add(Route route) {
    // name 用于指标与日志归属，缺 name 的路由在启动装配期直接判为配置错误。
    if (route.m_strName.empty()) {
        throw std::invalid_argument("路由必须设置 name: " + route.m_strPattern);
    }
    route.m_vSegments = splitSegments(route.m_strPattern);
    m_vRoutes.push_back(std::move(route));
}

// 匹配方法 + 路径，失败时区分“路径不存在”和“方法不允许”。
//
// - 路径命中但方法不符只记录标记，继续扫描后面的路由，允许同一路径注册多个方法。
// - 参数用局部 map 收集，只有确认命中才移交给调用方。
const Route *Router::match(const std::string &strMethod, const std::string &strPath,
                           std::map<std::string, std::string> &mapParams,
                           bool &bMethodMismatch) const {
    bMethodMismatch = false;
    const std::vector<std::string> vSegments = splitSegments(strPath);
    for (const Route &pRoute : m_vRoutes) {
        std::map<std::string, std::string> mapCandidate;
        if (!matches(pRoute, vSegments, mapCandidate)) {
            continue;
        }
        if (pRoute.m_strMethod == strMethod) {
            mapParams = std::move(mapCandidate);
            return &pRoute;
        }
        bMethodMismatch = true;
    }
    return nullptr;
}

// 收集该路径允许的方法，供 405 响应写 Allow 头。
//
// - 结果排序去重：同一路径可拆成多条路由（不同方法、不同 handler）。
// - 只按路径匹配，不看方法；排序保证 Allow 头内容稳定，便于缓存与比对。
std::vector<std::string> Router::allowedMethods(const std::string &strPath) const {
    std::vector<std::string> vMethods;
    const std::vector<std::string> vSegments = splitSegments(strPath);
    for (const Route &pRoute : m_vRoutes) {
        std::map<std::string, std::string> mapCandidate;
        if (matches(pRoute, vSegments, mapCandidate)) {
            vMethods.push_back(pRoute.m_strMethod);
        }
    }
    std::sort(vMethods.begin(), vMethods.end());
    vMethods.erase(std::unique(vMethods.begin(), vMethods.end()), vMethods.end());
    return vMethods;
}

}  // namespace sp