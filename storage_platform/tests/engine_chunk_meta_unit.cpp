// 块代际分配/恢复与对象块布局校验（引擎单测，P0-6 按域拆分，纯机械搬移）。
// 测试函数体逐字未改；共享 fixture 见 tests/support/（offline_fixtures 依次包含
// support 与 fixtures）。
#include "support/engine_unit_offline_fixtures.h"
#include "support/engine_unit_entrypoints.h"


// 块记录被回收后，代际不能从 1 重新计数。旧实现 nextChunkGeneration 只看
// 状态机里**现存**的记录（不存在就从 1 开始），于是"回收 → 同内容重传"会复用一个用过的
// 代际；迟到的旧代际副本删除（onDeleteReplicaChunk 只在本地代际更大时拒绝）因此被接受，
// 新副本文件随即被删。本用例断言代际跨回收严格单调，且旧代际删除被拒后新副本仍在。
void testChunkGenerationNotReusedAfterReclaim(const fs::path &pathRoot) {
    using namespace sp::engine;
    const std::string strBody = "gc-gen-body";
    const std::string strSha = sp::sha256Hex(strBody);
    const int64_t i64NowMs = 1780005000000;
    fs::remove_all(pathRoot / "gc-gen");
    sp::Config config = makeEngineConfig(pathRoot / "gc-gen");
    config.m_strNodeId = "node-1";
    config.m_vClusterNodes = {"node-1"};
    DistributedEngine engine(config);
    check(engine.start(), "块代际：引擎启动");

    auto putChunk = [&]() {
        ChunkRecord chunk;
        chunk.m_strChunkId = strSha;
        chunk.m_u64Length = strBody.size();
        chunk.m_strSha256 = strSha;
        chunk.m_u32PgId = 0;
        chunk.m_nDesiredReplicas = 1;
        chunk.m_vReplicaNodes = {"node-1"};
        chunk.m_i64CreatedAtMs = i64NowMs;
        (void)applyCommandForTest(engine, cmd::encodePutChunk(chunk));
        const auto optRecord = chunkRecordForTest(engine, strSha);
        return optRecord.has_value() ? optRecord->m_u64Generation : 0;
    };
    auto dumpReclaim = [&](uint64_t u64Generation) {
        return sp::parseJsonStrict(
                   applyCommandForTest(engine,
                                       cmd::encodeDeleteChunks({{strSha, u64Generation}},
                                                               i64NowMs)),
                   "gen reclaim")
            .value("deleted", 0ULL);
    };

    const uint64_t u64First = putChunk();
    check(u64First >= 1, "块代际：首次写入得到有效代际");
    check(dumpReclaim(u64First) == 1, "块代际：代际匹配时可回收（记录移除）");
    check(!chunkRecordForTest(engine, strSha).has_value(), "块代际：块记录已移除");

    // 回收后同内容重传 + 新副本落盘（模拟真实写入）。
    const uint64_t u64Second = putChunk();
    check(u64Second > u64First, "块代际：回收后重传得到更大代际（不复用已用过的值）");
    const fs::path pathFile = gcChunkFilePath(config, strSha);
    fs::create_directories(pathFile.parent_path());
    {
        std::FILE *pFile = std::fopen(pathFile.string().c_str(), "wb");
        check(pFile != nullptr, "块代际：写入新副本文件");
        if (pFile != nullptr) {
            (void)std::fwrite(strBody.data(), 1, strBody.size(), pFile);
            (void)std::fclose(pFile);
        }
    }
    // 迟到的旧代际副本删除必须被拒 —— 旧实现会在这里删掉新副本。
    check(!engine.onDeleteReplicaChunk(strSha, u64First),
          "块代际：重传后旧代际副本删除被拒");
    check(fs::exists(pathFile), "块代际：被拒后新副本文件仍在（旧实现此处已消失）");
    // 无墓碑时即使代际正确也不得删：授权只看墓碑。
    check(!engine.onDeleteReplicaChunk(strSha, u64Second),
          "块代际：无墓碑时当前代际副本删除也被拒");
    check(fs::exists(pathFile), "块代际：无墓碑被拒后新副本文件仍在");
    // 墓碑经 Raft 落盘（记录与水位同一批）后，同代际删除才可执行。
    check(dumpReclaim(u64Second) == 1, "块代际：第二轮回收成功（墓碑落盘）");
    check(engine.onDeleteReplicaChunk(strSha, u64Second), "块代际：墓碑落盘后当前代际删除可执行");
    check(!fs::exists(pathFile), "块代际：墓碑驱动删除后副本文件移除");

    // 再走一轮重传：水位必须继续单调。
    const uint64_t u64Third = putChunk();
    check(u64Third > u64Second, "块代际：第二轮重传仍严格递增");
}

