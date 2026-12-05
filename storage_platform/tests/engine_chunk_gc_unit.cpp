// 块 GC 生命周期、墓碑、代际保护与崩溃交错（引擎单测，P0-6 按域拆分，纯机械搬移）。
// 测试函数体逐字未改；共享 fixture 见 tests/support/（offline_fixtures 依次包含
// support 与 fixtures）。
#include "support/engine_unit_offline_fixtures.h"
#include "support/engine_unit_entrypoints.h"


// GC 删除必须在 **apply 内**复核引用与代际。旧实现按 apply 外的引用快照逐块
// 提交删除，快照与 apply 之间"同内容重新上传并先提交对象/ChunkRef"会删掉活跃块。
void testChunkGcRechecksReferencesInApply(const fs::path &pathRoot) {
    using namespace sp::engine;
    const std::string strBody = "gc-recheck-body";
    const std::string strSha = sp::sha256Hex(strBody);
    const int64_t i64NowMs = 1780002000000;

    fs::remove_all(pathRoot / "gc-recheck");
    sp::Config config = makeEngineConfig(pathRoot / "gc-recheck");
    config.m_strNodeId = "node-1";
    config.m_vClusterNodes = {"node-1"};
    DistributedEngine engine(config);
    check(engine.start(), "GC 复核：引擎启动");

    ChunkRecord chunk;
    chunk.m_strChunkId = strSha;
    chunk.m_u64Length = strBody.size();
    chunk.m_strSha256 = strSha;
    chunk.m_u32PgId = 0;
    chunk.m_nDesiredReplicas = 1;
    chunk.m_vReplicaNodes = {"node-1"};
    chunk.m_u64Generation = 1;
    chunk.m_i64CreatedAtMs = i64NowMs;
    (void)applyCommandForTest(engine, cmd::encodePutChunk(chunk));

    // ① 代际不符（命令带过期代际）→ 跳过，不删。
    const sp::Json jsStale = sp::parseJsonStrict(
        applyCommandForTest(engine, cmd::encodeDeleteChunks({{strSha, 99ULL}}, i64NowMs)), "gc stale");
    check(jsStale.value("deleted", 0ULL) == 0 && jsStale["skipped"].size() == 1 &&
              jsStale["skipped"][0].value("reason", std::string()) == "generation_mismatch",
          "代际不符时 apply 内跳过删除");

    // ② 模拟"快照之后、apply 之前"的新写入：对象先提交并引用该块 → 同一命令必须不删。
    ObjectRecord object;
    object.m_strObjectId = "gc-recheck-object";
    object.m_strTenant = "proj-gc";
    object.m_u64Size = strBody.size();
    object.m_u32ChunkCount = 1;
    object.m_u64Version = 1;
    object.m_strSha256 = strSha;
    object.m_vChunks = {{0, strSha, strBody.size()}};
    object.i64CreatedAtMs = i64NowMs;
    (void)applyCommandForTest(engine, cmd::encodePutObject(object));

    const sp::Json jsReferenced = sp::parseJsonStrict(
        applyCommandForTest(engine, cmd::encodeDeleteChunks({{strSha, 1ULL}}, i64NowMs)), "gc referenced");
    check(jsReferenced.value("deleted", 0ULL) == 0 && jsReferenced["skipped"].size() == 1 &&
              jsReferenced["skipped"][0].value("reason", std::string()) == "referenced",
          "apply 内引用复核保护活跃块（旧实现会在这里删掉它）");

    // ③ 引用消失（对象被回收）后同一命令才真正删除；releaseChunks 对已删块幂等返回 0。
    (void)applyCommandForTest(engine, cmd::encodePurgeObject("gc-recheck-object"));
    const sp::Json jsDeleted = sp::parseJsonStrict(
        applyCommandForTest(engine, cmd::encodeDeleteChunks({{strSha, 1ULL}}, i64NowMs)), "gc deleted");
    check(jsDeleted.value("deleted", 0ULL) == 1 && jsDeleted["skipped"].empty(),
          "引用消失且代际一致后按批删除成功");
}

void testSingleChunkDeleteAlsoLeavesIntent(const fs::path &pathRoot) {
    using namespace sp::engine;
    // 收尾不变量：任何"删块元数据"的路径都必须留下删除意图，否则副本文件
    // 永久残留（无墓碑 → 无法驱动物理回收）。本用例在未加不变量时必然失败。
    fs::remove_all(pathRoot / "gc-single");
    sp::Config config = makeEngineConfig(pathRoot / "gc-single");
    config.m_strNodeId = "node-1";
    config.m_vClusterNodes = {"node-1"};
    config.m_nGcGraceSeconds = 1;
    DistributedEngine engine(config);
    check(engine.start(), "GC 单块 op：引擎启动");

    const std::string strBody = "gc-single-body";
    const std::string strSha = sp::sha256Hex(strBody);
    const int64_t i64NowMs = 1780003400000;
    makeReclaimableOrphan(engine, pathRoot / "gc-single", config, strSha, strBody, {"node-1"},
                          i64NowMs - 100000);
    const fs::path pathFile = gcChunkFilePath(config, strSha);
    check(fs::exists(pathFile), "GC 单块 op：块文件就位");
    (void)applyCommandForTest(engine, cmd::encodeDeleteChunk(strSha));
    waitEngineLeader(engine, "GC 单块 op");
    check(engine.reclaimOrphans(256) >= 1, "GC 单块 op：留下删除意图（回收计数 +1）");
    check(!fs::exists(pathFile), "GC 单块 op：副本文件被真正删除（无意图时必然残留）");
}

void testChunkGcLifecycleFilesAndIdempotency(const fs::path &pathRoot) {
    using namespace sp::engine;
    fs::remove_all(pathRoot / "gc-life");
    sp::Config config = makeEngineConfig(pathRoot / "gc-life");
    config.m_strNodeId = "node-1";
    config.m_vClusterNodes = {"node-1"};
    config.m_nGcGraceSeconds = 1;
    DistributedEngine engine(config);
    check(engine.start(), "GC 生命周期：引擎启动");

    const std::string strBody = "gc-lifecycle-body";
    const std::string strSha = sp::sha256Hex(strBody);
    const int64_t i64NowMs = 1780003000000;
    makeReclaimableOrphan(engine, pathRoot / "gc-life", config, strSha, strBody, {"node-1"},
                          i64NowMs - 100000);
    const fs::path pathFile = gcChunkFilePath(config, strSha);
    check(fs::exists(pathFile), "GC 生命周期：块文件就位");
    waitEngineLeader(engine, "GC 生命周期");

    // ① 真实文件：回收后文件必须离开原位（进 trash），而不是只改元数据。
    check(engine.reclaimOrphans(256) >= 1, "GC 生命周期：孤儿块被回收");
    check(!fs::exists(pathFile), "GC 生命周期：真实块文件已移除");
    // ② 幂等：墓碑已清，再跑一轮不再重复删除、返回 0。
    check(engine.reclaimOrphans(256) == 0, "GC 生命周期：重复执行幂等（第二轮返回 0）");
}

void testChunkGcLifecycleRejectsLateReplicaDelete(const fs::path &pathRoot) {
    using namespace sp::engine;
    fs::remove_all(pathRoot / "gc-late");
    sp::Config config = makeEngineConfig(pathRoot / "gc-late");
    config.m_strNodeId = "node-1";
    config.m_vClusterNodes = {"node-1"};
    config.m_nGcGraceSeconds = 1;
    DistributedEngine engine(config);
    check(engine.start(), "GC 迟到删除：引擎启动");

    const std::string strBody = "gc-late-body";
    const std::string strSha = sp::sha256Hex(strBody);
    const int64_t i64NowMs = 1780003100000;
    makeReclaimableOrphan(engine, pathRoot / "gc-late", config, strSha, strBody, {"node-1"},
                          i64NowMs - 100000);
    // 模拟"新写入接管"：同 id 再写一次，代际升到 2（写入必须单调，否则核验无意义）。
    ChunkRecord chunkNew;
    chunkNew.m_strChunkId = strSha;
    chunkNew.m_u64Length = strBody.size();
    chunkNew.m_strSha256 = strSha;
    chunkNew.m_u32PgId = 0;
    chunkNew.m_nDesiredReplicas = 1;
    chunkNew.m_vReplicaNodes = {"node-1"};
    chunkNew.m_u64Generation = 2;
    chunkNew.m_i64CreatedAtMs = i64NowMs;
    (void)applyCommandForTest(engine, cmd::encodePutChunk(chunkNew));
    const fs::path pathFile = gcChunkFilePath(config, strSha);
    check(fs::exists(pathFile), "GC 迟到删除：新写入后文件在位");

    // 迟到的旧代际删除必须被接收节点拒绝（否则会删掉新写入的副本）。
    check(!engine.onDeleteReplicaChunk(strSha, 1), "GC 迟到删除：旧代际副本删除被拒绝");
    check(fs::exists(pathFile), "GC 迟到删除：被拒后文件仍在");
    // 无墓碑时当前代际的删除同样必须被拒：授权只看墓碑。
    check(!engine.onDeleteReplicaChunk(strSha, 2), "GC 迟到删除：无墓碑时当前代际删除也被拒");
    check(fs::exists(pathFile), "GC 迟到删除：无墓碑被拒后文件仍在");
    // 补上 Raft 墓碑后才允许删（合法回收路径）。
    check(sp::parseJsonStrict(
              applyCommandForTest(engine, cmd::encodeDeleteChunks({{strSha, 2ULL}}, i64NowMs)),
              "gc-late")
              .value("deleted", 0ULL) == 1,
          "GC 迟到删除：当前代际的墓碑已落盘");
    check(engine.onDeleteReplicaChunk(strSha, 2), "GC 迟到删除：墓碑落盘后当前代际删除成功");
    check(!fs::exists(pathFile), "GC 迟到删除：墓碑驱动的删除后文件移除");
}

