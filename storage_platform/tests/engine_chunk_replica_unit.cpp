// 副本删除/接收判据与代际重校验（引擎单测，P0-6 按域拆分，纯机械搬移）。
// 测试函数体逐字未改；共享 fixture 见 tests/support/（offline_fixtures 依次包含
// support 与 fixtures）。
#include "support/engine_unit_offline_fixtures.h"
#include "support/engine_unit_entrypoints.h"


// store-design §11「副本落盘与旧代际删除的竞态窗口」的端到端回归：
// 第 1 代落盘并被回收（墓碑在途），第 2 代已提前分配代际且文件已落盘、**元数据尚未
// 提交**——此时第 1 代的删除请求必须被拒绝、新副本必须还在；GC 轮则应清掉过时墓碑
// 而不是删文件。旧实现（文件不带代际）在这里会把新副本移进 trash。
void testReplicaDeleteWindowClosesWithFileTag(const fs::path &pathRoot) {
    using namespace sp::engine;
    fs::remove_all(pathRoot / "win-tag");
    sp::Config config = makeEngineConfig(pathRoot / "win-tag");
    config.m_strNodeId = "node-1";
    config.m_vClusterNodes = {"node-1"};
    config.m_nGcGraceSeconds = 1;
    DistributedEngine engine(config);
    check(engine.start(), "落盘窗口：引擎启动");
    waitEngineLeader(engine, "落盘窗口");

    const std::string strData = "window-body";
    const std::string strChunkId = sp::sha256Hex(strData);
    const int64_t i64NowMs = 1780009000000;
    const fs::path pathFile = gcChunkFilePath(config, strChunkId);
    std::string strError;

    // 第 1 代：先分配代际，再按分配值写文件（模拟副本落盘路径），最后提交块记录。
    const sp::Json jsAlloc1 = sp::parseJsonStrict(
        applyCommandForTest(engine, cmd::encodeAllocChunkGenerations({strChunkId})), "alloc1");
    const uint64_t u64Tag1 = jsAlloc1["generations"][strChunkId].get<uint64_t>();
    check(u64Tag1 >= 1, "落盘窗口：第一代拿到分配代际");
    check(replicaStored(engine.onStoreReplicaChunk(strChunkId, u64Tag1, strData.data(),
                                                   strData.size(), strError)),
          "落盘窗口：第一代副本落盘（带代际标记）");
    ChunkRecord chunk1;
    chunk1.m_strChunkId = strChunkId;
    chunk1.m_u64Length = strData.size();
    chunk1.m_strSha256 = strChunkId;
    chunk1.m_u32PgId = 0;
    chunk1.m_nDesiredReplicas = 1;
    chunk1.m_vReplicaNodes = {"node-1"};
    chunk1.m_i64CreatedAtMs = i64NowMs;
    (void)applyCommandForTest(engine, cmd::encodePutChunk(chunk1));
    const auto optRec1 = chunkRecordForTest(engine, strChunkId);
    check(optRec1.has_value(), "落盘窗口：第一代记录已提交");
    const uint64_t u64Rec1 = optRec1.has_value() ? optRec1->m_u64Generation : 0;

    // 回收第 1 代：只删元数据 + 落墓碑（物理删除由 GC 轮做），构造"墓碑在途"的现场。
    const sp::Json jsGc1 = sp::parseJsonStrict(
        applyCommandForTest(engine, cmd::encodeDeleteChunks({{strChunkId, u64Rec1}}, i64NowMs)),
        "gc1");
    check(jsGc1.value("deleted", 0ULL) == 1, "落盘窗口：第一代已回收（记录移除、墓碑落盘）");
    check(chunkGcForTest(engine, strChunkId).has_value(), "落盘窗口：墓碑确实在途");

    // 第 2 代：提前分配代际 → 文件落盘 → **故意不提交 put_chunk**（这就是窗口本身）。
    const sp::Json jsAlloc2 = sp::parseJsonStrict(
        applyCommandForTest(engine, cmd::encodeAllocChunkGenerations({strChunkId})), "alloc2");
    const uint64_t u64Tag2 = jsAlloc2["generations"][strChunkId].get<uint64_t>();
    check(u64Tag2 > u64Rec1, "落盘窗口：第二代代际严格大于第一代记录代际（不复用）");
    check(replicaStored(engine.onStoreReplicaChunk(strChunkId, u64Tag2, strData.data(),
                                                   strData.size(), strError)),
          "落盘窗口：第二代副本落盘（标记前进）");
    check(!chunkRecordForTest(engine, strChunkId).has_value(),
          "落盘窗口：第二代元数据尚未提交（窗口现场成立）");
    check(fs::exists(pathFile), "落盘窗口：新副本文件在位");

    // 在途的旧代际删除必须被拒——这正是的误删场景。
    check(!engine.onDeleteReplicaChunk(strChunkId, u64Rec1), "落盘窗口：旧代际删除被拒绝");
    check(fs::exists(pathFile), "落盘窗口：被拒后新副本仍在（旧实现此处已消失）");

    // GC 轮：本地文件标记更新 → 墓碑过时，清墓碑且绝不动文件。
    (void)engine.reclaimOrphans(256);
    check(fs::exists(pathFile), "落盘窗口：GC 轮未把新副本当孤儿删掉");
    check(!chunkGcForTest(engine, strChunkId).has_value(), "落盘窗口：过时墓碑被清除");
    (void)engine.reclaimOrphans(256);
    check(fs::exists(pathFile), "落盘窗口：后续 GC 轮同样不动它");

    // 墓碑已被判过时清除：连"当前代际"也不再有授权→ 拒绝且不动文件。
    check(!engine.onDeleteReplicaChunk(strChunkId, u64Tag2),
          "落盘窗口：墓碑被清后同一请求也必须被拒（授权只看墓碑）");
    check(fs::exists(pathFile), "落盘窗口：被拒后新副本仍在原位");
    // 正常回收仍要能工作：提交第二代记录并经 Raft 落墓碑后，该代删除按墓碑执行。
    ChunkRecord chunk2 = chunk1;
    (void)applyCommandForTest(engine, cmd::encodePutChunk(chunk2));
    const auto optRec2 = chunkRecordForTest(engine, strChunkId);
    check(optRec2.has_value() && optRec2->m_u64Generation > u64Tag2,
          "落盘窗口：第二代记录代际大于文件标记");
    const uint64_t u64Rec2 = optRec2.has_value() ? optRec2->m_u64Generation : 0;
    check(sp::parseJsonStrict(
              applyCommandForTest(engine,
                                  cmd::encodeDeleteChunks({{strChunkId, u64Rec2}}, i64NowMs)),
              "gc2")
              .value("deleted", 0ULL) == 1,
          "落盘窗口：第二代墓碑已落盘");
    check(engine.onDeleteReplicaChunk(strChunkId, u64Rec2), "落盘窗口：第二代按墓碑回收可执行");
    check(!fs::exists(pathFile), "落盘窗口：墓碑驱动的删除后文件移入 trash");
}