// 升级边界，由对抗式复核的探针复现：水位键是本改动引入的，旧二进制写下的
// 目录没有它；那里唯一残留的"已用过的代际"是回收墓碑（chunkgc/<id>）。分配器若只看
// 水位与现有记录，升级后同内容重传会重新分配到墓碑里的同一代际，而墓碑驱动的副本删除
// 重试正好带着那一代 —— 新副本被删。本用例直接构造该现场，断言分配必须参考墓碑，
// 且墓碑与记录在同一次落盘里清除。
void testChunkGenerationAllocationConsidersTombstone(const fs::path &pathRoot) {
    using namespace sp::engine;
    fs::remove_all(pathRoot / "metastate-gen");
    MetaState state(makeEngineConfig(pathRoot / "metastate-gen"), "node-1");
    state.open();

    const std::string strChunkId = "chunk-gen-tombstone";
    // 升级现场：没有块记录、没有水位键，只有一条代际 3 的回收墓碑。
    const sp::Json jsTombstone = {{"chunk_id", strChunkId},
                                 {"generation", uint64_t{3}},
                                 {"replica_nodes", sp::Json::array({"node-1"})},
                                 {"deleted_at_ms", int64_t{0}}};
    check(state.putChunkGc(strChunkId, sp::dumpJson(jsTombstone)), "代际水位：墓碑已写入");

    ChunkRecord chunk;
    chunk.m_strChunkId = strChunkId;
    chunk.m_u64Length = 7;
    chunk.m_eState = ChunkState::kCommitted;
    // 新写入不声明代际（0 = 无声明），权威值只能来自状态机。
    check(state.putChunkAllocatingGeneration(chunk), "代际水位：分配并写入块记录");
    check(chunk.m_u64Generation > 3,
          "代际水位：分配必须大于墓碑里的旧代际（否则旧删除请求会删掉新副本）");
    check(!state.getChunkGc(strChunkId).has_value(),
          "代际水位：墓碑与记录同批清除（写入保护不留窗口）");
    const auto optStored = state.getChunk(strChunkId);
    check(optStored.has_value() && optStored->m_u64Generation == chunk.m_u64Generation,
          "代际水位：生效代际已落盘");

    // 水位随记录存在而继续单调：回收后再分配必须再上一个台阶。
    check(state.deleteChunkRaw(strChunkId), "代际水位：移除块记录");
    ChunkRecord chunkAgain;
    chunkAgain.m_strChunkId = strChunkId;
    chunkAgain.m_eState = ChunkState::kCommitted;
    check(state.putChunkAllocatingGeneration(chunkAgain), "代际水位：再次分配");
    check(chunkAgain.m_u64Generation > chunk.m_u64Generation,
          "代际水位：回收后重传的代际仍严格递增");
}

// 快照恢复的确定性：逐块代际水位随快照迁移，恢复必须是**快照的纯函数**，
// 不再合并本地状态。旧实现把本地更大的水位并回来，使两个节点恢复**同一份快照**后
// 重放**同一条命令**得到不同代际（一个保留本地水位、一个用快照水位），永久分叉。
//
// 注意：这**有意放弃**了旧用例 testChunkGenerationSurvivesOldSnapshotRestore 的保证——
// “恢复一份完全没有 chunkgen/ 键的旧格式快照时保留本地水位”。该保护与恢复确定性互斥，
// 且旧格式缺口（升级前二进制写入、已 GC 完毕、无水位键）本就是 docs/store-design §11:424
// 记录的**已接受边界**：它只能靠“升级立即产生的水位/墓碑”缓解，不能靠合并本地状态；
// 引入确定性恢复后，该缺口在首个新格式快照落盘后即被关闭（replay 会从 snapshotIndex
// 重建快照之后的全部水位）。
void testChunkGenerationRestoreIsDeterministic(const fs::path &pathRoot) {
    using namespace sp::engine;
    fs::remove_all(pathRoot / "gen-restore-det");
    sp::Config configA = makeEngineConfig(pathRoot / "gen-restore-det-a");
    MetaState stateA(configA, "node-1");
    stateA.open();

    const std::string strChunkId = sp::sha256Hex("gen-restore-det");
    std::map<std::string, uint64_t> mapAlloc;
    check(stateA.allocateChunkGenerations({strChunkId}, 1, mapAlloc), "恢复确定：索引1分配成功");
    // 同一份快照：覆盖索引1的水位。
    const std::string strSnapshot = stateA.snapshotJson();
    // A 继续前进到索引3：本地水位/记录都比快照新（旧实现会把它并回来）。
    check(stateA.allocateChunkGenerations({strChunkId}, 2, mapAlloc), "恢复确定：A 前进到索引2");
    check(stateA.allocateChunkGenerations({strChunkId}, 3, mapAlloc), "恢复确定：A 前进到索引3");

    sp::Config configB = makeEngineConfig(pathRoot / "gen-restore-det-b");
    MetaState stateB(configB, "node-2");
    stateB.open();

    check(stateA.restoreSnapshotJson(strSnapshot), "恢复确定：A 恢复同一快照");
    check(stateB.restoreSnapshotJson(strSnapshot), "恢复确定：B 恢复同一快照");

    // 两边用**同一索引**重放同一条分配命令：必须得到相同代际。
    std::map<std::string, uint64_t> mapA;
    std::map<std::string, uint64_t> mapB;
    check(stateA.allocateChunkGenerations({strChunkId}, 2, mapA), "恢复确定：A 重放索引2");
    check(stateB.allocateChunkGenerations({strChunkId}, 2, mapB), "恢复确定：B 重放索引2");
    check(mapA[strChunkId] == mapB[strChunkId],
          "恢复确定：同一快照上重放同一命令得到相同代际（旧实现 A=本地水位+1、B=快照水位+1）");
    stateA.close();
    stateB.close();
}

