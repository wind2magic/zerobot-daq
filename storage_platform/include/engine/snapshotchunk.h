#pragma once

/**
 * @file snapshotchunk.h
 * @brief 分块快照传输：接收会话与收发共用的消息结构。
 *
 * 旧路径一次 `InstallSnapshot` 发送整份快照，收发上限均为 257 MiB，原始元数据约 187 MiB
 * 就可能触顶，落后节点反复重发且追不上。本模块承载独立 `InstallSnapshotChunked` 的接收
 * 会话与发送端共用的消息结构。
 *
 * 协议要点：
 *   - 每块独立 RPC；发送端逐块读取同一代不可变快照文件（offset 到 offset + len）。
 *   - 接收端按 leader + 任期 + 索引 + 摘要标识唯一在途会话，要求后续块身份不变且
 *     `offset == received_bytes`；中途块的 success 只表示当前接收成功，不跨重启。
 *   - `done` 块校验总长度与 total_sha256、fsync 临时文件、原子改名并 fsync 目录后，才由
 *     调用方（RaftNode）走不可变文件安装路径。
 *   - 接收文件与校验状态有大小、时长、数量上限，避免无限占盘。
 *   - 启动时清理没有安装标记引用的残留临时文件（incoming 目录整体清理）。
 *
 * 能力协商与命令版本 `cv` 无关：cv 只表示命令集，不能代替快照协议、文件格式或第六 CF 的
 * 能力。因此用 `SnapshotCapabilities` 单独上报三项。
 */

#include <atomic>
#include <cstdint>
#include <filesystem>
#include <functional>
#include <memory>
#include <mutex>
#include <string>
#include <utility>

#include "common/fsutil.h"
#include "engine/snapshotfile.h"

namespace sp {
namespace engine {

// 接收端硬上限（§5.6.2）：块大小上限 2 MiB，与发送侧 SNAPSHOT_CHUNK_BYTES 的范围上界
// 一致。接收端不信任对端配置，超过即拒（避免对端用小配置绕过或畸形放大）。
inline constexpr uint64_t kSnapshotChunkBytesMax = 2ULL << 20;
// 单会话最长空闲时长（毫秒）：超过则在下一块到达时丢弃并从头重收，避免半途而废的
// 会话长期占用临时文件与磁盘。5 分钟远大于 2 MiB 块在正常链路上的到达间隔。
inline constexpr int64_t kSnapshotChunkIdleTimeoutMs = 300000;

// 本二进制支持的最高快照格式/CF schema 版本（能力上报用）：format:3 与固定六 CF。
inline constexpr uint32_t kSnapshotLocalMaxFormat = 3;
inline constexpr uint32_t kSnapshotCfSchemaVersion = 6;

// 成员快照能力：成员能力响应分别上报最大快照格式、是否支持新 RPC、
// CF schema 版本。未上报（全 0/false）按旧能力处理：发送端继续用旧格式与旧方法。
struct SnapshotCapabilities {
    uint32_t m_u32MaxFormat = 0;        // 支持读取/接收的最高本地快照格式（3 = format:3）
    bool m_bSupportsChunked = false;    // 是否实现 InstallSnapshotChunked
    uint32_t m_u32CfSchemaVersion = 0;  // CF schema 版本（含第六 CF chunkrefs 时 >= 6）

    // 是否达到"可接收 format:3 分块快照"的能力门槛。
    bool supportsFormat3Chunked() const {
        return m_u32MaxFormat >= kSnapshotLocalMaxFormat && m_bSupportsChunked &&
               m_u32CfSchemaVersion >= kSnapshotCfSchemaVersion;
    }
};

// 分块快照请求/应答的消息载荷（发送端填写、接收端解析；与 proto 一一对应）。
struct SnapshotChunkMessage {
    std::string m_strLeaderId;
    uint64_t m_u64Term = 0;
    uint64_t m_u64SnapshotIndex = 0;
    uint64_t m_u64SnapshotTerm = 0;
    uint64_t m_u64TotalSize = 0;
    std::string m_strTotalSha256;  // 对整个快照文件（含末尾校验）计算的摘要
    uint64_t m_u64Offset = 0;
    bool m_bDone = false;
    std::string m_strChunkData;
    uint32_t m_u32Format = 0;  // 固定为 kSnapshotFormat（3）
    // 快照携带的已提交成员配置（JSON）；空 = 旧快照。
    std::string m_strConfJson;
};

// 单块接收结果。m_bInstallReady 仅在 done 块完整接收并校验通过时为 true，且携带
// 已原子改名到不可变路径的描述符；调用方据此进入安装。
struct SnapshotChunkOutcome {
    bool m_bAccepted = false;
    bool m_bInstallReady = false;
    // 本块是否新建了接收会话（offset==0 的合法块，含替换旧会话）：会话代次随之 +1。
    // RaftNode 用它把"本次接收"精确对应到一个会话代次（两阶段复核）。
    bool m_bSessionStarted = false;
    SnapshotFileDescriptor m_desc;
    std::string m_strError;
};

// 分块接收的中间临时目录：<root>/snapshots/incoming。与不可变快照目录分离，启动时
// 整体清理（里面的文件从不被安装标记引用）。
fs::path snapshotIncomingDirForRoot(const fs::path &pathRoot);

/**
 * @brief 分块接收端的会话状态机。
 *
 * - 同一实例只维护一个在途会话（§5.6.2）：新身份的 `offset==0` 块替换旧会话；身份不符
 *   或 offset 不连续的非零块一律拒绝。
 * - 所有公开方法内部串行化（接收可能被 gRPC 服务端并发调用）。
 */
class SnapshotChunkReceiver {
public:
    explicit SnapshotChunkReceiver(fs::path pathRoot);

