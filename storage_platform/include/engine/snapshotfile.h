#pragma once

/**
 * @file snapshotfile.h
 * @brief format:3 逻辑快照文件：流式导出、校验与恢复。
 *
 * 整份快照正文不再存进 Raft 库的单个键，也不构造整份内存 JSON。Raft 库只保存文件描述符与
 * 快照边界（见 raftlog.h），导出与恢复的常驻内存受记录大小与恢复批次上限约束，不再与快照
 * 总规模成正比。
 *
 * 文件结构（整数一律大端）：
 *
 *   magic          8 字节  "SPSNAP3\n"
 *   version        u32     = 3
 *   snapshot_index u64
 *   snapshot_term  u64
 *   commit_index   u64
 *   max_cmd_ver    u64     已应用的最高 command_version（读 state/max_command_version）
 *   cf_bitmap      u8      bit (id-1) 置位表示该固定 CF 在本次快照中被枚举
 *   record_count   u64
 *   记录 × N：
 *     cf_id       u8      固定 CF ID（1=meta…6=chunkrefs，§5.6.3）
 *     key_len     u32
 *     key         key_len 字节原始键
 *     value_len   u32
 *     value       value_len 字节原始值
 *   trailer        32 字节 SHA-256（覆盖头部与全部记录）
 *
 * 传输层另有 total_sha256：对含末尾校验的整个文件计算，随描述符保存与传输。
 *
 * 约束：
 *   - 严格性（§5.6.3）：长度与记录数做溢出和资源上限校验；未知 CF ID、缺少必需 CF、重复
 *     键、损坏记录、头部与安装请求边界不一致一律拒绝恢复，不跳过。
 *   - 记录的 CF ID 必须非递减、同一 CF 内键必须严格递增。这既是格式要求，也让重复键能在
 *     常数内存内被检出（导出按 CF 顺序、逐 CF 键序遍历，天然满足）。
 *   - 回滚限制：写出 v3 后旧二进制不能恢复快照；旧 v2 快照在新二进制仍可恢复（metastate
 *     侧保留 v2 读取），未知 format 一律 fail-closed。
 */

#include <cstdint>
#include <deque>
#include <filesystem>
#include <functional>
#include <memory>
#include <optional>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include "common/config.h"
#include "common/crypto.h"

