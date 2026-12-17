// 引擎基础层：键编码、放置、ChunkStore、MetaState、RaftLog、限流（引擎单测，P0-6 按域拆分，纯机械搬移）。
// 测试函数体逐字未改；共享 fixture 见 tests/support/（offline_fixtures 依次包含
// support 与 fixtures）。
#include "support/engine_unit_offline_fixtures.h"
#include "support/engine_unit_entrypoints.h"
#include "engine/placement_auto.h"
#include <limits>


void testKeyCodec() {
    using namespace sp::engine;
    // 大端编码保证字典序 == 数值序（前缀扫描按序号/版本升序）。
    check(encodeUint32(1) < encodeUint32(2), "uint32 大端序保序");
    check(encodeUint32(255) < encodeUint32(256), "uint32 跨字节边界保序");
    check(encodeUint64(1) < encodeUint64(2), "uint64 大端序保序");
    check(encodeUint64(0xFFFFFFFFULL) < encodeUint64(0x100000000ULL),
          "uint64 跨 32 位边界保序");

    // 解码往返。
    check(decodeUint32(encodeUint32(0xDEADBEEF)) == 0xDEADBEEF, "uint32 解码往返");
    check(decodeUint64(encodeUint64(0x0123456789ABCDEFULL)) == 0x0123456789ABCDEFULL,
          "uint64 解码往返");
    check(!decodeUint32("ab").has_value(), "不足 4 字节拒绝解码");
    check(!decodeUint64("abc").has_value(), "不足 8 字节拒绝解码");

    // 变长段长度前缀：幂等键含 '/' 不得造成跨命名空间碰撞。
    const std::string strKeyA = keyIdempotency("t1", "a/b");
    const std::string strKeyB = keyIdempotency("t1", "a");
    check(strKeyA != strKeyB, "幂等键含分隔符不碰撞");
    check(strKeyA.rfind(keyIdempotencyPrefix("t1"), 0) == 0,
          "幂等键归属正确前缀（可按租户扫描）");
    // 不同租户前缀不互相包含（避免 A 的前缀命中 B 的记录）。
    check(keyIdempotencyPrefix("t1") != keyIdempotencyPrefix("t10"),
          "租户前缀不互相包含");

    // 命名空间前缀互不重叠。
    check(keyObject("x").rfind(kPrefixObject, 0) == 0, "object 键前缀");
    check(keyChunk("x").rfind(kPrefixChunk, 0) == 0, "chunk 键前缀");
    check(keyObjectChunkPrefix("x").rfind(kPrefixObject, 0) == 0, "对象块前缀");

    // 对象块键按序号升序。
    check(keyObjectChunk("obj", 1) < keyObjectChunk("obj", 2), "对象块键按序号升序");
    check(keyObjectChunk("obj", 9) < keyObjectChunk("obj", 10), "块序号 9 < 10（非字典序陷阱）");
    check(keyPackageVersion("pkg", 9) < keyPackageVersion("pkg", 10), "版本号 9 < 10");
}

void testPlacement() {
    using namespace sp::engine;
    Placement placement;
    check(placement.pgForObject("obj-1") < kPlacementGroupCount, "PG 序号在范围内");

    // 同一对象映射稳定（不依赖调用顺序）。
    Placement placement2;
    placement2.setNodes({"n3", "n1", "n2"});
    Placement placement3;
    placement3.setNodes({"n1", "n2", "n3"});
    check(placement2.pgForObject("obj-9") == placement3.pgForObject("obj-9"),
          "节点输入顺序不影响 PG 归属");

    // 三节点：副本数固定 3 且互不相同。
    placement.setNodes({"n1", "n2", "n3"});
    const PlacementGroup group = placement.groupForPg(7);
    check(group.m_vReplicaNodes.size() == 3, "三节点时副本数为 3");
    check(std::set<std::string>(group.m_vReplicaNodes.begin(), group.m_vReplicaNodes.end())
                  .size() == 3,
          "副本节点互不相同");

    // 同一 PG 的副本列表稳定（§2 固定三副本）。
    check(placement.groupForPg(7).m_vReplicaNodes == group.m_vReplicaNodes,
          "同一 PG 副本列表稳定");

    // 节点数少于副本数时返回全部节点（不虚构副本）。
    Placement placementOne;
    placementOne.setNodes({"only"});
    check(placementOne.groupForPg(1).m_vReplicaNodes.size() == 1, "单节点时副本数为 1");

    // 修复候选：排除已有副本，按 attempt 轮换。
    const std::vector<std::string> vHealthy = {"n1", "n2", "n3", "n4"};
    const std::vector<std::string> vPick =
        placement.pickReplacementNodes(group, vHealthy, 3, 0);
    for (const std::string &strNode : vPick) {
        check(std::find(group.m_vReplicaNodes.begin(), group.m_vReplicaNodes.end(), strNode) ==
                  group.m_vReplicaNodes.end(),
              "修复候选不含已有副本");
    }

    // 分布均匀性粗检：大量对象的 PG 应分散（不应全落同一 PG）。
    std::set<uint32_t> setPgs;
    for (int nIndex = 0; nIndex < 200; ++nIndex) {
        setPgs.insert(placement.pgForObject("object-" + std::to_string(nIndex)));
    }
    check(setPgs.size() > 100, "对象在 PG 上分散分布");
}

void testChunkStore(const fs::path &pathRoot) {
    using namespace sp::engine;
    const fs::path pathData = pathRoot / "chunkstore-test";
    // 每次从干净数据根开始：本用例断言"保留期内的 trash 不被回收"，复用上一次运行
    // 留下的 trash（同一个 ctest 根会被多次运行命中）会在超过保留期后把断言变成假失败。
    fs::remove_all(pathData);
    ChunkStore store(makeEngineConfig(pathData));
    store.prepare();

    const std::string strData = "hello-chunk-data-0123456789";
    const std::string strChunkId = sp::sha256Hex(strData);
    check(!store.hasChunk(strChunkId), "写入前块不存在");

    const ChunkIoResult resWrite =
        store.writeChunk("req-1", strChunkId, strData.data(), strData.size());
    check(resWrite.m_bOk, "写块成功");
    check(store.hasChunk(strChunkId), "写入后块存在");
    check(store.chunkLength(strChunkId) == strData.size(), "块长度正确");
    check(store.stagingFileCount() == 0, "写入完成后 staging 无残留");

    // 校验：内容与内容寻址 ID 一致才算完好（§4 scrubber）。
    check(store.verifyChunk(strChunkId), "完好块校验通过");
    check(!store.verifyChunk("0123456789abcdef"), "不存在块校验失败");

    // 幂等：重复写同 chunk_id 短路成功。
    check(store.writeChunk("req-2", strChunkId, strData.data(), strData.size()).m_bOk,
          "重复写同块幂等成功");

    // 损坏检测 + 强制覆盖修复：把文件改坏后 verify 必须失败，overwriteChunk
    // 用正确内容重建后 verify 恢复（修复路径依赖这一点，否则损坏副本会被
    // 幂等短路当成"已落盘"而永远修不好）。
    {
        std::ofstream out(store.chunkPath(strChunkId), std::ios::binary | std::ios::trunc);
        out << "corrupted-content";
    }
    check(!store.verifyChunk(strChunkId), "被改坏的块校验失败");
    check(store.overwriteChunk("req-fix", strChunkId, strData.data(), strData.size()).m_bOk,
          "强制覆盖修复块成功");
    check(store.verifyChunk(strChunkId), "修复后块校验恢复");

    // 幂等短路不得信任"已存在"：文件被改坏后，普通 writeChunk 必须检出摘要
    // 不符并用新内容重建，而不是把损坏副本当已落盘返回成功。
    {
        std::ofstream out(store.chunkPath(strChunkId), std::ios::binary | std::ios::trunc);
        out << "corrupted-again";
    }
    check(store.writeChunk("req-3", strChunkId, strData.data(), strData.size()).m_bOk,
          "对已损坏文件写块返回成功");
    check(store.verifyChunk(strChunkId), "写块自动重建损坏副本");

    // 路径穿越防护：非 64 位小写十六进制的 chunk_id 一律拒绝，绝不拼进路径。
    check(!store.hasChunk("../etc/passwd"), "非法 chunk_id 视为不存在");
    check(!store.writeChunk("req-x", "../escape", strData.data(), strData.size()).m_bOk,
          "非法 chunk_id 写块被拒绝");
    check(!store.verifyChunk("ABCDEF0123456789"), "大写/短 chunk_id 校验失败");
    // staging 请求 ID 同样不得携带路径分隔符或 ".."（用一个尚未落盘的块，
    // 确保走到 overwriteChunk 的落盘路径而不是幂等短路）。
    const std::string strOther = "another-chunk-payload";
    const std::string strOtherId = sp::sha256Hex(strOther);
    check(!store.writeChunk("../evil", strOtherId, strOther.data(), strOther.size()).m_bOk,
          "非法 staging 请求 ID 被拒绝");

    // 按范围读。
    std::string strOut;
    check(store.readChunk(strChunkId, 6, 5, strOut).m_bOk, "范围读取成功");
    check(strOut == "chunk", "范围读取内容正确: " + strOut);

    // 越界读取按损坏处理（不返回截断数据）。
    std::string strBad;
    check(!store.readChunk(strChunkId, strData.size() - 2, 10, strBad).m_bOk,
          "越界读取被拒绝");
    // 不存在的块。
    check(!store.readChunk("nonexistent", 0, 1, strOut).m_bOk, "读取不存在块失败");

    // 删除入 trash（可回收），删除后不可读。
    check(store.deleteChunk(strChunkId, 1).m_bOk, "删除块成功");
    check(!store.hasChunk(strChunkId), "删除后块消失");
    check(!store.readChunk(strChunkId, 0, 1, strOut).m_bOk, "删除后不可读");
    check(store.deleteChunk(strChunkId, 1).m_bOk, "重复删除幂等");

    // trash 保留期内的分代不得被回收。
    check(store.reclaimTrash(3600) == 0, "保留期内的 trash 不被回收");
}