void testChunkGcWriteProtectionClearsTombstone(const fs::path &pathRoot) {
    using namespace sp::engine;
    fs::remove_all(pathRoot / "gc-write");
    sp::Config config = makeEngineConfig(pathRoot / "gc-write");
    config.m_strNodeId = "node-1";
    config.m_vClusterNodes = {"node-1"};
    config.m_nGcGraceSeconds = 1;
    DistributedEngine engine(config);
    check(engine.start(), "GC 写入保护：引擎启动");

    const std::string strBody = "gc-write-body";
    const std::string strSha = sp::sha256Hex(strBody);
    const int64_t i64NowMs = 1780003200000;
    makeReclaimableOrphan(engine, pathRoot / "gc-write", config, strSha, strBody, {"node-1"},
                          i64NowMs - 100000);
    const fs::path pathFile = gcChunkFilePath(config, strSha);
    // 先写下删除意图（墓碑）+ 删元数据（与真实 GC 的同一条 apply 同构）。
    const sp::Json jsGc = sp::parseJsonStrict(
        applyCommandForTest(engine, cmd::encodeDeleteChunks({{strSha, 1ULL}}, i64NowMs)),
        "gc tombstone");
    check(jsGc.value("deleted", 0ULL) == 1, "GC 写入保护：删除意图已落盘（元数据已删）");
    // 复活：同 id 新写入（代际 2）→ 墓碑被清除；随后 GC 不得删掉这个副本。
    ChunkRecord chunkNew;
    chunkNew.m_strChunkId = strSha;
    chunkNew.m_u64Length = strBody.size();
    chunkNew.m_strSha256 = strSha;
    chunkNew.m_u32PgId = 0;
    chunkNew.m_nDesiredReplicas = 1;
    chunkNew.m_vReplicaNodes = {"node-1"};
    chunkNew.m_u64Generation = 2;
    chunkNew.m_i64CreatedAtMs = i64NowMs;
    (void)applyCommandForTest(engine, cmd::encodePutChunk(chunkNew));
    // 真实的"复活"总是 块 → 对象引用 两步：补上对象，否则该块仍是无引用的孤儿，
    // 孤儿扫描会（正确地）把它当泄漏回收，测不出写入保护。
    ObjectRecord object;
    object.m_strObjectId = "gc-write-object";
    object.m_strTenant = "proj-gc";
    object.m_u64Size = strBody.size();
    object.m_u32ChunkCount = 1;
    object.m_u64Version = 1;
    object.m_strSha256 = strSha;
    object.m_vChunks = {{0, strSha, strBody.size()}};
    object.i64CreatedAtMs = i64NowMs;
    (void)applyCommandForTest(engine, cmd::encodePutObject(object));
    waitEngineLeader(engine, "GC 写入保护");
    check(engine.reclaimOrphans(256) == 0, "GC 写入保护：复活后 GC 不认领旧删除意图");
    check(fs::exists(pathFile), "GC 写入保护：复活后的副本文件未被删除");
}

void testChunkGcKeepsTombstoneUntilReplicasConfirmed(const fs::path &pathRoot) {
    using namespace sp::engine;
    fs::remove_all(pathRoot / "gc-retry");
    sp::Config config = makeEngineConfig(pathRoot / "gc-retry");
    config.m_strNodeId = "node-1";
    // 单节点集群（多节点需要 gRPC）。墓碑里的 replica_nodes 由块记录自带，
    // 因此仍能构造"有一个远端副本无法确认"的场景。
    config.m_vClusterNodes = {"node-1"};
    config.m_nGcGraceSeconds = 1;
    DistributedEngine engine(config);
    check(engine.start(), "GC 重试：引擎启动");

    const std::string strBody = "gc-retry-body";
    const std::string strSha = sp::sha256Hex(strBody);
    const int64_t i64NowMs = 1780003300000;
    // 副本集合含一个本进程之外的节点：本轮无法确认，必须保留墓碑等下一轮重试。
    makeReclaimableOrphan(engine, pathRoot / "gc-retry", config, strSha, strBody,
                          {"node-1", "node-2"}, i64NowMs - 100000);
    const fs::path pathFile = gcChunkFilePath(config, strSha);
    waitEngineLeader(engine, "GC 重试");
    check(engine.reclaimOrphans(256) == 0, "GC 重试：远端副本未确认时不计完成");
    check(!fs::exists(pathFile), "GC 重试：本节点副本已就地删除（幂等）");
    check(engine.reclaimOrphans(256) == 0, "GC 重试：下一轮仍保留意图并重试（不误报完成）");
}

