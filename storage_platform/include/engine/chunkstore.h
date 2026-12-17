#pragma once

/**
 * @file chunkstore.h
 * @brief 块的本地落盘、校验、隔离与退役，以及块校验缓存。
 *
 * 布局见 `docs/store-design.md` §4：
 *
 *     <data_dir>/chunks/<sha256[0:2]>/<sha256[2:4]>/<chunk_id>.chunk
 *     <data_dir>/chunks/<sha256[0:2]>/<sha256[2:4]>/<chunk_id>.chunk.gen   （代际标记）
 *     <data_dir>/staging/<request_id>/<chunk_id>.tmp
 *     <data_dir>/trash/<generation>/<chunk_id>.<deleted_ms>.chunk   （可回收）
 *     <data_dir>/trash/corrupt/<chunk_id>.<deleted_ms>.chunk        （隔离区，不回收）
 *
 * 约束：
 *   - 写入顺序固定：临时文件、SHA-256、fsync、校验长度、原子改名、写本地索引。只有走完这
 *     一步的块才是 DURABLE。
 *   - 本地文件状态不能单独使对象变为 committed；提交由 Raft 状态机决定（§3）。
 *   - 删除先把文件移进 trash，超过保留期后才回收。
 */

#include <array>
#include <condition_variable>
#include <cstdint>
#include <exception>
#include <filesystem>
#include <functional>
#include <list>
#include <memory>
#include <mutex>
#include <optional>
#include <string>
#include <sys/stat.h>
#include <unordered_map>
#include <vector>

#include "common/config.h"
#include "common/fsutil.h"
#include "common/writebudget.h"
#include "engine/chunkretire.h"
#include "engine/types.h"

namespace sp {
namespace engine {

/**
 * @brief 写入与读取结果，失败时携带可定位原因，不返回假成功（设计文档 §7.2）。
 *
 * `m_strCode` 是稳定错误码（`sp::Error::m_strCode` 原样透出，空表示未分类）。调用方按码
 * 分类（如容量不足转 507），不得匹配 `m_strError` 文本：文案会随措辞漂移，把含「空间」
 * 字样的普通 IO 故障误判成容量不足。
 */
struct ChunkIoResult {
    // 显式构造：两参初始化保持既有调用点不变，且不触发 -Wmissing-field-initializers
    // （m_strCode 默认未分类）。
    ChunkIoResult() = default;
    ChunkIoResult(bool bOk, std::string strError, std::string strCode = {})
        : m_bOk(bOk), m_strError(std::move(strError)), m_strCode(std::move(strCode)) {}

    bool m_bOk = false;
    std::string m_strError;
    std::string m_strCode;
};

/**
 * @brief 打开已验证块的结果分类（§3.7）。
 *
 * 读路径必须区分「内容确实损坏」与「这次打不开」：
 *   - `kDigestMismatch`：文件完整读出但摘要与 `chunk_id` 不符，真损坏，可隔离。
 *   - `kIoError`：打开、读取或摘要计算失败（EMFILE、EIO、短读），属瞬时资源或 IO 故障，
 *     副本内容未必坏，不得隔离；否则三份健康拷贝会被一起移走，repair 找不到源。
 *   - `kNotFound`：文件不存在（未落盘或已被回收）。
 *   - `kInvalidId`：`chunk_id` 非法，调用方错误。
 */
enum class ChunkOpenStatus {
    kOk,
    kNotFound,
    kInvalidId,
    kDigestMismatch,
    kIoError,
};

class VerifiedChunkReader;
class ChunkVerifyCache;

/** @brief 打开的结果：状态、失败原因与成功时的只读句柄。 */
struct ChunkOpenResult {
    ChunkOpenStatus m_eStatus = ChunkOpenStatus::kIoError;
    std::string m_strError;
    std::unique_ptr<VerifiedChunkReader> m_upReader;
    bool ok() const { return m_eStatus == ChunkOpenStatus::kOk && m_upReader != nullptr; }
};

/**
 * @brief 已校验缓存：进程级有界 LRU，键为 `chunk_id` 加可信文件身份
 *        （dev、ino、size、mtime_ns、ctime_ns）。
 *
 * - 命中即可跳过整块 SHA-256，小 Range 请求不再被放大成整块读加哈希。
 * - 条目随写入、删除、隔离与代际变更失效；身份变化或过期自动失效。
 * - 只缓存成功；同键校验 single-flight，等待者不持块锁。
 *
 * 缓存不能发现「不改身份」的介质静默损坏；周期 scrub（verifyChunkForced）补这一段边界。
 */
class ChunkVerifyCache {
public:
    /**
     * @param nMaxEntries 条目上限，超出按 LRU 淘汰。
     * @param nTtlSeconds 条目有效期（秒）。
     */
    ChunkVerifyCache(size_t nMaxEntries, int nTtlSeconds);