// store-design §11「副本落盘与旧代际删除的竞态窗口」的存储层契约：代际必须与实际
// 文件绑定（侧车标记），删除时按"标记 > 待回收代际则拒绝"判定，且标记只增不减。
void testChunkStoreGenerationTag(const fs::path &pathRoot) {
    using namespace sp::engine;
    fs::remove_all(pathRoot / "chunk-tag");
    sp::Config config = makeEngineConfig(pathRoot / "chunk-tag");
    ChunkStore store(config);
    store.prepare();

    const std::string strData = "tagged-chunk-body";
    const std::string strChunkId = sp::sha256Hex(strData);
    // 带代际 5 写入 → 标记应存在且等于 5。
    check(store.writeChunk("req-tag", strChunkId, strData.data(), strData.size(), 5).m_bOk,
          "带代际写入成功");
    const auto optTag = store.readChunkTag(strChunkId);
    check(optTag.has_value() && *optTag == 5, "代际标记已与实际文件绑定");
    check(fs::exists(store.chunkTagPath(strChunkId)), "标记文件与块文件同目录");

    // 旧代际删除必须被拒绝，且文件与标记都不动（这正是的误删场景）。
    const ChunkIoResult resStale = store.deleteChunk(strChunkId, 4);
    check(!resStale.m_bOk, "旧代际删除被拒绝");
    check(store.hasChunk(strChunkId), "被拒后文件仍在");
    check(store.readChunkTag(strChunkId).value_or(0) == 5, "被拒后标记仍在");

    // 同代际删除照常执行，且标记随文件一起离开原位。
    check(store.deleteChunk(strChunkId, 5).m_bOk, "同代际删除成功");
    check(!store.hasChunk(strChunkId), "删除后文件消失");
    check(!store.readChunkTag(strChunkId).has_value(), "删除后标记一并清除");

    // 标记只增不减：先 3 后 7 → 7；再写 4（更小的预约）→ 写入被拒、标记仍 7
    //（§11 的过期预约防线：报告 durable 会让迟到的旧代际删除误删这份更新副本）。
    check(store.writeChunk("req-tag-2", strChunkId, strData.data(), strData.size(), 3).m_bOk,
          "重新写入（代际 3）");
    check(store.readChunkTag(strChunkId).value_or(0) == 3, "标记为 3");
    check(store.writeChunk("req-tag-3", strChunkId, strData.data(), strData.size(), 7).m_bOk,
          "同内容再写入（代际 7）");
    check(store.readChunkTag(strChunkId).value_or(0) == 7, "标记前进到 7");
    // 过期预约（代际 4 < 文件标记 7）：幂等短路不再返回成功，而是拒绝并要求重新分配。
    const ChunkIoResult resStaleGen =
        store.writeChunk("req-tag-4", strChunkId, strData.data(), strData.size(), 4);
    check(!resStaleGen.m_bOk, "过期预约（代际 4 < 标记 7）写入被拒");
    check(resStaleGen.m_strError.find("预约已过期") != std::string::npos,
          "过期预约返回可定位原因");
    check(store.readChunkTag(strChunkId).value_or(0) == 7,
          "更小的代际不得把标记拉回（否则旧代际删除会误删）");

    // 无标记（未分配代际的历史写入）保持向后兼容：按历史行为删除。
    const std::string strLegacy = sp::sha256Hex("legacy-body");
    check(store.writeChunk("req-legacy", strLegacy, "legacy-body", 11).m_bOk, "无代际写入成功");
    check(!store.readChunkTag(strLegacy).has_value(), "无代际写入不产生标记");
    check(store.deleteChunk(strLegacy, 0).m_bOk, "无标记文件按历史行为删除");
}

// store-design §11：写路径的"存在性 + 内容校验 + 代际标记"与删除路径的"核对代际 +
// 移入 trash"必须处于同一临界区。此前 writeChunk 在锁外做 fileExists/verifyChunk、
// 只把 putChunkTag 放进锁内，于是并发的旧代际删除可在两步之间把文件移入 trash，写
// 线程随后只更新标记就返回 durable，而文件已不在原位——违反 §11「在途的旧代际删除
// 不得删除更新的副本」。
//
// 这是真并发竞态，无法用单线程确定性复现；本用例用双线程交错做判别：每轮先把块以
// 旧代际 1 落盘（模拟"元数据仍指向旧代际、新代际写入走在途"的现场），再并发执行
//   (a) writeChunk(代际 2)  —— 走幂等短路更新标记，
//   (b) deleteChunk(代际 1) —— 旧代际回收，
// 并断言核心不变式：只要写线程报告成功，块文件就必须仍在原位且内容完好。修复前，
// 删除线程若在写线程"校验完成、尚未加锁"的窗口里 rename 掉文件，该断言失败；修复后
// 两条路径对同一按块锁串行，不变式恒成立（删除先执行时写线程会走 overwriteChunk
// 重建，删除被拒时文件保持不动）。
void testChunkStoreWriteDeleteRace(const fs::path &pathRoot) {
    using namespace sp::engine;
    fs::remove_all(pathRoot / "chunk-race");
    ChunkStore store(makeEngineConfig(pathRoot / "chunk-race"));
    store.prepare();

    // 512 KiB：让 verifyChunk 在写线程内占用可观测的时间片，把"锁外校验"与"加锁写
    // 标记"之间的窗口放大到两条线程能稳定交错（小文件时窗口过窄，判别力不足）。
    const std::string strData(512 * 1024, 'r');
    const std::string strChunkId = sp::sha256Hex(strData);
    const fs::path pathFile = store.chunkPath(strChunkId);
    const fs::path pathTag = store.chunkTagPath(strChunkId);
    const fs::path pathTrash = pathRoot / "chunk-race" / "trash";

    static constexpr int kRaceIterations = 300;
    bool bViolation = false;
    for (int i = 0; i < kRaceIterations && !bViolation; ++i) {
        // 重置上一轮：清掉块、标记与 trash，再以旧代际 1 重新落盘。
        std::error_code ecIgnored;
        fs::remove(pathFile, ecIgnored);
        fs::remove(pathTag, ecIgnored);
        fs::remove_all(pathTrash, ecIgnored);
        if (!store
                 .overwriteChunk("race-setup", strChunkId, strData.data(), strData.size(), 1)
                 .m_bOk) {
            check(false, "写删竞态：初始化旧代际文件失败");
            return;
        }

        ChunkIoResult resWrite;
        ChunkIoResult resDelete;
        std::thread threadWriter([&] {
            resWrite = store.writeChunk("race-writer", strChunkId, strData.data(),
                                        strData.size(), 2);
        });
        std::thread threadDeleter([&] { resDelete = store.deleteChunk(strChunkId, 1); });
        threadWriter.join();
        threadDeleter.join();

        // §11 核心不变式：写线程报告 durable ⇒ 文件在位且内容完好。
        if (resWrite.m_bOk && !(fs::exists(pathFile) && store.verifyChunk(strChunkId))) {
            bViolation = true;
        }
        // 删除被拒只可能是"标记已前进到 2"（其余失败是环境异常，同样应报错）。
        if (!resDelete.m_bOk &&
            resDelete.m_strError.find("更新于待回收代际") == std::string::npos) {
            bViolation = true;
        }
    }
    check(!bViolation, "§11：并发旧代际删除不得让写线程在文件消失时报告 durable");
}