// 快照恢复迁移代际水位：新格式快照自带 chunkgen/ 水位，恢复必须把它一起
// 迁移（由 restoreSnapshotJson 的 jsCf 循环照常写入）。本用例守住"纯函数恢复不能把水位
// 键整个丢掉"这一侧——**注意它不断言代际不复用**：此处的本地水位与快照水位相同（同一
// 实例先分配再快照再恢复），因此无法区分"迁移了快照水位"与"保留了本地水位"。
// 旧格式（无 chunkgen/ 键）的"不复用已回收代际"保证已按 §11 **有意放弃**，见
// testChunkGenerationOldFormatRestoreDeterministic。
void testChunkGenerationRestoreMigratesWatermark(const fs::path &pathRoot) {
    using namespace sp::engine;
    fs::remove_all(pathRoot / "gen-restore-reuse");
    MetaState state(makeEngineConfig(pathRoot / "gen-restore-reuse"), "node-1");
    state.open();

    const std::string strChunkId = sp::sha256Hex("gen-restore-reuse");
    ChunkRecord chunk;
    chunk.m_strChunkId = strChunkId;
    chunk.m_eState = ChunkState::kCommitted;
    check(state.putChunkAllocatingGeneration(chunk, 1), "恢复迁移水位：索引1首次分配成功");
    const uint64_t u64First = chunk.m_u64Generation;
    check(u64First >= 1, "恢复迁移水位：首次分配得到有效代际");
    check(state.deleteChunkRaw(strChunkId), "恢复迁移水位：块记录已回收");
    check(!state.getChunk(strChunkId).has_value(), "恢复迁移水位：块记录不存在");

    // 快照自带水位（新格式）：恢复后水位随快照迁移，恢复后再次分配也必须严格递增。
    const std::string strSnapshot = state.snapshotJson();
    check(state.restoreSnapshotJson(strSnapshot), "恢复迁移水位：恢复含水位快照成功");

    ChunkRecord chunkAgain;
    chunkAgain.m_strChunkId = strChunkId;
    chunkAgain.m_eState = ChunkState::kCommitted;
    check(state.putChunkAllocatingGeneration(chunkAgain, 2), "恢复迁移水位：恢复后再次分配成功");
    check(chunkAgain.m_u64Generation > u64First,
          "恢复迁移水位：恢复快照后水位未丢失（chunkgen/ 键随快照迁移）");
    state.close();
}