    /** @brief 校验登记与查询的结果。 */
    enum class Lookup {
        kHit,       // 已缓存且身份/期限有效：调用方无需再次哈希。
        kInFlight,  // 同键校验在进行：调用方应 waitFlight 后重试，避免重复哈希。
        kMiss,      // 需本次校验：调用方负责在校验完成后调用 finish。
    };
    Lookup begin(const std::string &strKey);
    /** @brief 本次校验完成；`bOk` 为真时才写入缓存。 */
    void finish(const std::string &strKey, bool bOk);
    /** @brief 直接登记「已校验」，不涉及在途计数；供 scrub 在锁外完成哈希后刷新缓存。 */
    void recordVerified(const std::string &strKey);
    /** @brief 等待 `strKey` 的在途校验消失；返回此后是否命中缓存。 */
    bool waitFlight(const std::string &strKey);
    /**
     * @brief 在途校验的 RAII 守卫。
     *
     * 构造时执行完整的 begin/wait 循环：`kHit` 时 `lookup()` 返回 `kHit` 且不持在途标记；
     * `kMiss` 时由本对象持有在途标记。析构保证清除在途标记，异常或提前返回都不会遗留
     * 永久在途的键，否则其它等待者会永远阻塞。校验完成后用 `setResult` 记录结果，仅
     * `kMiss` 时登记缓存。
     */
    class Flight {
    public:
        Flight(ChunkVerifyCache *pCache, std::string strKey);
        ~Flight();
        Flight(const Flight &) = delete;
        Flight &operator=(const Flight &) = delete;
        Lookup lookup() const { return m_eLookup; }
        void setResult(bool bOk) { m_bResult = bOk; }
    private:
        ChunkVerifyCache *m_pCache = nullptr;
        std::string m_strKey;
        Lookup m_eLookup = Lookup::kMiss;
        bool m_bResult = false;
    };
    /** @brief 失效某块的全部缓存条目，写入、删除、隔离与代际变更后调用。 */
    void invalidate(const std::string &strChunkId);
    void clear();
    size_t size() const;

    // 累计「为整块校验而读入」的字节数，用于观测与测试：命中缓存必须零增量，这是热缓存不
    // 重复整块哈希的可观测判据（§4.1 的验证读字节计数）。
    void recordHashedBytes(uint64_t u64Bytes);
    uint64_t hashedBytes() const;
    void resetHashedBytes();

private:
    struct Entry {
        int64_t m_i64ExpiresMs = 0;
    };
    static int64_t monotonicMs();
    bool hitLocked(const std::string &strKey) const;
    void insertLocked(const std::string &strKey);
    void evictLocked();
    void clearFlightLocked(const std::string &strKey);

