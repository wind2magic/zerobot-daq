#pragma once

/**
 * @file engine_factory.h
 * @brief 存储引擎的构造入口。
 *
 * 约束：
 *   - 网关只依赖 `StorageEngine` 接口与本工厂，不包含 `DistributedEngine` 的实现头。
 *   - 全仓只有一个实现；替换实现只改本工厂。
 *   - 返回值为独占所有权，生命周期由调用方管理。
 */

#include <memory>

#include "common/config.h"
#include "engine/storage_engine.h"

namespace sp {
namespace engine {

std::unique_ptr<StorageEngine> createStorageEngine(const Config &config);

}  // namespace engine
}  // namespace sp