// 确定性：delete_chunks 的 apply 曾在引用枚举里用本机时钟判定"上传会话
// 是否到期"（sessionExpired → nowRfc3339）。同一份日志在时钟不同、应用进度不同的节点
// 因此算出不同的引用集合——同一条命令有的节点 deleted=0、有的 deleted=1，块元数据分叉。
// 本用例把**同一条日志**投喂给时钟相差一年半的两个实例，断言结果逐字相同；并断言
// 只有**已提交**的 EXPIRED 状态才会让分片块变成可回收（否则 GC 会永不回收）。
void testChunkGcReferenceSetIgnoresLocalClock(const fs::path &pathRoot) {
    using namespace sp::engine;
    const std::string strBody = "gc-clock-body";
    const std::string strSha = sp::sha256Hex(strBody);
    const std::string strProject = "proj-gc-clock";
    const std::string strUploadId = "upload-gc-clock";
    const int64_t i64NowMs = 1780004000000;

    // 会话正文：状态机不读时钟，全部字段来自命令。
    sp::Json jsPart;
    jsPart["number"] = 0;
    jsPart["size"] = strBody.size();
    jsPart["sha256"] = strSha;
    sp::Json jsParts = sp::Json::array();
    jsParts.push_back(jsPart);
    sp::Json jsSession;
    jsSession["upload_id"] = strUploadId;
    jsSession["blob_id"] = "blob-gc-clock";
    jsSession["project_id"] = strProject;
    jsSession["size"] = strBody.size();
    jsSession["sha256"] = "";
    jsSession["part_size"] = strBody.size();
    jsSession["state"] = "OPEN";
    jsSession["expires_at"] = "2026-06-01T00:00:00Z";
    jsSession["parts"] = jsParts;
    const std::string strSession = sp::dumpJson(jsSession);

    ChunkRecord chunk;
    chunk.m_strChunkId = strSha;
    chunk.m_u64Length = strBody.size();
    chunk.m_strSha256 = strSha;
    chunk.m_u32PgId = 0;
    chunk.m_nDesiredReplicas = 1;
    chunk.m_vReplicaNodes = {"node-1"};
    chunk.m_i64CreatedAtMs = i64NowMs;

    // 同一日志在给定本机时钟下的 apply 结果（返回"仍 OPEN"与"已提交 EXPIRED"两次删除）。
    auto applyLogAt = [&](const fs::path &pathEngine, const std::string &strClock) {
        const auto optClock = sp::parseRfc3339(strClock);
        check(optClock.has_value(), "GC 时钟无关：测试时钟可解析");
        sp::setClockOverride(optClock);
        fs::remove_all(pathEngine);
        sp::Config config = makeEngineConfig(pathEngine);
        config.m_strNodeId = "node-1";
        config.m_vClusterNodes = {"node-1"};
        DistributedEngine engine(config);
        check(engine.start(), "GC 时钟无关：引擎启动");
        (void)applyCommandForTest(engine, cmd::encodePutChunk(chunk));
        (void)applyCommandForTest(engine,
                                  cmd::encodePutUpload(strUploadId, strProject, strSession,
                                                       std::string(), std::string(), 0,
                                                       std::string()));
        const auto optRecord = chunkRecordForTest(engine, strSha);
        check(optRecord.has_value(), "GC 时钟无关：块记录已写入");
        const uint64_t u64Generation = optRecord.has_value() ? optRecord->m_u64Generation : 0;
        // ① 会话仍 OPEN（本机时钟/命令时间是否越过 expires_at 都不影响）：分片块被引用。
        const sp::Json jsOpen = sp::parseJsonStrict(
            applyCommandForTest(engine,
                                cmd::encodeDeleteChunks({{strSha, u64Generation}}, i64NowMs)),
            "gc open");
        const sp::Json jsExpire = sp::parseJsonStrict(
            applyCommandForTest(engine,
                                cmd::encodeExpireUpload(strUploadId, strProject,
                                                        "2026-06-02T00:00:00Z")),
            "gc expire");
        check(jsExpire.value("ok", false), "GC 时钟无关：会话经 Raft 置 EXPIRED");
        const sp::Json jsExpired = sp::parseJsonStrict(
            applyCommandForTest(engine,
                                cmd::encodeDeleteChunks({{strSha, u64Generation}}, i64NowMs)),
            "gc expired");
        sp::setClockOverride(std::nullopt);
        return std::make_pair(jsOpen, jsExpired);
    };

    // 时钟远在到期前 / 远在到期后：同一日志必须得到同一结果。
    const auto pairBefore = applyLogAt(pathRoot / "gc-clock-before", "2025-01-01T00:00:00Z");
    const auto pairAfter = applyLogAt(pathRoot / "gc-clock-after", "2027-01-01T00:00:00Z");
    const auto fnReferencedSkipped = [](const sp::Json &jsResult) {
        return jsResult.value("deleted", 0ULL) == 0 && jsResult["skipped"].size() == 1 &&
               jsResult["skipped"][0].value("reason", std::string()) == "referenced";
    };
    check(fnReferencedSkipped(pairBefore.first),
          "GC 时钟无关：会话仍 OPEN 时分片块不回收（本机时钟在到期前）");
    check(fnReferencedSkipped(pairAfter.first),
          "GC 时钟无关：会话仍 OPEN 时分片块不回收（本机时钟在到期后也一样）");
    check(sp::dumpJson(pairBefore.first) == sp::dumpJson(pairAfter.first),
          "GC 时钟无关：同一命令在两个时钟下的结果逐字相同（旧实现 0/1 分叉）");
    check(pairBefore.second.value("deleted", 0ULL) == 1 &&
              pairAfter.second.value("deleted", 0ULL) == 1,
          "GC 时钟无关：已提交 EXPIRED 后分片块才被回收");
}

// 交错点 ①：删除元数据批次**前/后**崩溃。
// 判据：批次前崩溃 -> 全部不变（记录/墓碑/pending/max_gc）；批次后崩溃 -> max_gc、墓碑、
// pending 与删除**同时存在**（同一个 WriteBatch 的原子结果），重启后仍然一致。
// 判别性：把 max_gc 的推进挪到副本确认（而不是元数据删除）或把 pending 写拆出批次，
// "前崩溃全不变"或"后崩溃四者同时存在"的断言失败。
void testChunkGcInterleaveDeleteBatchCrash(const fs::path &pathRoot) {
    using namespace sp::engine;
    fs::remove_all(pathRoot / "gc-v3-inter-1");
    sp::Config config = makeEngineConfig(pathRoot / "gc-v3-inter-1");
    config.m_strNodeId = "node-1";
    config.m_vClusterNodes = {"node-1"};
    const std::string strChunkId = sp::sha256Hex("gc-v3-inter-1");
    const int64_t i64NowMs = 1780009000000;
    std::string strTombstone;
    std::string strPending;
    {
        DistributedEngine engine(config);
        check(engine.start(), "交错①：引擎启动");
        waitEngineLeader(engine, "交错①");
        MetaState *pMeta = metaStateForTest(engine);
        (void)applyCommandForTest(engine, cmd::encodeEnableChunkGcV2());
        const std::string strDigest = seedChunkRecordForGcTest(*pMeta, strChunkId, {"node-1"});
        check(!strDigest.empty(), "交错①：预置块记录");
        // 批次落盘前崩溃：整批拒绝（storage_failure），四处状态全部不变。
        pMeta->failNextBatchForTest();
        const sp::Json jsBefore = sp::parseJsonStrict(
            applyCommandForTest(engine, cmd::encodeDeleteChunksV2(
                                            {{strChunkId, 1, strDigest}}, i64NowMs)),
            "delete-before-crash");
        check(!jsBefore.value("ok", true) && jsBefore.value("storage_failure", false),
              "交错①：批次前崩溃 -> storage_failure（不推进 lastApplied）");
        check(pMeta->getChunk(strChunkId).has_value() &&
                  !pMeta->getChunkGc(strChunkId).has_value() &&
                  !pMeta->getChunkGcPending(strChunkId, 1).has_value() &&
                  pMeta->chunkMaxGcGeneration(strChunkId) == 0,
              "交错①：批次前崩溃 -> 记录/墓碑/任务/max_gc 全部不变");
        // 批次落盘后崩溃：原子结果同时生效。
        const sp::Json jsAfter = sp::parseJsonStrict(
            applyCommandForTest(engine, cmd::encodeDeleteChunksV2(
                                            {{strChunkId, 1, strDigest}}, i64NowMs)),
            "delete-after-crash");
        check(jsAfter.value("ok", false) && jsAfter["response"]["applied"].size() == 1,
              "交错①：批次后崩溃 -> applied");
        check(!pMeta->getChunk(strChunkId).has_value(),
              "交错①：批次后 -> 块元数据已删除");
        check(pMeta->chunkMaxGcGeneration(strChunkId) == 1,
              "交错①：批次后 -> max_gc 已推进（推进点=元数据删除）");
        strTombstone = pMeta->getChunkGc(strChunkId).value_or("");
        strPending = pMeta->getChunkGcPending(strChunkId, 1).value_or("");
        check(!strTombstone.empty() && !strPending.empty(),
              "交错①：批次后 -> 墓碑与 pending 与删除同时存在");
        engine.stop();
    }
    {
        // 崩溃/重启：已落盘批次不丢，状态完全一致。
        DistributedEngine engine(config);
        check(engine.start(), "交错①：重启引擎");
        waitEngineLeader(engine, "交错①：重启");
        MetaState *pMeta = metaStateForTest(engine);
        check(!pMeta->getChunk(strChunkId).has_value() &&
                  pMeta->getChunkGc(strChunkId).value_or("") == strTombstone &&
                  pMeta->getChunkGcPending(strChunkId, 1).value_or("") == strPending &&
                  pMeta->chunkMaxGcGeneration(strChunkId) == 1,
              "交错①：重启后四者仍在（墓碑/pending/max_gc/删除）");
        engine.stop();
    }
}

