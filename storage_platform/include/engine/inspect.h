#pragma once

/**
 * @file inspect.h
 * @brief 离线只读检测：MetaState 健康与快照健康分开报告。
 *
 * 约束：
 *   - 判定只依据按偏移解析的键布局与流式校验结果，不按字节内容猜形状。
 *   - 任一现场不可检测（数据目录/数据库缺失或损坏、扫描错误）都显式返回"检测未完成"
 *     （退出码 1），不返回全零健康报告；也不由 `snapshot_index` 非零推断快照健康。
 *   - 只读：不创建目录/CF、不迁移项目、不恢复快照、不写业务键。
 *   - 本模块只做诊断，不自动执行 rebuild-snapshot / repair-snapshot。
 *   - 退出码：0 = 完成且健康，2 = 完成但异常，1 = 检测未完成。
 */

#include <string>

#include "common/config.h"
#include "common/jsonutil.h"

namespace sp {
namespace engine {

/** @brief 检测结果与分项报告。 */
struct OfflineInspection {
    bool m_bComplete = false;  // 检测是否全部跑完（false 时退出码恒为 1）
    bool m_bHealthy = false;   // 跑完且无异常（退出码 0）；跑完但有异常为 2
    int m_nExitCode = 1;
    // 分项：meta_state、snapshot、raft_log、blob_gc、cancel_resolution、chunk_gc_v2、
    // membership、overall。
    //
    // - membership：只读报告持久化 conf（source=conf|legacy_config、投票集与 learner 集、
    //   conf_index、drift、downgrade_blocked）。漂移计入异常（退出码 2），不改变投票行为。
    // - blob_gc：safe_blob_gc 启用前的只读检查（§4.3），看存活 Manifest 是否引用缺失或
    //   非 COMMITTED 的 Blob。报告脱敏（原因 + 摘要/十六进制键）；发现损坏只报告，不自动
    //   回收、不把墓碑改回 COMMITTED、不找回已删除字节。
    // - cancel_resolution：conversion_cancel_resolution 启用边界前的历史记录诊断（§9），
    //   统计 FAILED 且 cancel_requested=true 的存量记录（脱敏任务摘要）。只诊断：批量改写
    //   会伪造成"当时就按新判据执行"，破坏重放确定性。这类记录是旧语义下的期望形态，
    //   不计为异常，不改变 overall 的退出码。
    Json m_jsSections = Json::object();
    std::string m_strError;  // 检测未完成的直接原因（已写入对应分项与 overall）
};

/** @brief 只读检测 MetaState、快照与 Raft 日志；不写任何键。 */

OfflineInspection inspectOfflineState(const Config &config);

}  // namespace engine
}  // namespace sp