// 副本入口的纵深防线：副本侧此前只在**已有文件且带更大标记**时
// 拒绝过期预约（ChunkStore 的标记核对）；对"本节点尚无该块文件"的全新副本，一份已被更新的
// alloc+GC 取代的旧预约会被照单全收并上报 durable，随后携带新代际的删除把它清掉——假
// durable。修复后 onStoreReplicaChunk 在写文件前用状态机下界复核，下界已推进到预约之上即
// 拒绝（无论本地有无文件）。
// **§5.7 修订**：判据改为"预约那一代已被实际 GC 回收"（reservation <= max_gc）——普通 alloc
// 不再使在途预约失效。本用例因此用**真实 GC** 构造过期预约（而非两次 alloc，后者在新判据下
// 是被有意废止的误拒）。判别性：撤销该复核后 stale_durable==1。
void testReplicaIngressRejectsStaleReservation(const fs::path &pathRoot) {
    using namespace sp::engine;
    fs::remove_all(pathRoot / "ingress-stale");
    sp::Config config = makeEngineConfig(pathRoot / "ingress-stale");
    config.m_strNodeId = "node-1";
    config.m_vClusterNodes = {"node-1"};
    DistributedEngine engine(config);
    check(engine.start(), "副本入口：引擎启动");
    std::string strDetail;
    for (int nWait = 0; nWait < 200 && !engine.ready(strDetail); ++nWait) {
        std::this_thread::sleep_for(std::chrono::milliseconds(20));
    }
    check(engine.ready(strDetail), "副本入口：选举完成后就绪");

    const std::string strData = "ingress-stale-body";
    const std::string strChunkId = sp::sha256Hex(strData);
    const fs::path pathFile = gcChunkFilePath(config, strChunkId);
    std::string strError;

    // 预约 r1 提交块记录（拿到生效代际），随后**真正回收**该块（墓碑 + 删记录 + 推进 max_gc）。
    // 于是 r1 这一代确实被 GC 回收过——这才是"过期预约"的正确构造（§5.7）。
    const sp::Json jsA = sp::parseJsonStrict(
        applyCommandForTest(engine, cmd::encodeAllocChunkGenerations({strChunkId})), "alloc-a");
    const uint64_t u64A = jsA["generations"][strChunkId].get<uint64_t>();
    ChunkRecord record;
    record.m_strChunkId = strChunkId;
    record.m_u64Length = strData.size();
    record.m_strSha256 = strChunkId;
    record.m_u32PgId = 0;
    record.m_nDesiredReplicas = 1;
    record.m_vReplicaNodes = {"node-1"};
    record.m_i64CreatedAtMs = 1780016000000;
    record.m_u64Reservation = u64A;
    check(sp::parseJsonStrict(
              applyCommandForTest(engine, cmd::encodePutChunk(record)), "put-a")
              .value("ok", true),
          "副本入口：预约 r1 的块记录提交成功");
    const auto optRec = chunkRecordForTest(engine, strChunkId);
    check(optRec.has_value(), "副本入口：块记录已存在");
    const uint64_t u64Gc = optRec.has_value() ? optRec->m_u64Generation : 0;
    check(sp::parseJsonStrict(
              applyCommandForTest(engine,
                                  cmd::encodeDeleteChunks({{strChunkId, u64Gc}}, int64_t{0})),
              "gc")
              .value("deleted", 0ULL) == 1,
          "副本入口：块已真正回收（max_gc 推进）");
    // 回收后再次 alloc：拿到新预约 b（> 被回收代际）。
    const sp::Json jsB = sp::parseJsonStrict(
        applyCommandForTest(engine, cmd::encodeAllocChunkGenerations({strChunkId})), "alloc-b");
    const uint64_t u64B = jsB["generations"][strChunkId].get<uint64_t>();
    check(u64B > u64Gc, "副本入口：新预约代际严格大于被回收代际");
    check(!fs::exists(pathFile), "副本入口：本节点尚无该块文件（标记核对不触发）");

    // 已被回收的预约 a 写：必须被拒，且不得落盘（stale_durable==0）。
    const bool bStaleDurable =
        replicaStored(engine.onStoreReplicaChunk(strChunkId, u64A, strData.data(), strData.size(), strError));
    check(!bStaleDurable, "副本入口：过期预约不得上报 durable（假 durable 防线）");
    check(!strError.empty(), "副本入口：拒绝原因可定位（非空）");
    check(!fs::exists(pathFile), "副本入口：被拒后不落盘");

    // 反向确认：当前有效预约 b 可正常落盘（防线不过度拦截）。
    check(replicaStored(engine.onStoreReplicaChunk(strChunkId, u64B, strData.data(), strData.size(), strError)),
          "副本入口：当前有效预约可落盘（防线不过度拦截）");
    engine.stop();
}