// 读路径必须区分"内容损坏"与"这次读不成"。
//   - 只有摘要不符（kDigestMismatch）才是真损坏，可隔离；
//   - 打开/读取失败（EMFILE、EIO、EACCES…）是瞬时资源/IO 故障，**不得**隔离，
//     否则三节点健康副本会被一起移进 trash/corrupt，repair 找不到源，7 天后随
//     保留期被物理删除（违反"不自动删除业务数据"）。
// 这里用 RLIMIT_NOFILE=0 制造可控的 open 失败（fileExists 用 stat 无需 fd，仍为真），
// 复现"open 失败但 hasChunk 为真"的现场。
void testChunkOpenStatusDistinguishesIoError(const fs::path &pathRoot) {
    using namespace sp::engine;
    fs::remove_all(pathRoot / "chunk-open");
    ChunkStore store(makeEngineConfig(pathRoot / "chunk-open"));
    store.prepare();

    const std::string strData = "open-status-body";
    const std::string strChunkId = sp::sha256Hex(strData);
    check(store.writeChunk("req-open", strChunkId, strData.data(), strData.size()).m_bOk,
          "§3.7：写入待读块");
    const fs::path pathFile = store.chunkPath(strChunkId);
    const fs::path pathCorrupt = pathRoot / "chunk-open" / "trash" / "corrupt";
    // 预建隔离目录：让"隔离"本身在 fd 耗尽时仍能完成 rename（否则 quarantine 会因
    // 无法 fsync 新目录而失败，掩盖"是否误隔离"这一判别点）。
    fs::create_directories(pathCorrupt);
    const auto optCorruptFileCount = [&pathCorrupt]() -> size_t {
        std::error_code resEc;
        size_t nCount = 0;
        for (const auto &entry : fs::directory_iterator(pathCorrupt, resEc)) {
            if (!resEc && entry.is_regular_file(resEc)) {
                ++nCount;
            }
        }
        return nCount;
    };

    // 读路径应采用的策略（真实调用点在 distributed_engine.cpp，由另一子代理改）：
    // 仅在摘要不符时隔离。测试用它做判别，确认三态区分足以避免误隔离。
    const auto eApplyReadPolicy = [&](const std::string &strId) {
        const ChunkOpenResult resOpen = store.openVerifiedResult(strId);
        if (resOpen.m_eStatus == ChunkOpenStatus::kDigestMismatch && store.hasChunk(strId)) {
            store.quarantineChunk(strId);
        }
        return resOpen.m_eStatus;
    };

    // ① 正常打开：三态 ok，兼容包装 openVerified 仍返回可用句柄。
    check(store.openVerifiedResult(strChunkId).m_eStatus == ChunkOpenStatus::kOk,
          "§3.7：健康块 open 返回 ok");
    check(store.openVerified(strChunkId) != nullptr, "§3.7：openVerified 成功路径保持可用");
    // ② 不存在 / 非法 id 不误判为损坏。
    check(store.openVerifiedResult(sp::sha256Hex("missing-body")).m_eStatus ==
              ChunkOpenStatus::kNotFound,
          "§3.7：缺失块返回 not_found");
    check(store.openVerifiedResult("not-a-hash").m_eStatus == ChunkOpenStatus::kInvalidId,
          "§3.7：非法 chunk_id 返回 invalid_id");

    // ③ 用 RLIMIT_NOFILE=0 让 ::open 失败：这是"打开失败"，不是内容损坏。
    const size_t nCorruptBefore = optCorruptFileCount();
    ChunkOpenStatus eIoStatus = ChunkOpenStatus::kOk;
    bool bStillHas = false;
    {
        struct rlimit resOld {};
        if (::getrlimit(RLIMIT_NOFILE, &resOld) == 0) {
            struct rlimit resZero {
                0, resOld.rlim_max
            };
            ::setrlimit(RLIMIT_NOFILE, &resZero);
            eIoStatus = eApplyReadPolicy(strChunkId);
            bStillHas = store.hasChunk(strChunkId);
            ::setrlimit(RLIMIT_NOFILE, &resOld);
        }
    }
    check(eIoStatus == ChunkOpenStatus::kIoError, "§3.7：打开失败（EMFILE）返回 io_error");
    // 核心不变式：io_error 不得隔离——副本仍在原位，trash/corrupt 里没有新增。
    check(eIoStatus != ChunkOpenStatus::kDigestMismatch, "§3.7：io_error 不等同于摘要不符");
    check(bStillHas, "§3.7：io_error 后 hasChunk 仍为真");
    check(fs::exists(pathFile), "§3.7：io_error 后副本文件仍在原位（未被移走）");
    check(optCorruptFileCount() == nCorruptBefore, "§3.7：io_error 不产生隔离副本");

    // ④ 不得过度放宽：真损坏（整块内容被改写、摘要不符）仍必须被隔离。
    {
        std::ofstream out(pathFile, std::ios::binary | std::ios::trunc);
        out << "corrupted-body-x";  // 长度可变，摘要必然不符
    }
    check(eApplyReadPolicy(strChunkId) == ChunkOpenStatus::kDigestMismatch,
          "§3.7：内容被改写返回 digest_mismatch");
    check(!store.hasChunk(strChunkId), "§3.7：digest_mismatch 后副本被隔离");
    check(fs::exists(pathCorrupt), "§3.7：隔离副本进入 trash/corrupt");

    // ⑤ reclaimTrash 必须跳过 corrupt/：隔离副本是 repair 的最后手段，不得随保留期
    // 物理删除。retention=0 时普通分代里的文件全部到期，corrupt 里的仍须保留。
    {
        const std::string strNormal = sp::sha256Hex("normal-trash-body");
        check(store.writeChunk("req-open-2", strNormal, "normal-trash-body",
                               std::string("normal-trash-body").size())
                  .m_bOk,
              "§3.7：写入普通待删块");
        check(store.deleteChunk(strNormal, 3).m_bOk, "§3.7：普通块移入 trash");
        const uint64_t u64Reclaimed = store.reclaimTrash(0);
        check(u64Reclaimed >= 1, "§3.7：retention=0 时普通 trash 被回收");
        check(!fs::exists(pathRoot / "chunk-open" / "trash" / "3"),
              "§3.7：普通分代目录被清空");
    }
    // corrupt/ 下应有隔离副本且 reclaimed 未删它。
    bool bCorruptStillThere = false;
    std::error_code resEc;
    if (fs::exists(pathCorrupt, resEc)) {
        for (const auto &entry : fs::directory_iterator(pathCorrupt, resEc)) {
            if (entry.is_regular_file(resEc)) {
                bCorruptStillThere = true;
            }
        }
    }
    check(bCorruptStillThere, "§3.7：retention=0 回收后隔离副本仍在 trash/corrupt");
}

// trash 回收必须**按文件**判定年龄，而不是按目录 mtime。
// 缺陷：删除把文件 rename 到 trash/<代际>/，代际是小整数，绝大多数落同一目录；
// 每次移入刷新目录 mtime，于是只要保留期内持续有 GC，目录永不回收，磁盘只增不减。
// 回归：同一代际目录里放入一个"老"文件，再移入若干"新"文件（刷新目录 mtime），
// 断言老文件被回收、新文件保留。
void testChunkStoreTrashReclaimIsPerFile(const fs::path &pathRoot) {
    using namespace sp::engine;
    fs::remove_all(pathRoot / "chunk-trash");
    ChunkStore store(makeEngineConfig(pathRoot / "chunk-trash"));
    store.prepare();

    const fs::path pathTrashGen = pathRoot / "chunk-trash" / "trash" / "2";

    // ① 删除一个块进代际 2 目录，拿到其 trash 文件名（<id>.<deleted_ms>.chunk）。
    const std::string strOldBody = "old-trash-body";
    const std::string strOldId = sp::sha256Hex(strOldBody);
    check(store.writeChunk("req-old", strOldId, strOldBody.data(), strOldBody.size()).m_bOk,
          "§3.9：写入老块");
    check(store.deleteChunk(strOldId, 2).m_bOk, "§3.9：老块移入 trash/2");

    fs::path pathOldTrash;
    {
        std::error_code resEc;
        for (const auto &entry : fs::directory_iterator(pathTrashGen, resEc)) {
            const std::string strName = entry.path().filename().string();
            if (strName.rfind(strOldId + ".", 0) == 0) {
                pathOldTrash = entry.path();
            }
        }
    }
    check(!pathOldTrash.empty(), "§3.9：trash 文件名带 chunk_id 前缀");
    // 文件名形如 <64hex>.<ms>.chunk：证实删除时间已编入名字（按目录 mtime 无法区分）。
    check(pathOldTrash.filename().string().size() > strOldId.size() + 5,
          "§3.9：trash 文件名编码删除时间戳");

    // ② 把老文件改名为"很久以前删除"（100 小时前），模拟跨保留期的旧文件。
    const int64_t i64NowMs = std::chrono::duration_cast<std::chrono::milliseconds>(
                                 std::chrono::system_clock::now().time_since_epoch())
                                 .count();
    const int64_t i64OldMs = i64NowMs - 100LL * 3600 * 1000;
    const fs::path pathOldRenamed = pathTrashGen / (strOldId + "." + std::to_string(i64OldMs) +
                                                    ".chunk");
    std::error_code resRenameEc;
    fs::rename(pathOldTrash, pathOldRenamed, resRenameEc);
    check(!resRenameEc && fs::exists(pathOldRenamed), "§3.9：构造已过期的旧 trash 文件");

    // ③ 连续向**同一代际目录**移入新文件（刷新目录 mtime，正是缺陷触发条件）。
    const std::string strNewBody = "new-trash-body";
    const std::string strNewId = sp::sha256Hex(strNewBody);
    check(store.writeChunk("req-new", strNewId, strNewBody.data(), strNewBody.size()).m_bOk,
          "§3.9：写入新块");
    check(store.deleteChunk(strNewId, 2).m_bOk, "§3.9：新块移入同一 trash/2 目录");
    // 目录 mtime 现为"刚刚"，按目录判龄会认为整个目录都在保留期内（旧实现的缺陷）。
    std::error_code resTimeEc;
    const auto tpDir = fs::last_write_time(pathTrashGen, resTimeEc);
    check(!resTimeEc && tpDir > fs::file_time_type::clock::now() - std::chrono::hours(1),
          "§3.9：目录 mtime 被新移入刷新（缺陷现场成立）");

    // ④ 保留期回收：老文件按自身年龄被回收，新文件保留。
    const uint64_t u64Reclaimed = store.reclaimTrash(3600);
    check(u64Reclaimed >= 1, "§3.9：按文件判龄回收了过期文件");
    check(!fs::exists(pathOldRenamed), "§3.9：过期老文件被回收");
    bool bNewPresent = false;
    {
        std::error_code resEc;
        for (const auto &entry : fs::directory_iterator(pathTrashGen, resEc)) {
            const std::string strName = entry.path().filename().string();
            if (strName.rfind(strNewId + ".", 0) == 0) {
                bNewPresent = true;
            }
        }
    }
    check(bNewPresent, "§3.9：保留期内的新文件未被回收");

    // ⑤ 旧命名（无时间戳，历史遗留）回退到文件 mtime：mtime 已过期则应回收，
    // 保持对既有 trash 内容的兼容。
    const std::string strLegacyName = sp::sha256Hex("legacy-trash") + ".chunk";
    const fs::path pathLegacy = pathTrashGen / strLegacyName;
    {
        std::ofstream out(pathLegacy, std::ios::binary);
        out << "legacy";
    }
    // 回拨文件 mtime 到 100 小时前（rename 会保留 mtime，这里直接构造）。
    std::error_code resMtEc;
    fs::last_write_time(pathLegacy, fs::file_time_type::clock::now() - std::chrono::hours(100),
                        resMtEc);
    check(!resMtEc, "§3.9：构造无时间戳的旧命名 trash 文件");
    check(store.reclaimTrash(3600) >= 1, "§3.9：无时间戳旧文件按 mtime 回收");
    check(!fs::exists(pathLegacy), "§3.9：mtime 过期的旧命名文件被回收");

    // ⑥ 非本系统命名的残留文件不得被误删（保守保留）。
    const fs::path pathForeign = pathTrashGen / "keep-me.txt";
    {
        std::ofstream out(pathForeign, std::ios::binary);
        out << "foreign";
    }
    (void)store.reclaimTrash(0);
    check(fs::exists(pathForeign), "§3.9：非块命名的残留文件不被回收");
}

