#pragma once

/**
 * @file fsutil.h
 * @brief 目录/文件的持久化写入、容量判据、实例锁与故障注入。
 *
 * 约束：
 *   - 新建目录与 rename 涉及的目录必须在返回成功前 fsync，否则崩溃后可能丢目录项。
 *   - 容量判据只有 assertFreeCapacity 一处实现（设计文档 §9.1）。
 *   - 故障注入只在启用 SP_ENABLE_FAILPOINTS 的测试构建中生效，生产构建必须关闭。
 */

#include <sys/types.h>

#include <cstdint>
#include <filesystem>
#include <functional>
#include <string>
#include <string_view>

namespace sp {
namespace fs = std::filesystem;

/** @brief 持久化目录项；新建目录、rename 涉及的目录都必须在返回成功前调用。 */
void fsyncDir(const fs::path &pathDir);
/** @brief 创建目录（含父目录）并持久化。 */
void ensureDir(const fs::path &pathDir);
/** @brief 同文件系统原子 rename，并持久化源目录与目标目录。 */
void durableRename(const fs::path &pathFrom, const fs::path &pathTo);
/**
 * @brief 小文件持久化写入：临时文件 + fsync + rename + 目录 fsync。
 * @param uMode 新文件权限，默认 0600。
 */
void durableWriteFile(const fs::path &pathFile, std::string_view vData, mode_t uMode = 0600);

/** @brief 文件是否存在。 */
bool fileExists(const fs::path &pathFile);
/** @brief 文件字节数；不存在或不是普通文件时抛异常。 */
uint64_t fileSize(const fs::path &pathFile);
/** @brief 递归统计目录下普通文件的总字节数；目录不存在返回 0。 */
uint64_t directoryBytes(const fs::path &pathDir);
/**
 * @brief 与 directoryBytes 同为目录内普通文件逻辑字节总量（递归，不跟随符号链接），
 *        但不吞读取错误。
 *
 * - 目录不存在返回 0；枚举后正常消失的文件/子目录忽略。
 * - 不可读、IO 错误抛 std::system_error，指标据此区分"0"与"采集失败"。
 */
uint64_t directoryBytesStrict(const fs::path &pathDir);
/**
 * @brief 测试缝：条目枚举后、读取属性前触发回调。
 * @note 用于复现上传完成与清理的目录交错。
 */
uint64_t directoryBytesStrictForTest(const fs::path &pathDir,
                                     const std::function<void(const fs::path &)> &fnBeforeStat);
/** @brief 删除文件；不存在时视为成功。 */
void removeFile(const fs::path &pathFile);
/**
 * @brief 删除文件，不存在视为成功。
 * @note 删除失败（如权限）必须抛出，供回收等需要区分"已删除"与"删除失败"的调用方使用。
 */
void removeFileChecked(const fs::path &pathFile);

/**
 * @brief 故障注入：命中 STORAGE_FAILPOINT 时立即终止进程（_exit(86)）。
 *
 * - 仅在启用 SP_ENABLE_FAILPOINTS 的测试构建中生效，生产构建必须关闭（关闭时为空实现）；
 *   用于崩溃恢复测试。
 * - 快照安装协议（持久化标记 + 可重入恢复）已接线的调用点：
 *   - chunk_durable_before_put_chunk、raft_apply_before_last_applied、
 *     raft_snapshot_after_export；
 *   - snapshot_install_after_raft_record_before_restore、
 *     snapshot_install_after_restore_before_complete；
 *   - snapshot_install_complete_persist_failed：走 failpointTriggered，收尾落盘失败但
 *     不崩溃。
 * - 上传装配的四个持久化边界（§6.4，仅 build-fp）：
 *   - upload_assembly_after_claim：claim 已提交、装配尚未开始。
 *   - upload_assembly_after_partial_chunks：部分装配块已提交、对象尚未提交。
 *   - upload_assembly_after_object_commit：对象已提交、complete 尚未 apply。
 *   - upload_assembly_after_complete_before_response：complete 已 apply、响应尚未返回。
 * - Placement 的两个持久化边界：
 *   - placement_after_advance_commit：扫描游标与副本切换批次已提交。
 *   - placement_retire_after_delete_before_ack：旧副本已退休、Raft 确认尚未提交。
 * - 用例见 python/tests/test_failpoints.py；点名与含义同时记录在 CMakeLists 与 AGENTS.md。
 */
void failpoint(const char *szName);
/**
 * @brief 与 failpoint 同源，命中时不终止进程而返回 true。
 * @return 命中返回 true；生产构建恒返回 false，不注入。
 * @note 用于模拟"某一步持久化失败但不崩溃"，例如快照安装收尾的
 *       completeSnapshotInstall 落盘失败。调用方据返回值走失败分支，验证失败后仍保持
 *       一致状态。
 */
bool failpointTriggered(const char *szName);
/** @brief 当前构建是否启用故障注入。 */
bool failpointEnabled();

/**
 * @brief 把文件系统调用的 errno 映射为接口错误。
 * @note ENOSPC/EDQUOT 映射为 507 insufficient_storage（设计文档 §9.1），其余映射为普通
 *       系统错误（500）。空间预检查通过但实际写满时走这里。
 */
[[noreturn]] void throwFsError(int nErrno, const std::string &strWhat);

/** @brief 文件系统容量与可用空间（字节）。 */
struct SpaceInfo {
    uint64_t m_u64Available = 0;
    uint64_t m_u64Capacity = 0;
};
/**
 * @brief 容量判据的唯一实现（设计文档 §9.1）。
 *
 * - demand 字节全部落盘后，可用比例不得低于 dMinFreeRatio。
 * - 容量读不到、可用不足或低于阈值都抛 err::insufficientStorage（507）。
 * - demand 必须由调用方计入在途写入预约（见 common/writebudget.h 的 WriteBudget）。
 */
void assertFreeCapacity(const SpaceInfo &infoSpace, uint64_t u64Demand, double dMinFreeRatio);
/** @brief 读取容量：使用 available（不含特权保留块），不使用 free。 */
SpaceInfo spaceInfo(const fs::path &pathFile);

/** @brief 进程级独占锁：保证同一数据目录只有一个服务实例（设计文档 §5）。 */
class InstanceLock {
public:
    explicit InstanceLock(const fs::path &pathFile);
    ~InstanceLock();
    InstanceLock(const InstanceLock &) = delete;
    InstanceLock &operator=(const InstanceLock &) = delete;

private:
    int m_hFd = -1;
};

/** @brief 目录内随机命名的临时文件；未 commit 时析构自动删除。 */
class TempFile {
public:
    /**
     * @brief 在 pathDir 下创建临时文件。
     * @param strSuffix 文件名后缀，默认 ".tmp"。
     */
    TempFile(const fs::path &pathDir, const std::string &strSuffix = ".tmp");
    ~TempFile();
    TempFile(const TempFile &) = delete;
    TempFile &operator=(const TempFile &) = delete;