    const size_t m_nMaxEntries;
    const int64_t m_i64TtlMs;
    mutable std::mutex m_mtx;
    std::condition_variable m_cv;
    std::unordered_map<std::string, Entry> m_mapEntries;
    std::list<std::string> m_listOrder;  // 最近使用在末尾（LRU）
    std::unordered_map<std::string, std::list<std::string>::iterator> m_mapOrder;
    std::unordered_map<std::string, size_t> m_mapFlight;  // 在途校验计数
    uint64_t m_u64HashedBytes = 0;  // 累计整块校验读入字节（受 m_mtx 保护）
};

/**
 * @brief 一次校验请求。
 *
 * 缓存键必须同时包含期望内容身份（`chunk_id`、期望 SHA-256、期望长度、代际）与打开 fd 的
 * 文件身份（dev、ino、size、mtime_ns、ctime_ns）。任一分量变化都必须重新整块校验：只按
 * `chunk_id` 命中会把换了文件、换了代际或期望摘要不同的副本当成已验证。
 */
struct ChunkVerifyRequest {
    std::string m_strChunkId;        // 定位文件与失效前缀（内容寻址块 = 期望 SHA）
    std::string m_strExpectedSha256;  // 本次校验的期望摘要（正常等于 chunk_id）
    uint64_t m_u64ExpectedLength = 0;  // 调用方声明的块长度；0 = 未声明
    uint64_t m_u64Generation = 0;      // 文件代际标记；0 = 无标记
    ChunkVerifyCache *m_pCache = nullptr;
    // 测试缝（生产恒为空）：整块哈希完成、身份复核之前触发一次，用于确定性构造「验证前后
    // 身份不一致」（§4.1 要求重试一次后判失败）。
    const std::function<void()> *m_pfnIdentityFaultForTest = nullptr;
};

/**
 * @brief 已验证块的只读句柄：打开时整块核对摘要，之后从同一个 open 句柄读取范围。
 *
 * 校验与读取针对同一 inode，文件在两者之间被替换或改名也不会读到未校验的字节（POSIX 下
 * 已打开文件的 inode 在 unlink 或 rename 后仍有效）。内存上界是校验用的 1 MiB 缓冲，不把
 * 整块读入内存。
 */
class VerifiedChunkReader {
public:
    VerifiedChunkReader() = default;
    VerifiedChunkReader(const VerifiedChunkReader &) = delete;
    VerifiedChunkReader &operator=(const VerifiedChunkReader &) = delete;
    VerifiedChunkReader(VerifiedChunkReader &&) noexcept = default;
    VerifiedChunkReader &operator=(VerifiedChunkReader &&) noexcept = default;

    /** @brief 打开并校验；失败原因见 ChunkOpenStatus，成功时 `m_upReader` 非空。 */
    static ChunkOpenResult open(const std::filesystem::path &pathFile,
                                const ChunkVerifyRequest &request);

    /** @brief 读取范围；越界返回 false。 */
    bool readRange(uint64_t u64Offset, uint64_t u64Length, std::string &strOut) const;

    uint64_t length() const { return m_handle.size(); }

    // 本句柄累计已读取的区间字节数（观测/测试）：热缓存命中后的区间读只应读取目标
    // 区间，不再是整块读。
    uint64_t rangeReadBytes() const { return m_u64RangeReadBytes; }

private:
    ReadHandle m_handle;
    mutable uint64_t m_u64RangeReadBytes = 0;  // readRange 是 const
};

/** @brief 块的本地存储：落盘、校验、隔离、删除与逐代退役。 */
/** @brief 报告 Blob typed stage 物理写的显式分类；fresh 与 durable 不混同。 */
enum class StageChunkWriteStatus {
    kDurableExisting,      // 同内容、精确 generation 的既有副本：可计 durable，不是 fresh
    kDurableFresh,         // 块锁内观察无既有文件/tag 后新建并核验：fresh proof
    kConflict,             // 歧义/旧/新/不精确代际：不写、不覆盖
    kInsufficientStorage,  // 507
    kIoError,              // 其它落盘/校验失败
};

struct StageChunkWriteResult {
    StageChunkWriteStatus m_eStatus = StageChunkWriteStatus::kIoError;
    bool m_bDurable = false;
    bool m_bFreshCreationProven = false;
    bool m_bObservedUnderPhysicalLock = false;
    bool m_bNoExistingFileOrTagBeforeCreate = false;
    bool m_bFreshCreate = false;
    bool m_bBytesVerified = false;
    std::string m_strChunkId;
    uint64_t m_u64Generation = 0;
    uint64_t m_u64Length = 0;
    std::string m_strDetail;
};

class ChunkStore {
public:
    explicit ChunkStore(Config pConfig);

    /** @brief 建立目录结构；重复调用幂等。 */
    void prepare();