// 交错点 ②：回填预读后新 put。
// 判据：新 put 在**同一批**里把旧墓碑转成 pending（保留旧任务），回填的完整值 CAS 因墓碑
// 变化而跳过，任务仍不丢（旧代际任务仍在，deleted_at_ms 保留原值）。
// 判别性：让 put_chunk 直接清墓碑而不写任务，则"任务仍在"断言失败——那正是要堵的泄漏。
void testChunkGcInterleaveBackfillPreReadNewPut(const fs::path &pathRoot) {
    using namespace sp::engine;
    fs::remove_all(pathRoot / "gc-v3-inter-2");
    sp::Config config = makeEngineConfig(pathRoot / "gc-v3-inter-2");
    config.m_strNodeId = "node-1";
    config.m_vClusterNodes = {"node-1"};
    const std::string strChunkId = sp::sha256Hex("gc-v3-inter-2");
    DistributedEngine engine(config);
    check(engine.start(), "交错②：引擎启动");
    waitEngineLeader(engine, "交错②");
    MetaState *pMeta = metaStateForTest(engine);
    (void)applyCommandForTest(engine, cmd::encodeEnableChunkGcV2());
    // 存量墓碑（历史单块删除：deleted_at_ms=0 也要原样保留）。
    const std::string strTombstone = expectedTombstoneForTest(strChunkId, 1, {"node-1"}, 0);
    check(pMeta->putChunkGc(strChunkId, strTombstone), "交错②：预置存量墓碑");
    bool bInjected = false;
    setChunkGcBackfillAfterPageReadHookForTest(engine, [&engine, &bInjected, &strChunkId]() {
        bInjected = true;
        // 回填已读出一页、命令尚未提交：此时插入一次新 put（新代际 2）。
        ChunkRecord chunk;
        chunk.m_strChunkId = strChunkId;
        chunk.m_eState = ChunkState::kCommitted;
        chunk.m_u64Length = 16;
        chunk.m_strSha256 = strChunkId;
        chunk.m_nDesiredReplicas = 1;
        chunk.m_vReplicaNodes = {"node-1"};
        chunk.m_u64Generation = 2;
        chunk.m_i64CreatedAtMs = 1780010000000;
        (void)applyCommandForTest(engine, cmd::encodePutChunk(chunk));
    });
    const ChunkGcBackfillReport report = backfillChunkGcPendingForTest(engine, 1);
    setChunkGcBackfillAfterPageReadHookForTest(engine, nullptr);
    check(bInjected, "交错②：新 put 确实插在回填预读之后、提交之前");
    check(report.m_u64Skipped == 1 && report.m_u64Applied == 0,
          "交错②：回填完整值 CAS 跳过（墓碑已被新 put 清掉）");
    const auto optTask = pMeta->getChunkGcPending(strChunkId, 1);
    check(optTask.has_value(), "交错②：旧代际任务仍在（新 put 同批保留，没丢清理意图）");
    check(optTask.value_or("").find("\"deleted_at_ms\":0") != std::string::npos &&
              optTask.value_or("").find("\"generation\":1") != std::string::npos,
          "交错②：保留的任务仍是旧墓碑的四字段（deleted_at_ms 未被回填/新写改写）");
    check(!pMeta->getChunkGc(strChunkId).has_value(),
          "交错②：新 put 已把旧墓碑意图搬到任务（墓碑清除与任务写入同批）");
    engine.stop();
}

// 交错点 ③：rename 后同步前崩溃/同步失败。
// 判据：不 ACK（RETRY），重试补做目录同步后才 ALREADY_ABSENT；期间有新代文件时旧请求不得
// 删除新文件（NEWER_PRESERVED），任务继续保留。
// 判别性：把 rename 当持久化成功直接 ACK，则 RETRY 断言失败；去掉文件标记比较，
// 新代文件会被旧请求删掉。
void testChunkGcInterleaveRenameBeforeSync(const fs::path &pathRoot) {
    using namespace sp::engine;
    fs::remove_all(pathRoot / "gc-v3-inter-3");
    sp::Config config = makeEngineConfig(pathRoot / "gc-v3-inter-3");
    config.m_strNodeId = "node-1";
    config.m_vClusterNodes = {"node-1"};
    DistributedEngine engine(config);
    check(engine.start(), "交错③：引擎启动");
    waitEngineLeader(engine, "交错③");
    MetaState *pMeta = metaStateForTest(engine);
    ChunkStore *pStore = chunkStoreForTest(engine);
    (void)applyCommandForTest(engine, cmd::encodeEnableChunkGcV2());
    const std::string strBody = "gc-v3-inter-3-body";
    const std::string strChunkId = sp::sha256Hex(strBody);
    seedRetireChunkForTest(engine, strChunkId, strBody, 1, {"node-1"});
    const std::string strPending =
        deleteChunkForRetireTest(engine, *pMeta, strChunkId, 1, 1780011000000);
    const std::string strDigest = chunkGcTaskDigest(strPending);
    const fs::path pathFile = gcChunkFilePath(config, strChunkId);
    check(fs::exists(pathFile), "交错③：清理前文件在位");
    pStore->setDirSyncHookForTest([](const fs::path &pathDir) {
        if (pathDir.string().find("/trash") != std::string::npos) {
            throw std::runtime_error("injected trash dir sync failure");
        }
    });
    std::string strReason;
    check(engine.onRetireChunkGeneration(strChunkId, 1, strDigest, strReason) ==
                  ChunkRetireOutcome::kRetry &&
              strReason == "io_error",
          "交错③：rename 已生效但同步失败 -> RETRY/io_error（不 ACK）");
    check(pMeta->getChunkGcPending(strChunkId, 1).value_or("") == strPending,
          "交错③：未确认 -> 任务保留");
    // 期间发生新代替换：新文件+新记录（标记 2）。
    seedRetireChunkForTest(engine, strChunkId, strBody, 2, {"node-1"});
    check(pStore->readChunkTag(strChunkId).value_or(0) == 2,
          "交错③：新代文件标记为 2");
    pStore->setDirSyncHookForTest(nullptr);
    // 旧请求重试：必须保留新代文件（不得把新副本当旧副本删掉），任务继续保留等审计。
    strReason.clear();
    check(engine.onRetireChunkGeneration(strChunkId, 1, strDigest, strReason) ==
              ChunkRetireOutcome::kNewerPreserved,
          "交错③：重试看到新代 -> NEWER_PRESERVED（旧请求不删新文件）");
    check(fs::exists(pathFile) && pStore->readChunkTag(strChunkId).value_or(0) == 2,
          "交错③：新代文件与标记完好");
    // "保留更新代际"同样是**确认**（待清理代及更旧的在线副本已不在）：完成循环据此
    // 完成任务，但绝不删新代文件。判据落在"任务完成、文件仍在"上。
    check(retirePendingChunkGcForTest(engine, 0) == 1 &&
              !pMeta->getChunkGcPending(strChunkId, 1).has_value(),
          "交错③：NEWER_PRESERVED 是确认 -> 完成循环完成该任务");
    check(fs::exists(pathFile) && pStore->readChunkTag(strChunkId).value_or(0) == 2,
          "交错③：完成不删新代文件（旧请求从不充当新代的删除授权）");
    engine.stop();
}

// 交错点 ④：某副本确认后离线/迟到旧写。
// 判据：本地副本确认、另一副本永久离线 -> 任务保持 pending（不以多数派代替全部副本）；
// 已回收代的迟到旧写被水位（max_gc）拒绝，不会把旧副本放回在线目录。
// 判别性：把"未确认副本"按多数派/超时放过，则任务会被误完成；去掉水位复核则迟到写会
// 写出 gen=1 的文件（断言失败）。
void testChunkGcInterleaveReplicaConfirmedThenOffline(const fs::path &pathRoot) {
    using namespace sp::engine;
    fs::remove_all(pathRoot / "gc-v3-inter-4");
    sp::Config config = makeEngineConfig(pathRoot / "gc-v3-inter-4");
    config.m_strNodeId = "node-1";
    config.m_vClusterNodes = {"node-1"};  // 单节点：远端副本永远没有 RPC
    DistributedEngine engine(config);
    check(engine.start(), "交错④：引擎启动");
    waitEngineLeader(engine, "交错④");
    MetaState *pMeta = metaStateForTest(engine);
    ChunkStore *pStore = chunkStoreForTest(engine);
    (void)applyCommandForTest(engine, cmd::encodeEnableChunkGcV2());
    const std::string strBody = "gc-v3-inter-4-body";
    const std::string strChunkId = sp::sha256Hex(strBody);
    seedRetireChunkForTest(engine, strChunkId, strBody, 1, {"node-1", "node-2"});
    const std::string strPending =
        deleteChunkForRetireTest(engine, *pMeta, strChunkId, 1, 1780012000000);
    const std::string strDigest = chunkGcTaskDigest(strPending);
    const fs::path pathFile = gcChunkFilePath(config, strChunkId);
    // 本地副本确认（node-1）：文件进入 trash，任务仍是 pending（node-2 未确认）。
    std::string strReason;
    check(engine.onRetireChunkGeneration(strChunkId, 1, strDigest, strReason) ==
              ChunkRetireOutcome::kDeleted,
          "交错④：本地副本确认已删除");
    check(!fs::exists(pathFile), "交错④：本地文件已离开在线目录");
    check(retirePendingChunkGcForTest(engine, 0) == 0 &&
              pMeta->getChunkGcPending(strChunkId, 1).value_or("") == strPending,
          "交错④：node-2 离线未确认 -> 任务保持 pending（不以多数派代替）");
    // 迟到旧写：预约代际 1 已被回收（max_gc=1）-> 拒绝，不写文件、不推进标记。
    std::string strError;
    check(engine.onStoreReplicaChunk(strChunkId, 1, strBody.data(), strBody.size(), strError) !=
              sp::ReplicaWriteStatus::kDurable,
          "交错④：已回收代的迟到旧写被水位拒绝");
    check(!fs::exists(pathFile) && !pStore->readChunkTag(strChunkId).has_value(),
          "交错④：迟到写被拒后在线目录与标记都没有被放回");
    check(pMeta->getChunkGcPending(strChunkId, 1).has_value(),
          "交错④：任务仍在（离线副本的确认不能靠超时/多数派）");
    engine.stop();
}