namespace sp {
namespace engine {

inline constexpr char kSnapshotMagic[] = "SPSNAP3\n";
inline constexpr uint64_t kSnapshotMagicBytes = 8;
inline constexpr uint64_t kSnapshotFormat = 3;
// 头部长度：magic(8) + version(4) + 4×u64(32) + bitmap(1) + record_count(8)。
inline constexpr uint64_t kSnapshotHeaderBytes =
    kSnapshotMagicBytes + 4 + 4 * 8 + 1 + 8;
inline constexpr uint64_t kSnapshotTrailerBytes = 32;

// 资源上限（§5.6.5：接收/导出文件与校验状态须有大小、数量上限）。编译期常量，
// 与 Raft 参数一致的取舍（§5.5 Q4）：不引入新的运行期配置面。
inline constexpr uint64_t kSnapshotMaxFileBytes = 1ULL << 40;      // 1 TiB 硬上限
inline constexpr uint64_t kSnapshotMaxRecordKeyBytes = 1ULL << 24;  // 16 MiB
inline constexpr uint64_t kSnapshotMaxRecordValueBytes = 1ULL << 30;  // 1 GiB
inline constexpr uint64_t kSnapshotMaxRecords = 1ULL << 34;         // 溢出上界

// 固定 CF ID 与位图（§5.6.3 裁决）：bit (id-1)。ID 不复用，新增 CF 必须另分配 ID。
inline constexpr uint8_t kU8SnapshotCfIdMeta = 1;
inline constexpr uint8_t kU8SnapshotCfIdPlacement = 2;
inline constexpr uint8_t kU8SnapshotCfIdChunks = 3;
inline constexpr uint8_t kU8SnapshotCfIdTasks = 4;
inline constexpr uint8_t kU8SnapshotCfIdIdempotency = 5;
inline constexpr uint8_t kU8SnapshotCfIdChunkRefs = 6;
inline constexpr uint8_t kU8SnapshotCfIdMax = kU8SnapshotCfIdChunkRefs;
// 低六位已分配；bit7..6 保留，置位即未知 CF → 拒绝（fail-closed）。
inline constexpr uint8_t kU8SnapshotKnownCfBitmap = 0x3F;
// v3 必需 CF：六个全枚举（缺任一即拒绝恢复，不把"清空该 CF"当兼容）。
inline constexpr uint8_t kU8SnapshotRequiredCfBitmap = kU8SnapshotKnownCfBitmap;

// CF 名 ↔ 固定 ID。未知名字返回 0 / nullptr（调用方据 0 拒绝）。
uint8_t snapshotCfIdForName(const std::string &strCf);
const char *snapshotCfNameForId(uint8_t u8CfId);

// 快照文件目录：<root>/snapshots。导出与孤儿清理共用同一约定。
fs::path snapshotDirForRoot(const fs::path &pathRoot);

// 头部（内存镜像）。恢复时与安装描述符逐字段核对边界。
struct SnapshotFileHeader {
    uint64_t m_u64SnapshotIndex = 0;
    uint64_t m_u64SnapshotTerm = 0;
    uint64_t m_u64CommitIndex = 0;
    uint64_t m_u64MaxCommandVersion = 0;
    uint8_t m_u8CfBitmap = 0;
    uint64_t m_u64RecordCount = 0;
};

// 快照文件描述符：Raft 库只持久化这些字段（+ 边界），不保存正文。
// m_strSha256 是 total_sha256（对含末尾校验的整个文件计算），供安装前校验。
struct SnapshotFileDescriptor {
    std::string m_strPath;
    uint64_t m_u64Bytes = 0;
    std::string m_strSha256;
    uint64_t m_u64Index = 0;
    uint64_t m_u64Term = 0;
    uint64_t m_u64CommitIndex = 0;  // 头部记录的提交边界
    // 快照携带的已提交成员配置（JSON：conf_index/committed_index/voters/learners）。
    // 空 = 旧描述符（未携带 conf）；安装时按当前 conf 保守处理。
    std::string m_strConfJson;
};

// 头部合法性（位图必需位、未知位、记录数上限）。失败时 *pstrError 给出原因（拒绝恢复）。
bool validateSnapshotHeader(const SnapshotFileHeader &header, std::string *pstrError);

// 解析一段完整 v3 文件字节的头部（不落盘）。magic/版本/位图/记录数上界失败即拒绝。
bool parseSnapshotFileHeader(std::string_view vBody, SnapshotFileHeader *pHeader,
                             std::string *pstrError);

// 只读快照文件头部（O(1)，不读整份正文）。用于保存描述符时回填 commit_index 等边界。
bool readSnapshotFileHeaderFromPath(const std::string &strPath, SnapshotFileHeader *pHeader,
                                    std::string *pstrError);

/**
 * @brief 把一段完整 v3 文件字节落盘为不可变快照文件。
 *
 * - 步骤：校验头部边界与 magic/版本、写临时文件、fsync、原子改名、fsync 目录。
 * - 正文先 durable，随后调用方再发布描述符；提交前崩溃只留可清理的孤儿文件（启动清理）。
 * - 成功时 *pDesc 填 path/bytes/sha256。
 * - u64ExpectIndex/u64ExpectTerm 是安装请求携带的边界；头部与之不一致即拒绝。
 */
bool stageSnapshotFileBytes(const fs::path &pathDir, std::string_view vBody,
                            uint64_t u64ExpectIndex, uint64_t u64ExpectTerm,
                            SnapshotFileDescriptor *pDesc, std::string *pstrError);

// ---- 不可变快照文件的保留引用、根保护与锁外回收队列 ----
//
// 结束"导出在途"只表示不再有导出正在进行，不等于释放文件：已完成但尚未发布的导出、pending
// 安装的描述符、运行中的分块发送任务都会用到同一个路径。这里把"引用计数 + 根保护 + 待删除"
// 放进同一把锁下定序，使清理判定与新的登记互斥。一旦某路径被标记待删除，新的 acquire 不再
// 复活它，否则"检查后判定无人引用"与"新任务又取得该路径"会交错，unlink 掉别人正在读的
// 文件。
//
// 两条持有语义（§5.2）：
//   - acquire：普通保留引用（在途发送、迟到导出、接收 staging 窗口等）。
//   - protectRoot：持久化描述符（current 或 pending 安装）的根持有。根持有期间该路径绝不
//     进入待删除状态，否则迟到导出按路径删除会毁掉描述符正在用的文件。
//
// 引用归零且不被根保护的文件进入锁外回收队列：unlink 只由 drainReclaimQueue 在不持 Raft
// 锁与 MetaState 锁时执行；失败保留记账并按指数退避推迟下一次尝试，不丢任务、不忙等、
// 不依赖重启。
struct SnapshotFileRegistryImpl;

// 回收退避：第 n 次失败后推迟 min(base × 2^(n-1), max) 毫秒再试。
inline constexpr int64_t kSnapshotFileReclaimBackoffBaseMs = 50;
inline constexpr int64_t kSnapshotFileReclaimBackoffMaxMs = 5000;

// 保留引用的 RAII 持有者：析构即归还引用（不删文件）。同一路径的多个持有者
// 合并计数，一个持有者释放不会影响其它持有者正在使用的文件。
class SnapshotFileLease {
public:
    SnapshotFileLease() = default;
    ~SnapshotFileLease();
    SnapshotFileLease(const SnapshotFileLease &) = delete;
    SnapshotFileLease &operator=(const SnapshotFileLease &) = delete;
    SnapshotFileLease(SnapshotFileLease &&other) noexcept;
    SnapshotFileLease &operator=(SnapshotFileLease &&other) noexcept;

