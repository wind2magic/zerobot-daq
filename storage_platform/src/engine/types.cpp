/**
 * @file types.cpp
 * @brief 引擎枚举与持久化字符串之间的互转。
 *
 * 约束：
 *   - 这些字符串写进 metastate 的 JSON，也随快照导出；改名会让已落盘记录解析失败。
 *   - 解析只做全大写精确匹配，不做大小写折叠、别名或前缀兜底，未命中返回 nullopt。
 *   - 编码遇到枚举外的值返回 "UNKNOWN"，调用方据此判定记录损坏而非猜一个状态。
 */

#include "engine/types.h"

namespace sp {
namespace engine {

// 三组枚举名与持久化字符串的映射。
//
// - 编码与解析必须成对修改：名字同时写进 metastate JSON 与快照正文。
// - 未知枚举编码为 "UNKNOWN"，未知字符串解析为 nullopt；都不回落到默认值。
std::string objectStateName(ObjectState eState) {
    switch (eState) {
        case ObjectState::kCreating: return "CREATING";
        case ObjectState::kCommitted: return "COMMITTED";
        case ObjectState::kDeleting: return "DELETING";
        case ObjectState::kDeleted: return "DELETED";
        case ObjectState::kAborted: return "ABORTED";
    }
    return "UNKNOWN";
}

std::string chunkStateName(ChunkState eState) {
    switch (eState) {
        case ChunkState::kStaging: return "STAGING";
        case ChunkState::kDurable: return "DURABLE";
        case ChunkState::kCommitted: return "COMMITTED";
        case ChunkState::kRepairing: return "REPAIRING";
        case ChunkState::kCorrupt: return "CORRUPT";
    }
    return "UNKNOWN";
}

std::string taskStateName(TaskState eState) {
    switch (eState) {
        case TaskState::kPending: return "PENDING";
        case TaskState::kRunning: return "RUNNING";
        case TaskState::kSucceeded: return "SUCCEEDED";
        case TaskState::kFailed: return "FAILED";
        case TaskState::kCancelled: return "CANCELLED";
    }
    return "UNKNOWN";
}

std::optional<ObjectState> parseObjectState(const std::string &strName) {
    if (strName == "CREATING") return ObjectState::kCreating;
    if (strName == "COMMITTED") return ObjectState::kCommitted;
    if (strName == "DELETING") return ObjectState::kDeleting;
    if (strName == "DELETED") return ObjectState::kDeleted;
    if (strName == "ABORTED") return ObjectState::kAborted;
    return std::nullopt;
}

std::optional<ChunkState> parseChunkState(const std::string &strName) {
    if (strName == "STAGING") return ChunkState::kStaging;
    if (strName == "DURABLE") return ChunkState::kDurable;
    if (strName == "COMMITTED") return ChunkState::kCommitted;
    if (strName == "REPAIRING") return ChunkState::kRepairing;
    if (strName == "CORRUPT") return ChunkState::kCorrupt;
    return std::nullopt;
}

std::optional<TaskState> parseTaskState(const std::string &strName) {
    if (strName == "PENDING") return TaskState::kPending;
    if (strName == "RUNNING") return TaskState::kRunning;
    if (strName == "SUCCEEDED") return TaskState::kSucceeded;
    if (strName == "FAILED") return TaskState::kFailed;
    if (strName == "CANCELLED") return TaskState::kCancelled;
    return std::nullopt;
}

}  // namespace engine
}  // namespace sp
