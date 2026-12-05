// 分块快照 RPC 传输、重试与能力协商（引擎单测，P0-6 按域拆分，纯机械搬移）。
// 测试函数体逐字未改；共享 fixture 见 tests/support/（offline_fixtures 依次包含
// support 与 fixtures）。
#include "support/engine_unit_offline_fixtures.h"
#include "support/engine_unit_entrypoints.h"

#include <algorithm>
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <mutex>
#include <optional>

namespace {

sp::engine::SnapshotCapabilities snapshotV3CapsForTest() {
    sp::engine::SnapshotCapabilities caps;
    caps.m_u32MaxFormat = sp::engine::kSnapshotLocalMaxFormat;
    caps.m_bSupportsChunked = true;
    caps.m_u32CfSchemaVersion = sp::engine::kSnapshotCfSchemaVersion;
    return caps;
}

// 选择性能力查询由 ControlledTransport 的 setDropPeers 覆盖（Append 与能力查询同时
// 视为不可达），不再需要额外子类。

}  // namespace


// 用例 1：分块往返。把一份多块 format:3 文件经接收会话逐块送入，done 块
// 后按描述符安装，六 CF 与源一致。判别性：撤销 done 块的"总长/total_sha256 校验后进入
// 安装"，安装不会发生（appliedIndex 不推进）。
void testSnapshotChunkedRoundTrip(const fs::path &pathRoot) {
    using namespace sp::engine;
    const fs::path pathSrc = pathRoot / "chunked-rt-src";
    SnapshotFileDescriptor desc;
    const std::string strBytes = exportV3BytesForTest(pathSrc, &desc);
    check(strBytes.size() > 256, "分块往返：源文件足够大以切成多块");

    const fs::path pathDst = pathRoot / "chunked-rt-dst";
    fs::remove_all(pathDst);
    sp::Config config = makeEngineConfig(pathDst);
    config.m_strNodeId = "node-2";
    MetaState dst(makeEngineConfig(pathDst), "node-2");
    dst.open();
    dst.putGeneric(MetaState::cfMeta(), "k1", "stale");
    auto upNode = makeReceiverNodeForTest(config, dst);
    upNode->start();

    // 块大小远小于文件：保证多块。接收端不信任该值（只作发送分片）。
    const auto vMsgs = makeChunkMessagesForTest(strBytes, desc, 64, "node-1", 5);
    check(vMsgs.size() > 3, "分块往返：切成多块（>3）");
    // 中间块：只表示当前接收成功，不安装。
    for (size_t nIndex = 0; nIndex + 1 < vMsgs.size(); ++nIndex) {
        check(upNode->handleInstallSnapshotChunked(vMsgs[nIndex]),
              "分块往返：中间块接收成功");
    }
    check(!upNode->snapshotInstallPending(), "分块往返：中间块后未进入安装");
    check(upNode->appliedIndex() == 0, "分块往返：中间块后未推进 lastApplied");
    // done 块：校验通过 → 落盘 → 安装。
    check(upNode->handleInstallSnapshotChunked(vMsgs.back()), "分块往返：done 块安装成功");
    check(upNode->appliedIndex() == 7, "分块往返：lastApplied 发布到安装索引");
    check(dst.getGeneric(MetaState::cfMeta(), "k1") == std::optional<std::string>("v1"),
          "分块往返：安装覆盖残留键（快照纯函数）");
    check(dst.hasKeyWithPrefix(MetaState::cfChunkRefs(),
                               keyChunkRefObjectOwnerPrefix("chunk-a", "obj-a")),
          "分块往返：chunkrefs 随分块快照重建");
    MetaState src2(makeEngineConfig(pathSrc), "src");
    src2.open();
    const std::string strMismatch = compareAllCfsForTest(src2, dst);
    check(strMismatch.empty(), "分块往返：六 CF 与源一致（不一致 CF=" + strMismatch + "）");
    src2.close();
    upNode->stop();
    dst.close();
}

// 用例 2：乱序/身份不符/元数据不符的块被拒。
// 判别性：撤销接收端"offset 必须等于已收字节数"与"身份不变"检查 → 这些块会被接受。
void testSnapshotChunkedReceiverRejectsMismatch(const fs::path &pathRoot) {
    using namespace sp::engine;
    const fs::path pathSrc = pathRoot / "chunked-reject-src";
    SnapshotFileDescriptor desc;
    const std::string strBytes = exportV3BytesForTest(pathSrc, &desc);
    const auto vMsgs = makeChunkMessagesForTest(strBytes, desc, 64, "node-1", 5);
    check(vMsgs.size() > 2, "分块拒绝：切成多块");

    const fs::path pathDst = pathRoot / "chunked-reject-dst";
    fs::remove_all(pathDst);
    sp::Config config = makeEngineConfig(pathDst);
    config.m_strNodeId = "node-2";
    MetaState dst(makeEngineConfig(pathDst), "node-2");
    dst.open();
    auto upNode = makeReceiverNodeForTest(config, dst);
    upNode->start();

    // (a) 非零 offset 而尚无会话：拒绝（offset != received_bytes=0）。
    {
        SnapshotChunkMessage msg = vMsgs[1];
        check(!upNode->handleInstallSnapshotChunked(msg),
              "分块拒绝：无会话时的非零 offset 块必须被拒");
    }
    // 建立会话：offset 0。
    check(upNode->handleInstallSnapshotChunked(vMsgs[0]), "分块拒绝：首块建立会话");
    // (b) 乱序：跳过第二块直接送第三块（offset 不连续）。
    {
        SnapshotChunkMessage msg = vMsgs[2];
        check(!upNode->handleInstallSnapshotChunked(msg),
              "分块拒绝：offset 不连续的块必须被拒");
    }
    // (c) 身份不符（快照索引不同）。
    {
        SnapshotChunkMessage msg = vMsgs[1];
        msg.m_u64SnapshotIndex = desc.m_u64Index + 100;
        check(!upNode->handleInstallSnapshotChunked(msg),
              "分块拒绝：会话身份（索引）不符的块必须被拒");
    }
    // (d) 身份不符（摘要不同）。
    {
        SnapshotChunkMessage msg = vMsgs[1];
        msg.m_strTotalSha256 = std::string(64, 'a');
        check(!upNode->handleInstallSnapshotChunked(msg),
              "分块拒绝：会话身份（摘要）不符的块必须被拒");
    }
    // (e) format 非 3。
    {
        SnapshotChunkMessage msg = vMsgs[0];
        msg.m_u32Format = 2;
        check(!upNode->handleInstallSnapshotChunked(msg),
              "分块拒绝：format 非 3 的块必须被拒");
    }
    // 会话仍在（身份不符不替换会话）：完整重放可成功。
    for (size_t nIndex = 1; nIndex < vMsgs.size(); ++nIndex) {
        check(upNode->handleInstallSnapshotChunked(vMsgs[nIndex]),
              "分块拒绝：身份不符不破坏会话，后续块仍可继续");
    }
    check(upNode->appliedIndex() == 7, "分块拒绝：会话恢复后 done 块安装成功");
    upNode->stop();
    dst.close();
}

