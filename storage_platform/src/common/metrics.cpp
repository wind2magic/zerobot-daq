/**
 * @file metrics.cpp
 * @brief 进程内指标的聚合与 Prometheus 文本格式渲染。
 *
 * 约束：
 *   - 写入与渲染共用同一把互斥锁；持锁期间不访问 RocksDB、磁盘或网络。
 *   - 同一指标名在整数与浮点存储中互斥，重复样本会让整个抓取被拒。
 *   - 直方图按 {指标名, 标签} 分组，每组独立输出 bucket/sum/count。
 */

#include "common/metrics.h"

#include <algorithm>
#include <cmath>
#include <cstdio>

namespace sp {
namespace {

// 覆盖健康检查到 512 MiB 分片合并的耗时范围；分位数用 histogram_quantile 计算。
const std::vector<double> kVDurationBuckets = {
    0.005, 0.01, 0.025, 0.05, 0.1, 0.25, 0.5, 1.0, 2.5, 5.0,
    10.0, 30.0, 60.0, 120.0, 300.0, 600.0};

// 转义标签值中的反斜杠、双引号与换行。
//
// - 输出必须是合法的 label_value；未转义的引号或换行会截断样本行。
std::string escapeLabel(const std::string &strValue) {
    std::string strOut;
    strOut.reserve(strValue.size());
    for (char cChar : strValue) {
        switch (cChar) {
            case '\\': strOut += "\\\\"; break;
            case '"': strOut += "\\\""; break;
            case '\n': strOut += "\\n"; break;
            default: strOut.push_back(cChar); break;
        }
    }
    return strOut;
}

// 按 Prometheus 文本格式渲染浮点值。
//
// - 非数值固定写 NaN/+Inf/-Inf；`%f` 给出的 nan/inf 会被抓取端判为非法。
std::string formatDouble(double dValue) {
    // Prometheus 文本格式要求非数值用标准拼写（NaN/+Inf/-Inf），不能用 %f 的 "nan"/"inf"。
    if (std::isnan(dValue)) {
        return "NaN";
    }
    if (std::isinf(dValue)) {
        return dValue > 0 ? "+Inf" : "-Inf";
    }
    char arrBuffer[32];
    std::snprintf(arrBuffer, sizeof(arrBuffer), "%.6f", dValue);
    return arrBuffer;
}

// 渲染直方图桶上界的文本。
//
// - 用 `%g` 取最简表示（0.005、1、600）；`%.17g` 会写成 0.0050000000000000001。
// - 上界只参与 le 标签，不参与数值比较。
std::string formatBound(double dValue) {
    char arrBuffer[32];
    std::snprintf(arrBuffer, sizeof(arrBuffer), "%g", dValue);
    return arrBuffer;
}

// 拼出带标签的样本名，无标签时只返回指标名。
//
// - 附加标签前补逗号，`le` 与 `route` 共用同一层花括号。
std::string renderWithLabels(const std::string &strName, const std::string &strLabels,
                             const std::string &strExtra) {
    std::string strAll = strLabels;
    if (!strExtra.empty()) {
        if (!strAll.empty()) {
            strAll += ",";
        }
        strAll += strExtra;
    }
    if (strAll.empty()) {
        return strName;
    }
    return strName + "{" + strAll + "}";
}

}  // namespace

Metrics &Metrics::instance() {
    static Metrics metrics;
    return metrics;
}

void Metrics::increment(const std::string &strName, int64_t i64Delta) {
    std::lock_guard<std::mutex> lkGuard(m_mtxMutex);
    m_mapValues[strName] += i64Delta;
}

void Metrics::incrementLabeled(const std::string &strName, const std::string &strLabels,
                               int64_t i64Delta) {
    std::lock_guard<std::mutex> lkGuard(m_mtxMutex);
    if (strLabels.empty()) {
        m_mapValues[strName] += i64Delta;
        return;
    }
    m_mapValues[strName + "{" + strLabels + "}"] += i64Delta;
}

void Metrics::setGauge(const std::string &strName, int64_t i64Value) {
    std::lock_guard<std::mutex> lkGuard(m_mtxMutex);
    // 同名指标只保留整数或浮点一种存储：两种并存会输出重复样本，整个抓取被拒。
    m_mapFloatValues.erase(strName);
    m_mapValues[strName] = i64Value;
}

void Metrics::setGaugeDouble(const std::string &strName, double dValue) {
    std::lock_guard<std::mutex> lkGuard(m_mtxMutex);
    m_mapValues.erase(strName);
    m_mapFloatValues[strName] = dValue;
}

void Metrics::observeHistogramLocked(const std::string &strName, const std::string &strLabels,
                                     double dValue) {
    // 键必须包含标签：仅以指标名为键时，首个观测的标签会被保留并套用到
    // 后续所有观测（不同路由的耗时都计入同一 route 标签），按路由的 P95/P99 失真。
    const std::string strKey = strName + "{" + strLabels + "}";
    auto &histBucket = m_mapHistograms[strKey];
    if (histBucket.m_vBuckets.empty()) {
        histBucket.m_vBuckets.assign(kVDurationBuckets.size(), 0);
        histBucket.m_strName = strName;
        histBucket.m_strLabels = strLabels;
    }
    // 累计桶：值 <= 上界即计入，渲染时不再累加。
    for (size_t nIndex = 0; nIndex < kVDurationBuckets.size(); ++nIndex) {
        if (dValue <= kVDurationBuckets[nIndex]) {
            histBucket.m_vBuckets[nIndex] += 1;
        }
    }
    histBucket.m_nCount += 1;
    histBucket.m_dSum += dValue;
}

void Metrics::observeHistogram(const std::string &strName, const std::string &strLabels,
                               double dValue) {
    std::lock_guard<std::mutex> lkGuard(m_mtxMutex);
    observeHistogramLocked(strName, strLabels, dValue);
}

void Metrics::recordRequest(const std::string &strRoute, int nStatus, double dSeconds) {
    std::lock_guard<std::mutex> lkGuard(m_mtxMutex);
    const std::string strRouteLabel = "route=\"" + escapeLabel(strRoute) + "\"";
    m_mapValues["sp_requests_total{" + strRouteLabel + ",status=\"" +
                std::to_string(nStatus) + "\"}"] += 1;
    if (nStatus >= 400) {
        m_mapValues["sp_request_errors_total{" + strRouteLabel + "}"] += 1;
    }
    // 延迟只走直方图，分位数由 histogram_quantile 计算；再挂一份同名 summary 会让
    // 抓取端收到重复样本并拒绝整个响应。
    observeHistogramLocked("sp_request_duration_seconds", strRouteLabel, dSeconds);
}

std::string Metrics::statusClass(int nStatus) {
    if (nStatus >= 500) return "5xx";
    if (nStatus >= 400) return "4xx";
    if (nStatus >= 300) return "3xx";
    if (nStatus >= 200) return "2xx";
    return "1xx";
}

std::string Metrics::render() const {
    std::lock_guard<std::mutex> lkGuard(m_mtxMutex);
    std::string strOut;
    for (const auto &[strName, i64Value] : m_mapValues) {
        if (strName.find('{') == std::string::npos) {
            strOut += "# TYPE " + strName + " gauge\n";
        }
        strOut += strName + " " + std::to_string(i64Value) + "\n";
    }
    for (const auto &[strName, dValue] : m_mapFloatValues) {
        strOut += "# TYPE " + strName + " gauge\n";
        strOut += strName + " " + formatDouble(dValue) + "\n";
    }
    // 直方图按 {指标名, 标签} 分组：# TYPE 行对同名指标只输出一次，
    // 各标签组分别输出 bucket/sum/count。
    std::string strTypedHistogram;
    for (const auto &[strKey, histBucket] : m_mapHistograms) {
        if (strTypedHistogram != histBucket.m_strName) {
            strOut += "# TYPE " + histBucket.m_strName + " histogram\n";
            strTypedHistogram = histBucket.m_strName;
        }
        for (size_t nIndex = 0; nIndex < kVDurationBuckets.size(); ++nIndex) {
            strOut += renderWithLabels(histBucket.m_strName + "_bucket", histBucket.m_strLabels,
                                       "le=\"" + formatBound(kVDurationBuckets[nIndex]) + "\"") +
                      " " + std::to_string(histBucket.m_vBuckets[nIndex]) + "\n";
        }
        strOut += renderWithLabels(histBucket.m_strName + "_bucket", histBucket.m_strLabels,
                                   "le=\"+Inf\"") + " " +
                  std::to_string(histBucket.m_nCount) + "\n";
        strOut += renderWithLabels(histBucket.m_strName + "_sum", histBucket.m_strLabels, "") + " " +
                  formatDouble(histBucket.m_dSum) + "\n";
        strOut += renderWithLabels(histBucket.m_strName + "_count", histBucket.m_strLabels, "") +
                  " " + std::to_string(histBucket.m_nCount) + "\n";
    }
    return strOut;
}

}  // namespace sp