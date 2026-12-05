#pragma once

/**
 * @file manifestaudit.h
 * @brief Manifest 存量路径审计：只读统计本节点已落盘的清单。
 *
 * 入口路径校验（`docs/api.md` 的"路径校验"一节）只作用于新提交；存量清单在读取、旧日志
 * 重放与快照恢复时不被追溯拒绝。本工具按单路径非法、完全重复、文件与后代前缀冲突三类
 * 判据统计存量分布，供宣告强制校验前评估。
 *
 * 约束：
 *   - 只读：不创建目录/CF、不迁移、不重写任何 Manifest、不做任何修复。
 *   - 必须先取得与服务同一把实例锁（停机窗口执行），拿不到即拒绝并显式报"未完成"。
 *   - 报告脱敏：只输出数量与分类计数，不含 project_id、package_id、版本号与路径值。
 *   - 只报告：不因发现存量非法路径而失败或阻断启动。
 *   - 退出码：0 = 扫描完成（无论存量是否非法），2 = 扫描完成但未能在停机窗口取得实例锁，
 *     1 = 扫描未完成（数据目录/数据库缺失或损坏）。
 */

#include <string>

#include "common/config.h"
#include "common/jsonutil.h"

namespace sp {
namespace engine {

/** @brief 审计结果与分项报告。 */
struct ManifestPathAudit {
    bool m_bComplete = false;  // 扫描是否全部跑完（false 时退出码恒为 1）
    bool m_bLockHeld = false;  // 是否取得实例锁（停机窗口）；false 时退出码 2
    int m_nExitCode = 1;
    // 分项：meta_state、manifest_paths、overall。
    Json m_jsSections = Json::object();
    std::string m_strError;  // 未完成的直接原因
};

/**
 * @brief 扫描本节点 MetaState 里的全部版本记录（`package/<id>/version/<be64>`）。
 * @return 分项报告与退出码。
 */
ManifestPathAudit auditOfflineManifestPaths(const Config &config);

}  // namespace engine
}  // namespace sp