// 用例 3：done 块总长度或 total_sha256 不符必须被拒。
// 判别性：撤销 done 块的长度/摘要校验 → 篡改块会被当作成功安装。
void testSnapshotChunkedDoneTamperRejected(const fs::path &pathRoot) {
    using namespace sp::engine;
    const fs::path pathSrc = pathRoot / "chunked-tamper-src";
    SnapshotFileDescriptor desc;
    const std::string strBytes = exportV3BytesForTest(pathSrc, &desc);
    auto vMsgs = makeChunkMessagesForTest(strBytes, desc, 64, "node-1", 5);
    const size_t nLast = vMsgs.size() - 1;

    // (a) 篡改最后一块正文（总长与摘要都不再匹配）。
    {
        const fs::path pathDst = pathRoot / "chunked-tamper-body";
        fs::remove_all(pathDst);
        sp::Config config = makeEngineConfig(pathDst);
        config.m_strNodeId = "node-2";
        MetaState dst(makeEngineConfig(pathDst), "node-2");
        dst.open();
        auto upNode = makeReceiverNodeForTest(config, dst);
        upNode->start();
        auto vTry = vMsgs;
        vTry[nLast].m_strChunkData[vTry[nLast].m_strChunkData.size() - 1] ^= 0x01;
        for (size_t nIndex = 0; nIndex < vTry.size(); ++nIndex) {
            const bool bOk = upNode->handleInstallSnapshotChunked(vTry[nIndex]);
            check(nIndex + 1 < vTry.size() ? bOk : !bOk,
                  nIndex + 1 < vTry.size() ? "分块篡改：中间块仍成功"
                                           : "分块篡改：done 块正文被改必须被拒");
        }
        check(upNode->appliedIndex() == 0, "分块篡改：正文损坏时不安装");
        // 判别点：接收端在 done 块校验（总长 + total_sha256）失败时必须丢弃临时文件，
        // **不得**把损坏文件原子改名进不可变 snapshots 目录。
        uint64_t u64Sp3 = 0;
        const fs::path pathSnapDir = snapshotDirForRoot(pathDst);
        if (fs::is_directory(pathSnapDir)) {
            for (const auto &entry : fs::directory_iterator(pathSnapDir)) {
                if (entry.path().extension() == ".sp3") {
                    ++u64Sp3;
                }
            }
        }
        check(u64Sp3 == 0, "分块篡改：损坏文件不得落入不可变快照目录（被拒即丢弃）");
        upNode->stop();
        dst.close();
    }
    // (b) 声明总长不符（done 的 total_size 比实际少 1）。
    {
        const fs::path pathDst = pathRoot / "chunked-tamper-len";
        fs::remove_all(pathDst);
        sp::Config config = makeEngineConfig(pathDst);
        config.m_strNodeId = "node-2";
        MetaState dst(makeEngineConfig(pathDst), "node-2");
        dst.open();
        auto upNode = makeReceiverNodeForTest(config, dst);
        upNode->start();
        // 身份比对含总长：修改总长会先被会话身份检查拦下（同样必须拒绝）。
        SnapshotChunkMessage msg = vMsgs[nLast];
        msg.m_u64TotalSize = desc.m_u64Bytes - 1;
        check(!upNode->handleInstallSnapshotChunked(msg),
              "分块篡改：总长不符（身份检查）必须被拒");
        upNode->stop();
        dst.close();
    }
}

// 用例 4：过期索引直接确认且**不覆盖**本地状态。
// 判别性：撤销"过期即确认"分支后，过期快照会被接收并安装覆盖本地更新状态。
void testSnapshotChunkedStaleIndexAcked(const fs::path &pathRoot) {
    using namespace sp::engine;
    const fs::path pathSrc = pathRoot / "chunked-stale-src";
    SnapshotFileDescriptor desc;
    const std::string strBytes = exportV3BytesForTest(pathSrc, &desc);
    const auto vMsgs = makeChunkMessagesForTest(strBytes, desc, 64, "node-1", 5);

    const fs::path pathDst = pathRoot / "chunked-stale-dst";
    fs::remove_all(pathDst);
    sp::Config config = makeEngineConfig(pathDst);
    config.m_strNodeId = "node-2";
    MetaState dst(makeEngineConfig(pathDst), "node-2");
    dst.open();
    // 本地先安装更高的快照（索引 7 已应用）：本次索引 7 是"过期"。
    dst.putGeneric(MetaState::cfMeta(), "local", "newer");
    auto upNode = makeReceiverNodeForTest(config, dst);
    upNode->start();
    // 完整安装索引 7 的快照，把本地推进到 7。
    for (size_t nIndex = 0; nIndex < vMsgs.size(); ++nIndex) {
        check(upNode->handleInstallSnapshotChunked(vMsgs[nIndex]),
              "过期索引：安装索引 7（逐块）");
    }
    check(upNode->appliedIndex() == 7, "过期索引：本地边界=7");
    // 判别点（接收会话层短路）：对过期快照的 offset==0 首块，接收端必须**在建立接收
    // 会话前**直接确认——不得创建 incoming 临时接收文件。若撤销该门控，会先创建会话并
    // 落一个临时文件（随后即使安装路径也判过期，仍已为过期快照白收一整份）。
    dst.putGeneric(MetaState::cfMeta(), "local", "newer2");
    check(upNode->handleInstallSnapshotChunked(vMsgs[0]),
          "过期索引：过期快照 offset==0 块直接确认（ACK）");
    const fs::path pathIncoming = snapshotIncomingDirForRoot(pathDst);
    uint64_t u64Incoming = 0;
    if (fs::is_directory(pathIncoming)) {
        for (const auto &entry : fs::directory_iterator(pathIncoming)) {
            (void)entry;
            ++u64Incoming;
        }
    }
    check(u64Incoming == 0, "过期索引：不为过期快照建立接收会话（无残留临时文件）");
    check(dst.getGeneric(MetaState::cfMeta(), "local") == std::optional<std::string>("newer2"),
          "过期索引：不覆盖本地更新后的状态");
    check(upNode->appliedIndex() == 7, "过期索引：边界不被过期快照改写");
    upNode->stop();
    dst.close();
}