// 交错点 ⑤：收齐确认后换 Leader / 完成 CAS 前崩溃。
// 判据：全部确认已收齐但完成命令没进日志 -> 任务继续可用；重试（新 Leader）重新确认全部
// 目标后完成，墓碑按四字段投影一致同批清除。
// 判别性：把"确认收齐"当成"已完成"（本地布尔即完成），则第一次"任务仍保留"断言失败。
void testChunkGcInterleaveLeaderChangeBeforeComplete(const fs::path &pathRoot) {
    using namespace sp::engine;
    fs::remove_all(pathRoot / "gc-v3-inter-5");
    sp::Config config = makeEngineConfig(pathRoot / "gc-v3-inter-5");
    config.m_strNodeId = "node-1";
    config.m_vClusterNodes = {"node-1"};
    DistributedEngine engine(config);
    check(engine.start(), "交错⑤：引擎启动");
    waitEngineLeader(engine, "交错⑤");
    MetaState *pMeta = metaStateForTest(engine);
    (void)applyCommandForTest(engine, cmd::encodeEnableChunkGcV2());
    const std::string strBody = "gc-v3-inter-5-body";
    const std::string strChunkId = sp::sha256Hex(strBody);
    seedRetireChunkForTest(engine, strChunkId, strBody, 1, {"node-1"});
    const std::string strPending =
        deleteChunkForRetireTest(engine, *pMeta, strChunkId, 1, 1780013000000);
    int64_t nHookCalls = 0;
    setChunkGcBeforeCompleteCommitHookForTest(engine, [&nHookCalls]() {
        ++nHookCalls;
        return false;  // 模拟"确认收齐后崩溃/换 Leader：完成命令没有进日志"
    });
    check(retirePendingChunkGcForTest(engine, 0) == 0,
          "交错⑤：确认收齐但完成命令未提交 -> 本轮不完成");
    check(nHookCalls == 1, "交错⑤：确实走到「收齐确认之后、提交之前」这个窗口");
    check(pMeta->getChunkGcPending(strChunkId, 1).value_or("") == strPending,
          "交错⑤：任务继续可用（换 Leader 可重试）");
    setChunkGcBeforeCompleteCommitHookForTest(engine, nullptr);
    check(retirePendingChunkGcForTest(engine, 0) == 1,
          "交错⑤：新 Leader 重试全部确认后完成");
    check(!pMeta->getChunkGcPending(strChunkId, 1).has_value(),
          "交错⑤：完成后任务删除");
    check(!pMeta->getChunkGc(strChunkId).has_value(),
          "交错⑤：墓碑四字段与任务一致 -> 同批清除");
    engine.stop();
}

// 交错点 ⑥：完成批次落盘后 lastApplied 未更新（重放完成）。
// 判据：同一条完成命令重放是幂等的（already_completed），且不误清另一代的任务/墓碑。
// 判别性：把"任务不存在"当失败（而不是已完成），重放会报错且 apply 无法推进；
// 把完成改成按 chunk_id 删除，则另一代任务与墓碑会被重放清掉。
void testChunkGcInterleaveCompleteReplayAfterBatch(const fs::path &pathRoot) {
    using namespace sp::engine;
    fs::remove_all(pathRoot / "gc-v3-inter-6");
    sp::Config config = makeEngineConfig(pathRoot / "gc-v3-inter-6");
    config.m_strNodeId = "node-1";
    config.m_vClusterNodes = {"node-1"};
    DistributedEngine engine(config);
    check(engine.start(), "交错⑥：引擎启动");
    waitEngineLeader(engine, "交错⑥");
    MetaState *pMeta = metaStateForTest(engine);
    (void)applyCommandForTest(engine, cmd::encodeEnableChunkGcV2());
    const std::string strBodyA = "gc-v3-inter-6-a";
    const std::string strBodyB = "gc-v3-inter-6-b";
    const std::string strIdA = sp::sha256Hex(strBodyA);
    const std::string strIdB = sp::sha256Hex(strBodyB);
    seedRetireChunkForTest(engine, strIdA, strBodyA, 1, {"node-1"});
    seedRetireChunkForTest(engine, strIdB, strBodyB, 1, {"node-1"});
    const std::string strTaskA = deleteChunkForRetireTest(engine, *pMeta, strIdA, 1, 1780014000000);
    const std::string strTaskB = deleteChunkForRetireTest(engine, *pMeta, strIdB, 1, 1780014100000);
    const std::string strDigestA = chunkGcTaskDigest(strTaskA);
    const std::string strTombstoneB = pMeta->getChunkGc(strIdB).value_or("");
    const uint64_t u64ReplayIndex = 900001;
    const std::string strComplete =
        cmd::encodeCompleteChunkGcPending(strIdA, 1, strTaskA, strDigestA);
    const sp::Json jsFirst = sp::parseJsonStrict(
        applyCommandForTest(engine, strComplete, u64ReplayIndex), "complete-first");
    check(jsFirst.value("ok", false) && jsFirst["response"].value("completed", false) &&
              jsFirst["response"].value("tombstone_deleted", false),
          "交错⑥：完成批次已落盘（任务与对应墓碑删除）");
    // lastApplied 未更新 -> 重放同一条命令（同一索引）。
    const sp::Json jsReplay = sp::parseJsonStrict(
        applyCommandForTest(engine, strComplete, u64ReplayIndex), "complete-replay");
    check(jsReplay.value("ok", false) &&
              jsReplay["response"].value("already_completed", false) &&
              !jsReplay["response"].value("tombstone_deleted", true),
          "交错⑥：重放完成幂等（already_completed，不重复清墓碑）");
    check(pMeta->getChunkGcPending(strIdB, 1).value_or("") == strTaskB &&
              pMeta->getChunkGc(strIdB).value_or("") == strTombstoneB,
          "交错⑥：重放不误清另一代的 pending/墓碑");
    engine.stop();
}

// 交错点 ⑦：同块 g1/g2 两任务，g1 迟到 ACK/完成。
// 判据：只命中 g1 的**完整值**；g2 任务与其墓碑保留，新代文件受保护。
// 判别性：完成改成只按 chunk_id（或只按代际前缀）删除，则 g2 任务/墓碑被 g1 清掉；
// ACK 不比较文件标记，则 g2 文件被旧请求删除。
void testChunkGcInterleaveTwoGenerationsLateComplete(const fs::path &pathRoot) {
    using namespace sp::engine;
    fs::remove_all(pathRoot / "gc-v3-inter-7");
    sp::Config config = makeEngineConfig(pathRoot / "gc-v3-inter-7");
    config.m_strNodeId = "node-1";
    config.m_vClusterNodes = {"node-1"};
    DistributedEngine engine(config);
    check(engine.start(), "交错⑦：引擎启动");
    waitEngineLeader(engine, "交错⑦");
    MetaState *pMeta = metaStateForTest(engine);
    ChunkStore *pStore = chunkStoreForTest(engine);
    (void)applyCommandForTest(engine, cmd::encodeEnableChunkGcV2());
    const std::string strBody = "gc-v3-inter-7-body";
    const std::string strChunkId = sp::sha256Hex(strBody);
    seedRetireChunkForTest(engine, strChunkId, strBody, 1, {"node-1"});
    const std::string strTaskG1 =
        deleteChunkForRetireTest(engine, *pMeta, strChunkId, 1, 1780015000000);
    seedRetireChunkForTest(engine, strChunkId, strBody, 2, {"node-1"});
    const std::string strTaskG2 =
        deleteChunkForRetireTest(engine, *pMeta, strChunkId, 2, 1780015100000);
    check(!strTaskG1.empty() && !strTaskG2.empty() && strTaskG1 != strTaskG2,
          "交错⑦：同块两个代际各有一条不可变任务");
    const fs::path pathFile = gcChunkFilePath(config, strChunkId);
    check(fs::exists(pathFile) && pStore->readChunkTag(strChunkId).value_or(0) == 2,
          "交错⑦：新代（g2）文件在位、标记为 2");
    // g1 迟到 ACK：文件标记 2 > 1 -> 保留更新代际，不删文件。
    std::string strReason;
    check(engine.onRetireChunkGeneration(strChunkId, 1, chunkGcTaskDigest(strTaskG1),
                                        strReason) == ChunkRetireOutcome::kNewerPreserved,
          "交错⑦：g1 迟到 ACK -> NEWER_PRESERVED（保护 g2 文件）");
    check(fs::exists(pathFile), "交错⑦：g2 文件未被旧请求删除");
    // g1 迟到完成：只命中 g1 完整值；g2 任务与墓碑保留。
    const sp::Json jsCompleteG1 = sp::parseJsonStrict(
        applyCommandForTest(engine, cmd::encodeCompleteChunkGcPending(
                                        strChunkId, 1, strTaskG1,
                                        chunkGcTaskDigest(strTaskG1))),
        "complete-g1");
    check(jsCompleteG1.value("ok", false) && jsCompleteG1["response"].value("completed", false) &&
              !jsCompleteG1["response"].value("tombstone_deleted", true),
          "交错⑦：g1 完成只删 g1 任务，不清 g2 的墓碑");
    check(!pMeta->getChunkGcPending(strChunkId, 1).has_value() &&
              pMeta->getChunkGcPending(strChunkId, 2).value_or("") == strTaskG2,
          "交错⑦：g2 任务保留");
    check(pMeta->getChunkGc(strChunkId).has_value() && fs::exists(pathFile),
          "交错⑦：g2 墓碑与文件都还在");
    // g2 完成：四字段投影一致 -> 同批清墓碑。
    const sp::Json jsCompleteG2 = sp::parseJsonStrict(
        applyCommandForTest(engine, cmd::encodeCompleteChunkGcPending(
                                        strChunkId, 2, strTaskG2,
                                        chunkGcTaskDigest(strTaskG2))),
        "complete-g2");
    check(jsCompleteG2.value("ok", false) &&
              jsCompleteG2["response"].value("tombstone_deleted", false),
          "交错⑦：g2 完成后墓碑同批清除");
    engine.stop();
}