    /**
     * @brief 把异常归类成稳定错误码。
     * @return `sp::Error::m_strCode`，或 `std::system_error` 的 ENOSPC、EDQUOT；空串表示
     *         未分类。只看错误码，不匹配 message 文本。
     */
    static std::string chunkIoErrorCode(const std::exception &errorException);

    /**
     * @brief 空间检查：扣除本次写入后低于 MIN_FREE_RATIO 则抛出。
     *
     * 分片与合并写入前必须检查，避免并发会话各自通过检查后一起越过阈值写满磁盘。
     */
    void checkSpace(uint64_t u64Bytes) const;
    /**
     * @brief 非抛出版空间检查，供后台修复等维护路径判断「现在能不能写」。
     *
     * 不把 insufficientStorage 抛进维护线程、打断整轮巡检。检查同时计入在途写入预约，
     * 因此并发写入不会同时通过检查后一起越过阈值。
     */
    bool hasSpaceFor(uint64_t u64Bytes) const;

    /**
     * @brief 在途写入容量预约：原子地检查空间并把字节数计入在途量，RAII 守卫析构释放。
     *
     * - 副本与修复写入在实际新增字节前必须持有，否则并发副本写入可累计越过
     *   MIN_FREE_RATIO 写满磁盘，并拖垮同盘的元数据。
     * - 复用完整同内容文件、不新增字节时无需预约。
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
        friend class ChunkStore;
        WriteReserve(ChunkStore *pStore, uint64_t u64Bytes);
        void release() noexcept;

        ChunkStore *m_pStore = nullptr;
        uint64_t m_u64Bytes = 0;
    };
    /** @brief 取一份写入预约；调用方先判 hasChunk 命中同内容时跳过，不必预约。 */
    WriteReserve reserveForWrite(uint64_t u64Bytes);

    /**
     * @brief 写块：按 §4 的固定顺序落盘，返回内容摘要与长度。
     * @param u64Generation 写文件之前由 Raft 分配、随 ReplicateChunk 一起到达的代际
     *                      （§4/§11）。副本必须把它与实际文件绑定（侧车标记），删除才能
     *                      判断这个文件是哪一代写入的。0 表示未分配（旧调用方与单测），
     *                      不写标记，删除退化为仅按元数据判定，与历史行为一致。
     * @note 内容已存在（同 `chunk_id`）时幂等短路返回。
     */
    ChunkIoResult writeChunk(const std::string &strRequestId, const std::string &strChunkId,
                             const char *pData, uint64_t u64Length, uint64_t u64Generation = 0);
    /**
     * @brief 报告 Blob typed stage 的副本物理写；同一按块锁内完成全部判断。
     *
     * - 既有同内容且侧车 tag **精确等于** generation：`kDurableExisting`（可计 durable，
     *   但 `m_bFreshCreationProven=false`）。
     * - 无既有文件且无 tag：落盘后核验 tag/length/SHA，返回 `kDurableFresh` 与完整 proof。
     * - 文件/tag 任一存在但不精确相等、缺失 tag、内容校验失败：`kConflict`，绝不覆盖。
     * - 容量不足：`kInsufficientStorage`（507）。
     * - 本方法只写本地文件与 sidecar tag，不写任何 MetaState/对象/块元数据。
     */
    StageChunkWriteResult writeStageChunk(const std::string &strRequestId,
                                          const std::string &strChunkId, const char *pData,
                                          uint64_t u64Length, uint64_t u64Generation);
    /**
     * @brief 修复用强制写入：即使目标文件已存在也覆盖。
     *
     * 本地副本损坏时需要重建；幂等短路会把损坏文件当成已落盘而跳过修复。
     */
    ChunkIoResult overwriteChunk(const std::string &strRequestId, const std::string &strChunkId,
                                 const char *pData, uint64_t u64Length,
                                 uint64_t u64Generation = 0);

    /** @brief 按范围读块，返回实际读取长度；长度不符视为损坏。 */
    ChunkIoResult readChunk(const std::string &strChunkId, uint64_t u64Offset, uint64_t u64Length,
                            std::string &strOut);