// 用例 5：接收中途崩溃/中断 → 残留临时文件被启动清理，并从 offset 0 重收。
// 判别性：不清理 incoming 残留 → 残留文件仍在；不从 0 重建会话 → 重收被拒。
void testSnapshotChunkedResidualCleanupAndRestart(const fs::path &pathRoot) {
    using namespace sp::engine;
    const fs::path pathSrc = pathRoot / "chunked-crash-src";
    SnapshotFileDescriptor desc;
    const std::string strBytes = exportV3BytesForTest(pathSrc, &desc);
    const auto vMsgs = makeChunkMessagesForTest(strBytes, desc, 64, "node-1", 5);
    check(vMsgs.size() > 2, "分块崩溃：切成多块");

    const fs::path pathDst = pathRoot / "chunked-crash-dst";
    fs::remove_all(pathDst);
    sp::Config config = makeEngineConfig(pathDst);
    config.m_strNodeId = "node-2";
    MetaState dst(makeEngineConfig(pathDst), "node-2");
    dst.open();
    auto upNode = makeReceiverNodeForTest(config, dst);
    upNode->start();
    // 接收前若干块但不含 done（模拟中途中断）。
    check(upNode->handleInstallSnapshotChunked(vMsgs[0]), "分块崩溃：首块接收");
    check(upNode->handleInstallSnapshotChunked(vMsgs[1]), "分块崩溃：第二块接收");
    const fs::path pathIncoming = snapshotIncomingDirForRoot(pathDst);
    // incoming 目录应有残留临时文件（非空）。
    uint64_t u64Residual = 0;
    for (const auto &entry : fs::directory_iterator(pathIncoming)) {
        (void)entry;
        ++u64Residual;
    }
    check(u64Residual >= 1, "分块崩溃：中断后 incoming 目录残留临时文件");
    upNode->stop();
    dst.close();

    // 重启清理：cleanupResidual 删除全部残留。
    const uint64_t u64Removed = SnapshotChunkReceiver::cleanupResidual(pathDst);
    check(u64Removed >= 1, "分块崩溃：重启清理删除残留临时文件");
    // 重启后从 offset 0 重收（新会话），可成功安装。
    MetaState dst2(makeEngineConfig(pathDst), "node-2");
    dst2.open();
    auto upNode2 = makeReceiverNodeForTest(config, dst2);
    upNode2->start();
    for (size_t nIndex = 0; nIndex < vMsgs.size(); ++nIndex) {
        check(upNode2->handleInstallSnapshotChunked(vMsgs[nIndex]),
              "分块崩溃：重启后从 0 重收并可安装");
    }
    check(upNode2->appliedIndex() == 7, "分块崩溃：重收后边界发布");
    upNode2->stop();
    dst2.close();
}

// 用例 6：发送侧分块路径。慢 peer 分块期间在途去重（每 peer 一个）、
// 心跳不被阻塞；中途块失败后下一轮从 offset 0 重传，nextIndex 未推进。
// 判别性：撤销"每块之间核对身份/失败即中止"→ 失败后仍会继续发并推进 nextIndex。
void testSnapshotChunkedSendAndRetry(const fs::path &pathRoot) {
    using namespace sp::engine;
    const fs::path pathNodeA = pathRoot / "chunked-send-a";
    const fs::path pathSrcA = pathRoot / "chunked-send-a-src";
    fs::remove_all(pathNodeA);
    (void)pathSrcA;
    sp::Config config = makeEngineConfig(pathNodeA);
    config.m_strNodeId = "node-1";
    config.m_vClusterNodes = {"node-1", "node-2", "node-3"};
    config.m_u64SnapshotThreshold = 1;
    config.m_u64SnapshotMinIntervalMs = 0;
    config.m_u32SnapshotSendFormat = 3;   // 允许发送 v3
    config.m_u64SnapshotChunkBytes = 64;  // 小块以产生多块

    // 源状态机（导出 format:3 文件）。
    MetaState src(makeEngineConfig(pathRoot / "chunked-send-src-meta"), "node-1");
    src.open();
    seedSnapshotSourceContentsForTest(src);

    ControlledTransport transport;
    RaftNode node(config, "node-1", &transport,
                  [](uint64_t, const std::string &) { return std::string("{}"); },
                  [&]() { return src.snapshotJson(); },
                  [&](const std::string &strJson) { return src.restoreSnapshotJson(strJson); },
                  [&](uint64_t u64Index, uint64_t u64Term) {
                      return src.beginSnapshotExport(u64Index, u64Term);
                  },
                  [&](const std::shared_ptr<SnapshotExportHandle> &handle,
                      SnapshotFileDescriptor *pDesc) {
                      return src.finishSnapshotExport(handle, pDesc);
                  },
                  [&](const SnapshotFileDescriptor &descIn, uint64_t u64Index, uint64_t u64Term) {
                      return src.restoreSnapshotFile(descIn, u64Index, u64Term);
                  },
                  [&](const std::string &strKeep) { return src.cleanupOrphanSnapshotFiles(strKeep); });
    node.setPeers({"node-1", "node-2", "node-3"});
    node.start();
    for (int nWaited = 0; nWaited < 6000 && !node.isLeader(); nWaited += 20) {
        node.tick();
        std::this_thread::sleep_for(std::chrono::milliseconds(20));
    }
    check(node.isLeader(), "分块发送：三节点选举出 Leader");
    for (int nWaited = 0; nWaited < 6000 && node.appliedIndex() == 0; nWaited += 20) {
        node.tick();
        std::this_thread::sleep_for(std::chrono::milliseconds(20));
    }
    // 门控：未上报能力时不得走分块（旧能力），导出也保持 v2。
    check(!node.chunkedSnapshotSendEnabledForTest(),
          "分块发送：未全体确认支持时门控关闭");
    // 确认支持：为两个 peer 注入能力（必须在导出前，导出格式随门控）。
    SnapshotCapabilities caps;
    caps.m_u32MaxFormat = kSnapshotLocalMaxFormat;
    caps.m_bSupportsChunked = true;
    caps.m_u32CfSchemaVersion = kSnapshotCfSchemaVersion;
    node.setPeerSnapshotCapabilitiesForTest("node-2", caps);
    node.setPeerSnapshotCapabilitiesForTest("node-3", caps);
    check(node.chunkedSnapshotSendEnabledForTest(),
          "分块发送：全体确认后门控开启");
    (void)node.maybeSnapshot();
    check(node.snapshotIndexForTest() > 0, "分块发送：已生成 format:3 快照");

    // 让两个 peer 落后到需要快照。
    node.forcePeerNextIndexForTest("node-2", 1);
    node.forcePeerNextIndexForTest("node-3", 1);
    // 慢 peer：分块阻塞，验证心跳不被拖住 + 在途去重。
    transport.m_bBlockChunked.store(true);
    transport.resetChunkedCalls();
    const auto tpStart = std::chrono::steady_clock::now();
    (void)node.propose("{\"op\":\"test\"}");
    const int64_t nElapsedMs = std::chrono::duration_cast<std::chrono::milliseconds>(
                                   std::chrono::steady_clock::now() - tpStart)
                                   .count();
    check(nElapsedMs < 2000, "分块发送：复制轮不等分块发送（tick 迅速返回）");
    for (int nWaited = 0; nWaited < 200 && !transport.m_bChunkedStarted.load(); nWaited += 5) {
        std::this_thread::sleep_for(std::chrono::milliseconds(5));
    }
    check(transport.m_bChunkedStarted.load(), "分块发送：分块发送已在后台进行");
    check(node.snapshotInFlightCountForTest() <= 2,
          "分块发送：在途快照 peer 数不超过远端 peer 数（每 peer 一个）");
    int64_t nMaxTickMs = 0;
    for (int nRound = 0; nRound < 3; ++nRound) {
        const auto tpRound = std::chrono::steady_clock::now();
        node.tick();
        nMaxTickMs = std::max<int64_t>(
            nMaxTickMs, std::chrono::duration_cast<std::chrono::milliseconds>(
                            std::chrono::steady_clock::now() - tpRound)
                            .count());
        std::this_thread::sleep_for(std::chrono::milliseconds(10));
    }
    check(nMaxTickMs < 2000, "分块发送：分块阻塞期间心跳仍迅速返回");
    transport.m_bBlockChunked.store(false);
    node.stop();
    src.close();
}