    bool valid() const { return m_pRegistry != nullptr && !m_strPath.empty(); }
    // 路径在 release 之后仍可读，供调用方在锁外执行回收。
    const std::string &path() const { return m_strPath; }
    /**
     * @brief 归还引用。
     * @param bMarkPendingDelete true 时同时把该路径标记为待删除（此后不得再被 acquire
     *                           复活）；无根持有时会把它放进锁外回收队列。
     * @return true 表示该路径已无任何引用且处于待删除状态；调用方据此（且必须在不持 Raft
     *         锁时）驱动 SnapshotFileRegistry::drainReclaimQueue()。
     */
    bool release(bool bMarkPendingDelete = false);
    // 锁外回收：仅在"引用归零且已标记待删除"时 unlink 并清除记账。unlink 可能阻塞，
    // 调用方不得持 Raft 锁。失败保留待删除状态，留待有限退避重试。
    bool reclaim();

private:
    friend class SnapshotFileRegistry;
    SnapshotFileLease(std::shared_ptr<SnapshotFileRegistryImpl> pRegistry, std::string strPath,
                      bool bRoot)
        : m_pRegistry(std::move(pRegistry)), m_strPath(std::move(strPath)), m_bRoot(bRoot) {}

    std::shared_ptr<SnapshotFileRegistryImpl> m_pRegistry;
    std::string m_strPath;
    bool m_bReleased = false;
    bool m_bRoot = false;  // 持久化描述符的根持有（protectRoot）
};

class SnapshotFileRegistry {
public:
    SnapshotFileRegistry();
    // 登记一个保留引用。空路径或已标记待删除的路径返回无效引用（不得复活）。
    SnapshotFileLease acquire(const std::string &strPath);
    // 取"持久化描述符"（current / pending 安装）的根持有。待删除路径若尚未被 unlink
    // 且无人引用（refs==0、不在删除中）允许借根持有复活；否则同名文件被重新产出后，
    // 会被队列里尚未执行的旧任务删掉。返回无效引用表示拒绝（正在删除或已被删除）。
    SnapshotFileLease protectRoot(const std::string &strPath);
    // staging 文件在安装前若无法取得保护引用，登记为待删除；若仍有其它引用/根保护
    // 则拒绝操作，绝不误删在途或 current 文件。
    bool discardUnprotected(const std::string &strPath);

    bool referenced(const std::string &strPath) const;
    uint64_t refCount(const std::string &strPath) const;
    bool pendingDelete(const std::string &strPath) const;
    // 观测：已标记待删除且引用归零的路径（锁外回收队列的可回收子集）。
    std::vector<std::string> drainablePaths() const;
    // 锁外回收：对已到期（退避时间已过）、待删除、引用归零且无根保护的路径执行 unlink。
    // 不得持 Raft 锁或 MetaState 锁调用（unlink 可能阻塞）。返回本次真正
    // 删除的路径数；失败保留记账并按退避推迟下一次尝试，任务不丢。
    uint64_t drainReclaimQueue(int64_t i64NowMs);
    // 观测：队列长度 / 某路径的失败次数与下次允许尝试的时刻。
    size_t reclaimQueueSize() const;
    uint64_t reclaimAttempts(const std::string &strPath) const;
    int64_t reclaimNextAttemptMs(const std::string &strPath) const;
    // 测试缝：注入回收失败（EBUSY/权限/瞬时 IO 的替身）。返回 true 表示本次按失败
    // 处理且不执行 unlink。生产为空。
    void setReclaimFaultHookForTest(std::function<bool(const std::string &)> fnFault);

private:
    std::shared_ptr<SnapshotFileRegistryImpl> m_pImpl;
};

/**
 * @brief 两阶段导出的不透明句柄。
 *
 * RaftNode 在持 m_mtxRaft 时 begin（捕获边界与同一个 RocksDB Snapshot），在锁外 finish
 * （逐记录序列化落盘）。句柄析构释放 Snapshot 与"导出在途"门控，因此 MetaState::close
 * 能等到导出结束。
 *
 * §5.1 等待环：安装线程持 Raft 锁等"导出在途"门、导出线程持门等 Raft 锁，两者互等永不
 * 前进。因此调用方必须在 finish 返回后、重新取得 Raft 锁之前显式 releaseExportGate()
 * 并把文件保留引用转出（takeFileRetention）；句柄析构不得成为释放门的唯一路径。
 */
class SnapshotExportHandle {
public:
    virtual ~SnapshotExportHandle() = default;
    // 结束"导出在途"（幂等）。调用方须在重取 Raft 锁前调用。
    virtual void releaseExportGate() {}
    // 转出"已完成但未发布"文件的保留引用；句柄随后只承担释放门的职责。
    virtual SnapshotFileLease takeFileRetention() { return SnapshotFileLease(); }
};

// 流式写：逐记录 append + 增量 SHA-256，不构造整份正文。fd 由调用方（TempFile）持有。
// 写满后由调用方 fsync + 原子改名（"正文先 durable"）。本类不做 fsync。
class SnapshotFileWriter {
public:
    explicit SnapshotFileWriter(int hFd) : m_hFd(hFd) {}
    SnapshotFileWriter(const SnapshotFileWriter &) = delete;
    SnapshotFileWriter &operator=(const SnapshotFileWriter &) = delete;

