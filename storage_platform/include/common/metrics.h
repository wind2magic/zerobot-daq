#pragma once

/**
 * @file metrics.h
 * @brief 进程内指标登记与 Prometheus 文本渲染。
 *
 * 约束：
 *   - 指标标签只允许有界取值（路由模板、状态类别）；项目、文件、版本 ID 写结构化日志。
 *   - 标签基数与直方图同一约束：无界标签会让渲染耗时与内存随基数增长。
 */

#include <cstdint>
#include <map>
#include <mutex>
#include <string>
#include <vector>

namespace sp {

/** @brief 全局指标单例：计数器、gauge 与直方图。 */
class Metrics {
public:
    static Metrics &instance();

    /** @brief 计数器累加。 */
    void increment(const std::string &strName, int64_t i64Delta = 1);
    /**
     * @brief 带标签的计数器累加。
     * @param strLabels 不含首尾大括号的标签串；空表示无标签。
     * @note 渲染时标签拼在指标名之后（与 recordRequest 的 sp_requests_total 同形），
     *       Prometheus 文本格式合法；无标签时等价于 increment。
     */
    void incrementLabeled(const std::string &strName, const std::string &strLabels,
                          int64_t i64Delta = 1);
    /** @brief 设置整型 gauge 的当前值。 */
    void setGauge(const std::string &strName, int64_t i64Value);
    /**
     * @brief 设置浮点 gauge。
     * @note 比率类指标（如磁盘可用率）按 0..1 原值暴露，告警表达式才能直接写文档中的
     *       阈值（§12「磁盘低于 15%」）。
     */
    void setGaugeDouble(const std::string &strName, double dValue);
    /**
     * @brief 记录一次直方图观测值。
     * @param strName   指标名，不带标签。
     * @param strLabels 不含首尾大括号的标签串；空表示无标签。
     * @note 分位数由 Prometheus histogram_quantile 计算，本进程不保存分位数。
     */
    void observeHistogram(const std::string &strName, const std::string &strLabels, double dValue);
    /**
     * @brief 记录一次请求：路由模板、状态码与耗时，含延迟直方图。
     * @note §12 要求据此得到 P95/P99。
     */
    void recordRequest(const std::string &strRoute, int nStatus, double dSeconds);
    /** @brief 渲染为 Prometheus 文本格式。 */
    std::string render() const;

    /** @brief 把状态码映射为类别标签（如 2xx）。 */
    static std::string statusClass(int nStatus);

private:
    Metrics() = default;

    struct Histogram {
        std::string m_strName;            // 指标名（不含标签）
        std::string m_strLabels;          // 不含首尾大括号；空表示无标签
        std::vector<int64_t> m_vBuckets;  // 与 durationBuckets() 等长，不含 +Inf
        int64_t m_nCount = 0;
        double m_dSum = 0.0;
    };

    void observeHistogramLocked(const std::string &strName, const std::string &strLabels,
                                double dValue);

    mutable std::mutex m_mtxMutex;
    std::map<std::string, int64_t> m_mapValues;
    std::map<std::string, double> m_mapFloatValues;
    std::map<std::string, Histogram> m_mapHistograms;
};

}  // namespace sp