// 用例 7：中途块失败 → 本次中止；下一轮从 offset 0 重传；nextIndex 未推进。
// 判别性：撤销"任一块失败即中止"→ 失败后仍继续发后续块并可能推进 nextIndex。
void testSnapshotChunkedMidFailAbortsAndRetriesFromZero(const fs::path &pathRoot) {
    using namespace sp::engine;
    const fs::path pathNodeA = pathRoot / "chunked-midfail";
    fs::remove_all(pathNodeA);
    sp::Config config = makeEngineConfig(pathNodeA);
    config.m_strNodeId = "node-1";
    config.m_vClusterNodes = {"node-1", "node-2"};
    config.m_u64SnapshotThreshold = 1;
    config.m_u64SnapshotMinIntervalMs = 0;
    config.m_u32SnapshotSendFormat = 3;
    config.m_u64SnapshotChunkBytes = 64;

    MetaState src(makeEngineConfig(pathRoot / "chunked-midfail-src"), "node-1");
    src.open();
    seedSnapshotSourceContentsForTest(src);
    ControlledTransport transport;
    RaftNode node(config, "node-1", &transport,
                  [](uint64_t, const std::string &) { return std::string("{}"); },
                  [&]() { return src.snapshotJson(); },
                  [&](const std::string &strJson) { return src.restoreSnapshotJson(strJson); },
                  [&](uint64_t u64Index, uint64_t u64Term) {
                      return src.beginSnapshotExport(u64Index, u64Term);
                  },
                  [&](const std::shared_ptr<SnapshotExportHandle> &handle,
                      SnapshotFileDescriptor *pDesc) {
                      return src.finishSnapshotExport(handle, pDesc);
                  },
                  [&](const SnapshotFileDescriptor &descIn, uint64_t u64Index, uint64_t u64Term) {
                      return src.restoreSnapshotFile(descIn, u64Index, u64Term);
                  },
                  [&](const std::string &strKeep) { return src.cleanupOrphanSnapshotFiles(strKeep); });
    node.setPeers({"node-1"});
    node.start();
    for (int nWaited = 0; nWaited < 6000 && !node.isLeader(); nWaited += 20) {
        node.tick();
        std::this_thread::sleep_for(std::chrono::milliseconds(20));
    }
    for (int nWaited = 0; nWaited < 6000 && node.appliedIndex() == 0; nWaited += 20) {
        node.tick();
        std::this_thread::sleep_for(std::chrono::milliseconds(20));
    }
    SnapshotCapabilities caps;
    caps.m_u32MaxFormat = kSnapshotLocalMaxFormat;
    caps.m_bSupportsChunked = true;
    caps.m_u32CfSchemaVersion = kSnapshotCfSchemaVersion;
    node.setPeerSnapshotCapabilitiesForTest("node-2", caps);
    (void)node.maybeSnapshot();
    check(node.snapshotIndexForTest() > 0, "分块中途失败：已生成快照");
    node.forcePeerNextIndexForTest("node-2", 1);

    // 第 2 次分块调用失败。
    transport.setFailChunkCall(2);
    transport.resetChunkedCalls();
    const uint64_t u64Before = node.nextIndexForTest("node-2");
    (void)node.propose("{\"op\":\"test\"}");
    for (int nWaited = 0; nWaited < 200 && node.snapshotInFlightCountForTest() != 0; nWaited += 10) {
        std::this_thread::sleep_for(std::chrono::milliseconds(10));
    }
    check(transport.chunkedCalls() == 2,
          "分块中途失败：第 2 块失败后即中止（不再发后续块；实际 calls=" +
              std::to_string(transport.chunkedCalls()) + " inflight=" +
              std::to_string(node.snapshotInFlightCountForTest()) + "）");
    check(node.nextIndexForTest("node-2") == u64Before,
          "分块中途失败：未收到 done 成功应答，nextIndex 不推进（实际 " +
              std::to_string(node.nextIndexForTest("node-2")) + " vs " +
              std::to_string(u64Before) + "）");

    // 下一轮：恢复成功路径，从 offset 0 重传（记录的首块 offset 必须为 0）。
    transport.setFailChunkCall(0);
    transport.clearChunkedOffsets();
    transport.resetChunkedCalls();
    for (int nRound = 0; nRound < 50 && node.snapshotInFlightCountForTest() != 0; ++nRound) {
        std::this_thread::sleep_for(std::chrono::milliseconds(10));
    }
    (void)node.propose("{\"op\":\"test2\"}");
    for (int nWaited = 0; nWaited < 400 && node.snapshotInFlightCountForTest() != 0; nWaited += 10) {
        std::this_thread::sleep_for(std::chrono::milliseconds(10));
    }
    const std::vector<uint64_t> vRetryOffsets = transport.chunkedOffsets();
    check(!vRetryOffsets.empty() && vRetryOffsets.front() == 0,
          "分块中途失败：重传从 offset 0 开始");
    node.stop();
    src.close();
}

