#pragma once

#include <functional>
#include <string>

#include "common/jsonutil.h"

namespace sp::engine {

class MetaState;

/** @brief 同一个项目、任务和场景只保存当前复采承诺。历史依据保留在计划和采集任务中。 */
std::string recollectionCommitmentKey(const std::string &strProject,
                                     const std::string &strTask,
                                     const std::string &strScene);

/** @brief 未占用时输出 null，损坏的记录返回 false。 */
bool readRecollectionCommitment(MetaState &meta, const std::string &strProject,
                                const std::string &strTask, const std::string &strScene,
                                Json &jsCommitment);

/** @brief 只读核对已确认计划的剩余合格数和同组未处置采集工作。 */
bool readRecollectionCommitmentOpen(
    MetaState &meta, const Json &jsCommitment,
    const std::function<bool(const std::string &, const Json &)> &fnGuard, bool &bOpen,
    bool bStrictOrderScope = true);

/** @brief 核对精确计划的额度分配、历史执行单和结项反馈是否仍待处置。 */
bool readUnsettledRecollectionTasks(MetaState &meta, const std::string &strProject,
                                   const Json &jsPlanRef, bool &bUnsettled);

}  // namespace sp::engine