/// 旧格式快照（无 chunkgen/ 键）的恢复确定性：docs/store-design §11 明确**放弃**了旧格式
// 的"不复用已回收代际"保证（升级前二进制写入、已 GC 完毕的块，其已用代际不可恢复；原先
// "恢复旧快照时保留本地更大水位"的缓解与纯函数恢复互斥，已移除）。本用例只断言**确定性**：
// 两个节点恢复同一份旧格式快照、以同一索引重放同一分配命令，必须得到相同代际——不得声称
// 能阻止代际复用。
//
// 注意：快照格式 v2 已把键值改为 base64 数组；本用例要模拟的是**旧格式**
//（无 "format" 字段、键为原始 RocksDB 键的 JSON 对象），因此直接手工构造该形状，
// 而不是去篡改 v2 产物。
void testChunkGenerationOldFormatRestoreDeterministic(const fs::path &pathRoot) {
    using namespace sp::engine;
    const std::string strChunkId = sp::sha256Hex("gen-restore-oldfmt");

    // 直接构造旧格式快照：只有一条记录（无 chunkgen/ 水位键），模拟升级前的产物。
    std::string strOldFormat;
    {
        const sp::Json jsData = {{"meta", sp::Json::object()},
                                 {"chunks", sp::Json::object()},
                                 {"tasks", sp::Json::object()},
                                 {"idempotency", sp::Json::object()}};
        strOldFormat = sp::dumpJson({{"commit_index", 1},
                                     {"term", 1},
                                     {"data", jsData}});
        // 确认构造出的确实是旧格式（无 format 字段、无 U+FFFD）。
        check(strOldFormat.find("\"format\"") == std::string::npos,
              "旧格式恢复：构造的快照确实无 format 字段");
        check(strOldFormat.find("\xEF\xBF\xBD") == std::string::npos,
              "旧格式恢复：构造的快照不含 U+FFFD（属可接受的旧格式）");
    }

    // 两节点恢复同一份旧格式快照，以**同一索引**重放同一条分配命令：代际必须一致。
    fs::remove_all(pathRoot / "gen-restore-oldfmt-a");
    fs::remove_all(pathRoot / "gen-restore-oldfmt-b");
    MetaState stateA(makeEngineConfig(pathRoot / "gen-restore-oldfmt-a"), "node-1");
    MetaState stateB(makeEngineConfig(pathRoot / "gen-restore-oldfmt-b"), "node-2");
    stateA.open();
    stateB.open();
    check(stateA.restoreSnapshotJson(strOldFormat), "旧格式恢复：A 恢复旧格式快照");
    check(stateB.restoreSnapshotJson(strOldFormat), "旧格式恢复：B 恢复旧格式快照");
    std::map<std::string, uint64_t> mapA;
    std::map<std::string, uint64_t> mapB;
    check(stateA.allocateChunkGenerations({strChunkId}, 2, mapA), "旧格式恢复：A 重放索引2");
    check(stateB.allocateChunkGenerations({strChunkId}, 2, mapB), "旧格式恢复：B 重放索引2");
    check(mapA[strChunkId] == mapB[strChunkId],
          "旧格式恢复：同一旧格式快照上重放同一命令得到相同代际（确定性，不保证不复用）");
    stateA.close();
    stateB.close();
}

// 崩溃恢复（`raft_apply_before_last_applied`）：状态机已施加、lastApplied 未持久化时，
// 重启后同一条日志会被重放。代际分配与 put_chunk 都必须**按 Raft 日志索引幂等**——
// 同一索引重放只返回存量代际、不写任何键，否则重放会把水位/记录代际再抬一档，让重放
// 节点与在线节点分叉。
void testChunkGenerationReplayIdempotent(const fs::path &pathRoot) {
    using namespace sp::engine;
    fs::remove_all(pathRoot / "gen-replay");
    sp::Config config = makeEngineConfig(pathRoot / "gen-replay");
    config.m_strNodeId = "node-1";
    config.m_vClusterNodes = {"node-1"};
    DistributedEngine engine(config);
    check(engine.start(), "代际重放：引擎启动");

    const std::string strChunkId = sp::sha256Hex("gen-replay-body");

    // (a) alloc：同一索引重复投喂必须返回同一代际；换新索引才继续 +1。
    const uint64_t u64Index = 7;
    const sp::Json jsFirst = sp::parseJsonStrict(
        applyCommandForTest(engine, cmd::encodeAllocChunkGenerations({strChunkId}), u64Index),
        "replay-alloc-first");
    const uint64_t u64Gen1 = jsFirst["generations"][strChunkId].get<uint64_t>();
    check(u64Gen1 >= 1, "代际重放：首次分配得到有效代际");
    const sp::Json jsReplay = sp::parseJsonStrict(
        applyCommandForTest(engine, cmd::encodeAllocChunkGenerations({strChunkId}), u64Index),
        "replay-alloc-again");
    check(jsReplay["generations"][strChunkId].get<uint64_t>() == u64Gen1,
          "代际重放：同一索引重放返回存量代际（不再 +1）");
    const sp::Json jsNext = sp::parseJsonStrict(
        applyCommandForTest(engine, cmd::encodeAllocChunkGenerations({strChunkId}), u64Index + 1),
        "replay-alloc-next-index");
    check(jsNext["generations"][strChunkId].get<uint64_t>() == u64Gen1 + 1,
          "代际重放：新索引分配继续严格 +1");

    // (b) put_chunk：同一索引重复投喂，落盘记录代际不变且等于首次值。
    ChunkRecord record;
    record.m_strChunkId = strChunkId;
    record.m_u64Length = 15;
    record.m_strSha256 = strChunkId;
    record.m_u32PgId = 0;
    record.m_nDesiredReplicas = 1;
    record.m_vReplicaNodes = {"node-1"};
    record.m_i64CreatedAtMs = 1780010000000;
    const uint64_t u64PutIndex = 11;
    (void)applyCommandForTest(engine, cmd::encodePutChunk(record), u64PutIndex);
    const auto optFirst = chunkRecordForTest(engine, strChunkId);
    check(optFirst.has_value(), "代际重放：put_chunk 首次已写入记录");
    const uint64_t u64Rec1 = optFirst.has_value() ? optFirst->m_u64Generation : 0;
    check(u64Rec1 >= 1, "代际重放：put_chunk 首次得到有效记录代际");
    (void)applyCommandForTest(engine, cmd::encodePutChunk(record), u64PutIndex);
    const auto optReplay = chunkRecordForTest(engine, strChunkId);
    check(optReplay.has_value() && optReplay->m_u64Generation == u64Rec1,
          "代际重放：put_chunk 同索引重放后记录代际不变");

    engine.stop();
}