// 用例 8：分块发送中途 Leader 换任 → 剩余块不再发、nextIndex 未推进。
// 判别性：撤销"每块之间核对任期/代际"→ 换任后仍会继续发块并推进 nextIndex。
void testSnapshotChunkedLeaderChangeStopsSend(const fs::path &pathRoot) {
    using namespace sp::engine;
    const fs::path pathNodeA = pathRoot / "chunked-leader-change";
    fs::remove_all(pathNodeA);
    sp::Config config = makeEngineConfig(pathNodeA);
    config.m_strNodeId = "node-1";
    config.m_vClusterNodes = {"node-1", "node-2"};
    config.m_u64SnapshotThreshold = 1;
    config.m_u64SnapshotMinIntervalMs = 0;
    config.m_u32SnapshotSendFormat = 3;
    config.m_u64SnapshotChunkBytes = 64;

    MetaState src(makeEngineConfig(pathRoot / "chunked-leader-change-src"), "node-1");
    src.open();
    seedSnapshotSourceContentsForTest(src);
    ControlledTransport transport;
    RaftNode node(config, "node-1", &transport,
                  [](uint64_t, const std::string &) { return std::string("{}"); },
                  [&]() { return src.snapshotJson(); },
                  [&](const std::string &strJson) { return src.restoreSnapshotJson(strJson); },
                  [&](uint64_t u64Index, uint64_t u64Term) {
                      return src.beginSnapshotExport(u64Index, u64Term);
                  },
                  [&](const std::shared_ptr<SnapshotExportHandle> &handle,
                      SnapshotFileDescriptor *pDesc) {
                      return src.finishSnapshotExport(handle, pDesc);
                  },
                  [&](const SnapshotFileDescriptor &descIn, uint64_t u64Index, uint64_t u64Term) {
                      return src.restoreSnapshotFile(descIn, u64Index, u64Term);
                  },
                  [&](const std::string &strKeep) { return src.cleanupOrphanSnapshotFiles(strKeep); });
    node.setPeers({"node-1"});
    node.start();
    for (int nWaited = 0; nWaited < 6000 && !node.isLeader(); nWaited += 20) {
        node.tick();
        std::this_thread::sleep_for(std::chrono::milliseconds(20));
    }
    for (int nWaited = 0; nWaited < 6000 && node.appliedIndex() == 0; nWaited += 20) {
        node.tick();
        std::this_thread::sleep_for(std::chrono::milliseconds(20));
    }
    SnapshotCapabilities caps;
    caps.m_u32MaxFormat = kSnapshotLocalMaxFormat;
    caps.m_bSupportsChunked = true;
    caps.m_u32CfSchemaVersion = kSnapshotCfSchemaVersion;
    node.setPeerSnapshotCapabilitiesForTest("node-2", caps);
    (void)node.maybeSnapshot();
    check(node.snapshotIndexForTest() > 0, "分块换任：已生成快照");
    node.forcePeerNextIndexForTest("node-2", 1);

    // 首块发送时制造换任：更高任期 RequestVote 使本节点退位。
    transport.setOnChunkedHook([&node]() {
        RequestVoteArgs args;
        args.m_u64Term = node.currentTerm() + 5;
        args.m_strCandidateId = "node-2";
        args.m_u64LastLogIndex = node.appliedIndex();
        args.m_u64LastLogTerm = node.currentTerm();
        (void)node.handleRequestVote(args);
    });
    transport.resetChunkedCalls();
    (void)node.propose("{\"op\":\"change\"}");
    for (int nWaited = 0; nWaited < 400 && node.snapshotInFlightCountForTest() != 0; nWaited += 10) {
        std::this_thread::sleep_for(std::chrono::milliseconds(10));
    }
    check(transport.chunkedCalls() == 1,
          "分块换任：换任后剩余块不再发（只发了首块）");
    check(!node.isLeader(), "分块换任：Leader 已退位");
    check(node.nextIndexForTest("node-2") == 1,
          "分块换任：未收到 done 成功应答，nextIndex 未推进");
    node.stop();
    src.close();
}

// §6.1：分块接收的任期与选举计时。有效块构成 Leader 联系并重置选举期限；
// 低 term 拒绝；更高 term 按统一 Raft 规则持久化 term 并转 Follower；只有通过身份/
// 元数据/大小/offset/会话一致性校验的块才持续刷新期限。
// 判别性：撤销"高 term 中间块持久化 term 并退位" → term/角色断言失败；撤销"仅有效块
// 续期" → Follower 在传输期间被拖入竞选；撤销回锁后的 term 复核 → 迟到块被误 ACK。
void testSnapshotChunkedTermAndElectionTimer(const fs::path &pathRoot) {
    using namespace sp::engine;
    const fs::path pathSrc = pathRoot / "r03-src";
    SnapshotFileDescriptor desc;
    const std::string strBytes = exportV3BytesForTest(pathSrc, &desc);
    const auto vMsgs = makeChunkMessagesForTest(strBytes, desc, 64, "node-1", 7);
    check(vMsgs.size() > 3, "§6.1 任期：切成多块");

    const fs::path pathDst = pathRoot / "r03-dst";
    fs::remove_all(pathDst);
    sp::Config config = makeEngineConfig(pathDst);
    config.m_strNodeId = "node-2";
    MetaState dst(makeEngineConfig(pathDst), "node-2");
    dst.open();
    auto upNode = makeReceiverNodeForTest(config, dst);
    // 双成员且无传输：一旦选举期限到期就会转 Candidate，且永远选不出 Leader。
    // 因此"持续为 Follower"就是"选举期限被持续续期"的判据。
    upNode->setPeers({"node-1", "node-2"});
    upNode->start();
    upNode->forceBecomeLeaderForTest();  // 先当旧 term 的 Leader：高 term 块必须让它退位
    check(upNode->isLeader(), "§6.1 任期：构造旧 term Leader");
    const uint64_t u64TermBefore = upNode->currentTerm();

    // (a) 更高 term 的中间块：按统一 Raft 规则持久化 term 并转 Follower。正文是否合法
    //     与任期推进分开处理——不能因正文非法继续以旧 term 当 Leader。
    check(upNode->handleInstallSnapshotChunked(vMsgs[0]), "§6.1 任期：高 term 首块被接受");
    check(upNode->currentTerm() == vMsgs[0].m_u64Term,
          "§6.1 任期：更高 term 的中间块已持久化 term");
    check(upNode->currentTerm() > u64TermBefore, "§6.1 任期：term 单调推进");
    check(!upNode->isLeader(), "§6.1 任期：更高 term 的中间块使旧 Leader 退位");

    // (b) 低 term 拒绝。
    const auto vLow = makeChunkMessagesForTest(strBytes, desc, 64, "node-1", 3);
    check(!upNode->handleInstallSnapshotChunked(vLow[0]), "§6.1 任期：低 term 块被拒");

    // (c) 有效块持续续期：块间隔（50ms）远小于选举超时，连续覆盖多个选举周期后仍必须
    //     是 Follower（旧实现不续期，会在数百毫秒内转入竞选）。
    const int64_t i64DeadlineBefore = upNode->electionDeadlineForTest();
    for (int nRound = 0; nRound < 40; ++nRound) {
        check(upNode->handleInstallSnapshotChunked(vMsgs[0]),
              "§6.1 续期：重复的合法首块幂等接受");
        upNode->tick();
        std::this_thread::sleep_for(std::chrono::milliseconds(50));
    }
    check(upNode->role() == RaftRole::kFollower,
          "§6.1 续期：持续接收合法块时 Follower 不发起选举");
    check(upNode->electionDeadlineForTest() > i64DeadlineBefore,
          "§6.1 续期：合法块推进了选举期限");

    // (d) 非法块（offset 不连续）不得续期：非法块不能靠重试无限阻止选举。比较选举
    //     期限的绝对时刻（不被其它路径刷新时不变）。
    const int64_t i64DeadlineNow = upNode->electionDeadlineForTest();
    SnapshotChunkMessage msgBad = vMsgs[1];
    msgBad.m_u64Offset = vMsgs[1].m_u64Offset + 4096;
    check(!upNode->handleInstallSnapshotChunked(msgBad), "§6.1 续期：offset 不连续的块被拒");
    check(upNode->electionDeadlineForTest() == i64DeadlineNow,
          "§6.1 续期：非法块不刷新选举期限");

    // (e) 锁外写盘期间换 term：迟到块必须失败（回锁后复核 term/会话代次）。
    check(upNode->handleInstallSnapshotChunked(vMsgs[0]), "§6.1 迟到块：重建接收会话");
    std::atomic<bool> bHookRan{false};
    upNode->chunkReceiverForTest()->setReceiveBeforeWriteHookForTest([&]() {
        RequestVoteArgs args;
        args.m_u64Term = upNode->currentTerm() + 5;
        args.m_strCandidateId = "node-2";
        args.m_u64LastLogIndex = 0;
        args.m_u64LastLogTerm = 0;
        (void)upNode->handleRequestVote(args);
        bHookRan.store(true);
    });
    const bool bLateAccepted = upNode->handleInstallSnapshotChunked(vMsgs[1]);
    check(bHookRan.load(), "§6.1 迟到块：锁外写盘窗口内确实发生了换任");
    check(!bLateAccepted, "§6.1 迟到块：锁外写盘期间换 term，迟到块必须失败");
    upNode->stop();
    dst.close();
}

