#pragma once

/**
 * @file writebudget.h
 * @brief 按文件系统（st_dev）共享的写入预算。
 *
 * 同一块盘上的写入者（BlobStore 的 tmp/blobs、ChunkStore 的 chunks/staging）
 * 必须共同扣减“已承诺但尚未落盘”的字节，否则两份写入会各自通过 MIN_FREE_RATIO
 * 检查后一起越过阈值，把盘写满并拖垮同盘的 Raft / Meta RocksDB。
 *
 * 约束：
 *   - 预算以文件系统 st_dev 为键在进程内唯一；不同子目录仍命中同一份预算。
 *   - 只扣尚未落盘的预约字节；已写字节由 statvfs 反映，不重复计入。
 *   - 最后一个使用者析构即销毁，预约不跨代际残留。
 *   - 路径（含最近的存在祖先）stat 失败时返回独立实例，容量检查随即失败；
 *     不要把两块不同的盘当成同一块。
 */

#include <cstdint>
#include <filesystem>
#include <memory>
#include <mutex>

namespace sp {

namespace fs = std::filesystem;

/** @brief 按 st_dev 共享的在途写入字节预算与容量检查。 */
class WriteBudget {
public:
    /**
     * @brief 取该路径所在文件系统的共享预算。
     * @param pathDir 目标目录；允许尚不存在，沿父链取最近存在祖先的 st_dev。
     * @return 该文件系统的共享实例；无法定位挂载点时返回独立实例（fail-closed）。
     */
    static std::shared_ptr<WriteBudget> sharedForPath(const fs::path &pathDir);

    /**
     * @brief 原子地检查容量并把本次字节计入在途预约。
     * @param pathSample   用于读取该盘 statvfs 的采样路径。
     * @param u64Bytes     本次新增的预约字节数（不是累计值）。
     * @param dMinFreeRatio 预留的空闲比例下限。
     * @throws err::insufficientStorage（507）：容量不足或预约量溢出。
     * @note 检查与计入持同一把锁：并发写入不会同时通过检查后一起越过阈值。
     */
    void reserve(const fs::path &pathSample, uint64_t u64Bytes, double dMinFreeRatio);

    /**
     * @brief 释放预约，由 RAII 守卫析构时调用。
     * @param u64Bytes 要释放的字节数；大于当前预约量时按当前量归零。
     */
    void release(uint64_t u64Bytes) noexcept;

    /**
     * @brief 当前在途预约字节数。
     * @return 尚未落盘的预约总量，供各组件把它计入自己的容量检查。
     */
    uint64_t reservedBytes() const;

private:
    WriteBudget() = default;

    mutable std::mutex m_mtx;
    uint64_t m_u64ReservedBytes = 0;
};

}  // namespace sp