// store-design §11「副本落盘与旧代际删除的竞态窗口」+ 预约复核：写入者拿到预约 R 后、
// 写文件前，可能有更新的 alloc + GC 推进了水位与回收墓碑。若仍用旧预约 R 标记文件，
// 迟到的 GC（携带事件前记录的代际 gc）会把这份更新副本当"旧文件"删掉，而写入者已上报
// durable。修复的防线：writeChunk 幂等短路发现文件已带**更大**的代际标记时拒绝上报
// durable（三条写入路径另在写文件前用 revalidateChunkGeneration 复核）。
// 判别性：撤销防线后过期预约写入返回 durable（!bStaleDurable 失败），且既有文件会被
// 随后的删除清掉。
void testChunkGenerationStaleReservationCannotDeleteNewReplica(const fs::path &pathRoot) {
    using namespace sp::engine;
    fs::remove_all(pathRoot / "stale-reservation");
    sp::Config config = makeEngineConfig(pathRoot / "stale-reservation");
    config.m_strNodeId = "node-1";
    config.m_vClusterNodes = {"node-1"};
    DistributedEngine engine(config);
    check(engine.start(), "预约复核：引擎启动");

    const std::string strData = "stale-reservation-body";
    const std::string strChunkId = sp::sha256Hex(strData);
    const int64_t i64NowMs = 1780015000000;
    const fs::path pathFile = gcChunkFilePath(config, strChunkId);
    std::string strError;

    // 旧预约 ra 先分配，随后更新的 rb 抢先（模拟另一上传的 alloc）。
    const sp::Json jsA = sp::parseJsonStrict(
        applyCommandForTest(engine, cmd::encodeAllocChunkGenerations({strChunkId})), "alloc-ra");
    const uint64_t u64Ra = jsA["generations"][strChunkId].get<uint64_t>();
    const sp::Json jsB = sp::parseJsonStrict(
        applyCommandForTest(engine, cmd::encodeAllocChunkGenerations({strChunkId})), "alloc-rb");
    const uint64_t u64Rb = jsB["generations"][strChunkId].get<uint64_t>();
    check(u64Rb > u64Ra, "预约复核：新预约代际严格大于旧预约");

    // 新预约 rb 抢先落盘（文件标记 rb）。
    check(replicaStored(engine.onStoreReplicaChunk(strChunkId, u64Rb, strData.data(), strData.size(), strError)),
          "预约复核：新预约副本落盘");
    check(readChunkTagForTest(engine, strChunkId) == std::optional<uint64_t>(u64Rb),
          "预约复核：文件标记为新预约代际");

    // 提交块记录（拿到生效代际 gc），随后回收落墓碑（记录移除）。
    ChunkRecord chunk;
    chunk.m_strChunkId = strChunkId;
    chunk.m_u64Length = strData.size();
    chunk.m_strSha256 = strChunkId;
    chunk.m_u32PgId = 0;
    chunk.m_nDesiredReplicas = 1;
    chunk.m_vReplicaNodes = {"node-1"};
    chunk.m_i64CreatedAtMs = i64NowMs;
    (void)applyCommandForTest(engine, cmd::encodePutChunk(chunk));
    const auto optRec = chunkRecordForTest(engine, strChunkId);
    check(optRec.has_value(), "预约复核：块记录已提交");
    const uint64_t u64Gc = optRec.has_value() ? optRec->m_u64Generation : 0;
    check(sp::parseJsonStrict(
              applyCommandForTest(engine,
                                  cmd::encodeDeleteChunks({{strChunkId, u64Gc}}, i64NowMs)),
              "gc")
              .value("deleted", 0ULL) == 1,
          "预约复核：记录已回收（墓碑落盘）");

    // 迟到写入者用更早的预约 ra 写：必须被拒（不得上报 durable）。修复前它会被照单
    // 全收并报告 durable，随后携带更新代际的删除就把这份副本清掉，而调用方已认为它
    // 落盘成功——这正是 §11 的误删。断言 stale 写入被拒、既有新代际文件未被越过防线。
    const bool bStaleDurable =
        replicaStored(engine.onStoreReplicaChunk(strChunkId, u64Ra, strData.data(), strData.size(), strError));
    check(!bStaleDurable, "预约复核：过期预约副本写入必须被拒绝（不得上报 durable）");
    check(fs::exists(pathFile) &&
              readChunkTagForTest(engine, strChunkId) == std::optional<uint64_t>(u64Rb),
          "预约复核：被拒后既有新代际文件仍在且标记未回退");
    // 携带更新（当前）记录代际的删除是该代的正当回收，照常执行（防线不误拦正常回收）。
    check(engine.onDeleteReplicaChunk(strChunkId, u64Gc),
          "预约复核：当前代际的删除照常执行（防线只拦过期预约）");

    // 恢复：重新分配 + 重新落盘 + 提交，副本必须可读。
    const sp::Json jsRec = sp::parseJsonStrict(
        applyCommandForTest(engine, cmd::encodeAllocChunkGenerations({strChunkId})), "alloc-rec");
    const uint64_t u64Rec = jsRec["generations"][strChunkId].get<uint64_t>();
    check(u64Rec > u64Gc, "预约复核：恢复分配代际大于被回收代际");
    check(replicaStored(engine.onStoreReplicaChunk(strChunkId, u64Rec, strData.data(), strData.size(), strError)),
          "预约复核：恢复写入落盘");
    (void)applyCommandForTest(engine, cmd::encodePutChunk(chunk));
    std::string strOut;
    check(engine.onReadReplicaChunk(strChunkId, 0, strData.size(), strOut, strError) &&
              strOut == strData,
          "预约复核：恢复后副本可读且内容一致");
    check(fs::exists(pathFile), "预约复核：恢复后本地副本文件存在");
    check(readChunkTagForTest(engine, strChunkId) == std::optional<uint64_t>(u64Rec),
          "预约复核：恢复后文件标记为恢复预约代际");
}