void testMetaState(const fs::path &pathRoot) {
    using namespace sp::engine;
    const fs::path pathData = pathRoot / "metastate-test";
    MetaState state(makeEngineConfig(pathData), "node-1");
    state.open();
    check(state.opened(), "RocksDB 状态机打开");

    // 对象往返。
    ObjectRecord record;
    record.m_strObjectId = "obj-1";
    record.m_strTenant = "proj-1";
    record.m_u64Size = 1234;
    record.m_u32ChunkCount = 2;
    record.m_eState = ObjectState::kCommitted;
    record.m_strSha256 = "abc";
    record.m_vChunks.push_back({0, "chunk-a", 100});
    record.m_vChunks.push_back({1, "chunk-b", 50});
    state.putObject(record);
    const auto optRead = state.getObject("obj-1");
    check(optRead.has_value(), "对象可读回");
    check(optRead->m_u64Size == 1234 && optRead->m_vChunks.size() == 2, "对象字段往返");
    check(optRead->m_eState == ObjectState::kCommitted, "对象状态往返");
    check(optRead->m_vChunks[1].m_strChunkId == "chunk-b", "对象块引用往返");
    check(!state.getObject("missing").has_value(), "不存在的对象返回空");

    // 删除写墓碑。
    state.deleteObjectTombstone("obj-1", 42);
    check(state.getObject("obj-1")->m_eState == ObjectState::kDeleted, "删除写墓碑");

    // 块往返。
    ChunkRecord chunk;
    chunk.m_strChunkId = "chunk-x";
    chunk.m_u64Length = 999;
    chunk.m_u32PgId = 5;
    chunk.m_eState = ChunkState::kCommitted;
    chunk.m_vReplicaNodes = {"n1", "n2"};
    chunk.m_i64CreatedAtMs = 1700000000000;
    state.putChunk(chunk);
    const auto optChunk = state.getChunk("chunk-x");
    check(optChunk.has_value() && optChunk->m_u64Length == 999, "块记录往返");
    check(optChunk->m_vReplicaNodes.size() == 2, "块副本列表往返");
    // created_at_ms 必须往返：孤儿块 GC 用它做"新近登记不回收"的宽限，
    // 丢失会让刚提交的块在所有节点立刻可被回收。
    check(optChunk->m_i64CreatedAtMs == 1700000000000, "块创建时间往返");

    // 独立的块引用记录（文档键布局 object/<id>/chunk/<index>）必须可枚举：
    // 孤儿块 GC 的引用判定要把它们算进来，否则会误删仍被引用的块。
    state.putGeneric(MetaState::cfMeta(), keyObjectChunk("obj-1", 0),
                     "{\"index\":0,\"chunk_id\":\"chunk-ref-0\",\"length\":10}");
    state.putGeneric(MetaState::cfMeta(), keyObjectChunk("obj-1", 1),
                     "{\"index\":1,\"chunk_id\":\"chunk-ref-1\",\"length\":20}");
    const std::vector<std::string> vChunkRefs = state.listObjectChunkRefs();
    check(vChunkRefs.size() == 2, "独立块引用记录可枚举（含 2 条）");
    bool bHasRef0 = false;
    for (const std::string &strRefJson : vChunkRefs) {
        if (strRefJson.find("chunk-ref-0") != std::string::npos) bHasRef0 = true;
    }
    check(bHasRef0, "块引用记录内容可读回");
    // 对象记录的键不含 "/chunk/"，不应被当成 ChunkRef 记录。
    check(std::find(vChunkRefs.begin(), vChunkRefs.end(), "chunk-ref-0") == vChunkRefs.end(),
          "ChunkRef 枚举不含对象记录本身");

    // 幂等记录往返。
    state.putIdempotency("proj-1", "key/with/slash", 201, "{\"a\":1}");
    const auto optIdem = state.getIdempotency("proj-1", "key/with/slash");
    check(optIdem.has_value() && optIdem->first == 201, "幂等记录往返");
    check(!state.getIdempotency("proj-2", "key/with/slash").has_value(),
          "幂等记录按租户隔离");

    // 数据包版本：前缀扫描按版本号升序。
    state.putPackageVersion("pkg-1", 1, "{\"v\":1}");
    state.putPackageVersion("pkg-1", 2, "{\"v\":2}");
    state.putPackageVersion("pkg-1", 10, "{\"v\":10}");
    const std::vector<std::string> vVersions = state.listPackageVersions("pkg-1");
    check(vVersions.size() == 3, "版本列表数量");
    check(vVersions[2] == "{\"v\":10}", "版本前缀扫描按数值升序（10 在最后）");
    check(state.getPackageVersion("pkg-1", 2) == "{\"v\":2}", "指定版本读取");

    // 令牌。
    state.putToken("digest-1", "{\"project\":\"p1\"}");
    check(state.getToken("digest-1").has_value(), "令牌读写");
    check(!state.getToken("digest-2").has_value(), "不存在的令牌返回空");

    // 单请求一致读：快照捕获后旧值稳定，新写入/删除不改变已捕获视图。
    state.putGeneric(MetaState::cfMeta(), "snapshot-key", "v1");
    MetaStateReadSnapshot readSnapshot = state.beginReadSnapshot();
    check(readSnapshot.valid(), "一致读快照可捕获");
    state.putGeneric(MetaState::cfMeta(), "snapshot-key", "v2");
    std::string strSnapshotValue;
    check(readSnapshot.get(MetaState::cfMeta(), "snapshot-key", strSnapshotValue) ==
                  MetaStateReadSnapshot::LookupStatus::kOk &&
              strSnapshotValue == "v1",
          "一致读快照保持捕获时的旧值");
    check(state.getGeneric(MetaState::cfMeta(), "snapshot-key") ==
              std::optional<std::string>("v2"),
          "一致读外的新读取看到新值");
    const MetaStateReadSnapshot::Page readPage =
        readSnapshot.scan(MetaState::cfMeta(), "snapshot-", std::string(), 10);
    check(readPage.m_bOk && readPage.m_vEntries.size() == 1 &&
              readPage.m_vEntries[0].m_strValue == "v1",
          "一致读快照的有界扫描同样稳定");
    // 句柄必须在同一线程 close 前释放：close 会等待读计数归零。
    readSnapshot = MetaStateReadSnapshot();
    check(!readSnapshot.valid(), "一致读句柄可在 close 前显式释放");

    // 快照导出/恢复（§8 日志压缩）。
    const std::string strSnapshot = state.snapshotJson();
    check(!strSnapshot.empty(), "快照导出非空");
    MetaState restored(makeEngineConfig(pathRoot / "metastate-restore"), "node-2");
    restored.open();
    check(restored.restoreSnapshotJson(strSnapshot), "快照恢复成功");
    check(restored.getPackageVersion("pkg-1", 10) == "{\"v\":10}", "快照恢复后数据一致");

    // 落后节点装快照必须清旧键：恢复目标里先写入"快照发布后才删除"的对象
    // 与版本，恢复完成后它们必须消失（只写快照键会残留已删除对象）。
    // 注意对象删除是写墓碑：快照里本来就带 obj-1 的 Deleted 墓碑，所以恢复后
    // 应回到 Deleted，而不是键消失；pkg-9 完全不在快照里，恢复后键必须消失。
    restored.putObject(record);
    restored.putPackageVersion("pkg-9", 1, "{\"v\":stale}");
    check(restored.getObject("obj-1").has_value(), "恢复目标先写入旧态");
    check(restored.restoreSnapshotJson(strSnapshot), "二次恢复成功");
    const auto optObjAfter = restored.getObject("obj-1");
    check(optObjAfter.has_value() &&
              optObjAfter->m_eState == sp::engine::ObjectState::kDeleted,
          "快照恢复把对象打回墓碑态（不清墓碑、但覆盖掉新写）");
    check(!restored.getPackageVersion("pkg-9", 1).has_value(),
          "快照恢复清理了快照外的版本");

    // 幂等记录也随快照一致恢复：业务与幂等在同一快照内。
    check(restored.getIdempotency("proj-1", "key/with/slash").has_value(),
          "快照恢复后幂等记录一致");
    restored.close();

    state.close();
}