// 任务 5（前两波留下的口子）：不可规范化墓碑的退出路径。
// 判据：这类墓碑**不能**被推断成可删除任务（generation=0/缺字段/坏副本集合 -> 无删除范围），
// 也不被新协议的完成命令消费（只有 pending 能被完成），因此必须走"离线只读盘点 + 显式处置"：
//   * 盘点：inspect-state 的 chunk_gc_v2 分项列出数量与脱敏样本（chunk_id 前 8 位 + 墓碑值摘要），
//     只诊断、不改写；
//   * 处置：dispose_chunk_gc_tombstone（cv=3）只接受不可规范化的墓碑、完整值 CAS，
//     写只读处置记录 chunkgc_disposed/<id> 后删墓碑；不动任何块文件、不构造任务。
// 判别性：允许对可规范化墓碑处置（或按 generation=0 推断删除范围），"可规范化被拒"或
// "任务不被构造"断言失败；不加只读记录，"处置可审计"断言失败。
void testChunkGcUnrepresentableTombstoneDisposal(const fs::path &pathRoot) {
    using namespace sp::engine;
    fs::remove_all(pathRoot / "gc-v3-dispose");
    sp::Config config = makeEngineConfig(pathRoot / "gc-v3-dispose");
    config.m_strNodeId = "node-1";
    config.m_vClusterNodes = {"node-1"};
    const std::string strLegacy = sp::sha256Hex("gc-v3-dispose-legacy");
    const std::string strMissingReplicas = sp::sha256Hex("gc-v3-dispose-missing");
    const std::string strRepresentable = sp::sha256Hex("gc-v3-dispose-representable");
    const std::string strTombLegacy = "{\"chunk_id\":\"" + strLegacy +
                                     "\",\"generation\":0,\"replica_nodes\":[\"node-1\"],"
                                     "\"deleted_at_ms\":0}";
    const std::string strTombMissingReplicas =
        "{\"chunk_id\":\"" + strMissingReplicas + "\",\"generation\":1}";
    const std::string strTombRepresentable =
        expectedTombstoneForTest(strRepresentable, 1, {"node-1"}, 1780016000000);
    // 未启用标记时拒绝：历史语义下旧 purge 仍认领墓碑，处置不能绕过启用边界。
    {
        fs::remove_all(pathRoot / "gc-v3-dispose-nof");
        sp::Config configNoFlag = makeEngineConfig(pathRoot / "gc-v3-dispose-nof");
        configNoFlag.m_strNodeId = "node-1";
        configNoFlag.m_vClusterNodes = {"node-1"};
        DistributedEngine engineNoFlag(configNoFlag);
        check(engineNoFlag.start(), "处置：未启用用例引擎启动");
        waitEngineLeader(engineNoFlag, "处置：未启用");
        MetaState *pMetaNoFlag = metaStateForTest(engineNoFlag);
        check(pMetaNoFlag->putChunkGc(strLegacy, strTombLegacy), "处置：未启用现场写入旧墓碑");
        const sp::Json jsDisabled = sp::parseJsonStrict(
            applyCommandForTest(engineNoFlag, cmd::encodeDisposeChunkGcTombstone(
                                                  {{strLegacy, strTombLegacy, "delete", "why"}},
                                                  1780017000000)),
            "dispose-disabled");
        check(!jsDisabled.value("ok", true) &&
                  pMetaNoFlag->getChunkGc(strLegacy).value_or("") == strTombLegacy &&
                  !pMetaNoFlag->getChunkGcDisposalRecord(strLegacy).has_value(),
              "处置：未启用时拒绝（墓碑不变、不写处置记录）");
        engineNoFlag.stop();
    }
    {
        DistributedEngine engine(config);
        check(engine.start(), "处置：引擎启动");
        waitEngineLeader(engine, "处置");
        MetaState *pMeta = metaStateForTest(engine);
        (void)applyCommandForTest(engine, cmd::encodeEnableChunkGcV2());
        check(pMeta->putChunkGc(strLegacy, strTombLegacy) &&
                  pMeta->putChunkGc(strMissingReplicas, strTombMissingReplicas) &&
                  pMeta->putChunkGc(strRepresentable, strTombRepresentable),
              "处置：预置两条不可规范化墓碑 + 一条可规范化墓碑");
        // 盘点（只读、脱敏）：两条不可规范化，其中一条缺副本集合；chunk_id 不打印全值。
        bool bTruncated = false;
        bool bAuditOk = false;
        const std::vector<MetaState::ChunkGcTombstoneAuditEntry> vAudit =
            pMeta->auditUnrepresentableChunkGcTombstones(16, &bTruncated, &bAuditOk);
        check(bAuditOk && !bTruncated && vAudit.size() == 2,
              "处置：盘点列出全部不可规范化墓碑（可规范化的不在清单里）");
        check(vAudit[0].m_strChunkIdMasked.find("…(") != std::string::npos ||
                  vAudit[1].m_strChunkIdMasked.find("…(") != std::string::npos,
              "处置：盘点输出脱敏（chunk_id 只留前缀与长度）");
        check(vAudit[0].m_strValueSha256.size() == 64 &&
                  vAudit[1].m_strValueSha256.size() == 64,
              "处置：每条样本带墓碑值摘要（人工可核对现场）");
        // 可规范化墓碑必须走回填，人工丢弃被逐项拒绝。
        const sp::Json jsRepresentable = sp::parseJsonStrict(
            applyCommandForTest(engine, cmd::encodeDisposeChunkGcTombstone(
                                            {{strRepresentable, strTombRepresentable, "delete",
                                              "mistake"}},
                                            1780017100000)),
            "dispose-representable");
        check(jsRepresentable.value("ok", false) &&
                  jsRepresentable["response"]["skipped"].size() == 1 &&
                  jsRepresentable["response"]["skipped"][0].value("reason", std::string()) ==
                      "representable_tombstone" &&
                  pMeta->getChunkGc(strRepresentable).has_value() &&
                  !pMeta->getChunkGcPending(strRepresentable, 1).has_value(),
              "处置：可规范化墓碑被拒（必须回填），墓碑/任务都不变");
        // 动作白名单与理由必填：坏输入整条拒绝、不写任何键。
        check(!sp::parseJsonStrict(
                   applyCommandForTest(engine, cmd::encodeDisposeChunkGcTombstone(
                                                   {{strLegacy, strTombLegacy, "drop", "why"}},
                                                   1780017200000)),
                   "dispose-bad-action")
                   .value("ok", true),
              "处置：action 不在 delete/quarantine 白名单 -> invalid_request");
        check(!sp::parseJsonStrict(
                   applyCommandForTest(engine, cmd::encodeDisposeChunkGcTombstone(
                                                   {{strLegacy, strTombLegacy, "delete", ""}},
                                                   1780017200000)),
                   "dispose-empty-reason")
                   .value("ok", true),
              "处置：空理由被拒（无理由处置等于静默删除）");
        // 完整值 CAS：expected 与现场不符 -> skipped，墓碑保留。
        const sp::Json jsChanged = sp::parseJsonStrict(
            applyCommandForTest(engine, cmd::encodeDisposeChunkGcTombstone(
                                            {{strLegacy, strTombRepresentable, "delete",
                                              "stale-confirm"}},
                                            1780017300000)),
            "dispose-changed");
        check(jsChanged.value("ok", false) &&
                  jsChanged["response"]["skipped"].size() == 1 &&
                  jsChanged["response"]["skipped"][0].value("reason", std::string()) ==
                      "tombstone_changed" &&
                  pMeta->getChunkGc(strLegacy).value_or("") == strTombLegacy,
              "处置：完整值 CAS 不匹配 -> skipped，现场保留");
        // 显式处置：删除类。只删墓碑 + 写只读记录，不构造任务、不动块文件。
        const sp::Json jsDelete = sp::parseJsonStrict(
            applyCommandForTest(engine, cmd::encodeDisposeChunkGcTombstone(
                                            {{strLegacy, strTombLegacy, "delete",
                                              "operator-confirmed-no-scope"}},
                                            1780017400000)),
            "dispose-delete");
        check(jsDelete.value("ok", false) && jsDelete["response"]["applied"].size() == 1,
              "处置：不可规范化墓碑被显式处置（applied）");
        check(!pMeta->getChunkGc(strLegacy).has_value() &&
                  !pMeta->getChunkGcPending(strLegacy, 0).has_value() &&
                  !pMeta->getChunkGcPending(strLegacy, 1).has_value(),
              "处置：墓碑删除且不构造任何清理任务（不推断删除范围）");
        const auto optRecord = pMeta->getChunkGcDisposalRecord(strLegacy);
        check(optRecord.has_value(), "处置：写入只读处置记录（可审计）");
        const sp::Json jsRecord = sp::parseJsonStrict(optRecord.value_or("{}"), "dispose-record");
        check(jsRecord.value("action", std::string()) == "delete" &&
                  jsRecord.value("chunk_id", std::string()) == strLegacy &&
                  jsRecord.value("tombstone_sha256", std::string()) ==
                      sp::sha256Hex(strTombLegacy) &&
                  jsRecord.value("operator_reason", std::string()) ==
                      "operator-confirmed-no-scope" &&
                  jsRecord.value("schema", 0ULL) == 1ULL,
              "处置：记录含动作/墓碑全值摘要/人工理由/schema（不可规范化判据也记在 reason）");
        // 重放同一条处置命令：幂等（墓碑已不在 + 记录摘要一致 -> applied，不重复写）。
        const sp::Json jsReplay = sp::parseJsonStrict(
            applyCommandForTest(engine, cmd::encodeDisposeChunkGcTombstone(
                                            {{strLegacy, strTombLegacy, "delete",
                                              "operator-confirmed-no-scope"}},
                                            1780017500000)),
            "dispose-replay");
        check(jsReplay.value("ok", false) && jsReplay["response"]["applied"].size() == 1,
              "处置：重放同一条处置命令幂等（换 Leader 重试不报错）");
        // quarantine 动作：只读记录，语义与 delete 的区别在 action 字段。
        const sp::Json jsQuarantine = sp::parseJsonStrict(
            applyCommandForTest(engine, cmd::encodeDisposeChunkGcTombstone(
                                            {{strMissingReplicas, strTombMissingReplicas,
                                              "quarantine", "keep-as-evidence"}},
                                            1780017600000)),
            "dispose-quarantine");
        check(jsQuarantine.value("ok", false) &&
                  jsQuarantine["response"]["applied"].size() == 1 &&
                  pMeta->getChunkGcDisposalRecord(strMissingReplicas)
                          .value_or("")
                          .find("\"quarantine\"") != std::string::npos,
              "处置：quarantine -> 只读记录（墓碑删除、证据保留在状态机）");
        // 处置后迁移核对：不可规范化为 0（退出路径真的让积压归零）。
        const MetaState::ChunkGcMigrationCounts counts = chunkGcMigrationCountsForTest(engine);
        check(counts.m_bOk && counts.m_u64Unrepresentable == 0 && counts.m_u64Tombstones == 1,
              "处置：不可规范化墓碑归零，可规范化墓碑仍留给回填");
        engine.stop();
    }
    // 离线只读盘点（inspect-state 的 chunk_gc_v2 分项）：服务停机后才能跑，只诊断不改写。
    {
        const OfflineInspection inspection = inspectOfflineState(config);
        check(inspection.m_jsSections.contains("chunk_gc_v2"),
              "处置：inspect-state 输出 chunk_gc_v2 分项");
        const sp::Json jsSection = inspection.m_jsSections["chunk_gc_v2"];
        check(jsSection.value("status", std::string()) == "complete" &&
                  jsSection.value("unrepresentable", 999ULL) == 0ULL &&
                  jsSection.value("unmigrated", 999ULL) == 1ULL,
              "处置：盘点给出 0 条不可规范化、1 条可迁移待回填（只读结论）");
        check(jsSection.value("action", std::string()) == "diagnose_only" &&
                  jsSection.value("disposal", std::string()) ==
                      "dispose_chunk_gc_tombstone",
              "处置：盘点声明只诊断并指向显式处置命令");
        // 只读：盘点前后状态一字不改（墓碑仍在，可迁移条目未被写任务）。
        MetaState state(config, "node-1");
        state.openReadOnly();
        check(state.getChunkGc(strRepresentable).has_value() &&
                  !state.getChunkGcPending(strRepresentable, 1).has_value(),
              "处置：盘点不写任何键（可规范化墓碑仍待回填）");
        state.close();
    }
}