// Leader 侧写入预约复核 + §5.7（判据以 max_gc 为界）：三条主写入路径
// 共用的 revalidateChunkGeneration 在**预约那一代已被实际 GC 回收**（reservation <= max_gc）
// 时重新分配（返回更大代际），否则原样返回。**关键差异**：普通 alloc 推进的水位不再使在途
// 预约失效——预约 < floor 但 > max_gc 时必须原样返回（这正是 §5.7 修的性能根因）。
// 判别性：若 helper 退化为恒等返回（不做复核），"已被回收"分支会返回旧值、断言失败；
// 若退回旧判据（floor > 预约），"普通 alloc 抬高水位"分支会误判为过期、断言失败。
void testLeaderRevalidateChunkGeneration(const fs::path &pathRoot) {
    using namespace sp::engine;
    fs::remove_all(pathRoot / "revalidate-gen");
    sp::Config config = makeEngineConfig(pathRoot / "revalidate-gen");
    config.m_strNodeId = "node-1";
    config.m_vClusterNodes = {"node-1"};
    DistributedEngine engine(config);
    check(engine.start(), "写入复核：引擎启动");
    std::string strDetail;
    for (int nWait = 0; nWait < 200 && !engine.ready(strDetail); ++nWait) {
        std::this_thread::sleep_for(std::chrono::milliseconds(20));
    }
    check(engine.ready(strDetail), "写入复核：选举完成后就绪");

    const std::string strChunkId = sp::sha256Hex("revalidate-gen-body");

    // 分配 r1 并提交块记录（拿到生效代际 g1），随后**真正回收**该块 → max_gc = g1。
    const sp::Json jsR1 = sp::parseJsonStrict(
        applyCommandForTest(engine, cmd::encodeAllocChunkGenerations({strChunkId})), "alloc-r1");
    const uint64_t u64R1 = jsR1["generations"][strChunkId].get<uint64_t>();
    ChunkRecord record;
    record.m_strChunkId = strChunkId;
    record.m_u64Length = 16;
    record.m_strSha256 = strChunkId;
    record.m_u32PgId = 0;
    record.m_nDesiredReplicas = 1;
    record.m_vReplicaNodes = {"node-1"};
    record.m_i64CreatedAtMs = 1780016000000;
    record.m_u64Reservation = u64R1;
    (void)applyCommandForTest(engine, cmd::encodePutChunk(record));
    const auto optRec = chunkRecordForTest(engine, strChunkId);
    check(optRec.has_value(), "写入复核：块记录已提交");
    const uint64_t u64Gc = optRec.has_value() ? optRec->m_u64Generation : 0;
    (void)applyCommandForTest(
        engine, cmd::encodeDeleteChunks({{strChunkId, u64Gc}}, int64_t{0}));
    check(u64Gc >= u64R1, "写入复核：被回收代际不小于预约");

    // 预约已被回收（r1 <= max_gc=g1）：必须重新分配到严格更大的新代际。
    const auto optNew = revalidateChunkGenerationForTest(engine, strChunkId, u64R1);
    check(optNew.has_value() && *optNew > u64R1 && *optNew > u64Gc,
          "写入复核：已被回收的预约重新分配到严格更大的新代际");

    // §5.7 核心：普通 alloc 把水位抬到 rNew+1 后，取一个 < floor 但 > max_gc 的预约——
    // 旧判据（floor > 预约）会误判为过期，新判据必须原样返回（普通 alloc 无否决权）。
    (void)applyCommandForTest(engine, cmd::encodeAllocChunkGenerations({strChunkId}));
    const uint64_t u64AboveGc = u64Gc + 1;  // > max_gc，但 < 最新水位
    const auto optKeep = revalidateChunkGenerationForTest(engine, strChunkId, u64AboveGc);
    check(optKeep.has_value() && *optKeep == u64AboveGc,
          "写入复核：预约高于 max_gc 时不被普通 alloc 抬高水位而失效（§5.7 核心）");

    // 新代际即状态机水位（floor+1），再次以它复核应原样返回（已收敛）。
    const auto optSettled = revalidateChunkGenerationForTest(engine, strChunkId, *optNew);
    check(optSettled.has_value() && *optSettled == *optNew,
          "写入复核：重新分配后的代际不再触发再次分配");
    engine.stop();
}