// RaftLog：持久化 term/投票 + 日志追加与索引推进。回归覆盖一个静默缺陷——
// lastIndex 曾用 SeekToLast 扫描整库，取到排序在 "log/" 之后的 voted_for，
// decode 失败即返回 0，导致每条新日志都写 index=1、状态机只应用第一条。
void testRaftLog(const fs::path &pathRoot) {
    const fs::path pathRaft = pathRoot / "raftlog";
    fs::remove_all(pathRaft);
    sp::engine::RaftLog log(makeEngineConfig(pathRaft), "node-1");
    log.open();
    check(log.lastIndex() == log.snapshotIndex(), "空日志 lastIndex 等于快照边界");

    // 连续追加多条：lastIndex 必须逐条推进（而非恒为 0）。
    for (uint64_t u64Index = 1; u64Index <= 5; ++u64Index) {
        sp::engine::LogEntry entry;
        entry.m_u64Term = 2;
        entry.m_u64Index = u64Index;
        entry.m_strPayload = "cmd-" + std::to_string(u64Index);
        check(log.append({entry}), "追加日志条目 " + std::to_string(u64Index));
        check(log.lastIndex() == u64Index,
              "lastIndex 推进到 " + std::to_string(u64Index));
    }
    check(log.lastTerm() == 2, "lastTerm 取到最后一条的 term");
    const auto optEntry = log.entryAt(3);
    check(optEntry.has_value() && optEntry->m_strPayload == "cmd-3", "entryAt 命中第 3 条");
    check(log.entriesFrom(2, 2).size() == 2, "entriesFrom 按区间取两条");

    // 持久化元数据不能被日志键扫描误伤：写 term/投票后 lastIndex 仍指向日志末尾。
    log.setCurrentTerm(7);
    log.setVotedFor("node-2");
    check(log.currentTerm() == 7 && log.votedFor() == "node-2", "term/投票持久化");
    check(log.lastIndex() == 5, "写元数据后 lastIndex 仍为 5");

    // 截断冲突后缀：仅删日志键，不碰 voted_for/current_term。
    check(log.truncateFrom(4), "截断 index>=4");
    check(log.lastIndex() == 3, "截断后 lastIndex 回退到 3");
    check(log.votedFor() == "node-2" && log.currentTerm() == 7,
          "截断未删除 term/投票");
    log.close();

    // 重开：term/投票/日志从磁盘恢复。
    sp::engine::RaftLog reopened(makeEngineConfig(pathRaft), "node-1");
    reopened.open();
    check(reopened.currentTerm() == 7 && reopened.votedFor() == "node-2",
          "重开后 term/投票一致");
    check(reopened.lastIndex() == 3, "重开后 lastIndex 一致");

    // 冲突后缀整体截断：term=7 的 1..3 后，重写 term=9 的第 2 条，
    // 第 3 条旧日志必须消失（只覆盖第 2 条是缺陷）。
    {
        sp::engine::LogEntry entry;
        entry.m_u64Term = 9;
        entry.m_u64Index = 2;
        entry.m_strPayload = "cmd-2-newterm";
        check(reopened.append({entry}), "冲突追加成功");
    }
    check(reopened.lastIndex() == 2, "冲突截断后 lastIndex 为 2");
    check(!reopened.entryAt(3).has_value(), "冲突后缀第 3 条已删除");
    {
        const auto optEntryInner = reopened.entryAt(2);
        check(optEntryInner.has_value() && optEntryInner->m_u64Term == 9, "第 2 条为新任期");
    }
    reopened.close();

    // 快照边界持久化：保存快照后重开，snapshotIndex/Term 不得归零。
    sp::engine::RaftLog snapshotted(makeEngineConfig(pathRaft), "node-1");
    snapshotted.open();
    check(snapshotted.saveSnapshot("{\"s\":1}", 2, 9), "保存快照成功");
    check(!snapshotted.entryAt(1).has_value(), "快照后旧日志已压缩");
    check(snapshotted.lastIndex() == 2, "快照后 lastIndex 落到快照边界");
    snapshotted.close();
    sp::engine::RaftLog afterRestart(makeEngineConfig(pathRaft), "node-1");
    afterRestart.open();
    check(afterRestart.snapshotIndex() == 2 && afterRestart.snapshotTerm() == 9,
          "重开后快照边界一致（非 0）");
    check(afterRestart.lastIndex() == 2, "重开后 lastIndex 等于快照边界");
    afterRestart.close();
}

// 引擎端到端：单节点（peers={self}）跑通上传→下载→版本→清单→发布→检索。
// 这是对两个静默缺陷的回归：(1) RaftLog.lastIndex 恒为 0 导致提交被覆盖，
// 表现为上传成功但 blob 读不到；(2) 版本 JSON 的可空字段用 value() 读取抛
// type_error.302，表现为清单/发布/检索 500。
void testEngineFlow(const fs::path &pathRoot) {
    const fs::path pathEngine = pathRoot / "engine-flow";
    fs::remove_all(pathEngine);
    sp::Config config = makeEngineConfig(pathEngine);
    config.m_strNodeId = "node-1";
    config.m_vClusterNodes = {"node-1"};
    sp::engine::DistributedEngine engine(config);
    check(engine.start(), "引擎启动");
    // 启动后需完成选举（300~600ms）才成为 Leader；ready 应在此期间返回 false，
    // 选出 Leader 后为 true —— 这正是启动竞态的表现点。
    std::string strDetail;
    engine.ready(strDetail);
    for (int nWait = 0; nWait < 150 && !engine.ready(strDetail); ++nWait) {
        std::this_thread::sleep_for(std::chrono::milliseconds(20));
    }
    check(engine.ready(strDetail), "选举完成后引擎就绪");

    // 历史日志仍能重放旧记录，但已移除的会话类别不能被当作普通用户会话接受。
    const int64_t i64AuthNow = std::chrono::duration_cast<std::chrono::milliseconds>(
        std::chrono::system_clock::now().time_since_epoch()).count();
    (void)sp::engine::applyCommandForTest(engine, sp::engine::cmd::encodeCreateWebUser(
        "auth-user", "auth-user", "auth-user", "unused-hash", "Auth User", i64AuthNow));
    for (const std::string strKind : {"browser", "program", "agent"}) {
        const std::string strDigest = sp::sha256Hex("session-" + strKind);
        (void)sp::engine::applyCommandForTest(engine, sp::engine::cmd::encodeCreateWebSession(
            strDigest, "auth-user", "", strKind, "metadata,transfer", i64AuthNow,
            i64AuthNow + 3600000, sp::sha256Hex("csrf")));
        check(engine.webSession(strDigest).m_nStatus == (strKind == "agent" ? 401 : 200),
              "会话类别校验：" + strKind);
    }

    const std::string strProject = "proj-flow";
    std::string strData;
    for (int nIndex = 0; nIndex < 3000; ++nIndex) {
        strData.push_back(static_cast<char>(nIndex % 256));
    }
    const auto resCreate = engine.createUpload(strProject, strData.size(),
                                               sp::sha256Hex(strData), "up-1");
    check(resCreate.m_nStatus == 201, "创建上传 201");
    const std::string strUploadId = resCreate.m_jsBody.value("upload_id", "");
    const auto resPart = engine.putPart(strProject, strUploadId, 0, strData.data(),
                                        strData.size(), sp::sha256Hex(strData));
    check(resPart.m_nStatus == 200, "上传分片 200");
    const auto resComplete = engine.completeUpload(strProject, strUploadId);
    check(resComplete.m_nStatus == 200, "完成上传 200");
    const std::string strBlobId = resComplete.m_jsBody.value("blob_id", "");
    check(!strBlobId.empty(), "返回 blob_id");

    // 下载：正文分块流式返回（m_spChunked），内容必须逐字节一致。
    // 读取器把整个响应区间读出来（生产里由接入层每块 64 KiB 拉取）。
    auto readWhole = [](const sp::engine::EngineResult &res) {
        std::string strOut;
        if (res.m_spChunked == nullptr || !res.m_optChunkedLength.has_value()) {
            return strOut;
        }
        uint64_t u64Offset = 0;
        const uint64_t u64Total = *res.m_optChunkedLength;
        while (u64Offset < u64Total) {
            const uint64_t u64Wanted = std::min<uint64_t>(u64Total - u64Offset, 64 * 1024);
            std::string strBlock;
            if (!res.m_spChunked->readRange(u64Offset, u64Wanted, strBlock) ||
                strBlock.size() != u64Wanted) {
                return std::string();
            }
            strOut += strBlock;
            u64Offset += u64Wanted;
        }
        return strOut;
    };
    const auto resRead = engine.readBlob(strProject, strBlobId, "", "", "", false);
    check(resRead.m_nStatus == 200, "读取 blob 200");
    check(readWhole(resRead) == strData, "blob 正文与上传内容一致");
    const auto resRange = engine.readBlob(strProject, strBlobId, "bytes=10-19", "", "", false);
    check(resRange.m_nStatus == 206 && readWhole(resRange) == strData.substr(10, 10),
          "范围读取 206 且内容正确");
    // HEAD 只取真实长度，不带正文（避免为取长度而读入整段内容）。
    const auto resHead = engine.readBlob(strProject, strBlobId, "", "", "", true);
    check(resHead.m_bHeadOnly && resHead.m_optChunkedLength.has_value() &&
              *resHead.m_optChunkedLength == strData.size() && resHead.m_spChunked == nullptr,
          "HEAD 只给真实长度、不读正文");

    // 版本 → 清单 → 发布 → 检索（可空字段 round-trip 的回归点）。
    const auto resPkg = engine.createPackage(strProject, "pkg-1");
    check(resPkg.m_nStatus == 201, "创建数据包 201");
    const std::string strPkgId = resPkg.m_jsBody.value("package_id", "");
    const auto resVer = engine.createVersion(strProject, strPkgId, "ver-1", 0, std::nullopt, "");
    check(resVer.m_nStatus == 201, "创建版本 201");
    const int nVersion = resVer.m_jsBody.value("version", 0);
    check(nVersion == 1, "首版版本号为 1");
    // 清单必须引用已提交的 blob（引擎会校验其存在且属于本项目）。
    const sp::Json jsManifest = {
        {"metadata", {{"device", "d1"}, {"task", "t1"}, {"captured_at", "2026-09-27T00:00:00Z"}}},
        {"entries", sp::Json::array(
                        {{{"path", "raw/a.bin"}, {"role", "raw"}, {"blob_id", strBlobId}}})}};
    const auto resManifest = engine.setManifest(strProject, strPkgId, nVersion, jsManifest);
    check(resManifest.m_nStatus == 200, "设置清单 200");
    const std::string strDigest = resManifest.m_jsBody.value("manifest_digest", "");
    check(!strDigest.empty(), "返回清单摘要");
    const auto resPublish =
        engine.publishVersion(strProject, strPkgId, nVersion, strDigest, "pub-1");
    check(resPublish.m_nStatus == 200, "发布版本 200");
    check(resPublish.m_jsBody.value("state", "") == "PUBLISHED", "发布后状态为 PUBLISHED");

    // 幂等重放：同一幂等键再次发布命中 apply 内写的幂等记录，不新建版本。
    const auto resPublishReplay =
        engine.publishVersion(strProject, strPkgId, nVersion, strDigest, "pub-1");
    check(resPublishReplay.m_nStatus == 200 &&
              resPublishReplay.m_jsBody.value("state", "") == "PUBLISHED",
          "发布幂等重放 200 且结果一致");

    // 陈旧摘要发布必须被拒绝：清单被改写后，旧发布请求不能覆盖新 Manifest。
    const sp::Json jsManifest2 = {
        {"metadata", {{"device", "d1"}, {"task", "t1"}, {"captured_at", "2026-09-27T00:00:00Z"}}},
        {"entries", sp::Json::array(
                        {{{"path", "raw/a.bin"}, {"role", "raw"}, {"blob_id", strBlobId}},
                         {{"path", "raw/b.bin"}, {"role", "raw"}, {"blob_id", strBlobId}}})}};
    const auto resManifest2 = engine.setManifest(strProject, strPkgId, nVersion, jsManifest2);
    check(resManifest2.m_nStatus == 409, "已发布版本的 Manifest 不可修改");
    // 陈旧发布重放：摘要已不匹配当前版本会怎样？已发布版本本身不可重复发布。
    const auto resStalePublish =
        engine.publishVersion(strProject, strPkgId, nVersion, strDigest, "pub-stale");
    check(resStalePublish.m_nStatus == 409, "已发布版本再次发布被拒绝（非 DRAFT）");
    // 未发布的可选字段以 null 存储：检索路径必须能读回而不抛异常。
    const auto resGet = engine.getVersion(strProject, strPkgId, nVersion);
    check(resGet.m_nStatus == 200, "读取版本 200（可空字段不抛异常）");
    sp::engine::PackageQuery query;
    query.m_optDevice = "d1";
    const auto resList = engine.listPackages(strProject, query);
    check(resList.m_nStatus == 200 &&
              resList.m_jsBody.value("items", sp::Json::array()).size() == 1,
          "按设备检索命中 1 条");

    // 转换任务全生命周期：create→claim→heartbeat→complete→get→list。回归覆盖
    // 任务曾写在 package/conv/ 命名空间、而 list/claim 扫 task/ 前缀的错配——
    // 表现为创建 201 但领取恒 204、列表恒空。
    const auto resConv = engine.createConversion(strProject, "conv-1", strPkgId, nVersion,
                                                 "identity", sp::Json::object());
    check(resConv.m_nStatus == 201, "创建转换任务 201");
    const std::string strTaskId = resConv.m_jsBody.value("task_id", "");
    check(!strTaskId.empty(), "返回 task_id");
    const auto resListQueued = engine.listConversions(strProject, "", "", 50, "");
    check(resListQueued.m_nStatus == 200 &&
              resListQueued.m_jsBody.value("items", sp::Json::array()).size() == 1,
          "排队任务可被检索到");
    const auto resClaim = engine.claimConversion(strProject, "worker-1");
    check(resClaim.m_nStatus == 200 && resClaim.m_jsBody.value("worker_id", "") == "worker-1",
          "领取任务 200 且归属该 Worker");
    const auto resClaim2 = engine.claimConversion(strProject, "worker-2");
    check(resClaim2.m_nStatus == 204, "任务已被领取，第二个 Worker 得 204");
    const auto resHeartbeat = engine.heartbeatConversion(strProject, strTaskId, "worker-1", 50);
    check(resHeartbeat.m_nStatus == 200 && resHeartbeat.m_jsBody.value("progress", 0) == 50,
          "心跳更新进度");
    const auto resTaskDone = engine.completeConversion(strProject, strTaskId, "worker-1",
                                                       strPkgId, nVersion, "1.0");
    check(resTaskDone.m_nStatus == 200, "完成任务 200");
    check(resTaskDone.m_jsBody.value("state", "") == "SUCCEEDED" &&
              resTaskDone.m_jsBody.value("progress", 0) == 100,
          "完成后状态 SUCCEEDED、进度 100");
    const auto resGetConv = engine.getConversion(strProject, strTaskId);
    check(resGetConv.m_nStatus == 200 && resGetConv.m_jsBody.value("task_id", "") == strTaskId,
          "按 id 读取转换任务");
    engine.stop();
}

