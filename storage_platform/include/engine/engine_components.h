#pragma once

/**
 * @file engine_components.h
 * @brief 引擎协作对象（ChunkStore / MetaState / Placement）的装配边界。
 *
 * 约束：
 *   - 业务接口不暴露 RocksDB 或文件系统；协作对象各自管理生命周期。
 *   - 回调在 `start()` 前注入，运行中不得替换，否则与后台线程竞争。
 */

#include <functional>
#include <memory>
#include <utility>

#include "common/config.h"
#include "engine/chunkstore.h"
#include "engine/metastate.h"
#include "engine/placement.h"

namespace sp::engine {
/** @brief 协作对象的构造回调与后台指标开关。 */
struct EngineComponents {
    bool m_bBackgroundMetrics = true;
    std::function<std::unique_ptr<ChunkStore>(const Config &)> m_fnChunkStore =
        [](const Config &config) { return std::make_unique<ChunkStore>(config); };
    std::function<std::unique_ptr<MetaState>(const Config &)> m_fnMetaState =
        [](const Config &config) { return std::make_unique<MetaState>(config, config.m_strNodeId); };
    std::function<std::unique_ptr<Placement>()> m_fnPlacement =
        [] { return std::make_unique<Placement>(); };
};
}  // namespace sp::engine