// maxGcGeneration 水位：MetaState 层的确定性用例，覆盖判据的三条性质——
// (1) max_gc 只在删除真正发生时推进，普通 alloc / put_chunk 不推进；
// (2) 旧键（无 max_gc 字段）按 0 上转换，0 永不误判；
// (3) max_gc 随快照迁移（新旧快照往返一致）。
// 判别性：撤销 max_gc 推进（deleteChunkLeavingTombstone 不写该字段）后本用例失败。
void testChunkMaxGcWatermark(const fs::path &pathRoot) {
    using namespace sp::engine;
    fs::remove_all(pathRoot / "chunk-maxgc");
    MetaState state(makeEngineConfig(pathRoot / "chunk-maxgc"), "node-1");
    state.open();

    const std::string strChunkId = sp::sha256Hex("chunk-maxgc-body");
    check(state.chunkMaxGcGeneration(strChunkId) == 0, "maxgc：初始无水位时 max_gc=0");

    // 分配 + 提交记录：max_gc 不得被推进（只有回收才有否决权）。
    ChunkRecord chunk;
    chunk.m_strChunkId = strChunkId;
    chunk.m_eState = ChunkState::kCommitted;
    check(state.putChunkAllocatingGeneration(chunk, 1), "maxgc：提交块记录成功");
    const uint64_t u64Gen = chunk.m_u64Generation;
    check(u64Gen >= 1, "maxgc：记录拿到有效代际");
    check(state.chunkMaxGcGeneration(strChunkId) == 0,
          "maxgc：普通 alloc/put_chunk 不推进 max_gc（§5.7 核心）");

    // 再分配一次：水位抬高，max_gc 仍为 0。
    std::map<std::string, uint64_t> mapAlloc;
    check(state.allocateChunkGenerations({strChunkId}, 2, mapAlloc), "maxgc：再次分配成功");
    check(state.chunkMaxGcGeneration(strChunkId) == 0,
          "maxgc：再次普通 alloc 仍不推进 max_gc");

    // 真正回收（墓碑 + 删记录 + 推进 max_gc 同批）：max_gc ← 被删记录代际。
    const std::string strTombstone = sp::dumpJson({{"chunk_id", strChunkId},
                                                  {"generation", u64Gen},
                                                  {"replica_nodes", sp::Json::array()},
                                                  {"deleted_at_ms", int64_t{0}}});
    check(state.deleteChunkLeavingTombstone(strChunkId, strTombstone, u64Gen),
          "maxgc：删除并落墓碑成功");
    check(state.chunkMaxGcGeneration(strChunkId) == u64Gen,
          "maxgc：删除真正发生时 max_gc 推进到被删记录代际");
    check(!state.getChunk(strChunkId).has_value(), "maxgc：块记录已移除");

    // 快照往返：max_gc 随快照迁移（新格式快照含该字段）。
    const std::string strSnapshot = state.snapshotJson();
    check(state.restoreSnapshotJson(strSnapshot), "maxgc：恢复含 max_gc 的快照");
    check(state.chunkMaxGcGeneration(strChunkId) == u64Gen,
          "maxgc：max_gc 随快照往返保持一致");
    state.close();

    // 旧键（无 max_gc 字段）上转换：直接手工写一个只有 generation/last_index 的水位键，
    // 读出的 max_gc 必须为 0（0 永不误判为"已回收"）。
    fs::remove_all(pathRoot / "chunk-maxgc-old");
    MetaState stateOld(makeEngineConfig(pathRoot / "chunk-maxgc-old"), "node-1");
    stateOld.open();
    // 通过公开 API 造一个旧形状水位不可行，改为验证"从未分配过的块 max_gc 恒为 0"——
    // 等价于旧键缺省语义（缺字段 value() 默认 0）。
    check(stateOld.chunkMaxGcGeneration(sp::sha256Hex("never-allocated")) == 0,
          "maxgc：无水位键的块 max_gc=0（旧键缺省语义）");
    stateOld.close();
}