    const fs::path &path() const { return m_pathFile; }
    int fd() const { return m_hFd; }
    /** @brief 写入全部数据；写失败抛异常。 */
    void writeAll(std::string_view vData);
    /** @brief fsync 落盘。 */
    void sync();
    /** @brief fsync 后原子 rename 到 pathFinal，并持久化两侧目录。 */
    void commit(const fs::path &pathFinal);
    /** @brief 删除临时文件，不提交。 */
    void discard();

private:
    fs::path m_pathDir;
    fs::path m_pathFile;
    int m_hFd = -1;
    bool m_bCommitted = false;
};

/** @brief 只读句柄：打开后即使文件被回收 unlink，本次传输仍能读完。 */
class ReadHandle {
public:
    ReadHandle() = default;
    /** @brief 打开文件并记录其大小。 */
    static ReadHandle open(const fs::path &pathFile);
    ReadHandle(ReadHandle &&other) noexcept;
    ReadHandle &operator=(ReadHandle &&other) noexcept;
    ~ReadHandle();

    uint64_t size() const { return m_u64Size; }
    int fd() const { return m_hFd; }
    /** @brief 精确读取 nSize 字节；短读或错误抛异常。 */
    void preadExact(char *pBuffer, size_t nSize, uint64_t u64Offset) const;

private:
    int m_hFd = -1;
    uint64_t m_u64Size = 0;
};

}  // namespace sp