    /**
     * @brief 接收一块。
     * @param msg 对端的块消息；身份与 offset 必须与在途会话一致。
     * @return 结果；`m_bAccepted=false` 表示本次拒绝（身份不符、offset 不连续、超限或校验
     *         失败），调用方应回报失败让 Leader 从 offset 0 重发。
     */
    SnapshotChunkOutcome receive(const SnapshotChunkMessage &msg);

    // 丢弃在途会话与临时文件（Leader 变更、过期索引、安装完成后调用）。
    void reset();

    /**
     * @brief 启动清理：删除 incoming 目录内全部残留临时文件。
     * @return 清理数。崩溃或中断后的半份接收文件由本方法清除，下一次传输从 offset 0 重收。
     */
    static uint64_t cleanupResidual(const fs::path &pathRoot);

    uint64_t receivedBytesForTest() const { return m_u64ReceivedBytes.load(); }
    bool hasSessionForTest() const;
    // 会话代次：每次新建会话单调递增。调用方在锁外 IO 前后各取一次，
    // 用它复核"本次确认对应的是发起时那个会话"，而不是被并发块替换后的新会话。
    uint64_t sessionEpoch() const;
    // 测试缝（"锁外写盘期间换 term，迟到块失败"）：在接收本块的写盘之前
    // 调用一次。回调在接收器内部锁下执行，因此只能按 receiver→raft 的方向取 Raft
    // 锁（接收器锁不得与 Raft 锁形成锁序环）。生产为空。
    void setReceiveBeforeWriteHookForTest(std::function<void()> fnHook);

private:
    // P4 2B2d 栅栏专用：与公开 receive 共用同一状态机，但 done 块发布到**每次完成收据
    // 独立**的本地 `snapshots/activation-chunk-<随机>.sp3` 路径（不覆盖 legacy/stage/export
    // 命名），并在单把接收器锁下显式拒绝已存在目标/符号链接。仅 RaftNode 的私有栅栏路径调用，
    // 无生产选择器；默认公开 receive 路径与命名不变。
    friend class RaftNode;
    SnapshotChunkOutcome receiveFenced(const SnapshotChunkMessage &msg);
    SnapshotChunkOutcome receiveImpl(const SnapshotChunkMessage &msg, bool bUniqueFinalPath);
    void closeSessionLocked();
    int64_t nowMs() const;

    fs::path m_pathRoot;
    mutable std::mutex m_mtx;
    bool m_bActive = false;
    // 会话身份（§5.6.2）：这些字段在一次会话内必须保持不变。
    std::string m_strLeaderId;
    uint64_t m_u64Term = 0;
    uint64_t m_u64SnapshotIndex = 0;
    uint64_t m_u64SnapshotTerm = 0;
    uint64_t m_u64TotalSize = 0;
    std::string m_strTotalSha256;
    // 会话内保持不变的成员配置。
    std::string m_strConfJson;
    int64_t m_i64LastActivityMs = 0;
    std::unique_ptr<sp::TempFile> m_upTemp;
    // 会话内的增量 SHA-256（对已接收的全部文件字节），done 时与 total_sha256 比对。
    std::unique_ptr<sp::Sha256> m_upHasher;
    // 测试只读：包在原子里避免与 receive 的锁交叉（写入仍在 m_mtx 下）。
    std::atomic<uint64_t> m_u64ReceivedBytes{0};
    // 会话代次（§6.1）：只在 m_mtx 下递增。
    uint64_t m_u64SessionEpoch = 0;
    // 测试缝：写盘之前的回调（生产为空）。
    std::function<void()> m_fnBeforeWriteHook;
};

}  // namespace engine
}  // namespace sp