// 写入预约复核与提交的原子约束 + §5.7（判据以 max_gc 为界）：Leader 侧
// "读下界→写文件"与提交块记录之间可能夹入更新的 alloc + **GC**。现要求 put_chunk 命令携带
// 写文件时的预约代际，apply 在提交前复核：**预约那一代已被实际回收**（reservation <= max_gc）
// 即拒绝提交（reservation_stale），绝不留下"文件已被 GC 删除、块元数据却 COMMITTED"的可见对象。
// **§5.7 修订**：普通 alloc 抬高水位不再使预约失效——本用例用**真实 GC** 构造过期预约，
// 并新增"仅 alloc 抬高水位不得拒绝"的反向断言。
// 判别性：撤销 reservation 复核后，被回收预约的 put_chunk 会被照单提交（ok:true）。
void testPutChunkRejectsStaleReservation(const fs::path &pathRoot) {
    using namespace sp::engine;
    fs::remove_all(pathRoot / "put-chunk-reservation");
    sp::Config config = makeEngineConfig(pathRoot / "put-chunk-reservation");
    config.m_strNodeId = "node-1";
    config.m_vClusterNodes = {"node-1"};
    DistributedEngine engine(config);
    check(engine.start(), "预约提交：引擎启动");
    std::string strDetail;
    for (int nWait = 0; nWait < 200 && !engine.ready(strDetail); ++nWait) {
        std::this_thread::sleep_for(std::chrono::milliseconds(20));
    }
    check(engine.ready(strDetail), "预约提交：选举完成后就绪");

    const std::string strChunkId = sp::sha256Hex("put-chunk-reservation-body");

    // 预约 r1 提交块记录（生效代际 g1），随后**真正回收**该块 → max_gc = g1。
    const sp::Json jsR1 = sp::parseJsonStrict(
        applyCommandForTest(engine, cmd::encodeAllocChunkGenerations({strChunkId})), "alloc-r1");
    const uint64_t u64R1 = jsR1["generations"][strChunkId].get<uint64_t>();
    ChunkRecord record;
    record.m_strChunkId = strChunkId;
    record.m_u64Length = 11;
    record.m_strSha256 = strChunkId;
    record.m_u32PgId = 0;
    record.m_nDesiredReplicas = 1;
    record.m_vReplicaNodes = {"node-1"};
    record.m_i64CreatedAtMs = 1780016000000;
    record.m_u64Reservation = u64R1;
    (void)applyCommandForTest(engine, cmd::encodePutChunk(record));
    const auto optRec = chunkRecordForTest(engine, strChunkId);
    check(optRec.has_value(), "预约提交：块记录已提交");
    const uint64_t u64Gc = optRec.has_value() ? optRec->m_u64Generation : 0;
    (void)applyCommandForTest(
        engine, cmd::encodeDeleteChunks({{strChunkId, u64Gc}}, int64_t{0}));

    // 已被回收的预约 r1 提交：必须被拒（不得提交块元数据）。
    ChunkRecord stale = record;
    stale.m_u64Reservation = u64R1;  // 已被回收：r1 <= max_gc
    const sp::Json jsStale = sp::parseJsonStrict(
        applyCommandForTest(engine, cmd::encodePutChunk(stale)), "put-stale");
    check(!jsStale.value("ok", true),
          "预约提交：已被回收预约的 put_chunk 必须被拒（不得提交块元数据）");
    check(jsStale.value("code", std::string()) == "reservation_stale",
          "预约提交：拒绝原因特指预约过期（reservation_stale）");
    check(!chunkRecordForTest(engine, strChunkId).has_value(),
          "预约提交：被拒后不得留下块记录（状态机保持不变）");

    // §5.7 核心：仅普通 alloc 抬高水位（无 GC）时，携带当前水位预约的写入必须成功。
    const sp::Json jsR2 = sp::parseJsonStrict(
        applyCommandForTest(engine, cmd::encodeAllocChunkGenerations({strChunkId})), "alloc-r2");
    const uint64_t u64R2 = jsR2["generations"][strChunkId].get<uint64_t>();
    ChunkRecord fresh = record;
    fresh.m_u64Reservation = u64R2;
    const sp::Json jsFresh = sp::parseJsonStrict(
        applyCommandForTest(engine, cmd::encodePutChunk(fresh)), "put-fresh");
    check(jsFresh.value("ok", true), "预约提交：当前预约的 put_chunk 正常提交");
    check(chunkRecordForTest(engine, strChunkId).has_value(), "预约提交：块记录已落盘");
    engine.stop();
}