// 修复限速（§6/§9）：不限速时立即返回；限速时按字节数阻塞，长期速率受限。
void testRateLimiter() {
    using namespace std::chrono;
    // 0 = 不限速：不阻塞。
    sp::RateLimiter unlimited(0);
    check(!unlimited.limited(), "0 表示不限速");
    const auto tpStart = steady_clock::now();
    unlimited.take(1ULL << 30);  // 1 GiB
    check(duration_cast<milliseconds>(steady_clock::now() - tpStart).count() < 50,
          "不限速时不阻塞");

    // 1 MiB/s：首次突发给满一秒额度（1 MiB）后应立即返回。
    sp::RateLimiter limited(1ULL << 20);
    check(limited.limited(), "非 0 表示启用限速");
    const auto tpBurst = steady_clock::now();
    limited.take(1ULL << 20);
    check(duration_cast<milliseconds>(steady_clock::now() - tpBurst).count() < 100,
          "一秒额度内不阻塞（突发）");

    // 额度已用尽：再取 512 KiB 约需 0.5s（留出调度余量）。
    const auto tpWait = steady_clock::now();
    limited.take(512ULL << 10);
    const auto nElapsed = duration_cast<milliseconds>(steady_clock::now() - tpWait).count();
    check(nElapsed >= 350 && nElapsed <= 1500,
          "超出额度后按速率阻塞约 0.5s（实测 " + std::to_string(nElapsed) + "ms）");
}

// 「按键布局检测」：只读解码必须按协议逐段推进（长度前缀按声明字节数读取、
// 只在协议位置消费分隔符、整数定长、必须恰好到键尾），而不是 rfind('/') + 后缀长度猜测。
// 判别性：把 decodeObjectChunkKey/decodePackageVersionKey 换回 rfind('/') 判定，或把注解族
// 前缀换回 "anno/"，本用例与 testInspectKeyLayoutReport 必须失败。
void testKeycodecOffsetDecode() {
    using namespace sp::engine;
    std::string strOut;
    std::string strPackage;
    uint32_t u32Index = 0;
    uint64_t u64Value = 0;

    // 段内同时含 '/' 与 0xFF：长度前缀必须按声明字节数读取（按 '/' 切分会读错段）。
    std::string strTrickyId = "a/b";
    strTrickyId.push_back(static_cast<char>(0xFF));
    strTrickyId += "c";

    const std::string strChunk = keyObjectChunk(strTrickyId, 47);  // be32 末字节 '/'（47）
    check(decodeObjectChunkKey(strChunk, strOut, u32Index) && strOut == strTrickyId &&
              u32Index == 47,
          "解码：段内 '/' 与 0xFF、块序号 47 正确还原");
    check(!decodeObjectChunkKey(strChunk.substr(0, strChunk.size() - 1), strOut, u32Index),
          "解码：块键截断被拒");
    check(!decodeObjectChunkKey(strChunk + "x", strOut, u32Index), "解码：块键多余后缀被拒");
    check(decodeObjectChunkKey(keyObjectChunk("o", 255), strOut, u32Index) && u32Index == 255,
          "解码：块序号 255（be32 含 0xFF）合法");
    check(decodeObjectChunkKey(keyObjectChunk("o", 0xEFBFBD), strOut, u32Index) &&
              u32Index == 0xEFBFBD,
          "解码：块序号含原始 U+FFFD 字节序列仍合法（按布局判定，不做模式匹配）");

    // package/<seg>/version/<be64>：版本 47 的 be64 末字节就是 '/'。
    const std::string strVersion = keyPackageVersion("pkg", 47);
    check(decodePackageVersionKey(strVersion, strOut, u64Value) && strOut == "pkg" &&
              u64Value == 47,
          "解码：版本 47（be64 末字节 '/'）合法");
    check(!decodePackageVersionKey(strVersion + "x", strOut, u64Value),
          "解码：版本键多余后缀被拒");

    // annotation/episode/<seg>/<seg>/<be64>：两段长度前缀，项目 id 内含 '/'。
    const std::string strEpisode = keyAnnotationEpisode("p/1", "q", 0xEFBFBDULL);
    check(decodeAnnotationEpisodeKey(strEpisode, strOut, strPackage, u64Value) &&
              strOut == "p/1" && strPackage == "q" && u64Value == 0xEFBFBDULL,
          "解码：episode 键（段内 '/'、be64 含 U+FFFD 原始字节）正确还原");
    check(!decodeAnnotationEpisodeKey("annotation/episode/9:ab/1:q/" + encodeUint64(1), strOut,
                                      strPackage, u64Value),
          "解码：长度前缀声明字节数超出剩余键被拒");
    check(!decodeAnnotationEpisodeKey("annotation/episode/01:p/1:q/" + encodeUint64(1), strOut,
                                      strPackage, u64Value),
          "解码：非规范长度前缀（前导 0）被拒");

    // review 的两段整数**各 8 字节**：16 字节后缀缺中间 '/' 时，"后缀可整除 8"的旧判据
    // 会放行，按偏移解析必须拒绝。
    uint64_t u64Seq = 0;
    check(decodeAnnotationReviewKey(keyAnnotationReview("p", "q", 5, 6), strOut, strPackage,
                                    u64Value, u64Seq) &&
              u64Value == 5 && u64Seq == 6,
          "解码：review 两段整数（episode/seq）正确还原");
    const std::string strNoSeparator = std::string(kPrefixAnnotationReview) +
                                       encodeSegment("p") + "/" + encodeSegment("q") + "/" +
                                       encodeUint64(5) + encodeUint64(6);
    check(!decodeAnnotationReviewKey(strNoSeparator, strOut, strPackage, u64Value, u64Seq),
          "解码：review 缺中间分隔符被拒（不以后缀可整除 8 判合法）");
    check(!decodeAnnotationReviewKey(
              keyAnnotationReviewPrefix("p", "q", 5) + encodeUint64(6) + "x", strOut, strPackage,
              u64Value, u64Seq),
          "解码：review 键多余后缀被拒");

    // 族判定：普通记录键不属于数值键族（不能按"含 /chunk/ 子串"之类的模糊包含判定）。
    check(!isObjectChunkKeyFamily(keyObject("x")) && isObjectChunkKeyFamily(keyObjectChunk("x", 1)),
          "族判定：object 记录键与块键分离");
    check(!isPackageVersionKeyFamily(keyPackageMeta("x")) &&
              isPackageVersionKeyFamily(keyPackageVersion("x", 1)),
          "族判定：包元数据键与版本键分离");

    // 共用布局判定（MetaState 现场与快照内容同一套结论）。
    check(checkKeyLayout(keyObjectChunk("o", 47)) == KeyLayoutVerdict::kObjectChunkOk,
          "判定：合法块引用键为 kObjectChunkOk");
    check(checkKeyLayout(keyObject("x")) == KeyLayoutVerdict::kPlainRecord,
          "判定：对象记录键为 kPlainRecord（不是数值键族）");
    check(checkKeyLayout("object/1:x/garbage") == KeyLayoutVerdict::kOther,
          "判定：同前缀未知形状为 kOther（无法判定，不当作损坏）");
    check(checkKeyLayout(strNoSeparator) == KeyLayoutVerdict::kAnnotationReviewBad,
          "判定：review 缺中间分隔符为 kAnnotationReviewBad");
    check(checkKeyLayout("annotation/episode/1:p/1:q/" + encodeUint64(1)) ==
              KeyLayoutVerdict::kAnnotationEpisodeOk,
          "判定：合法 episode 键为 kAnnotationEpisodeOk");
}

