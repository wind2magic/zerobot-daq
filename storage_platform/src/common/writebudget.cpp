/**
 * @file writebudget.cpp
 * @brief WriteBudget 的注册表与预约计数实现。
 *
 * 约束：
 *   - 注册表以 st_dev 为键、存 weak_ptr：预算随最后一个使用者销毁，不残留预约。
 *   - reserve 必须在同一把锁内完成“检查 + 计入”，否则并发写会一起越过阈值。
 */

#include "common/writebudget.h"

#include <map>
#include <sys/stat.h>
#include <utility>

#include "common/error.h"
#include "common/fsutil.h"

namespace sp {

namespace {

// 保护预算注册表的互斥量；注册表键为 st_dev。
std::mutex &budgetRegistryMutex() {
    static std::mutex mtxRegistry;
    return mtxRegistry;
}

// 进程内预算注册表。
//
// - 键为文件系统 st_dev，同一挂载点下的不同目录共享一份预算。
// - 值为 weak_ptr：最后一个使用者析构后条目自然失效，下次重建不会继承旧预约。
std::map<uint64_t, std::weak_ptr<WriteBudget>> &budgetRegistry() {
    static std::map<uint64_t, std::weak_ptr<WriteBudget>> mapRegistry;
    return mapRegistry;
}

}  // namespace

std::shared_ptr<WriteBudget> WriteBudget::sharedForPath(const fs::path &pathDir) {
    // 沿父链找到最近的已存在祖先，用它的 st_dev 作预算键。
    //
    // - 构造期可能早于 prepare，目录尚未建立，直接 stat 会失败。
    // - 不能因目录未建就退回独立实例：BlobStore 与 ChunkStore 会各自承诺同一份余量，
    //   两份写入一起越过阈值。
    fs::path pathProbe = pathDir;
    struct stat resStat {};
    while (!pathProbe.empty()) {
        if (::stat(pathProbe.c_str(), &resStat) == 0) {
            break;
        }
        pathProbe = pathProbe.parent_path();
    }
    if (pathProbe.empty()) {
        return std::shared_ptr<WriteBudget>(new WriteBudget());  // 不可达路径：独立实例
    }
    const uint64_t u64Dev = static_cast<uint64_t>(resStat.st_dev);
    std::lock_guard<std::mutex> lkGuard(budgetRegistryMutex());
    auto &mapRegistry = budgetRegistry();
    if (const auto iterEntry = mapRegistry.find(u64Dev); iterEntry != mapRegistry.end()) {
        if (std::shared_ptr<WriteBudget> spExisting = iterEntry->second.lock()) {
            return spExisting;
        }
    }
    std::shared_ptr<WriteBudget> spBudget(new WriteBudget());
    mapRegistry[u64Dev] = spBudget;
    return spBudget;
}

void WriteBudget::reserve(const fs::path &pathSample, uint64_t u64Bytes, double dMinFreeRatio) {
    std::lock_guard<std::mutex> lkGuard(m_mtx);
    // 预约量回绕会让容量检查失效：按容量不足拒绝，而不是继续累加。
    if (u64Bytes > UINT64_MAX - m_u64ReservedBytes) {
        throw err::insufficientStorage("写入预约量超出可表示范围");
    }
    const SpaceInfo infoSpace = spaceInfo(pathSample);
    assertFreeCapacity(infoSpace, m_u64ReservedBytes + u64Bytes, dMinFreeRatio);
    m_u64ReservedBytes += u64Bytes;
}

void WriteBudget::release(uint64_t u64Bytes) noexcept {
    std::lock_guard<std::mutex> lkGuard(m_mtx);
    // 释放多于当前预约时按当前量归零：重复释放不能把计数减成负数。
    m_u64ReservedBytes -= (u64Bytes <= m_u64ReservedBytes) ? u64Bytes : m_u64ReservedBytes;
}

uint64_t WriteBudget::reservedBytes() const {
    std::lock_guard<std::mutex> lkGuard(m_mtx);
    return m_u64ReservedBytes;
}

}  // namespace sp
