#pragma once

/**
 * @file rebuildsnapshot.h
 * @brief 离线快照重建：从完好的 MetaState 重新导出快照（存量数据处置情况 A/B）。
 *
 * 旧格式快照把含大端整数的二进制键当成 JSON 对象的键，数值 >=128 时出现非 UTF-8 字节
 * 并被替换成 U+FFFD：不撞的键被静默改错，撞了的键在恢复时被重复键检查拒绝（节点拒绝
 * 启动，但 MetaState 本身完好）。情况 A/B 的处置是：MetaState 完好（四个数值键族 M = 0）
 * 时从 MetaState 重新导出一份快照覆盖旧快照，不从已损坏的快照文本重建。
 *
 * 约束（退出码与 inspect-state 同一套语义）：
 *   - 必须先停服务：取 `STORAGE_ROOT` 下的实例锁（flock，与服务同一把），拿不到即拒绝；
 *     数据目录 / meta / raft 缺失也一律拒绝，不建库后给"健康"报告。
 *   - 以只读方式打开 MetaState 校验一致性：坏键、坏值或无法判定的键非零即拒绝重建
 *     （退出码 2，不写任何键、不动任何既有文件）。
 *   - 重新导出走既有严格编码（format:3 文件式快照，与 `MetaState::exportSnapshotFile`
 *     同一条路径）：临时文件 + fsync + 原子改名，不原地半写。
 *   - 边界按情况 B 的裁决：`snapshot_index = lastApplied`、`term = termAt(lastApplied)`。
 *   - 描述符与边界经 `RaftLog::saveSnapshotFile` 在一个 sync 批次发布（旧正文键与陈旧
 *     描述符一并替换）；发布成功后才回收不再被引用的旧快照文件。
 *   - 失败路径：导出、复验或发布失败时既有快照逐字节不变（新导出的文件按"与旧快照同
 *     路径即不删"清理，不误删仍被描述符引用的文件）。
 *   - 摘要只含边界与四个键族的键数、字节数，不含业务值与凭据。
 *   - 幂等：同一状态重复执行得到同一文件名与同一份摘要（文件名由边界 + 内容摘要派生）。
 *   - 范围只覆盖情况 A/B：情况 C/D、repair-snapshot 与未完成的安装标记不在本工具内
 *     （安装未完成时 MetaState 可能是安装中途的内容，重建会把部分状态固化成"已提交"）。
 *   - 退出码：0 = 完成且健康，2 = 完成但异常（拒绝重建 / 复验不一致），1 = 重建未完成。
 */

#include <string>

#include "common/config.h"
#include "common/jsonutil.h"

namespace sp {
namespace engine {

/** @brief 重建结果与分项报告。 */
struct OfflineSnapshotRebuild {
    bool m_bComplete = false;  // 重建流程是否跑完（false 时退出码恒为 1）
    bool m_bHealthy = false;   // 跑完且无异常（退出码 0）
    int m_nExitCode = 1;
    // 分项：meta_state、raft_log、snapshot_before、snapshot_after、overall。全部字段脱敏
    // （计数、边界、字节数与路径），不含业务值与凭据。
    Json m_jsReport = Json::object();
    std::string m_strError;  // 重建未完成的直接原因
};

/** @brief 执行一次离线重建；调用方必须先停服务并持有实例锁。 */

OfflineSnapshotRebuild rebuildOfflineSnapshot(const Config &config);

}  // namespace engine
}  // namespace sp