// 并发上传同一块的误判：两个上传交错 alloc 同一块时，后者的 alloc 会把
// chunkGenerationFloor 抬高，使前者已拿到的预约被判"过期"——但这**不是 GC**。
// 旧实现在此直接返回 503 database_unavailable（"未达多数派"），让并发写同一内容必然
// 有一个失败，且错误码误导。修复后单块写入对"预约过期"重试（重新分配→重写→重提交），
// 直到成功或用尽（用尽返回可区分的 kGenerationStale）。
// 判别性：撤销重试（首轮 stale 即返回失败）后，本用例第一次写入会得到 GenerationStale。
void testChunkGenerationConcurrentAllocRetry(const fs::path &pathRoot) {
    using namespace sp::engine;
    fs::remove_all(pathRoot / "gen-concurrent-retry");
    sp::Config config = makeEngineConfig(pathRoot / "gen-concurrent-retry");
    config.m_strNodeId = "node-1";
    config.m_vClusterNodes = {"node-1"};
    DistributedEngine engine(config);
    check(engine.start(), "并发预约：引擎启动");
    std::string strDetail;
    for (int nWait = 0; nWait < 200 && !engine.ready(strDetail); ++nWait) {
        std::this_thread::sleep_for(std::chrono::milliseconds(20));
    }
    check(engine.ready(strDetail), "并发预约：选举完成后就绪");

    const std::string strData = "concurrent-alloc-body";
    const std::string strChunkId = sp::sha256Hex(strData);

    // 上传 A 拿到预约 r1。
    const sp::Json jsR1 = sp::parseJsonStrict(
        applyCommandForTest(engine, cmd::encodeAllocChunkGenerations({strChunkId})), "alloc-r1");
    const uint64_t u64R1 = jsR1["generations"][strChunkId].get<uint64_t>();
    // 上传 B 交错，把水位抬高（这是"并发同内容上传"的常态，未发生 GC）。
    (void)applyCommandForTest(engine, cmd::encodeAllocChunkGenerations({strChunkId}));

    // A 用陈旧预约 r1 提交：复核阶段(写文件前)就会重新分配，直接成功。这条覆盖"交错
    // 发生在写文件之前"的常见窗口。
    const int nOutcome = writeChunkWithReservationForTest(engine, strChunkId, strData, u64R1);
    check(nOutcome == 0,
          "并发预约：陈旧预约的单块写入应自动重试成功（不得返回未达多数派/冲突）");
    const auto optRecord = chunkRecordForTest(engine, strChunkId);
    check(optRecord.has_value(), "并发预约：块记录已提交且对象可见性可推进");

    // 关键窗口：复核**之后**、提交**之前**发生并发 alloc。用测试缝在这一刻抬高水位，
    // 使提交时预约已过期 → 必须触发重试并最终成功，而不是误报失败（核心）。
    // 判别性：撤销重试（首轮 stale 即返回 GenerationStale）后，此处第二次写入返回 3。
    const std::string strData2 = "concurrent-alloc-body-2";
    const std::string strChunkId2 = sp::sha256Hex(strData2);
    const sp::Json js2 = sp::parseJsonStrict(
        applyCommandForTest(engine, cmd::encodeAllocChunkGenerations({strChunkId2})), "alloc-c2");
    const uint64_t u64C2 = js2["generations"][strChunkId2].get<uint64_t>();
    int nHookCalls = 0;
    setChunkWriteBeforeCommitHookForTest(engine, [&engine, &nHookCalls, strChunkId2]() {
        ++nHookCalls;
        // 在"复核后、提交前"抬高下界：使本次携带的预约在 apply 复核时被判过期。
        (void)applyCommandForTest(engine, cmd::encodeAllocChunkGenerations({strChunkId2}));
    });
    const int nOutcome2 = writeChunkWithReservationForTest(engine, strChunkId2, strData2, u64C2);
    check(nHookCalls == 1, "并发预约：测试缝在复核后/提交前恰好触发一次");
    check(nOutcome2 == 0,
          "并发预约：提交时预约被并发 alloc 抬高时，必须重试成功（不得误报失败）");
    check(chunkRecordForTest(engine, strChunkId2).has_value(),
          "并发预约：重试后块记录已提交");
    engine.stop();
}