// 副本删除的授权**唯一**来源是"本节点已 apply 的可解析 chunkgc/<id>
// 墓碑，且请求 generation 精确等于墓碑 generation"。旧实现按"墓碑 → 活跃块记录 →
// 本地文件标记"逐级回退：落后的 Follower（墓碑尚未 apply）收到删除就真删文件，等它
// 追平、把同一墓碑当"过时"清掉之后，副本永久缺失。本用例逐条封堵这些回退源——无墓碑
// 一律拒绝（含 generation=0 与 UINT64_MAX）、坏墓碑与缺 generation 字段的墓碑都不构成
// 授权，合法删除必须**先经 Raft 生成墓碑**，且重复删除按同墓碑幂等成功。
// 判别性：把授权回退到活跃块记录、或按缺省 generation=0 解析墓碑后，①⑤的断言失败。
void testReplicaDeleteRequiresAppliedTombstone(const fs::path &pathRoot) {
    using namespace sp::engine;
    fs::remove_all(pathRoot / "del-tombstone");
    sp::Config config = makeEngineConfig(pathRoot / "del-tombstone");
    config.m_strNodeId = "node-1";
    config.m_vClusterNodes = {"node-1"};
    DistributedEngine engine(config);
    check(engine.start(), "墓碑授权：引擎启动");

    const std::string strBody = "del-tombstone-body";
    const std::string strSha = sp::sha256Hex(strBody);
    const int64_t i64NowMs = 1780020000000;
    std::string strError;
    makeReclaimableOrphan(engine, pathRoot / "del-tombstone", config, strSha, strBody, {"node-1"},
                          i64NowMs);
    const fs::path pathFile = gcChunkFilePath(config, strSha);
    check(fs::exists(pathFile), "墓碑授权：副本文件就位");
    const auto optRec = chunkRecordForTest(engine, strSha);
    check(optRec.has_value(), "墓碑授权：块记录存在");
    const uint64_t u64Gen = optRec.has_value() ? optRec->m_u64Generation : 0;
    check(!chunkGcForTest(engine, strSha).has_value(), "墓碑授权：此时尚无墓碑");

    // ① Follower 落后现场：只有块记录，没有墓碑。记录代际**不再是**授权来源。
    check(!engine.onDeleteReplicaChunk(strSha, u64Gen),
          "墓碑授权：无墓碑时精确等于块记录代际也必须拒绝（旧实现会真删）");
    check(fs::exists(pathFile), "墓碑授权：无墓碑被拒后副本文件仍在");
    // ② 缺省 0 不是授权。
    check(!engine.onDeleteReplicaChunk(strSha, 0), "墓碑授权：generation=0 不得通过");
    // ③ 越界代际不是授权。
    check(!engine.onDeleteReplicaChunk(strSha, std::numeric_limits<uint64_t>::max()),
          "墓碑授权：generation=UINT64_MAX 必须被拒");
    check(!engine.onDeleteReplicaChunk(strSha, u64Gen + 1), "墓碑授权：更大的代际值必须被拒");
    check(fs::exists(pathFile), "墓碑授权：越界代际被拒后副本文件仍在");

    // ④ 坏墓碑（不可解析）：保守拒绝，绝不据此删文件。
    check(metaStateForTest(engine)->putChunkGc(strSha, "not-a-json-tombstone"),
          "墓碑授权：构造坏墓碑");
    check(!engine.onDeleteReplicaChunk(strSha, u64Gen), "墓碑授权：坏墓碑必须拒绝删除");
    check(fs::exists(pathFile), "墓碑授权：坏墓碑被拒后副本文件仍在");
    // ⑤ 可解析但缺 generation 字段：不是授权（不得按缺省 0 通过）。两种现场都要拒：
    //    (i) 有活跃块记录；(ii) 无记录、文件也没有代际标记——旧实现解析出缺省 0 就会
    //    把这份副本文件删掉。
    check(metaStateForTest(engine)->putChunkGc(strSha, sp::dumpJson({{"chunk_id", strSha}})),
          "墓碑授权：构造缺字段墓碑");
    check(!engine.onDeleteReplicaChunk(strSha, 0),
          "墓碑授权：墓碑缺 generation 字段时不得按缺省 0 授权");
    check(fs::exists(pathFile), "墓碑授权：缺字段墓碑被拒后副本文件仍在");
    check(metaStateForTest(engine)->deleteChunkGc(strSha), "墓碑授权：清理构造的墓碑");

    const std::string strBodyNoTag = "del-tombstone-notag-body";
    const std::string strShaNoTag = sp::sha256Hex(strBodyNoTag);
    check(replicaStored(engine.onStoreReplicaChunk(strShaNoTag, 0, strBodyNoTag.data(),
                                                   strBodyNoTag.size(), strError)),
          "墓碑授权：无代际标记的副本落盘（generation=0）");
    const fs::path pathFileNoTag = gcChunkFilePath(config, strShaNoTag);
    check(!chunkRecordForTest(engine, strShaNoTag).has_value() &&
              !readChunkTagForTest(engine, strShaNoTag).has_value(),
          "墓碑授权：该块既无记录也无文件标记");
    check(metaStateForTest(engine)->putChunkGc(strShaNoTag,
                                               sp::dumpJson({{"chunk_id", strShaNoTag}})),
          "墓碑授权：无记录现场构造缺字段墓碑");
    check(!engine.onDeleteReplicaChunk(strShaNoTag, 0),
          "墓碑授权：无记录时缺 generation 字段也不得按缺省 0 授权");
    check(fs::exists(pathFileNoTag), "墓碑授权：缺字段墓碑被拒后无标记副本仍在");
    check(metaStateForTest(engine)->deleteChunkGc(strShaNoTag), "墓碑授权：清理无记录现场的墓碑");

    // ⑥ 合法路径：墓碑必须经 Raft（apply delete_chunks）落盘，之后才允许删。
    const sp::Json jsGc = sp::parseJsonStrict(
        applyCommandForTest(engine, cmd::encodeDeleteChunks({{strSha, u64Gen}}, i64NowMs)), "gc");
    check(jsGc.value("deleted", 0ULL) == 1, "墓碑授权：Raft 已生成墓碑");
    check(chunkGcForTest(engine, strSha).has_value(), "墓碑授权：墓碑确实存在");
    check(!engine.onDeleteReplicaChunk(strSha, u64Gen + 1), "墓碑授权：与墓碑代际不等仍拒绝");
    check(!engine.onDeleteReplicaChunk(strSha, std::numeric_limits<uint64_t>::max()),
          "墓碑授权：有墓碑时 UINT64_MAX 仍拒绝");
    check(fs::exists(pathFile), "墓碑授权：代际不等被拒后副本文件仍在");
    check(engine.onDeleteReplicaChunk(strSha, u64Gen), "墓碑授权：精确等于墓碑代际才允许删除");
    check(!fs::exists(pathFile), "墓碑授权：合法删除后副本文件移入 trash");
    check(engine.onDeleteReplicaChunk(strSha, u64Gen), "墓碑授权：同墓碑重复删除幂等成功");

    // ⑦ IO 失败必须分类为可重试（kIoError），绝不报告"副本已清除"：授权成立但删除
    //    落盘失败（这里注入目录同步失败）时保留删除意图，恢复后按同墓碑重试成功。
    const std::string strBodyIo = "del-tombstone-io-body";
    const std::string strShaIo = sp::sha256Hex(strBodyIo);
    makeReclaimableOrphan(engine, pathRoot / "del-tombstone", config, strShaIo, strBodyIo,
                          {"node-1"}, i64NowMs);
    const auto optRecIo = chunkRecordForTest(engine, strShaIo);
    check(optRecIo.has_value(), "墓碑授权：IO 现场块记录存在");
    const uint64_t u64GenIo = optRecIo.has_value() ? optRecIo->m_u64Generation : 0;
    check(sp::parseJsonStrict(
              applyCommandForTest(engine, cmd::encodeDeleteChunks({{strShaIo, u64GenIo}}, i64NowMs)),
              "gc-io")
              .value("deleted", 0ULL) == 1,
          "墓碑授权：IO 现场墓碑已落盘");
    setChunkStoreDirSyncFailureForTest(engine, true);
    std::string strDetailIo;
    check(engine.onDeleteReplicaChunkClassified(strShaIo, u64GenIo, strDetailIo) ==
              ReplicaDeleteStatus::kIoError,
          "墓碑授权：落盘失败分类为可重试 IO 错误");
    check(strDetailIo.find("io_error") != std::string::npos,
          "墓碑授权：IO 诊断可区分于缺墓碑与代际冲突");
    setChunkStoreDirSyncFailureForTest(engine, false);
    check(engine.onDeleteReplicaChunkClassified(strShaIo, u64GenIo, strDetailIo) ==
              ReplicaDeleteStatus::kDeleted,
          "墓碑授权：IO 恢复后同墓碑重试成功（幂等）");
}