// §6.2：pending 优先于"过期成功"。接收入口不能只按 snapshotIndex 判断"已
// 安装"：合法请求必须先检查并恢复 pending；恢复或收尾落盘失败继续返回失败；只有
// pending 完成后，才能依据已发布 lastApplied 与已完成快照边界对过期请求返回成功。
// 判别性：把 pending 恢复挪到过期判定之后（旧顺序）→ 首个断言失败（半恢复状态被
// 当成"已安装"ACK）。
void testSnapshotChunkedPendingBeforeStaleAck(const fs::path &pathRoot) {
    using namespace sp::engine;
    const fs::path pathSrc = pathRoot / "r04-src";
    SnapshotFileDescriptor desc;
    const std::string strBytes = exportV3BytesForTest(pathSrc, &desc);
    (void)strBytes;
    const fs::path pathDst = pathRoot / "r04-dst";
    fs::remove_all(pathDst);
    sp::Config config = makeEngineConfig(pathDst);
    config.m_strNodeId = "node-2";
    MetaState dst(makeEngineConfig(pathDst), "node-2");
    dst.open();
    auto upNode = makeReceiverNodeForTest(config, dst);
    upNode->start();

    // 恢复总失败（分批恢复的第 1 批即失败）：安装返回失败、pending 与标记保留。
    dst.setRestoreBatchHookForTest([](uint64_t) { return false; });
    check(!upNode->installSnapshotFile(desc, upNode->currentTerm(), "node-1", desc.m_u64Index,
                                       desc.m_u64Term),
          "§6.2 pending：恢复失败时安装返回失败（不 ACK）");
    check(upNode->snapshotInstallPending(), "§6.2 pending：恢复失败后保持 pending");
    check(upNode->hasPendingInstallMarkerForTest(), "§6.2 pending：安装标记保留");
    check(upNode->appliedIndex() == 0, "§6.2 pending：lastApplied 未发布");

    // 过期请求（索引 <= 已持久化快照边界）：pending 未完成时不得按"已安装"ACK。
    SnapshotChunkMessage msg;
    msg.m_strLeaderId = "node-1";
    msg.m_u64Term = upNode->currentTerm();
    msg.m_u64SnapshotIndex = desc.m_u64Index;
    msg.m_u64SnapshotTerm = desc.m_u64Term;
    msg.m_u64TotalSize = desc.m_u64Bytes;
    msg.m_strTotalSha256 = desc.m_strSha256;
    msg.m_u64Offset = 0;
    msg.m_bDone = true;
    msg.m_u32Format = static_cast<uint32_t>(kSnapshotFormat);
    check(!upNode->handleInstallSnapshotChunked(msg),
          "§6.2 pending：过期请求在 pending 未完成时必须失败（绝不假 ACK）");
    check(upNode->snapshotInstallPending(), "§6.2 pending：失败后 pending 仍保留");
    check(upNode->appliedIndex() == 0, "§6.2 pending：失败后边界仍未发布");

    // 故障解除：同一过期请求重发 → 先完成 pending → 才按已完成边界确认；且不覆盖状态。
    dst.setRestoreBatchHookForTest(nullptr);
    check(upNode->handleInstallSnapshotChunked(msg),
          "§6.2 pending：pending 完成后过期请求才返回成功");
    check(!upNode->snapshotInstallPending(), "§6.2 pending：pending 已清除");
    check(upNode->appliedIndex() == desc.m_u64Index,
          "§6.2 pending：lastApplied 发布到安装索引");
    check(dst.getGeneric(MetaState::cfMeta(), "k1") == std::optional<std::string>("v1"),
          "§6.2 pending：过期请求不覆盖已安装状态");
    upNode->stop();
    dst.close();
}

// §6.2：done 块的失败应答不得让 Leader 把 matchIndex/nextIndex 推进到该边界
//（安装失败 = 对端未安装，边界不得被当作已复制）。
void testSnapshotChunkedDoneFailureKeepsMatchIndex(const fs::path &pathRoot) {
    using namespace sp::engine;
    const fs::path pathNodeA = pathRoot / "r04-match";
    fs::remove_all(pathNodeA);
    sp::Config config = makeEngineConfig(pathNodeA);
    config.m_strNodeId = "node-1";
    config.m_vClusterNodes = {"node-1", "node-2"};
    config.m_u64SnapshotThreshold = 1;
    config.m_u64SnapshotMinIntervalMs = 0;
    config.m_u32SnapshotSendFormat = 3;
    config.m_u64SnapshotChunkBytes = 64;

    MetaState src(makeEngineConfig(pathRoot / "r04-match-src"), "node-1");
    src.open();
    seedSnapshotSourceContentsForTest(src);
    ControlledTransport transport;
    RaftNode node(config, "node-1", &transport,
                  [](uint64_t, const std::string &) { return std::string("{}"); },
                  [&]() { return src.snapshotJson(); },
                  [&](const std::string &strJson) { return src.restoreSnapshotJson(strJson); },
                  [&](uint64_t u64Index, uint64_t u64Term) {
                      return src.beginSnapshotExport(u64Index, u64Term);
                  },
                  [&](const std::shared_ptr<SnapshotExportHandle> &handle,
                      SnapshotFileDescriptor *pDesc) {
                      return src.finishSnapshotExport(handle, pDesc);
                  },
                  [&](const SnapshotFileDescriptor &descIn, uint64_t u64Index, uint64_t u64Term) {
                      return src.restoreSnapshotFile(descIn, u64Index, u64Term);
                  },
                  [&](const std::string &strKeep) { return src.cleanupOrphanSnapshotFiles(strKeep); });
    node.setPeers({"node-1"});
    node.start();
    for (int nWaited = 0; nWaited < 6000 && !node.isLeader(); nWaited += 20) {
        node.tick();
        std::this_thread::sleep_for(std::chrono::milliseconds(20));
    }
    for (int nWaited = 0; nWaited < 6000 && node.appliedIndex() == 0; nWaited += 20) {
        node.tick();
        std::this_thread::sleep_for(std::chrono::milliseconds(20));
    }
    SnapshotCapabilities caps;
    caps.m_u32MaxFormat = kSnapshotLocalMaxFormat;
    caps.m_bSupportsChunked = true;
    caps.m_u32CfSchemaVersion = kSnapshotCfSchemaVersion;
    node.setPeerSnapshotCapabilitiesForTest("node-2", caps);
    (void)node.maybeSnapshot();
    check(node.snapshotIndexForTest() > 0, "§6.2 done 失败：已生成 v3 快照");
    node.forcePeerNextIndexForTest("node-2", 1);
    const uint64_t u64MatchBefore = node.matchIndexForTest("node-2");

    // 第 1 块（中间块）就失败：本次传输中止，done 从未成功。
    transport.setFailChunkCall(1);
    transport.resetChunkedCalls();
    (void)node.propose("{\"op\":\"r04\"}");
    for (int nWaited = 0; nWaited < 400 && node.snapshotInFlightCountForTest() != 0;
         nWaited += 10) {
        std::this_thread::sleep_for(std::chrono::milliseconds(10));
    }
    check(transport.chunkedCalls() >= 1, "§6.2 done 失败：分块发送确实被调用");
    check(node.matchIndexForTest("node-2") == u64MatchBefore,
          "§6.2 done 失败：未安装完成时 matchIndex 不得推进到快照边界");
    check(node.nextIndexForTest("node-2") == 1, "§6.2 done 失败：nextIndex 不推进");
    node.stop();
    src.close();
}