int64_t referenceDecodeCount() {
    std::istringstream stream(sp::Metrics::instance().render());
    std::string strLine;
    while (std::getline(stream, strLine)) {
        if (strLine.starts_with("sp_chunkref_reference_decodes_total ")) {
            return std::stoll(strLine.substr(strLine.find(' ') + 1));
        }
    }
    return 0;
}

void testGcReusesOnlyIdenticalAuthorityValues(const fs::path &pathRoot) {
    using namespace sp::engine;
    const fs::path pathBase = pathRoot / "gc-decode-cache";
    fs::remove_all(pathBase);
    sp::Config config = makeEngineConfig(pathBase);
    config.m_strNodeId = "node-1";
    config.m_vClusterNodes = {"node-1"};
    DistributedEngine engine(config, manualMetricsComponentsForTest());
    check(engine.start(), "GC 解码复用：启动");
    waitEngineLeader(engine, "GC 解码复用");
    MetaState *pMeta = metaStateForTest(engine);
    const std::string strId = sp::sha256Hex("cache-protected");
    ChunkRecord chunk;
    chunk.m_strChunkId = strId;
    chunk.m_strSha256 = strId;
    chunk.m_vReplicaNodes = {"node-1"};
    chunk.m_u64Generation = 1;
    check(pMeta->putChunkAllocatingGeneration(chunk), "GC 解码复用：预置块");
    std::vector<MetaState::RawWrite> vWrites;
    for (int nIndex = 0; nIndex < 2048; ++nIndex) {
        const std::string strObject = "obj-" + std::to_string(nIndex);
        vWrites.push_back(MetaState::rawPut(MetaState::cfMeta(), keyObject(strObject),
            sp::dumpJson({{"object_id", strObject}, {"state", "COMMITTED"},
                          {"chunks", sp::Json::array({{{"chunk_id", strId}, {"index", 0}}})}})));
    }
    check(pMeta->applyBatch(vWrites), "GC 解码复用：预置 2048 条权威记录");
    const auto fnDelete = [&]() {
        return sp::parseJsonStrict(applyCommandForTest(engine,
            cmd::encodeDeleteChunks({{strId, 1}}, 1780002000000)), "cached GC");
    };
    check(fnDelete().value("deleted", 99ULL) == 0, "GC 解码复用：首次保护活块");
    const int64_t i64First = referenceDecodeCount();
    check(fnDelete().value("deleted", 99ULL) == 0, "GC 解码复用：重复扫描仍保护活块");
    check(referenceDecodeCount() == i64First,
          "GC 解码复用：未变的 2048 条权威值不再次 JSON 解码");
    // 仍须真实扫描：热缓存不能遮盖迭代器错误。
    pMeta->failNextScanForTest();
    const sp::Json jsScan = fnDelete();
    check(jsScan["skipped"][0].value("reason", "") == "reference_scan_failed",
          "GC 解码复用：热缓存不掩盖读取失败");
    // 同键换坏值必须拒删，不能使用缓存；清除全部引用后必须允许删除。
    check(pMeta->putGeneric(MetaState::cfMeta(), keyObject("obj-0"), "{"),
          "GC 解码复用：注入坏值");
    const sp::Json jsBad = fnDelete();
    check(jsBad["skipped"][0].value("reason", "") == "reference_scan_failed",
          "GC 解码复用：同键坏值不沿用旧解码");
    vWrites.clear();
    for (int nIndex = 0; nIndex < 2048; ++nIndex) {
        vWrites.push_back(MetaState::rawDelete(MetaState::cfMeta(),
                                              keyObject("obj-" + std::to_string(nIndex))));
    }
    check(pMeta->applyBatch(vWrites), "GC 解码复用：清除所有权威引用");
    check(fnDelete().value("deleted", 0ULL) == 1,
          "GC 解码复用：已删除来源不被旧缓存继续引用");
    // 同键重新出现、不同值引用新块时仍须保护，覆盖快照替换同键的等价边界。
    check(pMeta->putChunkAllocatingGeneration(chunk), "GC 解码复用：重建新代际");
    check(pMeta->putGeneric(MetaState::cfMeta(), keyObject("obj-0"),
        sp::dumpJson({{"object_id", "obj-0"}, {"state", "DELETED"},
                      {"chunks", sp::Json::array({{{"chunk_id", strId}, {"index", 1}}})}})),
          "GC 解码复用：同键替换为未 purge 墓碑引用");
    check(fnDelete()["skipped"][0].value("reason", "") == "referenced",
          "GC 解码复用：同键恢复后的新引用保护新代际");
    check(pMeta->applyBatch({MetaState::rawDelete(MetaState::cfMeta(), keyObject("obj-0"))}),
          "GC 解码复用：删除对象引用，转为会话引用");
    UploadState session;
    session.m_strProjectId = "cache-project";
    session.m_strUploadId = "cache-upload";
    session.m_strState = "OPEN";
    session.m_vParts.push_back({0, 1, strId});
    check(pMeta->putUploadSession(session.m_strProjectId, session.m_strUploadId,
                                  uploadSessionJsonForTest(session.m_strUploadId, "cache-blob",
                                      session.m_strProjectId, 1, strId, session.m_strState,
                                      "2099-01-01T00:00:00Z",
                                      sp::Json::array({{{"number", 0}, {"size", 1}, {"sha256", strId}}}), 0)), "GC 解码复用：写入 OPEN 会话");
    check(fnDelete()["skipped"][0].value("reason", "") == "referenced",
          "GC 解码复用：新增 OPEN 会话保护其分片");
    session.m_strState = "COMPLETE";
    check(pMeta->putUploadSession(session.m_strProjectId, session.m_strUploadId,
                                  uploadSessionJsonForTest(session.m_strUploadId, "cache-blob",
                                      session.m_strProjectId, 1, strId, session.m_strState,
                                      "2099-01-01T00:00:00Z",
                                      sp::Json::array({{{"number", 0}, {"size", 1}, {"sha256", strId}}}), 0)), "GC 解码复用：会话转终态");
    const sp::Json jsComplete = sp::parseJsonStrict(applyCommandForTest(engine,
        cmd::encodeDeleteChunks({{strId, chunk.m_u64Generation}}, 1780002000000)), "terminal GC");
    check(jsComplete.value("deleted", 0ULL) == 1,
          "GC 解码复用：同键转终态不沿用 OPEN 引用，允许回收");
    engine.stop();
}