// 回退源逐条封堵：本地文件标记与活跃块记录都**不是**删除授权。
// 文件标记只用于拒绝更旧的删除（标记更新于墓碑时拒绝），不能反过来允许删除；块记录
// 只在墓碑缺代际时被读来判定"更新代际"，同样不构成授权。
// 判别性：恢复"无墓碑也无记录时按文件标记授权"后，"精确等于文件标记"的断言失败。
void testReplicaDeleteNeverFallsBackToRecordOrTag(const fs::path &pathRoot) {
    using namespace sp::engine;
    fs::remove_all(pathRoot / "del-no-fallback");
    sp::Config config = makeEngineConfig(pathRoot / "del-no-fallback");
    config.m_strNodeId = "node-1";
    config.m_vClusterNodes = {"node-1"};
    DistributedEngine engine(config);
    check(engine.start(), "删除授权：引擎启动");

    const std::string strBody = "del-no-fallback-body";
    const std::string strSha = sp::sha256Hex(strBody);
    std::string strError;
    // 只经副本落盘写入文件与代际标记（既无块记录、也无墓碑）。
    const uint64_t u64Tag = 7;
    check(replicaStored(
              engine.onStoreReplicaChunk(strSha, u64Tag, strBody.data(), strBody.size(), strError)),
          "删除授权：副本落盘（带代际标记）");
    const fs::path pathFile = gcChunkFilePath(config, strSha);
    check(fs::exists(pathFile), "删除授权：副本文件就位");
    check(!chunkRecordForTest(engine, strSha).has_value() &&
              !chunkGcForTest(engine, strSha).has_value(),
          "删除授权：既无块记录也无墓碑（旧实现只能靠文件标记授权）");

    check(!engine.onDeleteReplicaChunk(strSha, std::numeric_limits<uint64_t>::max()),
          "删除授权：无墓碑时 UINT64_MAX 必须被拒");
    check(!engine.onDeleteReplicaChunk(strSha, u64Tag + 1), "删除授权：无墓碑时更大代际被拒");
    check(!engine.onDeleteReplicaChunk(strSha, u64Tag),
          "删除授权：**精确等于本地文件标记**也必须被拒（文件标记不是授权来源）");
    check(fs::exists(pathFile), "删除授权：被拒后副本文件仍在");
    check(readChunkTagForTest(engine, strSha) == std::optional<uint64_t>(u64Tag),
          "删除授权：被拒后文件标记未被改动");
}

// 同内容重传后的迟到删除：墓碑 G1 在途时同内容被重新上传到更大代际
// G2，携带 G1 的迟到删除绝不能删掉新副本。分别覆盖两种现场：(a) 记录尚未提交、只有
// 文件标记前进（落地窗口）；(b) 记录已提交、墓碑已被更新的活跃代际取代。
// 判别性：撤销"活跃块代际更新即拒"后，(b) 的文件标记若被 (a) 的删除推进过就会消失。
void testReplicaDeleteLateDeleteCannotHurtNewReplica(const fs::path &pathRoot) {
    using namespace sp::engine;
    fs::remove_all(pathRoot / "del-late-new");
    sp::Config config = makeEngineConfig(pathRoot / "del-late-new");
    config.m_strNodeId = "node-1";
    config.m_vClusterNodes = {"node-1"};
    DistributedEngine engine(config);
    check(engine.start(), "迟到删除：引擎启动");
    waitEngineLeader(engine, "迟到删除");

    const std::string strBody = "del-late-new-body";
    const std::string strSha = sp::sha256Hex(strBody);
    const int64_t i64NowMs = 1780021000000;
    const fs::path pathFile = gcChunkFilePath(config, strSha);
    std::string strError;

    // 第 1 代：分配代际 → 副本落盘（写文件标记）→ 提交记录 → Raft 回收落墓碑。
    const sp::Json jsAlloc1 = sp::parseJsonStrict(
        applyCommandForTest(engine, cmd::encodeAllocChunkGenerations({strSha})), "alloc1");
    const uint64_t u64Tag1 = jsAlloc1["generations"][strSha].get<uint64_t>();
    check(replicaStored(engine.onStoreReplicaChunk(strSha, u64Tag1, strBody.data(), strBody.size(),
                                                   strError)),
          "迟到删除：第一代副本落盘");
    ChunkRecord chunk1;
    chunk1.m_strChunkId = strSha;
    chunk1.m_u64Length = strBody.size();
    chunk1.m_strSha256 = strSha;
    chunk1.m_u32PgId = 0;
    chunk1.m_nDesiredReplicas = 1;
    chunk1.m_vReplicaNodes = {"node-1"};
    chunk1.m_i64CreatedAtMs = i64NowMs;
    (void)applyCommandForTest(engine, cmd::encodePutChunk(chunk1));
    const auto optRec1 = chunkRecordForTest(engine, strSha);
    check(optRec1.has_value(), "迟到删除：第一代记录已提交");
    const uint64_t u64Rec1 = optRec1.has_value() ? optRec1->m_u64Generation : 0;
    check(u64Rec1 >= u64Tag1, "迟到删除：记录代际不低于文件标记");
    check(sp::parseJsonStrict(
              applyCommandForTest(engine, cmd::encodeDeleteChunks({{strSha, u64Rec1}}, i64NowMs)),
              "gc1")
              .value("deleted", 0ULL) == 1,
          "迟到删除：第一代墓碑已落盘");
    check(chunkGcForTest(engine, strSha).has_value(), "迟到删除：第一代墓碑在途");

    // (a) 同内容重传：新代际更大，但记录尚未提交，只有文件标记前进。
    const sp::Json jsAlloc2 = sp::parseJsonStrict(
        applyCommandForTest(engine, cmd::encodeAllocChunkGenerations({strSha})), "alloc2");
    const uint64_t u64Tag2 = jsAlloc2["generations"][strSha].get<uint64_t>();
    check(u64Tag2 > u64Rec1, "迟到删除：重传代际严格大于第一代");
    check(replicaStored(engine.onStoreReplicaChunk(strSha, u64Tag2, strBody.data(), strBody.size(),
                                                   strError)),
          "迟到删除：重传副本落盘（标记前进）");
    check(!chunkRecordForTest(engine, strSha).has_value(), "迟到删除：重传记录尚未提交（窗口现场）");
    check(!engine.onDeleteReplicaChunk(strSha, u64Rec1),
          "迟到删除：文件标记更新于墓碑时携带墓碑代际的删除也必须被拒");
    check(fs::exists(pathFile) &&
              readChunkTagForTest(engine, strSha) == std::optional<uint64_t>(u64Tag2),
          "迟到删除：被拒后重传副本与标记仍在");

    // (b) 记录提交后墓碑被更新的活跃代际取代：迟到的旧删除仍然不得伤新副本。
    (void)applyCommandForTest(engine, cmd::encodePutChunk(chunk1));
    const auto optRec2 = chunkRecordForTest(engine, strSha);
    check(optRec2.has_value() && optRec2->m_u64Generation > u64Rec1,
          "迟到删除：重传记录代际更大（墓碑已过时）");
    check(!engine.onDeleteReplicaChunk(strSha, u64Rec1),
          "迟到删除：活跃块代际更新时必须拒绝旧代际删除");
    check(fs::exists(pathFile), "迟到删除：被拒后新副本文件仍在");
    std::string strOut;
    check(engine.onReadReplicaChunk(strSha, 0, strBody.size(), strOut, strError) &&
              strOut == strBody,
          "迟到删除：新副本仍然可读且内容一致");
}