// 在同一幂等键的成功提交跨过 Leader 预检时，两个请求都必须返回同一成功结果。
void testPublishConcurrentReplayPrecheck(const fs::path &pathRoot) {
    using namespace sp::engine;
    const fs::path pathCase = pathRoot / "publish-precheck-replay";
    fs::remove_all(pathCase);
    sp::Config config = makeEngineConfig(pathCase);
    config.m_strNodeId = "node-1";
    config.m_vClusterNodes = {"node-1"};
    DistributedEngine engine(config, manualMetricsComponentsForTest());
    check(engine.start(), "发布预检重放：启动");
    waitEngineLeader(engine, "发布预检重放");
    const std::string strProject = "publish-race-project";
    const std::string strData = "publish-race-payload";
    const std::string strSha = sp::sha256Hex(strData);
    const auto resUpload = engine.createUpload(strProject, strData.size(), strSha, "upload");
    check(resUpload.m_nStatus == 201, "发布预检重放：创建上传");
    const std::string strUpload = resUpload.m_jsBody.value("upload_id", "");
    check(engine.putPart(strProject, strUpload, 0, strData.data(), strData.size(), strSha).m_nStatus == 200,
          "发布预检重放：上传分片");
    const auto resBlob = engine.completeUpload(strProject, strUpload);
    check(resBlob.m_nStatus == 200, "发布预检重放：完成上传");
    const sp::Json jsManifest = {{"metadata", sp::Json::object()}, {"entries", sp::Json::array({
        {{"path", "raw/data.bin"}, {"role", "raw"}, {"blob_id", resBlob.m_jsBody.value("blob_id", "")}}})}};
    const auto resPackage = engine.createPackage(strProject, "package");
    check(resPackage.m_nStatus == 201, "发布预检重放：创建数据包");
    const std::string strPackage = resPackage.m_jsBody.value("package_id", "");
    int nParent = 0;
    for (const std::string strPhase : {"cache_miss", "version_read"}) {
        const auto resVersion = engine.createVersion(strProject, strPackage, "version-" + strPhase, nParent, std::nullopt, "");
        const int nVersion = resVersion.m_jsBody.value("version", 0);
        const auto resManifest = engine.setManifest(strProject, strPackage, nVersion, jsManifest);
        check(resPackage.m_nStatus == 201 && resVersion.m_nStatus == 201 && resManifest.m_nStatus == 200,
              "发布预检重放：构造草稿 " + strPhase + " package=" + sp::dumpJson(resPackage.m_jsBody) +
                  " version=" + sp::dumpJson(resVersion.m_jsBody) + " manifest=" + sp::dumpJson(resManifest.m_jsBody));
        const std::string strDigest = resManifest.m_jsBody.value("manifest_digest", "");
        bool bInterleaved = false;
        EngineResult resWinner;
        setPublishAfterReadHookForTest(engine, [&](const std::string &strRead) {
            if (strRead != strPhase || bInterleaved) return;
            bInterleaved = true;
            resWinner = engine.publishVersion(strProject, strPackage, nVersion, strDigest, "same-key");
        });
        const auto resReplay = engine.publishVersion(strProject, strPackage, nVersion, strDigest, "same-key");
        setPublishAfterReadHookForTest(engine, {});
        check(bInterleaved && resWinner.m_nStatus == 200, "发布预检重放：交错请求成功 " + strPhase);
        check(resReplay.m_nStatus == 200 && resReplay.m_jsBody == resWinner.m_jsBody,
              "发布预检重放：状态/发布头变化后同键仍返回同一成功 " + strPhase);
        check(engine.publishVersion(strProject, strPackage, nVersion, strDigest, "different-key").m_nStatus == 409,
              "发布预检重放：不同键仍被拒绝 " + strPhase);
        const auto resConflict = engine.publishVersion(strProject, strPackage, nVersion, "different-digest", "same-key");
        check(resConflict.m_nStatus == 409 &&
                  resConflict.m_jsBody.at("error").value("code", "") == "idempotency_conflict",
              "发布预检重放：同键不同内容仍冲突 " + strPhase);
        nParent = nVersion;
    }
    engine.stop();
}