    /** @brief 读整块长度；0 表示不存在。 */
    uint64_t chunkLength(const std::string &strChunkId) const;

    /**
     * @brief 本地副本文件的年龄（秒）。
     * @return 文件不存在或无法读取时返回 -1。
     * @note 孤儿块兜底 GC 用它加「新近写入不回收」的宽限，避免删掉装配中短暂无引用的新块。
     */
    int64_t chunkFileAgeSeconds(const std::string &strChunkId) const;

    bool hasChunk(const std::string &strChunkId) const;

    /**
     * @brief 校验：读取整块并核对 SHA-256 是否等于内容寻址的 `chunk_id`（§4 scrubber）。
     * @return true 表示内容完好；false 表示缺失或损坏，调用方据此触发修复。
     * @note 命中已校验缓存（同文件身份且在有效期内）时直接返回 true，不重复整块哈希，小
     *       Range 请求不再被放大成整块读加哈希。
     */
    bool verifyChunk(const std::string &strChunkId) const;

    /**
     * @brief 带原因分类的强制校验，供 scrub 使用：忽略热缓存，整块读取并核对摘要。
     *
     * 仅 `kDigestMismatch` 才隔离副本，`kIoError` 与 `kNotFound` 不得隔离，与读路径 §3.7
     * 同一判据。周期 scrub 用它补「不改身份的介质静默损坏」这一缓存覆盖不到的边界。
     * @param pfnTakeBandwidth 非空时按分段回调消耗的字节数，在每 1 MiB 段读取前调用，供
     *                         scrub 以独立带宽限速并可中止。
     */
    ChunkOpenStatus verifyChunkForcedResult(
        const std::string &strChunkId,
        const std::function<void(uint64_t)> &pfnTakeBandwidth = {});

    /** @brief 已校验缓存访问器；引擎读路径经 openVerifiedResult 使用它。 */
    ChunkVerifyCache &verifyCache() { return *m_upVerifyCache; }

    /**
     * @brief 本地块 id 分页扫描的一页，供 scrub 遍历。
     *
     * `m_bTruncated` 为 true 表示后面还有。
     */
    struct LocalChunkPage {
        std::vector<std::string> m_vChunkIds;
        bool m_bTruncated = false;
    };
    /**
     * @brief 按 256×256 分片目录的确定性顺序，返回字典序严格大于 `strAfterChunkId` 的最多
     *        `nMax` 个本地块 id。
     *
     * 不构造全局列表：一次只列一个分片目录，其条目数上界为块总数除以 65536，内存有界。
     */
    LocalChunkPage scanLocalChunkIdsFrom(const std::string &strAfterChunkId, size_t nMax) const;

    /**
     * @brief 打开已验证只读句柄：校验与后续读取共用同一 open 句柄，闭合两者之间的替换窗口。
     * @return 缺失、损坏或 IO 失败返回 nullptr。
     * @note 兼容包装，供只关心「能不能用」的调用方使用。读路径需要区分损坏与 IO 失败
     *       （§3.7）时应改用 openVerifiedResult，只有 `kDigestMismatch` 才隔离。
     */
    std::unique_ptr<VerifiedChunkReader> openVerified(const std::string &strChunkId) const;

    /**
     * @brief 带原因的打开（§3.7），返回三态状态。
     * @param u64ExpectedLength 调用方声明的块长度，进缓存键：同一文件被声明为不同长度视为
     *                          不同的校验请求，不共享缓存条目。
     * @note 读路径据此决定是否隔离：只有 `kDigestMismatch` 才移动副本，`kIoError` 与
     *       `kNotFound` 不得隔离。命中已校验缓存时跳过整块哈希。
     */
    ChunkOpenResult openVerifiedResult(const std::string &strChunkId,
                                       uint64_t u64ExpectedLength = 0) const;

    /**
     * @brief 当前在途写入预约字节数，用于观测与测试。
     *
     * 预算按文件系统共享，因此该值同时包含同盘 BlobStore 的预约。
     */
    uint64_t reservedWriteBytes() const { return m_spWriteBudget->reservedBytes(); }

