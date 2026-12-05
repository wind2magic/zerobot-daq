/**
 * @file engine_factory.cpp
 * @brief 存储引擎的构造入口：按 Config 返回唯一的 StorageEngine 实现。
 *
 * 约束：
 *   - 网关只依赖 StorageEngine 接口与本工厂，不包含 DistributedEngine 的实现头。
 *   - 全仓仅 DistributedEngine 一个实现；替换实现只改本文件。
 *   - 返回值为独占所有权，生命周期由调用方管理。
 */

#include "engine/engine_factory.h"

#include "engine/distributed_engine.h"

namespace sp {
namespace engine {

std::unique_ptr<StorageEngine> createStorageEngine(const Config &config) {
    return std::make_unique<DistributedEngine>(config);
}

}  // namespace engine
}  // namespace sp