// 对象提交的块布局校验：位置必须等于块序号，非末块必须满块（末块 1..kChunkSize）。
// 长度之和与逐块摘要都自洽但布局错位的记录会让跨块读静默错位，必须 fail-closed。
// 判别性：去掉位置/非末块长度校验 → 三个用例都返回成功（断言失败）。
void testObjectCommitRejectsBadChunkLayout(const fs::path &pathRoot) {
    using namespace sp::engine;
    const fs::path pathObject = pathRoot / "object-layout";
    fs::remove_all(pathObject);
    DistributedEngine engine(unitNodeConfig(pathObject));
    check(engine.start(), "块布局：引擎启动");
    waitEngineLeader(engine, "块布局");
    MetaState *pMeta = metaStateForTest(engine);

    // 两个块、块 ID 合法、长度之和等于对象大小——只有布局本身是错的。
    const std::string strShaA(64, 'a');
    const std::string strShaB(64, 'b');
    auto fnRecord = [&](uint32_t u32IndexA, uint64_t u64LenA, uint32_t u32IndexB,
                        uint64_t u64LenB) {
        ObjectRecord record;
        record.m_strObjectId = "obj-layout";
        record.m_strTenant = "proj-layout";
        record.m_u64Size = u64LenA + u64LenB;
        record.m_u32ChunkCount = 2;
        record.m_vChunks.push_back(ChunkRef{u32IndexA, strShaA, u64LenA});
        record.m_vChunks.push_back(ChunkRef{u32IndexB, strShaB, u64LenB});
        return record;
    };
    auto fnApply = [&](const ObjectRecord &record) {
        return sp::parseJsonStrict(applyCommandForTest(engine, cmd::encodePutObject(record)),
                                   "put_object 布局");
    };

    // ① 非末块不是满块（1024 + 1024）。
    const sp::Json jsShortTail = fnApply(fnRecord(0, 1024, 1, 1024));
    check(!jsShortTail.value("ok", true) &&
              jsShortTail.value("code", std::string()) == "invalid_state" &&
              jsShortTail.value("message", std::string()).find("非末块") != std::string::npos,
          "块布局：非末块长度不是 kChunkSize -> invalid_state");
    // ② 块序号与位置不符（首块序号 7）。
    const sp::Json jsBadIndex =
        fnApply(fnRecord(7, kChunkSize, 1, 1));
    check(!jsBadIndex.value("ok", true) &&
              jsBadIndex.value("message", std::string()).find("位置") != std::string::npos,
          "块布局：块序号与位置不符 -> invalid_state");
    // ③ 末块超过固定块大小。
    const sp::Json jsLongTail = fnApply(fnRecord(0, kChunkSize, 1, kChunkSize + 1));
    check(!jsLongTail.value("ok", true) &&
              jsLongTail.value("message", std::string()).find("末块") != std::string::npos,
          "块布局：末块长度超过 kChunkSize -> invalid_state");
    // fail-closed：被拒的记录不得落盘（不得留下不可读的可见对象）。
    check(!pMeta->getObject("obj-layout").has_value(), "块布局：被拒的对象记录不落盘");
    engine.stop();
}

int runEngineChunkMetaUnitTests(const fs::path &pathRoot) {
    testChunkGenerationNotReusedAfterReclaim(pathRoot);
    testChunkGenerationAllocationConsidersTombstone(pathRoot);
    testChunkGenerationRestoreIsDeterministic(pathRoot);
    testChunkGenerationRestoreMigratesWatermark(pathRoot);
    testChunkGenerationOldFormatRestoreDeterministic(pathRoot);
    testChunkGenerationReplayIdempotent(pathRoot);
    testChunkGenerationStaleReservationCannotDeleteNewReplica(pathRoot);
    testChunkGenerationConcurrentAllocRetry(pathRoot);
    testChunkMaxGcWatermark(pathRoot);
    testObjectCommitRejectsBadChunkLayout(pathRoot);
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
    return runEngineChunkMetaUnitTests(pathRoot) == 0 ? 0 : 1;
}