void testReplicaDeleteRpcRequiresAppliedTombstone(const fs::path &pathRoot) {
    using namespace sp::engine;
    if (!nodeRpcAvailable()) {
        check(true, "删除 RPC：本构建未启用节点 RPC，跳过");
        return;
    }
    fs::remove_all(pathRoot / "del-rpc");
    sp::Config configEngine = makeEngineConfig(pathRoot / "del-rpc");
    configEngine.m_strNodeId = "node-1";
    configEngine.m_vClusterNodes = {"node-1"};
    DistributedEngine engine(configEngine);
    // 真实状态机：落后/追平都由它自己裁决（不经过第二套判定逻辑）。
    check(engine.start(), "删除 RPC：状态机引擎启动");

    const int nPort = pickFreeLoopbackPort();
    check(nPort > 0, "删除 RPC：取得空闲回环端口");
    EngineDeleteBackend backend(engine);
    sp::Config configServer;
    configServer.m_strNodeId = "node-1";
    configServer.m_vClusterNodes = {"node-1", "node-2"};
    configServer.m_strNodeRpcAddress = "127.0.0.1";
    configServer.m_nNodeRpcPort = nPort;
    // 不配证书 → 明文回环（仅测试；非回环监听才强制 TLS）。
    NodeRpcServer server(configServer, &backend);
    std::string strError;
    if (!server.start(strError)) {
        check(false, "删除 RPC：启动节点 RPC 服务失败：" + strError);
        engine.stop();
        return;
    }
    sp::Config configClient = configServer;
    configClient.m_vNodeEndpoints = {{"node-2", "127.0.0.1:" + std::to_string(nPort)}};
    NodeRpcTransport transport(configClient);

    const std::string strBody = "del-rpc-body";
    const std::string strSha = sp::sha256Hex(strBody);
    const int64_t i64NowMs = 1780022000000;
    const fs::path pathFile = gcChunkFilePath(configEngine, strSha);
    // 落后现场：状态机只 apply 了 put_chunk（有块记录、副本已落盘），墓碑尚未 apply。
    makeReclaimableOrphan(engine, pathRoot / "del-rpc", configEngine, strSha, strBody,
                          {"node-1", "node-2"}, i64NowMs);
    const auto optRec = chunkRecordForTest(engine, strSha);
    check(optRec.has_value(), "删除 RPC：块记录已提交（Follower 只走到这一条）");
    const uint64_t u64Gen = optRec.has_value() ? optRec->m_u64Generation : 0;
    check(!chunkGcForTest(engine, strSha).has_value(), "删除 RPC：墓碑尚未在本节点 apply");

    // ① 落后：删除必须被拒，且必须是**可重试**失败（旧实现回退块记录后授权，会真的
    //    删掉健康副本）；对端诊断必须指出"缺墓碑"，发送侧据此保留删除意图。
    std::string strDetailLag;
    check(transport.deleteChunkClassified("node-2", strSha, u64Gen, &strDetailLag) ==
              ReplicaDeleteStatus::kRetryable,
          "删除 RPC：墓碑未 apply 时回报可重试失败（旧实现直接删除成功）");
    check(strDetailLag.find("tombstone_missing") != std::string::npos,
          "删除 RPC：可重试诊断指出缺墓碑（区分于代际冲突/IO 错误）");
    check(!transport.deleteChunk("node-2", strSha, u64Gen), "删除 RPC：兼容入口同样报告失败");
    check(fs::exists(pathFile), "删除 RPC：被拒后副本文件仍在");

    // ② 追平（墓碑经 Raft 落盘）：同一请求成功。
    check(sp::parseJsonStrict(
              applyCommandForTest(engine, cmd::encodeDeleteChunks({{strSha, u64Gen}}, i64NowMs)),
              "gc")
              .value("deleted", 0ULL) == 1,
          "删除 RPC：墓碑已 apply");
    check(transport.deleteChunkClassified("node-2", strSha, u64Gen) ==
              ReplicaDeleteStatus::kDeleted,
          "删除 RPC：追平后同一删除成功");
    check(!fs::exists(pathFile), "删除 RPC：追平后副本文件移入 trash");
    // ③ 幂等：文件已不存在，同墓碑重复删除仍成功。
    check(transport.deleteChunkClassified("node-2", strSha, u64Gen) ==
              ReplicaDeleteStatus::kDeleted,
          "删除 RPC：同墓碑重复删除幂等成功");
    // ④ 代际不等（含 UINT64_MAX）：即使墓碑在，也必须拒，且分类为**明确拒绝**
    //    （不会自愈，与"落后"区分开）。
    std::string strDetailConflict;
    check(transport.deleteChunkClassified("node-2", strSha, u64Gen + 1, &strDetailConflict) ==
              ReplicaDeleteStatus::kRejected,
          "删除 RPC：与墓碑代际不等被拒且分类为明确拒绝");
    check(strDetailConflict.find("generation_conflict") != std::string::npos,
          "删除 RPC：明确拒绝的诊断指出代际冲突");
    check(transport.deleteChunkClassified("node-2", strSha,
                                          std::numeric_limits<uint64_t>::max()) ==
              ReplicaDeleteStatus::kRejected,
          "删除 RPC：UINT64_MAX 被拒");

    // ⑤ 并发复制安全：新的同内容副本以更大代际反复落盘，同时重试携带旧墓碑代际的删除。
    //    写删共用按块锁：文件在时标记更大即拒，文件不在时幂等成功但不影响随后写入。
    const sp::Json jsAlloc = sp::parseJsonStrict(
        applyCommandForTest(engine, cmd::encodeAllocChunkGenerations({strSha})), "alloc");
    const uint64_t u64TagNew = jsAlloc["generations"][strSha].get<uint64_t>();
    check(u64TagNew > u64Gen, "删除 RPC：新副本代际严格更大");
    check(replicaStored(engine.onStoreReplicaChunk(strSha, u64TagNew, strBody.data(),
                                                   strBody.size(), strError)),
          "删除 RPC：新副本落盘");
    std::thread threadWriter([&] {
        std::string strWriteError;
        for (int n = 0; n < 20; ++n) {
            (void)engine.onStoreReplicaChunk(strSha, u64TagNew, strBody.data(), strBody.size(),
                                             strWriteError);
        }
    });
    for (int n = 0; n < 20; ++n) {
        (void)transport.deleteChunkClassified("node-2", strSha, u64Gen);
    }
    threadWriter.join();
    check(fs::exists(pathFile) &&
              readChunkTagForTest(engine, strSha) == std::optional<uint64_t>(u64TagNew),
          "删除 RPC：并发复制后新副本与标记仍在（旧代际删除不得伤新副本）");

    server.stop();
    engine.stop();
}