    /** @brief 累计整块校验读入字节数，用于观测与回归（见 ChunkVerifyCache::hashedBytes）。 */
    uint64_t verifyHashedBytes() const { return m_upVerifyCache->hashedBytes(); }
    void resetVerifyHashedBytes() const { m_upVerifyCache->resetHashedBytes(); }

    /**
     * @brief 隔离损坏副本：把本地损坏块移入 trash，后续由修复巡检从健康副本重建。
     *
     * 读取路径检出摘要不符时调用，避免继续把坏数据返回客户端。
     */
    bool quarantineChunk(const std::string &strChunkId);

    /**
     * @brief 删除：移动到 `trash/<generation>/`，返回是否成功。
     *
     * 代际核对（§11 的副本落盘与旧代际删除竞态窗口）：若文件带标记且标记大于
     * `u64Generation`，说明该文件由更新的写入产生（典型场景是新上传已落盘、元数据尚未提交，
     * 而在途的旧代际删除请求正在重试），必须拒绝删除，否则会把新副本移进 trash。核对与
     * 移入 trash 在同一把按块锁内完成，不存在 TOCTOU。标记缺失（旧文件或未分配代际的写入）
     * 时按历史行为删除。
     */
    ChunkIoResult deleteChunk(const std::string &strChunkId, uint64_t u64Generation,
                             const std::function<bool()> &fnAuthorize = {});

    // ---- 逐代退役：RetireChunkGeneration 的本地执行部分 ----
    /**
     * @brief 在同一把按块锁内完成一次逐代退役。
     *
     * 步骤：复核授权（`fnGate` 在锁内做短 MetaState 读取）、判定文件与标记与记录代际、
     * 移到唯一 trash 名、fsync 原块目录与 trash 目录、只删对应旧标记并 fsync 标记目录、
     * 失效校验缓存，之后才返回。
     *
     * 任何 syscall 或目录同步失败一律 `kRetry` 加 `io_error`，绝不返回成功：rename 成功而
     * 同步失败时，下一轮看到文件缺失也要先补做目录同步才能报 `kAlreadyAbsent`。
     *
     * 结果约定：缺标记但有文件为 `kRetry` / `bad_marker`；标记大于待清理代为
     * `kNewerPreserved`，不动文件与标记；在线文件缺失为 `kAlreadyAbsent`，不删更新标记、
     * 不动 trash。
     *
     * @param fnGate    授权回调，在块锁内调用；只允许短 MetaState 读取，不得等待网络、
     *                  提交 Raft 或计算哈希。禁止反向加锁（MetaState 锁内取块锁）。
     * @param strReason [out] 失败的有界原因。
     * @param strError  [out] 可定位的错误信息。
     */
    ChunkRetireOutcome retireChunkGeneration(
        const std::string &strChunkId, uint64_t u64Generation,
        const std::function<ChunkRetireGrant()> &fnGate, std::string &strReason,
        std::string &strError);

    /**
     * @brief 安装写入与修复入口的代际闸门。
     *
     * 在块锁内、文件落地之前调用，返回 false 即拒绝写入（零预约或因回收失效的预约）。引擎
     * 注入它读取 max_gc 与启用标记；未注入时保持历史语义，测试与离线工具直接使用
     * ChunkStore。
     */
    void setGenerationWriteGate(std::function<bool(const std::string &, uint64_t)> fnGate) {
        m_fnGenerationGate = std::move(fnGate);
    }

    /**
     * @brief 读取文件上的代际标记。
     * @return 无标记（旧文件或未分配代际的写入）返回 `std::nullopt`。
     * @note 孤儿块 GC 用它决定 trash 分代，排查文件属于哪一代也用它。
     */
    std::optional<uint64_t> readChunkTag(const std::string &strChunkId) const;

    /** @brief 代际标记文件路径，与块文件同目录（`<chunk_id>.chunk.gen`）。 */
    fs::path chunkTagPath(const std::string &strChunkId) const;

    /** @brief 清理 staging 中指定请求的临时文件；写失败或请求中断后调用。 */
    void discardStaging(const std::string &strRequestId);

