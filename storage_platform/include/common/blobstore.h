#pragma once

/**
 * @file blobstore.h
 * @brief 存储布局、容量检查与在途写入/读取保护。
 *
 * 约束：
 *   - 后端中立：实例锁、磁盘水位与在途写入预留都由它提供，不依赖具体存储实现。
 *   - 物理路径只由服务端生成；客户端 path 与文件名不进入磁盘路径。
 *   - 正在传输的对象不得被回收，见 protect 与 ReadGuard。
 *   - 空间检查必须先于落盘，多会话并发写入要靠预留共同扣减。
 */

#include <map>
#include <memory>
#include <mutex>
#include <string>

#include "common/config.h"
#include "common/writebudget.h"

namespace sp {

/** @brief 数据根目录的布局与空间检查，一个实例对应一个存储根。 */
class BlobStore {
public:
    /** @brief 保存配置，并绑定该根目录所在文件系统的共享写入预算。 */
    explicit BlobStore(Config config);

    /** @brief 创建目录并持久化，校验 tmp 与 blobs 位于同一文件系统。 */
    void prepareRoot();
    const Config &config() const { return m_config; }

    /** @brief Blob 的最终路径，按 ID 前两位分桶。 */
    fs::path blobPath(const std::string &strBlobId) const;
    /** @brief 上传会话的临时目录。 */
    fs::path uploadDir(const std::string &strUploadId) const;
    /** @brief 单个分片的落盘路径。 */
    fs::path partPath(const std::string &strUploadId, int nPartNumber) const;
    /** @brief 装配产物的中间文件路径。 */
    fs::path assembledPath(const std::string &strUploadId) const;
    /** @brief 隔离目录。 */
    fs::path quarantineDir() const;
    /** @brief HTTP 请求体溢写目录。 */
    fs::path httpTempDir() const;
    /** @brief 进程实例锁文件路径。 */
    fs::path instanceLockPath() const;

    /** @brief 可用容量占容量的比例；容量读不到时返回 0.0。 */
    double freeRatio() const;
    /**
     * @brief 扣除本次预计用量与在途写入预留后低于阈值即拒绝新写入。
     * @throws err::insufficientStorage（507 insufficient_storage）：容量不足（设计文档 §9.1）。
     */
    void checkSpace(uint64_t u64Bytes) const;
    /**
     * @brief 在途写入预留的 RAII 守卫，析构时释放。
     *
     * 分片写入、合并这类"先检查、后长时间落盘"的操作必须持有预留，否则多个会话的
     * 并发写入可累计越过 MIN_FREE_RATIO 直至写满磁盘；检查与计入在 reserveForWrite
     * 内同一把锁中完成。
     */
    class WriteReserve {
    public:
        WriteReserve() = default;
        ~WriteReserve();
        WriteReserve(WriteReserve &&other) noexcept;
        WriteReserve &operator=(WriteReserve &&other) noexcept;
        WriteReserve(const WriteReserve &) = delete;
        WriteReserve &operator=(const WriteReserve &) = delete;

    private:
        friend class BlobStore;
        explicit WriteReserve(BlobStore *pStore, uint64_t u64Bytes);
        void release() noexcept;

        BlobStore *m_pStore = nullptr;
        uint64_t m_u64Bytes = 0;
    };
    /**
     * @brief 取得一次写入预留；守卫析构时释放。
     * @param u64Bytes 本次预计写入的字节数。
     * @throws err::insufficientStorage（507）：容量不足。
     */
    WriteReserve reserveForWrite(uint64_t u64Bytes);
    /** @brief 删除上传临时目录；失败不报错也不重试。 */
    void removeUploadDir(const std::string &strUploadId);
    /**
     * @brief 删除上传临时目录，可区分成功与失败。
     * @return 失败返回 false 并保留告警日志。
     * @note 清理任务据此决定是否标记 tmp_cleaned，失败必须留待下轮重试。
     */
    bool tryRemoveUploadDir(const std::string &strUploadId);
    /**
     * @brief HTTP 临时目录与既有 tmp 目录的普通文件逻辑字节总量。
     *
     * - 递归统计，不跟随符号链接；目录不存在按 0。
     * - 目录不可读等 I/O 错误抛出，由调用方输出 NaN 并计数：统计失败不能被当成
     *   没有临时文件。
     */
    uint64_t tmpBytes() const;
    /**
     * @brief 数据根目录的可写性，readiness 的存储侧判据。
     * @param strDetail 不可写时写入详情文本。
     * @note 路径拼接与系统调用都由本设施持有，API 层不得自行拼接数据目录路径或直接
     *       做系统调用（§7）。
     */
    bool checkReady(std::string &strDetail) const;

    /**
     * @brief 清理启动期的 HTTP 请求体溢写孤儿文件。
     *
     * - 只处理 http 临时目录内名称严格匹配 `body-[0-9a-f]{32}.tmp` 的普通文件。
     * - 不跟随符号链接，不递归未知目录；目录不存在视为无残留。
     * - 删除失败记录后停止本次清理，不删其它类型文件，启动仍可继续。
     * - 必须在持有实例锁、监听接入之前调用：此时进程内没有写入者。
     */
    void cleanupHttpOrphans() const;

    /** @brief 读取保护：正在传输的对象不得被回收。 */
    class ReadGuard {
    public:
        ReadGuard() = default;
        ReadGuard(BlobStore *pStore, std::string strBlobId);
        ~ReadGuard();
        ReadGuard(ReadGuard &&other) noexcept;
        ReadGuard &operator=(ReadGuard &&other) noexcept;
        ReadGuard(const ReadGuard &) = delete;
        ReadGuard &operator=(const ReadGuard &) = delete;

    private:
        BlobStore *m_pStore = nullptr;
        std::string m_strBlobId;
    };

    /** @brief 登记一次读取，返回的守卫析构时撤销登记。 */
    ReadGuard protect(const std::string &strBlobId);
    /** @brief 该 Blob 当前是否有读取者。 */
    bool isProtected(const std::string &strBlobId) const;

private:
    Config m_config;
    mutable std::mutex m_mtxProtect;
    std::map<std::string, int> m_mapProtected;
    // 在途写入预算：按文件系统共享，与同盘的 ChunkStore 共同扣减，避免各自承诺同一份
    // 余量。各组件仍自己管理路径。
    std::shared_ptr<WriteBudget> m_spWriteBudget;
};

}  // namespace sp