void testAutoPlacementCapacityDecision() {
    using namespace sp::engine;
    check(cmd::minimumCommandVersionForOp("placement_auto_begin") ==
              cmd::kPlacementAutoCommandVersion,
          "自动放置：begin 登记为 cv44");
    check(cmd::minimumCommandVersionForOp("placement_auto_start") ==
              cmd::kPlacementAutoCommandVersion &&
              cmd::minimumCommandVersionForOp("placement_auto_abort") ==
                  cmd::kPlacementAutoCommandVersion,
          "自动放置：start/abort 登记为 cv44");
    check(cmd::withCommandVersion({{"op", "placement_auto_begin"}}).value("cv", 0ULL) == 44ULL,
          "自动放置：编码注入 cv44");
    check(cmd::kCurrentCommandVersion >= cmd::kPlacementAutoCommandVersion,
          "自动放置：二进制最高版本不低于 cv44（CV45 叠加时仍为 44 的独立边界）");
    const auto fnSample = [](const std::string &strNode, uint64_t u64Available,
                             uint64_t u64Capacity, bool bValid = true,
                             int64_t i64Receipt = 1'000,
                             double dCpu = 0.0) {
        CapacitySample sample;
        sample.m_strNodeId = strNode;
        sample.m_u64AvailableBytes = u64Available;
        sample.m_u64CapacityBytes = u64Capacity;
        sample.m_bValid = bValid;
        sample.m_i64ReceiptMonotonicMs = i64Receipt;
        sample.m_dCpuUtilizationAdvisory = dCpu;
        sample.m_strFilesystemId = "fs-" + strNode;
        return sample;
    };

    // 79.99% / 恰好 80% / >80%：严格小于 80% 才 eligible。
    check(eligibilityUsedRatioStrictlyBelow80(
              fnSample("n1", 200'010, 1'000'000)),
          "自动放置：79.999% 已用通过");
    check(!eligibilityUsedRatioStrictlyBelow80(
              fnSample("n1", 200'000, 1'000'000)),
          "自动放置：恰好 80% 已用不通过");
    check(!eligibilityUsedRatioStrictlyBelow80(
              fnSample("n1", 199'999, 1'000'000)),
          "自动放置：>80% 已用不通过");
    check(!eligibilityUsedRatioStrictlyBelow80(fnSample("n1", 100, 0)),
          "自动放置：容量为 0 不通过");
    check(!eligibilityUsedRatioStrictlyBelow80(fnSample("n1", 101, 100, true)),
          "自动放置：available > capacity 不通过");
    check(!eligibilityUsedRatioStrictlyBelow80(fnSample("n1", 100, 100, false)),
          "自动放置：invalid 样本不通过");
    // 溢出：capacity 大到 capacity*4 溢出；即便 available 比例看似合法也 fail-closed。
    check(!eligibilityUsedRatioStrictlyBelow80(
              fnSample("n1", 0, std::numeric_limits<uint64_t>::max())),
          "自动放置：乘法溢出 fail-closed");

    // 集合判定：缺样本、身份不符、过期、目标数不足。
    const std::vector<std::string> vVoters = {"n3", "n1", "n2"};
    std::vector<CapacitySample> vSamples = {
        fnSample("n1", 800'000, 1'000'000), fnSample("n2", 700'000, 1'000'000),
        fnSample("n3", 600'000, 1'000'000)};
    const AutoPlacementDecision ok = evaluateAutoPlacementTargets(
        vVoters, vSamples, 900, 2'000, static_cast<size_t>(kReplicaCount));
    check(ok.m_bOk, "自动放置：三个合格 voter 形成计划");
    check(ok.m_vTargets == std::vector<std::string>({"n1", "n2", "n3"}),
          "自动放置：目标按节点 ID 升序确定");
    std::vector<CapacitySample> vCpuChanged = vSamples;
    for (auto &sample : vCpuChanged) sample.m_dCpuUtilizationAdvisory = 0.99;
    check(evaluateAutoPlacementTargets(vVoters, vCpuChanged, 900, 2'000,
                                       static_cast<size_t>(kReplicaCount))
                  .m_vTargets == ok.m_vTargets,
          "自动放置：CPU 咨询值变化不影响目标（不是放置判据）");

    std::vector<CapacitySample> vMissing = {vSamples[0], vSamples[1]};
    check(evaluateAutoPlacementTargets(vVoters, vMissing, 900, 2'000,
                                       static_cast<size_t>(kReplicaCount))
                  .m_strReason == "missing_or_identity_mismatch_sample",
          "自动放置：缺样本 fail-closed");
    std::vector<CapacitySample> vMismatch = {vSamples[0], vSamples[1],
                                             fnSample("other", 600'000, 1'000'000)};
    check(evaluateAutoPlacementTargets(vVoters, vMismatch, 900, 2'000,
                                       static_cast<size_t>(kReplicaCount))
                  .m_strReason == "missing_or_identity_mismatch_sample",
          "自动放置：响应节点身份不符 fail-closed");
    std::vector<CapacitySample> vStale = vSamples;
    vStale[0].m_i64ReceiptMonotonicMs = 899;
    check(evaluateAutoPlacementTargets(vVoters, vStale, 900, 2'000,
                                       static_cast<size_t>(kReplicaCount))
                  .m_strReason == "stale_sample",
          "自动放置：过期样本 fail-closed");
    std::vector<CapacitySample> vTwoEligible = {
        fnSample("n1", 800'000, 1'000'000), fnSample("n2", 800'000, 1'000'000),
        fnSample("n3", 100'000, 1'000'000)};
    check(evaluateAutoPlacementTargets(vVoters, vTwoEligible, 900, 2'000,
                                       static_cast<size_t>(kReplicaCount))
                  .m_strReason == "insufficient_eligible_targets",
          "自动放置：合格目标少于副本数不启动");
    std::vector<CapacitySample> vInvalid = vSamples;
    vInvalid[0].m_u64CapacityBytes = 0;
    check(evaluateAutoPlacementTargets(vVoters, vInvalid, 900, 2'000,
                                       static_cast<size_t>(kReplicaCount))
                  .m_strReason == "invalid_capacity_sample",
          "自动放置：容量为零/非法样本 fail-closed");
    std::vector<CapacitySample> vOverflow = vSamples;
    vOverflow[0].m_u64AvailableBytes = 0;
    vOverflow[0].m_u64CapacityBytes = std::numeric_limits<uint64_t>::max();
    check(evaluateAutoPlacementTargets(vVoters, vOverflow, 900, 2'000,
                                       static_cast<size_t>(kReplicaCount))
                  .m_strReason == "capacity_overflow",
          "自动放置：容量算术溢出 fail-closed");
    // 4 个 voter 中 1 个已用 >=80%：只排除该节点，其余 3 个仍可形成合法目标集合。
    const std::vector<std::string> vFourVoters = {"n1", "n2", "n3", "n4"};
    std::vector<CapacitySample> vFourSamples = {
        fnSample("n1", 800'000, 1'000'000), fnSample("n2", 800'000, 1'000'000),
        fnSample("n3", 800'000, 1'000'000), fnSample("n4", 100'000, 1'000'000)};
    const AutoPlacementDecision four = evaluateAutoPlacementTargets(
        vFourVoters, vFourSamples, 900, 2'000, static_cast<size_t>(kReplicaCount));
    check(four.m_bOk && four.m_vTargets == std::vector<std::string>({"n1", "n2", "n3"}),
          "自动放置：只排除已用 >=80% 的 voter，不整单失败");
    std::vector<CapacitySample> vSharedFs = vFourSamples;
    vSharedFs[1].m_strFilesystemId = vSharedFs[0].m_strFilesystemId;
    check(evaluateAutoPlacementTargets(vFourVoters, vSharedFs, 900, 2'000,
                                       static_cast<size_t>(kReplicaCount))
                  .m_strReason == "shared_filesystem_risk",
          "自动放置：目标共用同一文件系统 fail-closed");
    std::vector<CapacitySample> vMissingFs = vFourSamples;
    vMissingFs[0].m_strFilesystemId.clear();
    check(evaluateAutoPlacementTargets(vFourVoters, vMissingFs, 900, 2'000,
                                       static_cast<size_t>(kReplicaCount))
                  .m_strReason == "missing_filesystem_identity",
          "自动放置：缺文件系统身份 fail-closed");
    check(!collectionWindowWithinFiveSeconds(0, 5001),
          "自动放置：采集阶段超过 5s fail-closed");

    // 有效带宽：floor(预算*30/100)，仅当修复上限 >0 时取 min。
    check(effectiveAutoBandwidthBytesPerSec(1000, 0) == 300,
          "自动放置：生效带宽 floor(预算*30/100)");
    check(effectiveAutoBandwidthBytesPerSec(1000, 100) == 100,
          "自动放置：修复上限更小时取较小值");
    check(effectiveAutoBandwidthBytesPerSec(1000, 500) == 300,
          "自动放置：修复上限更大时不抬高生效带宽");
    check(effectiveAutoBandwidthBytesPerSec(3, 0) == 0,
          "自动放置：极低预算按 floor 得到 0");
    check(autoBandwidthPolicyValid(1000, 300) &&
              !autoBandwidthPolicyValid(1000, 0) &&
              !autoBandwidthPolicyValid(1000, 301) &&
              !autoBandwidthPolicyValid(3, 1) &&
              !autoBandwidthPolicyValid(0, 1),
          "自动放置：生效带宽必须 >0 且不超过 30% 预算（0 不得视为不限速）");
    // 从冻结预算重算：本地 0 表示不额外限速，不能沿用前任 repair 派生出的更严格 cap。
    check(effectiveAutoLocalCap(1000, 0) == 300 &&
              effectiveAutoLocalCap(1000, 100) == 100 &&
              effectiveAutoLocalCap(1000, 5000) == 300 &&
              effectiveAutoLocalCap(3, 0) == 0 &&
              effectiveAutoLocalCap(0, 100) == 0,
          "自动放置：本地自动上限 = floor(冻结预算*30%) 再与当前非零 repair cap 取 min");

    // 投影：严格 <80% 且 free >= 10%。capacity=1000, available=260（74% used）。
    CapacitySample target = fnSample("t1", 260, 1000);
    check(projectedTargetCapacityOk(target, 59, 0.10),
          "自动放置：投影后 79.9% 已用通过");
    check(!projectedTargetCapacityOk(target, 60, 0.10),
          "自动放置：投影恰好 80% 已用不通过");
    check(!projectedTargetCapacityOk(target, 61, 0.10),
          "自动放置：投影超过 80% 已用不通过");
    check(!projectedTargetCapacityOk(target, 261, 0.10),
          "自动放置：incoming 超过 available 不通过");
    // 10% free 边界：投影后可用恰好 100/1000。此时 80% 规则已先失败，但函数必须
    // 同时拒绝，避免任何一条判据被绕过。
    check(!projectedTargetCapacityOk(fnSample("t1", 210, 1000), 110, 0.10),
          "自动放置：投影后可用降至 10% 边界不通过");
    check(!projectedTargetCapacityOk(fnSample("t1", 200, 1000), 0, 0.10),
          "自动放置：恰好 20% 可用但已用 80% 不通过");

    // 峰值投影：worker 会重写目标 PG 的每个副本，所以每个目标各计一次块长。已记录副本
    // 只作为"临时覆盖峰值"，绝不能被当成免费。
    Placement placement;
    placement.setNodes({"n1", "n2", "n3"});
    const PlacementGroup group = placement.groupForPg(7);
    std::map<std::string, uint64_t> mapPeak;
    std::string strReason;
    ChunkPlacementInput partial;
    partial.m_u32PgId = 7;
    partial.m_u64Length = 100;
    partial.m_vReplicaNodes = {group.m_vReplicaNodes[0], group.m_vReplicaNodes[1]};
    check(addChunkPeakBytes(placement, partial, mapPeak, strReason),
          "自动放置：峰值投影输入可解析");
    check(mapPeak.size() == 3 && mapPeak[group.m_vReplicaNodes[0]] == 100 &&
              mapPeak[group.m_vReplicaNodes[1]] == 100 &&
              mapPeak[group.m_vReplicaNodes[2]] == 100,
          "自动放置：每个目标都计临时覆盖峰值，不把已有副本当免费");
    ChunkPlacementInput present;
    present.m_u32PgId = 7;
    present.m_u64Length = 100;
    present.m_vReplicaNodes = group.m_vReplicaNodes;
    check(addChunkPeakBytes(placement, present, mapPeak, strReason) &&
              mapPeak[group.m_vReplicaNodes[0]] == 200,
          "自动放置：已存在副本仍计入覆盖峰值");
    std::map<std::string, uint64_t> mapOverflow;
    mapOverflow[group.m_vReplicaNodes[0]] = std::numeric_limits<uint64_t>::max() - 1;
    ChunkPlacementInput overflowChunk;
    overflowChunk.m_u32PgId = 7;
    overflowChunk.m_u64Length = 2;
    overflowChunk.m_vReplicaNodes = group.m_vReplicaNodes;
    check(!addChunkPeakBytes(placement, overflowChunk, mapOverflow, strReason) &&
              strReason == "peak_bytes_overflow",
          "自动放置：峰值投影溢出 fail-closed");
    ChunkPlacementInput emptyReplicas;
    emptyReplicas.m_u32PgId = 7;
    emptyReplicas.m_u64Length = 1;
    check(!addChunkPeakBytes(placement, emptyReplicas, mapPeak, strReason) &&
              strReason == "missing_replica_nodes",
          "自动放置：缺 replica_nodes 的块 fail-closed");
    ChunkPlacementInput malformed;
    malformed.m_u32PgId = 7;
    malformed.m_u64Length = 1;
    malformed.m_vReplicaNodes = {"n1", "n1"};
    check(!addChunkPeakBytes(placement, malformed, mapPeak, strReason) &&
              strReason == "invalid_replica_nodes",
          "自动放置：replica_nodes 重复 fail-closed");
    ChunkPlacementInput badPg;
    badPg.m_u32PgId = kPlacementGroupCount;
    check(!addChunkPeakBytes(placement, badPg, mapPeak, strReason) &&
              strReason == "invalid_pg_id",
          "自动放置：非法 PG fail-closed");
}

int runEngineCoreUnitTests(const fs::path &pathRoot) {
    testKeyCodec();
    testPlacement();
    testAutoPlacementCapacityDecision();
    testChunkStore(pathRoot);
    testChunkStoreGenerationTag(pathRoot);
    testChunkStoreWriteDeleteRace(pathRoot);
    // 读路径区分 IO 失败与内容损坏；§3.9：trash 按文件回收。
    testChunkOpenStatusDistinguishesIoError(pathRoot);
    testChunkStoreTrashReclaimIsPerFile(pathRoot);
    testMetaState(pathRoot);
    testRaftLog(pathRoot);
    testEngineFlow(pathRoot);
    testPublishConcurrentReplayPrecheck(pathRoot);
    testRateLimiter();
    // 按键布局检测，并分开报告 MetaState 与快照。
    testKeycodecOffsetDecode();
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
    return runEngineCoreUnitTests(pathRoot) == 0 ? 0 : 1;
}