    /** @brief 回收 trash 中超过保留期（秒）的分代，返回回收的文件数。 */
    uint64_t reclaimTrash(int nRetentionSeconds);

    /** @brief staging 中残留的临时文件数，崩溃后诊断用。 */
    uint64_t stagingFileCount() const;

    /**
     * @brief staging 目录下普通文件的逻辑字节总量，即 `sp_tmp_bytes` 的引擎侧分量。
     *
     * 只统计本设施管理的 staging 普通文件，不跟随符号链接；目录不存在按 0，读取失败抛出。
     */
    uint64_t stagingBytes() const;

    /**
     * @brief 测试缝：注入目录同步函数，非空时替代 fsyncDir。
     *
     * 抛异常即模拟「rename 成功、目录 fsync 失败」。生产不调用，恒为空。
     */
    void setDirSyncHookForTest(std::function<void(const fs::path &)> fnHook) {
        m_fnTestDirSync = std::move(fnHook);
    }

    /**
     * @brief 测试缝：整块哈希完成、身份复核之前触发一次。
     *
     * 用于确定性构造「验证前后文件身份不一致」。生产恒为空。
     */
    void setVerifyIdentityFaultHookForTest(std::function<void()> fnHook) {
        m_fnTestIdentityFault = std::move(fnHook);
    }

    fs::path chunkPath(const std::string &strChunkId) const;
    fs::path stagingDir(const std::string &strRequestId) const;

private:
    // 按块锁：写标记与「核对并移入 trash」必须对同一个 chunk_id 串行，否则核对通过到删除
    // 之间会被新的写入插入（TOCTOU）。用固定桶数的互斥量而不是 map：无需管理生命周期，
    // 碰撞只带来额外串行，不影响正确性。
    static constexpr size_t kChunkLockBuckets = 64;
    std::mutex &chunkLock(const std::string &strChunkId);
    /** @brief 写或更新侧车标记，取较大者：同一内容被新一代再写入时标记必须前进。 */
    bool putChunkTag(const std::string &strChunkId, uint64_t u64Generation);
    /** @brief 代际闸门，锁内调用；未注入即放行，零代际的拒绝由注入方判定。 */
    bool generationAllowedLocked(const std::string &strChunkId, uint64_t u64Generation) const;
    // 落盘原语：要求调用方已持有该块的按块锁。writeChunk 与 overwriteChunk 都只取一次锁并
    // 调用它；持有块锁再调用会重取同一把非递归锁，自死锁。
    ChunkIoResult writeChunkFileLocked(const std::string &strRequestId,
                                       const std::string &strChunkId, const char *pData,
                                       uint64_t u64Length, uint64_t u64Generation);
    // 删除原语：同样要求调用方已持有按块锁。
    ChunkIoResult deleteChunkLocked(const std::string &strChunkId, uint64_t u64Generation);
    /** @brief 目录持久化，经测试缝或 fsyncDir；失败抛异常。 */
    void syncDir(const fs::path &pathDir) const;

    Config m_config;
    std::array<std::mutex, kChunkLockBuckets> m_arrChunkLocks;
    std::unique_ptr<ChunkVerifyCache> m_upVerifyCache;
    // 在途写入预算：按文件系统共享，与同盘的 BlobStore 共同扣减。检查与计入在同一把预算锁
    // 内完成，并发写入不会同时通过检查后一起越过 MIN_FREE_RATIO。复用完整同内容文件、
    // 不新增字节时不预约。
    std::shared_ptr<WriteBudget> m_spWriteBudget;
    // 允许测试注入目录同步失败：trash 与隔离目录 fsync 失败不得报 durable 删除。非空时替代
    // fsyncDir，抛异常即模拟同步失败。生产恒为空。
    std::function<void(const fs::path &)> m_fnTestDirSync;
    // 允许测试注入「哈希后身份变化」，即验证前后身份不一致时重试一次。生产恒为空。
    std::function<void()> m_fnTestIdentityFault;
    // 写入与修复的代际闸门（见 setGenerationWriteGate）。空表示历史语义，即放行。
    std::function<bool(const std::string &, uint64_t)> m_fnGenerationGate;
};

}  // namespace engine
}  // namespace sp