void testLegacyChunkGcOneDurableBatch(const fs::path &pathRoot) {
    using namespace sp::engine;
    const fs::path pathBase = pathRoot / "gc-one-batch";
    fs::remove_all(pathBase);
    sp::Config config = makeEngineConfig(pathBase);
    config.m_strNodeId = "node-1";
    config.m_vClusterNodes = {"node-1"};
    DistributedEngine engine(config, manualMetricsComponentsForTest());
    check(engine.start(), "GC 批量落盘：启动");
    waitEngineLeader(engine, "GC 批量落盘");
    MetaState *pMeta = metaStateForTest(engine);
    std::vector<std::pair<std::string, uint64_t>> vChunks;
    for (int nIndex = 0; nIndex < 32; ++nIndex) {
        ChunkRecord chunk;
        chunk.m_strChunkId = sp::sha256Hex("batch-" + std::to_string(nIndex));
        chunk.m_strSha256 = chunk.m_strChunkId;
        chunk.m_u64Generation = 1;
        chunk.m_vReplicaNodes = {"node-1"};
        check(pMeta->putChunkAllocatingGeneration(chunk, static_cast<uint64_t>(nIndex + 1)),
              "GC 批量落盘：预置块");
        vChunks.emplace_back(chunk.m_strChunkId, 1);
    }
    // 重复声明与过期代际保留历史顺序：第一项删掉后，同块声明是 record absent。
    vChunks.push_back(vChunks.front());
    vChunks.emplace_back(vChunks.back().first, 99);
    const std::string strCommand = cmd::encodeDeleteChunks(vChunks, 1780002000000);
    pMeta->failNextBatchForTest();
    const sp::Json jsFailed = sp::parseJsonStrict(
        applyCommandForTest(engine, strCommand), "failed batch");
    check(jsFailed.value("storage_failure", false), "GC 批量落盘：写失败明确返回 storage_failure");
    for (size_t nIndex = 0; nIndex < 32; ++nIndex) {
        const std::string &strId = vChunks[nIndex].first;
        check(pMeta->getChunk(strId).has_value() && !pMeta->getChunkGc(strId).has_value() &&
                  pMeta->chunkMaxGcGeneration(strId) == 0,
              "GC 批量落盘：失败不发布记录/墓碑/水位半状态");
    }
    const uint64_t u64Before = pMeta->batchWriteCountForTest();
    const sp::Json js = sp::parseJsonStrict(applyCommandForTest(engine, strCommand), "batch");
    check(js.value("deleted", 0ULL) == 32 && js["skipped"].empty(),
          "GC 批量落盘：重复块不重复计数，也不产生过期代际跳过");
    check(pMeta->batchWriteCountForTest() - u64Before == 1,
          "GC 批量落盘：整命令只执行一次同步 WriteBatch");
    for (size_t nIndex = 0; nIndex < 32; ++nIndex) {
        const std::string &strId = vChunks[nIndex].first;
        check(!pMeta->getChunk(strId).has_value() && pMeta->getChunkGc(strId).has_value() &&
                  pMeta->chunkMaxGcGeneration(strId) == 1,
              "GC 批量落盘：记录删除、墓碑与 max_gc 一致");
    }
    engine.stop();
    MetaState reopened(config, "node-1");
    reopened.open();
    for (size_t nIndex = 0; nIndex < 32; ++nIndex) {
        const std::string &strId = vChunks[nIndex].first;
        check(!reopened.getChunk(strId).has_value() && reopened.getChunkGc(strId).has_value() &&
                  reopened.chunkMaxGcGeneration(strId) == 1,
              "GC 批量落盘：重开保留全部墓碑与代际水位");
    }
    reopened.close();
}

int runEngineChunkGcUnitTests(const fs::path &pathRoot) {
    testGcReusesOnlyIdenticalAuthorityValues(pathRoot);
    testLegacyChunkGcOneDurableBatch(pathRoot);
    testChunkGcRechecksReferencesInApply(pathRoot);
    testSingleChunkDeleteAlsoLeavesIntent(pathRoot);
    testChunkGcLifecycleFilesAndIdempotency(pathRoot);
    testChunkGcLifecycleRejectsLateReplicaDelete(pathRoot);
    testChunkGcWriteProtectionClearsTombstone(pathRoot);
    testChunkGcKeepsTombstoneUntilReplicasConfirmed(pathRoot);
    testChunkGcReferenceSetIgnoresLocalClock(pathRoot);
    testChunkGcInterleaveDeleteBatchCrash(pathRoot);
    testChunkGcInterleaveBackfillPreReadNewPut(pathRoot);
    testChunkGcInterleaveRenameBeforeSync(pathRoot);
    testChunkGcInterleaveReplicaConfirmedThenOffline(pathRoot);
    testChunkGcInterleaveLeaderChangeBeforeComplete(pathRoot);
    testChunkGcInterleaveCompleteReplayAfterBatch(pathRoot);
    testChunkGcInterleaveTwoGenerationsLateComplete(pathRoot);
    testChunkGcUnrepresentableTombstoneDisposal(pathRoot);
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
    return runEngineChunkGcUnitTests(pathRoot) == 0 ? 0 : 1;
}