// delete_chunk 的 chunk_id 是内容摘要：非法形状必须按参数错误拒绝，而不是被当成
// "记录不存在"幂等成功（那等于接受任意键去删元数据）。
// 判别性：去掉 isHexSha256 校验 → 非法 ID 返回成功（旧行为）。
void testDeleteChunkRejectsInvalidChunkId(const fs::path &pathRoot) {
    using namespace sp::engine;
    const fs::path pathChunk = pathRoot / "delete-chunk-id";
    fs::remove_all(pathChunk);
    DistributedEngine engine(unitNodeConfig(pathChunk));
    check(engine.start(), "块删除：引擎启动");
    waitEngineLeader(engine, "块删除");

    const sp::Json jsBad = sp::parseJsonStrict(
        applyCommandForTest(engine, cmd::encodeDeleteChunk("not-a-chunk-id")),
        "delete_chunk 非法");
    check(jsBad.value("code", std::string()) == "invalid_request",
          "块删除：非法 chunk_id -> invalid_request（不是 storage_failure）");
    check(!jsBad.value("storage_failure", false), "块删除：非法 chunk_id 不冒充落盘失败");
    check(!chunkGcForTest(engine, "not-a-chunk-id").has_value(),
          "块删除：非法 chunk_id 不留墓碑");

    // 合法但未登记的块仍是幂等成功：校验只针对形状，不扩大到存在性。
    const std::string strAbsent(64, 'c');
    const sp::Json jsAbsent = sp::parseJsonStrict(
        applyCommandForTest(engine, cmd::encodeDeleteChunk(strAbsent)), "delete_chunk 不存在");
    check(!jsAbsent.contains("code") && jsAbsent.value("ok", true),
          "块删除：合法且未登记的块仍是幂等成功");
    engine.stop();
}

int runEngineChunkReplicaUnitTests(const fs::path &pathRoot) {
    testReplicaIngressRejectsStaleReservation(pathRoot);
    testLeaderRevalidateChunkGeneration(pathRoot);
    testReplicaDeleteWindowClosesWithFileTag(pathRoot);
    testPutChunkRejectsStaleReservation(pathRoot);
    testReplicaDeleteRequiresAppliedTombstone(pathRoot);
    testReplicaDeleteNeverFallsBackToRecordOrTag(pathRoot);
    testReplicaDeleteLateDeleteCannotHurtNewReplica(pathRoot);
    testReplicaDeleteRpcRequiresAppliedTombstone(pathRoot);
    testDeleteChunkRejectsInvalidChunkId(pathRoot);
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
    return runEngineChunkReplicaUnitTests(pathRoot) == 0 ? 0 : 1;
}
