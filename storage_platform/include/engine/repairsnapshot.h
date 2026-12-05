#pragma once

/**
 * @file repairsnapshot.h
 * @brief 在已损坏的旧格式快照文本上重建键（存量数据处置情况 D，最后手段）。
 *
 * 旧格式快照把含大端整数的二进制键当成 JSON 对象的键，数值 >=128 时出现非 UTF-8 字节
 * 并被替换成 U+FFFD（EF BF BD）。两个键可能替换成同一段键文本（版本 128 与 129 都变成
 * "...EF BF BD"），不撞的键被静默改错。情况 D = 健康节点不足多数派、已提交条目只存在于
 * 被污染的节点、所有节点都被污染，且没有停机冷备份：此时 MetaState 本身已不可信（可能在
 * 污染后成功恢复过），只能在已损坏的快照文本上重建键。
 *
 * 做法：
 *   - 容忍重复键地解析 Raft 库里的旧格式快照正文：SAX 回调按出现顺序原样收集每一对键值，
 *     不把重复键折叠成一个。
 *   - 对四个数值键族（`object/<seg>/chunk/<be32>`、`package/<seg>/version/<be64>`、
 *     `annotation/episode/...`、`annotation/review/...`）用值里的字段重建原键。
 *   - 键的 ASCII 前缀（对象/包/项目标识）污染后仍完好，作为归族与交叉校验依据。
 *   - 重建后的键与键里幸存的字节必须逐字节自洽（每段 U+FFFD 恰好对应原键中一个 >=0x80
 *     的字节），否则拒绝。
 *
 * 约束（与 rebuild-snapshot / inspect-state 同一套）：
 *   - 必须先停服务：取 `STORAGE_ROOT` 下的实例锁（flock，与服务同一把），拿不到即拒绝；
 *     数据目录 / meta / raft 缺失也一律拒绝，不建库后给"健康"报告。
 *   - 默认只报告（dry-run）：不写任何文件、不写任何键；只有 `bApply=true`（CLI 的
 *     `--apply`）才把重建结果写成 v2 快照正文并交正常启动（restore + 日志重放）。
 *   - 不打开 MetaState：情况 D 的现场 MetaState 可能已被污染，不能作为判据；本工具只读
 *     `raft/`，`meta/` 目录逐字节不变可由用例直接断言。
 *   - 不改写业务值：值按解析出的字节原样 base64 写入 v2，不修正、不新建、不删除；不把
 *     墓碑改成 COMMITTED，也不找回已被替换掉的字节。
 *   - 拒绝优先：重建后键冲突、损坏键不属于四个数值键族、值无法重建键、值与键里幸存字节
 *     不一致、日志不连续、存在未完成的安装标记，任一成立都拒绝写回（退出码 2），现场
 *     逐字节不变。
 *   - 报告只含计数、边界、键的十六进制/摘要与文件摘要，不含业务值与凭据；摘要必须写出
 *     残余风险并标注"需业务方确认后才能启用"。
 *   - 退出码：0 = 完成且健康（无需修复，或 `--apply` 写回并通过复验），2 = 完成但异常
 *     （检测到损坏/冲突而拒绝写回，或 dry-run 有损坏未写回），1 = 未完成（数据目录、
 *     metadb 或 raft 缺失，服务在运行，写回或落盘确认失败）。
 *
 * 残余风险（设计原文，交业务方确认）：污染发生到该快照之间，针对这些记录的删除与更新可能
 * 丢失，已删除的记录可能复活。本工具只重建键，不重放、不回滚日志，也不还原被替换掉的
 * 字节：它把"能启动"与"状态完全正确"分开，启动前必须人工核对差异报告。
 */

#include <string>

#include "common/config.h"
#include "common/jsonutil.h"

namespace sp {
namespace engine {

/** @brief 键重建的结果与分项报告。 */
struct OfflineSnapshotRepair {
    bool m_bComplete = false;  // 流程是否跑完（false 时退出码恒为 1）
    bool m_bHealthy = false;   // 跑完且无需修复/修复成功（退出码 0）
    int m_nExitCode = 1;
    // 分项：legacy_snapshot、raft_log、key_families、conflicts、residual_risk、
    // snapshot_after、overall。全部字段脱敏（计数、边界、键的十六进制/摘要与文件摘要），
    // 不含业务值与凭据。
    Json m_jsReport = Json::object();
    std::string m_strError;  // 未完成的直接原因
};

/**
 * @brief 在损坏的旧格式快照上重建数值键族的键。
 * @param bApply false 时只报告不写盘；true 才写回 v2 快照正文。
 * @return 分项报告与退出码。
 */
OfflineSnapshotRepair repairOfflineSnapshot(const Config &config, bool bApply);

}  // namespace engine
}  // namespace sp