    bool writeHeader(const SnapshotFileHeader &header, std::string *pstrError);
    // cf_id 必须已在头部位图中声明；越界/未声明/键非严格递增 → 拒绝（返回 false）。
    bool writeRecord(uint8_t u8CfId, std::string_view vKey, std::string_view vValue,
                     std::string *pstrError);
    // 写入末尾内部校验，返回整个文件的 total_sha256 与总长度（供描述符）。
    bool finish(std::string *pstrTotalSha256, uint64_t *pu64TotalBytes,
                std::string *pstrError);

    uint64_t recordCount() const { return m_u64RecordCount; }
    uint64_t bytesWritten() const { return m_u64Bytes; }

private:
    int m_hFd;
    sp::Sha256 m_internal;  // 头部 + 全部记录
    sp::Sha256 m_total;     // 头部 + 全部记录 + 末尾校验
    uint64_t m_u64Bytes = 0;
    uint64_t m_u64RecordCount = 0;
    SnapshotFileHeader m_header;
    bool m_bHeaderWritten = false;
    bool m_bFinished = false;
    uint8_t m_u8LastCfId = 0;
    std::string m_strLastKey;
};

// 流式读：按 record_count 逐条产出，增量校验内部 SHA-256 与 total_sha256。
class SnapshotFileReader {
public:
    SnapshotFileReader(int hFd, uint64_t u64FileBytes) : m_hFd(hFd), m_u64FileBytes(u64FileBytes) {}
    SnapshotFileReader(const SnapshotFileReader &) = delete;
    SnapshotFileReader &operator=(const SnapshotFileReader &) = delete;

    bool readHeader(SnapshotFileHeader *pHeader, std::string *pstrError);
    // 读一条记录；返回 true 表示已写入一条（*pbHasMore 表示后面是否还有），false 表示
    // 出错（*pstrError 已填）。
    bool readRecord(uint8_t *pu8CfId, std::string *pstrKey, std::string *pstrValue,
                    bool *pbHasMore, std::string *pstrError);
    // 记录读完后核对末尾内部校验，并（若给出）比对期望的 total_sha256。
    bool finishVerify(const std::string &strExpectedTotalSha256, std::string *pstrError,
                      std::string *pstrActualTotalSha256 = nullptr);

    uint64_t recordCount() const { return m_u64RecordCount; }
    uint64_t bytesRead() const { return m_u64Offset; }

private:
    bool readExact(void *pBuffer, size_t nBytes, std::string *pstrError);
    int m_hFd;
    uint64_t m_u64FileBytes = 0;
    uint64_t m_u64Offset = 0;
    uint64_t m_u64RecordCount = 0;
    uint64_t m_u64RecordsRead = 0;
    SnapshotFileHeader m_header;
    bool m_bHeaderRead = false;
    bool m_bTrailerRead = false;
    uint8_t m_u8LastCfId = 0;
    std::string m_strLastKey;
    sp::Sha256 m_internal;
    sp::Sha256 m_total;
};

// 删除目录内未被引用的快照文件（提交描述符前崩溃只留可清理的孤儿）。被引用的
// 路径集合由调用方给出（当前描述符 + 安装标记里的描述符）。返回删除数。
uint64_t removeUnreferencedSnapshotFiles(const fs::path &pathDir,
                                         const std::vector<std::string> &vReferencedPaths);

}  // namespace engine
}  // namespace sp