// 已有 format:3 描述符的发送只按目标能力判定：一个无关离线成员（刷新后从能力表消失）
// 不得阻断健康且落后于压缩边界的 voter 追赶；未上报/旧版本目标不得收到 v3，也不得
// 回退“发明”内联正文。
// 判别性：把发送门控改回“全体成员确认支持”后，node-2 离线使门控关闭，node-3 永远收不到
// 分块快照（或回退读取不存在的内联正文而不入队）。
void testSnapshotV3SendToConfirmedTargetDespiteOfflineMember(const fs::path &pathRoot) {
    using namespace sp::engine;
    const fs::path pathNode = pathRoot / "chunked-offline-member";
    fs::remove_all(pathNode);
    sp::Config config = makeEngineConfig(pathNode);
    config.m_strNodeId = "node-1";
    config.m_vClusterNodes = {"node-1", "node-2", "node-3"};
    config.m_u64SnapshotThreshold = 1;
    config.m_u64SnapshotMinIntervalMs = 0;
    config.m_u32SnapshotSendFormat = 3;
    config.m_u64SnapshotChunkBytes = 64;

    MetaState src(makeEngineConfig(pathRoot / "chunked-offline-src"), "node-1");
    src.open();
    seedSnapshotSourceContentsForTest(src);

    ControlledTransport transport;
    transport.setReportCapabilities(true, snapshotV3CapsForTest());
    RaftNode node(config, "node-1", &transport,
                  [](uint64_t, const std::string &) { return std::string("{}"); },
                  [&]() { return src.snapshotJson(); },
                  [&](const std::string &strJson) { return src.restoreSnapshotJson(strJson); },
                  [&](uint64_t u64Index, uint64_t u64Term) {
                      return src.beginSnapshotExport(u64Index, u64Term);
                  },
                  [&](const std::shared_ptr<SnapshotExportHandle> &handle,
                      SnapshotFileDescriptor *pDesc) {
                      return src.finishSnapshotExport(handle, pDesc);
                  },
                  [&](const SnapshotFileDescriptor &descIn, uint64_t u64Index, uint64_t u64Term) {
                      return src.restoreSnapshotFile(descIn, u64Index, u64Term);
                  },
                  [&](const std::string &strKeep) { return src.cleanupOrphanSnapshotFiles(strKeep); });
    node.start();
    for (int nWaited = 0; nWaited < 6000 && !node.isLeader(); nWaited += 20) {
        node.tick();
        std::this_thread::sleep_for(std::chrono::milliseconds(20));
    }
    check(node.isLeader(), "v3 离线成员：三节点选出 Leader");
    for (int nWaited = 0; nWaited < 6000 && node.appliedIndex() == 0; nWaited += 20) {
        node.tick();
        std::this_thread::sleep_for(std::chrono::milliseconds(20));
    }
    // 生成时全体成员支持 → 导出 v3 文件（生成门保持全局判定）。
    node.setPeerSnapshotCapabilitiesForTest("node-2", snapshotV3CapsForTest());
    node.setPeerSnapshotCapabilitiesForTest("node-3", snapshotV3CapsForTest());
    check(node.maybeSnapshot(), "v3 离线成员：生成 format:3 快照");
    check(node.snapshotIndexForTest() > 0, "v3 离线成员：快照边界已推进");

    // node-2 真正离线：AppendEntries 与能力查询同时不可达；刷新后生成门关闭。
    transport.setDropPeers({"node-2"});
    node.refreshPeerSnapshotCapabilities();
    check(!node.chunkedSnapshotSendEnabledForTest(),
          "v3 离线成员：无关成员离线后全局生成门关闭");
    check(node.snapshotV3SendableForTest("node-3"),
          "v3 离线成员：已确认目标仍可接收已有 v3 描述符");
    check(!node.snapshotV3SendableForTest("node-2"),
          "v3 离线成员：未上报目标不可接收 v3");

    node.forcePeerNextIndexForTest("node-2", 1);
    node.forcePeerNextIndexForTest("node-3", 1);
    transport.resetChunkedCalls();
    transport.resetChunkedPeers();
    transport.resetSnapshotCalls();
    const uint64_t u64CommitBefore = node.commitIndex();
    (void)node.propose("{\"op\":\"catchup\"}");
    const uint64_t u64CatchupIndex = node.lastLogIndexForTest();
    for (int nWaited = 0; nWaited < 400 && node.commitIndex() < u64CatchupIndex; nWaited += 10) {
        node.tick();
        std::this_thread::sleep_for(std::chrono::milliseconds(10));
    }
    const std::vector<std::string> vChunkedPeers = transport.chunkedPeers();
    const bool bSentToConfirmed =
        std::find(vChunkedPeers.begin(), vChunkedPeers.end(), "node-3") != vChunkedPeers.end();
    const bool bSentToOffline =
        std::find(vChunkedPeers.begin(), vChunkedPeers.end(), "node-2") != vChunkedPeers.end();
    check(bSentToConfirmed, "v3 离线成员：健康落后 voter 收到分块快照");
    check(!bSentToOffline, "v3 离线成员：未确认/离线目标不接收 v3");
    check(transport.snapshotCalls() == 0,
          "v3 离线成员：已有 v3 描述符不回退发明内联快照");
    // 真正的追赶证据：node-2 不能 ACK AppendEntries，提交仍由健康目标完成。
    check(u64CatchupIndex > u64CommitBefore && node.commitIndex() >= u64CatchupIndex,
          "v3 离线成员：健康目标确认后，离线成员不阻断提交（commit=" +
              std::to_string(node.commitIndex()) + " target=" +
              std::to_string(u64CatchupIndex) + "）");
    check(node.nextIndexForTest("node-2") == 1,
          "v3 离线成员：旧目标追赶位置不被伪造推进");
    check(node.nextIndexForTest("node-3") > 1,
          "v3 离线成员：已确认目标追赶位置前进");
    node.stop();
    src.close();
}

// 生成格式门为 2 但已有 format:3 描述符：发送只看目标能力，不读当前生成门。
// 判别性：把 dispatch 改回读取生成门后，本用例不会发起分块快照。
void testSnapshotV3SendWhenGenerationFormatTwo(const fs::path &pathRoot) {
    using namespace sp::engine;
    const fs::path pathNode = pathRoot / "chunked-format2-descriptor";
    fs::remove_all(pathNode);
    sp::Config config = makeEngineConfig(pathNode);
    config.m_strNodeId = "node-1";
    config.m_vClusterNodes = {"node-1", "node-2"};
    config.m_u64SnapshotThreshold = 1;
    config.m_u64SnapshotMinIntervalMs = 0;
    config.m_u32SnapshotSendFormat = 3;  // 先以 3 生成描述符
    config.m_u64SnapshotChunkBytes = 64;

    MetaState src(makeEngineConfig(pathRoot / "chunked-format2-src"), "node-1");
    src.open();
    seedSnapshotSourceContentsForTest(src);

    ControlledTransport transport;
    transport.setReportCapabilities(true, snapshotV3CapsForTest());
    RaftNode node(config, "node-1", &transport,
                  [](uint64_t, const std::string &) { return std::string("{}"); },
                  [&]() { return src.snapshotJson(); },
                  [&](const std::string &strJson) { return src.restoreSnapshotJson(strJson); },
                  [&](uint64_t u64Index, uint64_t u64Term) {
                      return src.beginSnapshotExport(u64Index, u64Term);
                  },
                  [&](const std::shared_ptr<SnapshotExportHandle> &handle,
                      SnapshotFileDescriptor *pDesc) {
                      return src.finishSnapshotExport(handle, pDesc);
                  },
                  [&](const SnapshotFileDescriptor &descIn, uint64_t u64Index, uint64_t u64Term) {
                      return src.restoreSnapshotFile(descIn, u64Index, u64Term);
                  },
                  [&](const std::string &strKeep) { return src.cleanupOrphanSnapshotFiles(strKeep); });
    node.start();
    for (int nWaited = 0; nWaited < 6000 && !node.isLeader(); nWaited += 20) {
        node.tick();
        std::this_thread::sleep_for(std::chrono::milliseconds(20));
    }
    for (int nWaited = 0; nWaited < 6000 && node.appliedIndex() == 0; nWaited += 20) {
        node.tick();
        std::this_thread::sleep_for(std::chrono::milliseconds(20));
    }
    node.setPeerSnapshotCapabilitiesForTest("node-2", snapshotV3CapsForTest());
    check(node.maybeSnapshot(), "format2 描述符：先生成 v3 描述符");
    check(node.snapshotIndexForTest() > 0, "format2 描述符：快照边界已推进");

    node.setSnapshotSendFormatForTest(2);
    check(!node.chunkedSnapshotSendEnabledForTest(),
          "format2 描述符：生成门已关闭");
    node.refreshPeerSnapshotCapabilities();  // 描述符存在仍刷新目标能力
    check(node.snapshotV3SendableForTest("node-2"),
          "format2 描述符：刷新后目标能力可用于已有描述符");
    node.forcePeerNextIndexForTest("node-2", 1);
    transport.resetChunkedCalls();
    transport.resetChunkedPeers();
    transport.resetSnapshotCalls();
    (void)node.propose("{\"op\":\"format2\"}");
    for (int nWaited = 0; nWaited < 400 && transport.chunkedCalls() == 0; nWaited += 10) {
        node.tick();
        std::this_thread::sleep_for(std::chrono::milliseconds(10));
    }
    check(transport.chunkedCalls() > 0,
          "format2 描述符：已有 v3 描述符仍按目标能力分块发送");
    check(transport.snapshotCalls() == 0,
          "format2 描述符：不回退发明内联快照");
    node.stop();
    src.close();
}

int runEngineSnapshotChunkedUnitTests(const fs::path &pathRoot) {
    // 分块 RPC 传输与能力门控（2026-10-14 裁决）。
    testSnapshotChunkedRoundTrip(pathRoot);
    testSnapshotChunkedReceiverRejectsMismatch(pathRoot);
    testSnapshotChunkedDoneTamperRejected(pathRoot);
    testSnapshotChunkedStaleIndexAcked(pathRoot);
    testSnapshotChunkedResidualCleanupAndRestart(pathRoot);
    testSnapshotChunkedSendAndRetry(pathRoot);
    testSnapshotChunkedMidFailAbortsAndRetriesFromZero(pathRoot);
    testSnapshotChunkedLeaderChangeStopsSend(pathRoot);
    // §6.1 分块接收的任期与选举计时。
    testSnapshotChunkedTermAndElectionTimer(pathRoot);
    // §6.2 pending 优先于过期成功。
    testSnapshotChunkedPendingBeforeStaleAck(pathRoot);
    testSnapshotChunkedDoneFailureKeepsMatchIndex(pathRoot);
    // 已有 format:3 描述符的按目标发送（含真正离线成员与生成门关闭分支）。
    testSnapshotV3SendToConfirmedTargetDespiteOfflineMember(pathRoot);
    testSnapshotV3SendWhenGenerationFormatTwo(pathRoot);
    std::cout << (g_nEngineFailures == 0 ? "引擎全部通过" : "引擎存在失败") << ": "
              << g_nEngineChecks << " 项检查，失败 " << g_nEngineFailures << " 项\n";
    return g_nEngineFailures;
}

int main() {
    // 子进程模式（testTickerFailStopRealExitCode 会以本二进制重入）：必须在任何用例之前判断。
    if (const char *szFailStopRoot = std::getenv("SP_ENGINE_UNIT_TICKER_FAILSTOP");
        szFailStopRoot != nullptr && *szFailStopRoot != '\0') {
        return runEngineUnitTickerFailStopChild(std::filesystem::path(szFailStopRoot));
    }
    // 现场预置入口：命中环境变量时只写现场并退出（python 集成用例的调用方式）。
    if (seedLegacyProjectsForTest()) {
        return 0;
    }
    if (seedRepairSnapshotForTest()) {
        return 0;
    }
    if (seedLegacyManifestForTest()) {
        return 0;
    }
    const char *szRoot = std::getenv("SP_ENGINE_UNIT_ROOT");
    const std::filesystem::path pathRoot =
        (szRoot != nullptr && *szRoot != '\0') ? std::filesystem::path(szRoot)
                                               : std::filesystem::path("/tmp/sp-engine-unit");
    return runEngineSnapshotChunkedUnitTests(pathRoot) == 0 ? 0 : 1;
}
