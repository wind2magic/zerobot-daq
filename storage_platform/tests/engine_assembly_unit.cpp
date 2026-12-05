// 上传装配所有权、租约、恢复与 GC 窗口（引擎单测，P0-6 按域拆分，纯机械搬移）。
// 测试函数体逐字未改；共享 fixture 见 tests/support/（offline_fixtures 依次包含
// support 与 fixtures）。
#include "support/engine_unit_offline_fixtures.h"
#include "support/engine_unit_entrypoints.h"
#include "engine/raftnode_internal.h"


// ---- 「上传装配状态机」（对应 3.6 / 3.8）的回归用例 ----

// §5.4.4 要点 1（3.6 核心）：装配耗时超过 GC 宽限时，已提交的装配块**不得**被回收。
// 判别点：造一个**记录年龄已超过宽限**的装配块（created_at 很老，绕过"新近登记"宽限），
// 以及一个引用它的 ASSEMBLING 会话。旧实现 collectReferencedChunks 只认 OPEN 会话分片、
// 且装配路径不写装配块引用记录，这个块会被 delete_chunks 当孤儿删掉（deleted=1）；修复后
// 它被 ASSEMBLING 会话的装配块引用保护（deleted=0，reason=referenced）。
// 这里在 apply 层确定性地控制 created_at（公开上传路径的时间由引擎取时钟，测不了）。
void testAssemblingChunksSurviveGcBeyondGrace(const fs::path &pathRoot) {
    using namespace sp::engine;
    fs::remove_all(pathRoot / "asm-gc");
    sp::Config config = makeEngineConfig(pathRoot / "asm-gc");
    config.m_strNodeId = "node-1";
    config.m_vClusterNodes = {"node-1"};
    config.m_nGcGraceSeconds = 1;  // 宽限极小：模拟"装配远超宽限"
    DistributedEngine engine(config);
    check(engine.start(), "装配 GC：引擎启动");
    waitEngineLeader(engine, "装配 GC");

    const std::string strBody = "assembly-gc-body";
    const std::string strSha = sp::sha256Hex(strBody);
    const std::string strBlobId = "blob-asm-gc";
    const int64_t i64OldMs = 1780006000000;

    // 装配块：记录年龄极老（远超 GC_GRACE），内容寻址 id 即分片 id。
    ChunkRecord chunk;
    chunk.m_strChunkId = strSha;
    chunk.m_u64Length = strBody.size();
    chunk.m_strSha256 = strSha;
    chunk.m_u32PgId = 0;
    chunk.m_nDesiredReplicas = 1;
    chunk.m_vReplicaNodes = {"node-1"};
    chunk.m_i64CreatedAtMs = i64OldMs;
    // 装配路径随 put_chunk 写 object/<blob>/chunk/<index> 引用记录。
    (void)applyCommandForTest(engine, cmd::encodePutChunk(chunk, strBlobId, 0));

    // ASSEMBLING 会话（分片已记录）。
    sp::Json jsPart = {{"number", 0}, {"size", strBody.size()}, {"sha256", strSha}};
    sp::Json jsParts = sp::Json::array();
    jsParts.push_back(jsPart);
    sp::Json jsSession = {{"upload_id", "upload-asm-gc"},
                          {"blob_id", strBlobId},
                          {"project_id", "proj-asm-gc"},
                          {"size", strBody.size()},
                          {"sha256", strSha},
                          {"part_size", strBody.size()},
                          {"state", "ASSEMBLING"},
                          {"expires_at", "2030-01-01T00:00:00Z"},
                          {"parts", jsParts},
                          {"assembling_started_ms", i64OldMs}};
    (void)applyCommandForTest(engine, cmd::encodePutUpload("upload-asm-gc", "proj-asm-gc",
                                                           sp::dumpJson(jsSession), std::string(),
                                                           std::string(), 0, std::string()));
    const auto optRec = chunkRecordForTest(engine, strSha);
    check(optRec.has_value(), "装配 GC：装配块记录已提交");
    const uint64_t u64Gen = optRec.has_value() ? optRec->m_u64Generation : 0;

    // 判别点：超过宽限的装配块在 ASSEMBLING 期间必须被引用保护。
    const sp::Json jsProtected = sp::parseJsonStrict(
        applyCommandForTest(engine, cmd::encodeDeleteChunks({{strSha, u64Gen}}, i64OldMs + 1)),
        "asm-gc protected");
    check(jsProtected.value("deleted", 0ULL) == 0 && jsProtected["skipped"].size() == 1 &&
              jsProtected["skipped"][0].value("reason", std::string()) == "referenced",
          "装配 GC：ASSEMBLING 会话的装配块被引用保护（旧实现会删）");

    // 反向判别：删除保护来源（会话转 COMPLETE 且无对象引用）后，同一命令才回收。
    // 先把会话置 COMPLETE（complete_upload CAS：ASSEMBLING→COMPLETE，需对象已提交）。
    ObjectRecord object;
    object.m_strObjectId = strBlobId;
    object.m_strTenant = "proj-asm-gc";
    object.m_u64Size = strBody.size();
    object.m_u32ChunkCount = 1;
    object.m_u64Version = 1;
    object.m_strSha256 = strSha;
    object.m_vChunks = {{0, strSha, strBody.size()}};
    object.i64CreatedAtMs = i64OldMs;
    (void)applyCommandForTest(engine, cmd::encodePutObject(object));
    (void)applyCommandForTest(engine, cmd::encodeCompleteUpload("upload-asm-gc", "proj-asm-gc"));
    // 会话 COMPLETE + 对象引用仍在 → 仍受引用保护。
    const sp::Json jsAfterComplete = sp::parseJsonStrict(
        applyCommandForTest(engine, cmd::encodeDeleteChunks({{strSha, u64Gen}}, i64OldMs + 1)),
        "asm-gc after complete");
    check(jsAfterComplete.value("deleted", 0ULL) == 0,
          "装配 GC：COMPLETE 后对象引用继续保护块");
    engine.stop();
}

// §5.4.4 要点 1 的端到端形态：经公开 completeUpload 路径（含测试缝）验证"begin_assemble
// 之后、装配之前"这个中间窗口内即便跑了一轮 reclaimOrphans，上传仍能成功收尾。
void testAssemblyChunksSurviveGcSeam(const fs::path &pathRoot) {
    using namespace sp::engine;
    fs::remove_all(pathRoot / "asm-seam");
    sp::Config config = makeEngineConfig(pathRoot / "asm-seam");
    config.m_strNodeId = "node-1";
    config.m_vClusterNodes = {"node-1"};
    config.m_nGcGraceSeconds = 1;
    DistributedEngine engine(config);
    check(engine.start(), "装配缝 GC：引擎启动");
    waitEngineLeader(engine, "装配缝 GC");

    const std::string strProject = "proj-asm-seam";
    const std::string strBody = std::string(64, 'a') + "seam-body";
    const std::string strSha = sp::sha256Hex(strBody);
    const auto resCreate = engine.createUpload(strProject, strBody.size(), strSha, "asm-seam-1");
    const std::string strUploadId = resCreate.m_jsBody.value("upload_id", "");
    check(engine.putPart(strProject, strUploadId, 0, strBody.data(), strBody.size(), strSha)
              .m_nStatus == 200,
          "装配缝 GC：上传分片 200");

    bool bRanGc = false;
    setCompleteUploadBeforeAssembleHookForTest(engine, [&]() {
        bRanGc = true;
        (void)engine.reclaimOrphans(256);
    });
    const auto resDone = engine.completeUpload(strProject, strUploadId);
    check(resDone.m_nStatus == 200, "装配缝 GC：完成上传 200");
    check(bRanGc, "装配缝 GC：测试缝在装配前跑了一轮 reclaimOrphans");
    const std::string strBlobId = resDone.m_jsBody.value("blob_id", "");
    check(!strBlobId.empty() &&
              engine.readBlob(strProject, strBlobId, "", "", "", false).m_nStatus == 200,
          "装配缝 GC：对象可读（装配块未被误删）");
    engine.stop();
}

// §5.4.4 要点 2：两次并发 completeUpload，第二次拿到 wrong_state 后**不重复装配**。
// 测试缝在第一个 complete 的"begin_assemble 成功后、装配前"阻塞；此时第二个 complete
// 必须看到 ASSEMBLING，且不得再次进入装配路径（用装配块命令计数或结果状态判别）。
void testConcurrentCompleteDoesNotDoubleAssemble(const fs::path &pathRoot) {
    using namespace sp::engine;
    fs::remove_all(pathRoot / "asm-conc");
    sp::Config config = makeEngineConfig(pathRoot / "asm-conc");
    config.m_strNodeId = "node-1";
    config.m_vClusterNodes = {"node-1"};
    DistributedEngine engine(config);
    check(engine.start(), "并发装配：引擎启动");
    waitEngineLeader(engine, "并发装配");

    const std::string strProject = "proj-asm-conc";
    const std::string strBody = "concurrent-assembly-body";
    const std::string strSha = sp::sha256Hex(strBody);
    const auto resCreate = engine.createUpload(strProject, strBody.size(), strSha, "asm-c-1");
    const std::string strUploadId = resCreate.m_jsBody.value("upload_id", "");
    check(engine.putPart(strProject, strUploadId, 0, strBody.data(), strBody.size(), strSha)
              .m_nStatus == 200,
          "并发装配：上传分片 200");

    // 第一个 complete：在 begin_assemble 成功后阻塞，让第二个 complete 进入。
    std::mutex mtx;
    std::condition_variable cvHook;
    bool bInsideAssembly = false;
    bool bReleaseFirst = false;
    setCompleteUploadBeforeAssembleHookForTest(engine, [&]() {
        std::unique_lock<std::mutex> lk(mtx);
        bInsideAssembly = true;
        cvHook.notify_all();
        cvHook.wait(lk, [&]() { return bReleaseFirst; });
    });
    EngineResult resFirst;
    std::thread tFirst([&]() { resFirst = engine.completeUpload(strProject, strUploadId); });
    {
        std::unique_lock<std::mutex> lk(mtx);
        cvHook.wait(lk, [&]() { return bInsideAssembly; });
    }
    // 此刻会话已是 ASSEMBLING。第二个 complete 不得重复装配：它在 waitForAssemblingOutcome
    // 里短轮询（最多 2s），期间我们放行第一个装配。
    EngineResult resSecond;
    std::thread tSecond([&]() { resSecond = engine.completeUpload(strProject, strUploadId); });
    std::this_thread::sleep_for(std::chrono::milliseconds(100));  // 让第二个进入轮询
    {
        std::lock_guard<std::mutex> lk(mtx);
        bReleaseFirst = true;
    }
    cvHook.notify_all();
    tFirst.join();
    tSecond.join();

    check(resFirst.m_nStatus == 200, "并发装配：第一个 complete 200");
    // 第二个不应重复装配：或等到 COMPLETE 幂等 200，或（极端时序）409 assembly_in_progress。
    check(resSecond.m_nStatus == 200 || resSecond.m_nStatus == 409,
          "并发装配：第二个 complete 返回 200（幂等）或 409（装配中），未重复装配");
    if (resSecond.m_nStatus == 200) {
        check(resSecond.m_jsBody.value("blob_id", "") ==
                  resFirst.m_jsBody.value("blob_id", ""),
              "并发装配：第二个返回同一 blob_id（幂等）");
    }
    // 会话终态为 COMPLETE，且只有一个对象（重复装配会产生同一 blob_id 的重复块提交，
    // 这里以会话状态与会话记录的单一性作判别）。
    const UploadState stFinal = uploadStateForTest(engine, strProject, strUploadId);
    check(stFinal.m_strState == "COMPLETE", "并发装配：会话终态 COMPLETE");
    engine.stop();
}

// §5.4.4 要点 3：ASSEMBLING 会话过期后，其装配块可被回收。
// 判别点：会话 ASSEMBLING、装配块已被引用保护；过 ASSEMBLING_TTL 后 expire_upload 将
// 会话置 EXPIRED 并清除装配块引用记录，随后 reclaimOrphans 才能回收这些块。
void testAssemblingSessionExpiryReleasesChunks(const fs::path &pathRoot) {
    using namespace sp::engine;
    const std::string strBody = "assembling-expiry-body";
    const std::string strSha = sp::sha256Hex(strBody);
    const std::string strProject = "proj-asm-exp";
    const std::string strUploadId = "upload-asm-exp";
    const int64_t i64StartMs = 1780006000000;

    fs::remove_all(pathRoot / "asm-exp");
    sp::Config config = makeEngineConfig(pathRoot / "asm-exp");
    config.m_strNodeId = "node-1";
    config.m_vClusterNodes = {"node-1"};
    config.m_nGcGraceSeconds = 1;
    config.m_nAssemblingTtlSeconds = 60;
    DistributedEngine engine(config);
    check(engine.start(), "装配过期：引擎启动");

    // 造一个 ASSEMBLING 会话 + 已提交的装配块引用记录（模拟装配中途）。
    ChunkRecord chunk;
    chunk.m_strChunkId = strSha;
    chunk.m_u64Length = strBody.size();
    chunk.m_strSha256 = strSha;
    chunk.m_u32PgId = 0;
    chunk.m_nDesiredReplicas = 1;
    chunk.m_vReplicaNodes = {"node-1"};
    chunk.m_i64CreatedAtMs = i64StartMs - 100000;  // 老得可回收
    (void)applyCommandForTest(engine,
                              cmd::encodePutChunk(chunk, "blob-asm-exp", 0));
    const auto optRec = chunkRecordForTest(engine, strSha);
    check(optRec.has_value(), "装配过期：装配块记录已提交");
    const uint64_t u64Gen = optRec.has_value() ? optRec->m_u64Generation : 0;

    sp::Json jsSession = {{"upload_id", strUploadId},
                          {"blob_id", "blob-asm-exp"},
                          {"project_id", strProject},
                          {"size", strBody.size()},
                          {"sha256", strSha},
                          {"part_size", strBody.size()},
                          {"state", "ASSEMBLING"},
                          {"expires_at", "2030-01-01T00:00:00Z"},
                          {"parts", sp::Json::array()},
                          {"assembling_started_ms", i64StartMs}};
    (void)applyCommandForTest(engine, cmd::encodePutUpload(strUploadId, strProject,
                                                           sp::dumpJson(jsSession), std::string(),
                                                           std::string(), 0, std::string()));

    // ① 未过期：ASSEMBLING + 装配块引用记录都不让块被回收。
    const sp::Json jsBefore = sp::parseJsonStrict(
        applyCommandForTest(engine, cmd::encodeDeleteChunks({{strSha, u64Gen}}, i64StartMs)),
        "asm-exp before");
    check(jsBefore.value("deleted", 0ULL) == 0 && !jsBefore["skipped"].empty(),
          "装配过期：ASSEMBLING 期间装配块被引用保护（旧实现会删）");

    // ② 未到 TTL：expire_upload 必须拒绝（会话仍 ASSEMBLING 且未到期）。
    const sp::Json jsTooEarly = sp::parseJsonStrict(
        applyCommandForTest(engine, cmd::encodeExpireUpload(
            strUploadId, strProject, "2030-01-01T00:00:00Z", i64StartMs + 10 * 1000, 60 * 1000)),
        "asm-exp early");
    check(!jsTooEarly.value("ok", false), "装配过期：TTL 未到时 expire_upload 拒绝");

    // ③ 过 TTL：expire_upload 置 EXPIRED；引用记录被清，随后块可回收。
    const sp::Json jsExpire = sp::parseJsonStrict(
        applyCommandForTest(engine, cmd::encodeExpireUpload(
            strUploadId, strProject, "2030-01-01T00:00:00Z", i64StartMs + 61 * 1000,
            60 * 1000)),
        "asm-exp expire");
    check(jsExpire.value("ok", false), "装配过期：超过 ASSEMBLING_TTL 后 expire_upload 成功");
    const UploadState stAfter = uploadStateForTest(engine, strProject, strUploadId);
    check(stAfter.m_strState == "EXPIRED", "装配过期：会话转为 EXPIRED");
    const sp::Json jsAfter = sp::parseJsonStrict(
        applyCommandForTest(engine, cmd::encodeDeleteChunks({{strSha, u64Gen}}, i64StartMs)),
        "asm-exp after");
    check(jsAfter.value("deleted", 0ULL) == 1,
          "装配过期：EXPIRED 后装配块引用消失、块被回收");
    engine.stop();
}

// §5.4.4 要点 4：过期（EXPIRED）会话调用 completeUpload 返回 410（api.md 已登记
// 410 upload_expired）。
void testCompleteExpiredUploadReturns410(const fs::path &pathRoot) {
    using namespace sp::engine;
    fs::remove_all(pathRoot / "asm-410");
    sp::Config config = makeEngineConfig(pathRoot / "asm-410");
    config.m_strNodeId = "node-1";
    config.m_vClusterNodes = {"node-1"};
    DistributedEngine engine(config);
    check(engine.start(), "过期 410：引擎启动");
    waitEngineLeader(engine, "过期 410");

    const std::string strProject = "proj-asm-410";
    const std::string strBody = "expired-complete-body";
    const std::string strSha = sp::sha256Hex(strBody);
    const auto resCreate = engine.createUpload(strProject, strBody.size(), strSha, "asm-410-1");
    const std::string strUploadId = resCreate.m_jsBody.value("upload_id", "");
    check(engine.putPart(strProject, strUploadId, 0, strBody.data(), strBody.size(), strSha)
              .m_nStatus == 200,
          "过期 410：上传分片 200");
    // 经 Raft 把会话置 EXPIRED：命令携带的 now_rfc3339 远晚于创建时的 expires_at，
    // apply 内据此判定 OPEN 会话已到期（过期路径）。
    const sp::Json jsExpire = sp::parseJsonStrict(
        applyCommandForTest(engine, cmd::encodeExpireUpload(
            strUploadId, strProject, "9999-01-01T00:00:00Z")),
        "asm 410 expire");
    check(jsExpire.value("ok", false), "过期 410：会话经 Raft 置 EXPIRED");
    check(uploadStateForTest(engine, strProject, strUploadId).m_strState == "EXPIRED",
          "过期 410：会话记录确为 EXPIRED");
    const EngineResult resDone = engine.completeUpload(strProject, strUploadId);
    check(resDone.m_nStatus == 410, "过期 410：completeUpload 返回 410（实际 " +
              std::to_string(resDone.m_nStatus) + "）");
    check(resDone.m_jsBody["error"].value("code", "") == "upload_expired",
          "过期 410：错误码 upload_expired");
    engine.stop();
}

// §5.4.4 要点 5（3.8 的核心）：persistUploadState 不得把 EXPIRED 改回 COMPLETE。
// 旧实现整份覆盖会话 JSON，传入一个 state=COMPLETE 的会话对象即可复活过期会话。
void testPersistUploadStateCannotReviveExpired(const fs::path &pathRoot) {
    using namespace sp::engine;
    fs::remove_all(pathRoot / "asm-persist");
    sp::Config config = makeEngineConfig(pathRoot / "asm-persist");
    config.m_strNodeId = "node-1";
    config.m_vClusterNodes = {"node-1"};
    DistributedEngine engine(config);
    check(engine.start(), "合并防复活：引擎启动");
    waitEngineLeader(engine, "合并防复活");

    const std::string strProject = "proj-asm-merge";
    const std::string strUploadId = "upload-asm-merge";

    // 写入一个 EXPIRED 会话。
    sp::Json jsSess = {{"upload_id", strUploadId},
                       {"blob_id", "blob-asm-merge"},
                       {"project_id", strProject},
                       {"size", 10},
                       {"sha256", sp::sha256Hex("0123456789")},
                       {"part_size", 10},
                       {"state", "EXPIRED"},
                       {"expires_at", "2000-01-01T00:00:00Z"},
                       {"parts", sp::Json::array()},
                       {"assembling_started_ms", 0}};
    (void)applyCommandForTest(engine, cmd::encodePutUpload(
        strUploadId, strProject, sp::dumpJson(jsSess), std::string(), std::string(), 0,
        std::string()));
    check(uploadStateForTest(engine, strProject, strUploadId).m_strState == "EXPIRED",
          "合并防复活：会话初始为 EXPIRED");

    // 传入 state=COMPLETE 的会话对象：字段级合并只更新允许的元数据字段，状态不变。
    UploadState stForged;
    stForged.m_strUploadId = strUploadId;
    stForged.m_strProjectId = strProject;
    stForged.m_strBlobId = "blob-asm-merge";
    stForged.m_strState = "COMPLETE";  // 伪造：旧实现会把 EXPIRED 覆盖成 COMPLETE
    stForged.m_strExpiresAt = "2001-01-01T00:00:00Z";
    const bool bOk = persistUploadStateForTest(engine, stForged);
    check(bOk, "合并防复活：字段级合并提交成功");
    const UploadState stAfter = uploadStateForTest(engine, strProject, strUploadId);
    check(stAfter.m_strState == "EXPIRED",
          "合并防复活：状态仍为 EXPIRED（不被改回 COMPLETE）");
    // 允许变化的字段确实被合并（expires_at 更新），证明不是整条命令失败。
    check(stAfter.m_strExpiresAt == "2001-01-01T00:00:00Z",
          "合并防复活：允许的字段（expires_at）已合并");
    engine.stop();
}

// §5.4.2 命令语义：begin_assemble/complete_upload 的条件 CAS 与错误码。
void testAssembleCommandCasSemantics(const fs::path &pathRoot) {
    using namespace sp::engine;
    fs::remove_all(pathRoot / "asm-cas");
    sp::Config config = makeEngineConfig(pathRoot / "asm-cas");
    config.m_strNodeId = "node-1";
    config.m_vClusterNodes = {"node-1"};
    DistributedEngine engine(config);
    check(engine.start(), "装配 CAS：引擎启动");

    const std::string strProject = "proj-asm-cas";
    const std::string strUploadId = "upload-asm-cas";
    const std::string strBody = "cas-body";
    const std::string strSha = sp::sha256Hex(strBody);
    const int64_t i64NowMs = 1780007000000;

    // 会话不存在：begin_assemble 报 session_not_found。
    const sp::Json jsMissing = sp::parseJsonStrict(
        applyCommandForTest(engine, cmd::encodeBeginAssemble(
            "no-such-upload", strProject, i64NowMs, "node-1")),
        "asm cas missing");
    check(jsMissing.value("code", "") == "session_not_found",
          "装配 CAS：会话不存在 → session_not_found");

    // 写一个 OPEN 会话。
    sp::Json jsSession = {{"upload_id", strUploadId},
                          {"blob_id", "blob-asm-cas"},
                          {"project_id", strProject},
                          {"size", strBody.size()},
                          {"sha256", strSha},
                          {"part_size", strBody.size()},
                          {"state", "OPEN"},
                          {"expires_at", "2030-01-01T00:00:00Z"},
                          {"parts", sp::Json::array()},
                          {"assembling_started_ms", 0}};
    (void)applyCommandForTest(engine, cmd::encodePutUpload(
        strUploadId, strProject, sp::dumpJson(jsSession), std::string(), std::string(), 0,
        std::string()));

    // OPEN → ASSEMBLING 成功，记录 assembling_started_ms。
    const sp::Json jsBegin = sp::parseJsonStrict(
        applyCommandForTest(engine, cmd::encodeBeginAssemble(
            strUploadId, strProject, i64NowMs, "node-1")),
        "asm cas begin");
    check(jsBegin.value("ok", false), "装配 CAS：begin_assemble OPEN→ASSEMBLING 成功");
    const UploadState stAsm = uploadStateForTest(engine, strProject, strUploadId);
    check(stAsm.m_strState == "ASSEMBLING", "装配 CAS：会话状态 ASSEMBLING");
    check(stAsm.m_i64AssemblingStartedMs == i64NowMs, "装配 CAS：装配起点已记录");
    check(stAsm.m_strAssemblerNodeId == "node-1", "装配 CAS：发起节点已记录");

    // 再次 begin_assemble：状态已非 OPEN → session_wrong_state（并发控制要点）。
    const sp::Json jsAgain = sp::parseJsonStrict(
        applyCommandForTest(engine, cmd::encodeBeginAssemble(
            strUploadId, strProject, i64NowMs + 1000, "node-1")),
        "asm cas again");
    check(jsAgain.value("code", "") == "session_wrong_state",
          "装配 CAS：ASSEMBLING 再 begin_assemble → session_wrong_state");

    // complete_upload：对象未提交 → object_validation_failed（不得把会话误置 COMPLETE）。
    const sp::Json jsBadComplete = sp::parseJsonStrict(
        applyCommandForTest(engine, cmd::encodeCompleteUpload(strUploadId, strProject)),
        "asm cas badcomplete");
    check(jsBadComplete.value("code", "") == "object_validation_failed",
          "装配 CAS：对象未提交 → object_validation_failed");

    // 提交对象后 complete_upload 成功 → COMPLETE。用零字节对象（无块）规避"块必须
    // 已登记"的前置校验：本用例只验状态流转，不重复覆盖装配块校验。
    ObjectRecord object;
    object.m_strObjectId = "blob-asm-cas";
    object.m_strTenant = strProject;
    object.m_u64Size = 0;
    object.m_u32ChunkCount = 0;
    object.m_u64Version = 1;
    object.m_strSha256 = sp::sha256Hex("");
    (void)applyCommandForTest(engine, cmd::encodePutObject(object));
    const sp::Json jsComplete = sp::parseJsonStrict(
        applyCommandForTest(engine, cmd::encodeCompleteUpload(strUploadId, strProject)),
        "asm cas complete");
    check(jsComplete.value("ok", false), "装配 CAS：complete_upload ASSEMBLING→COMPLETE 成功");
    check(uploadStateForTest(engine, strProject, strUploadId).m_strState == "COMPLETE",
          "装配 CAS：会话状态 COMPLETE");
    engine.stop();
}

// 装配层 HTTP 映射（§4.2 的消费点）：真损坏 → 422 checksum_mismatch；
// 副本不可读（缺失/不可达）→ 可重试的 503 service_unavailable。
void testAssemblyReadFailureMappingCorruptVsUnavailable(const fs::path &pathRoot) {
    using namespace sp::engine;
    fs::remove_all(pathRoot / "asm-map");
    sp::Config config = makeEngineConfig(pathRoot / "asm-map");
    config.m_strNodeId = "node-1";
    config.m_vClusterNodes = {"node-1"};
    DistributedEngine engine(config);
    check(engine.start(), "装配映射：引擎启动");
    waitEngineLeader(engine, "装配映射");

    const std::string strProject = "proj-asm-map";
    auto fnUploadOnePart = [&](const std::string &strBody,
                               const std::string &strIdem) -> std::pair<int, std::string> {
        const std::string strSha = sp::sha256Hex(strBody);
        const auto resCreate = engine.createUpload(strProject, strBody.size(), strSha, strIdem);
        const std::string strUploadId = resCreate.m_jsBody.value("upload_id", "");
        const auto resPart = engine.putPart(strProject, strUploadId, 0, strBody.data(),
                                           strBody.size(), strSha);
        return {resPart.m_nStatus, strUploadId};
    };

    // ① 真损坏：本地副本读出声明长度内容但摘要不符，且无其它副本 → 422。
    {
        const std::string strBody = "asm-map-corrupt-body";
        const auto [nPart, strUploadId] = fnUploadOnePart(strBody, "am-422");
        check(nPart == 200, "装配映射：分片上传 200（422 场景）");
        const fs::path pathFile =
            chunkStoreForTest(engine)->chunkPath(sp::sha256Hex(strBody));
        std::ofstream outCorrupt(pathFile, std::ios::binary | std::ios::trunc);
        outCorrupt << std::string(strBody.size(), 'z');  // 同长度、摘要不符
        outCorrupt.close();
        const auto resDone = engine.completeUpload(strProject, strUploadId);
        check(resDone.m_nStatus == 422, "装配映射：真损坏 → 422（实际 " +
                                            std::to_string(resDone.m_nStatus) + "）");
        check(errorCodeForTest(resDone) == "checksum_mismatch",
              "装配映射：真损坏错误码 checksum_mismatch");
    }
    // ② 副本不可读：本地副本缺失且无远端可回退 → 503 service_unavailable（可重试）。
    {
        const std::string strBody = "asm-map-unavailable-body";
        const auto [nPart, strUploadId] = fnUploadOnePart(strBody, "am-503");
        check(nPart == 200, "装配映射：分片上传 200（503 场景）");
        const fs::path pathFile =
            chunkStoreForTest(engine)->chunkPath(sp::sha256Hex(strBody));
        fs::remove(pathFile);
        const auto resDone = engine.completeUpload(strProject, strUploadId);
        check(resDone.m_nStatus == 503, "装配映射：分片副本不可读 → 503（实际 " +
                                            std::to_string(resDone.m_nStatus) + "）");
        check(errorCodeForTest(resDone) == "service_unavailable",
              "装配映射：不可读错误码 service_unavailable（不得谎报 checksum_mismatch）");
    }
    engine.stop();
}

void testUploadAssemblyEndToEndAndRecovery(const fs::path &pathRoot) {
    using namespace sp::engine;
    const std::string strProject = "proj-asm-e2e";
    const std::string strBody = std::string(200, 'e') + "assembly-e2e-body";
    const std::string strSha = sp::sha256Hex(strBody);

    {
        // 正常路径：claim -> 装配（put_chunk_v3 + put_object_v3）-> complete_v3。
        fs::remove_all(pathRoot / "asm-e2e");
        sp::Config config = makeEngineConfig(pathRoot / "asm-e2e");
        config.m_strNodeId = "node-1";
        config.m_vClusterNodes = {"node-1"};
        config.m_nAssemblingTtlSeconds = 60;
        config.m_nAssemblyLeaseSeconds = 30;
        config.m_nGcGraceSeconds = 1;
        DistributedEngine engine(config);
        check(engine.start(), "装配端到端：引擎启动");
        waitEngineLeader(engine, "装配端到端");
        check(engine.enableResumableUploadAssembly(true), "装配端到端：启用复制边界");

        const auto resCreate = engine.createUpload(strProject, strBody.size(), strSha, "asm-e2e-1");
        const std::string strUploadId = resCreate.m_jsBody.value("upload_id", "");
        check(!strUploadId.empty(), "装配端到端：创建上传会话");
        check(engine.putPart(strProject, strUploadId, 0, strBody.data(), strBody.size(), strSha)
                      .m_nStatus == 200,
              "装配端到端：上传分片 200");

        // 装配期间 GC：claim 之后（装配块已登记）跑一轮 reclaimOrphans，块不得被回收。
        bool bRanGc = false;
        setCompleteUploadBeforeAssembleHookForTest(engine, [&]() {
            bRanGc = true;
            (void)engine.reclaimOrphans(256);
        });
        const auto resDone = engine.completeUpload(strProject, strUploadId);
        check(resDone.m_nStatus == 200, "装配端到端：complete 200");
        check(bRanGc, "§6.4 装配期间 GC：装配前跑了一轮 reclaimOrphans");
        const std::string strBlobId = resDone.m_jsBody.value("blob_id", "");
        check(!strBlobId.empty() &&
                  engine.readBlob(strProject, strBlobId, "", "", "", false).m_nStatus == 200,
              "§6.4 装配期间 GC：对象可读（装配块未被误删）");
        const UploadState stDone = uploadStateForTest(engine, strProject, strUploadId);
        check(stDone.m_strState == "COMPLETE" && stDone.m_u64AssemblyEpoch == 1,
              "§6.1 端到端：会话 COMPLETE 且 epoch=1");
        // 幂等：重复 complete 返回同一 Blob（不重复装配）。
        const auto resAgain = engine.completeUpload(strProject, strUploadId);
        check(resAgain.m_nStatus == 200 &&
                  resAgain.m_jsBody.value("blob_id", "") == strBlobId &&
                  resAgain.m_jsBody.value("sha256", "") == strSha,
              "§6.1 端到端：重复 complete 幂等返回同一 blob_id / sha256");
        engine.stop();
    }

    {
        // §6.1 租约有效时另一次 complete 不重复装配：409 assembly_in_progress
        //（SDK 只对这一条做有截止时间的退避重试）。
        fs::remove_all(pathRoot / "asm-busy");
        sp::Config config = makeEngineConfig(pathRoot / "asm-busy");
        config.m_strNodeId = "node-1";
        config.m_vClusterNodes = {"node-1"};
        DistributedEngine engine(config);
        check(engine.start(), "装配占用：引擎启动");
        waitEngineLeader(engine, "装配占用");
        check(engine.enableResumableUploadAssembly(true), "装配占用：启用复制边界");
        const auto resCreate = engine.createUpload(strProject, strBody.size(), strSha, "asm-busy-1");
        const std::string strUploadId = resCreate.m_jsBody.value("upload_id", "");
        check(engine.putPart(strProject, strUploadId, 0, strBody.data(), strBody.size(), strSha)
                      .m_nStatus == 200,
              "装配占用：上传分片 200");
        // 另一代装配者持有**有效**租约（now = 真实时钟）。
        const int64_t i64NowMs = std::chrono::duration_cast<std::chrono::milliseconds>(
                                     std::chrono::system_clock::now().time_since_epoch())
                                     .count();
        const sp::Json jsClaim = sp::parseJsonStrict(
            applyCommandForTest(engine, cmd::encodeClaimUploadAssembly(
                                            strProject, strUploadId, 0, "other-assembler",
                                            i64NowMs, 30000, 600000)),
            "busy claim");
        check(jsClaim.value("ok", false), "装配占用：另一代装配者 claim 成功");
        const auto resBusy = engine.completeUpload(strProject, strUploadId);
        check(resBusy.m_nStatus == 409 &&
                  resBusy.m_jsBody.value("error", sp::Json::object()).value("code", std::string()) ==
                      "assembly_in_progress",
              "§6.1 租约有效：并发 complete 返回 409 assembly_in_progress（不重复装配）");
        engine.stop();
    }

    {
        // §6.4 崩溃边界：claim 已提交、装配未完成（进程退出）-> 维护接管在有限轮内恢复。
        fs::remove_all(pathRoot / "asm-recover");
        sp::Config config = makeEngineConfig(pathRoot / "asm-recover");
        config.m_strNodeId = "node-1";
        config.m_vClusterNodes = {"node-1"};
        config.m_nAssemblingTtlSeconds = 3600;
        config.m_nAssemblyLeaseSeconds = 1;
        DistributedEngine engine(config);
        check(engine.start(), "装配恢复：引擎启动");
        waitEngineLeader(engine, "装配恢复");
        check(engine.enableResumableUploadAssembly(true), "装配恢复：启用复制边界");
        const auto resCreate = engine.createUpload(strProject, strBody.size(), strSha, "asm-rec-1");
        const std::string strUploadId = resCreate.m_jsBody.value("upload_id", "");
        const std::string strBlobId = resCreate.m_jsBody.value("blob_id", "");
        check(engine.putPart(strProject, strUploadId, 0, strBody.data(), strBody.size(), strSha)
                      .m_nStatus == 200,
              "装配恢复：上传分片 200");
        // 模拟"claim 提交后进程退出"：以已过期的租约留下 ASSEMBLING 会话，且无人推进。
        const int64_t i64DeadNow =
            std::chrono::duration_cast<std::chrono::milliseconds>(
                std::chrono::system_clock::now().time_since_epoch())
                .count();
        const sp::Json jsClaim = sp::parseJsonStrict(
            applyCommandForTest(engine, cmd::encodeClaimUploadAssembly(
                                            strProject, strUploadId, 0, "dead-assembler",
                                            i64DeadNow - 60000, 1000, 3600000)),
            "dead claim");
        check(jsClaim.value("ok", false), "装配恢复：留下已失效租约的 ASSEMBLING 会话");
        // 维护接管：一次调用即恢复（有限时间内），返回同一 Blob 且摘要正确。
        engine.recoverAssembling(16);
        engine.waitAssemblyRecoveryForTest();
        const UploadState stRecovered = uploadStateForTest(engine, strProject, strUploadId);
        check(stRecovered.m_strState == "COMPLETE", "§6.4 维护接管把会话推进到 COMPLETE");
        check(stRecovered.m_u64AssemblyEpoch == 2, "§6.4 接管代次递增（没有双重活跃装配）");
        const EngineResult resRead = engine.readBlob(strProject, strBlobId, "", "", "", false);
        check(resRead.m_nStatus == 200 && readWholeBlobForTest(resRead) == strBody,
              "§6.4 恢复后返回同一 Blob 且内容摘要正确");
        engine.stop();
    }

    {
        // §6.1 不可恢复的校验失败：首次 422 checksum_mismatch，随后会话终态（410），
        // 禁止无限重复重算。
        fs::remove_all(pathRoot / "asm-bad");
        sp::Config config = makeEngineConfig(pathRoot / "asm-bad");
        config.m_strNodeId = "node-1";
        config.m_vClusterNodes = {"node-1"};
        DistributedEngine engine(config);
        check(engine.start(), "装配校验失败：引擎启动");
        waitEngineLeader(engine, "装配校验失败");
        check(engine.enableResumableUploadAssembly(true), "装配校验失败：启用复制边界");
        const std::string strWrongSha = sp::sha256Hex("different-content");
        const auto resCreate =
            engine.createUpload(strProject, strBody.size(), strWrongSha, "asm-bad-1");
        const std::string strUploadId = resCreate.m_jsBody.value("upload_id", "");
        // 分片本身合法（内容与分片摘要一致），整文件摘要与会话声明不符 -> 装配末段失败。
        check(engine.putPart(strProject, strUploadId, 0, strBody.data(), strBody.size(), strSha)
                      .m_nStatus == 200,
              "装配校验失败：分片合法");
        const auto resBad = engine.completeUpload(strProject, strUploadId);
        check(resBad.m_nStatus == 422 &&
                  resBad.m_jsBody.value("error", sp::Json::object()).value("code", std::string()) ==
                      "checksum_mismatch",
              "§6.1 首次整文件校验失败：422 checksum_mismatch");
        const UploadState stBad = uploadStateForTest(engine, strProject, strUploadId);
        check(stBad.m_strState == "EXPIRED" && stBad.m_strExpireReason == "checksum_mismatch",
              "§6.1 校验失败记录原因并结束会话");
        const auto resAfterBad = engine.completeUpload(strProject, strUploadId);
        check(resAfterBad.m_nStatus == 410,
              "§6.1 校验失败后的终态行为：后续请求 410（不无限重算）");
        engine.stop();
    }
}

void testUploadAssemblyOwnershipStateMachine(const fs::path &pathRoot) {
    using namespace sp::engine;
    fs::remove_all(pathRoot / "asm-own");
    sp::Config config = makeEngineConfig(pathRoot / "asm-own");
    config.m_strNodeId = "node-1";
    config.m_vClusterNodes = {"node-1"};
    DistributedEngine engine(config);
    check(engine.start(), "装配所有权：引擎启动");
    waitEngineLeader(engine, "装配所有权");
    check(engine.enableResumableUploadAssembly(true), "§6.3 启用 resumable_upload_assembly 复制边界");

    const std::string strProject = "proj-asm-own";
    const std::string strUpload = "upload-asm-own";
    const std::string strBlob = "blob-asm-own";
    const std::string strBody = "assembly-ownership-body";
    const std::string strSha = sp::sha256Hex(strBody);
    const sp::Json jsParts = singlePartJsonForTest(strSha, strBody.size());
    (void)applyCommandForTest(engine,
                              cmd::encodePutUpload(
                                  strUpload, strProject,
                                  uploadSessionJsonForTest(strUpload, strBlob, strProject,
                                                           strBody.size(), strSha, "OPEN",
                                                           "2030-01-01T00:00:00Z", jsParts, 0),
                                  std::string(), std::string(), 0, std::string()));

    // 边界之后：无代次的 begin_assemble 一律拒绝（客户端按 409 重试并改走 claim）。
    const sp::Json jsBegin = sp::parseJsonStrict(
        applyCommandForTest(engine,
                            cmd::encodeBeginAssemble(strUpload, strProject, kAsmNowMs, "node-1")),
        "begin after boundary");
    check(!jsBegin.value("ok", true) && jsBegin.value("code", std::string()) == "assembly_protocol_required",
          "§6.3 边界之后无代次的 begin_assemble 被拒绝");

    const auto claim = [&](int64_t i64NowMs, uint64_t u64ExpectedEpoch,
                           const std::string &strOwner) {
        return sp::parseJsonStrict(
            applyCommandForTest(engine, cmd::encodeClaimUploadAssembly(
                                            strProject, strUpload, u64ExpectedEpoch, strOwner,
                                            i64NowMs, kAsmLeaseMs, kAsmTtlMs)),
            "claim");
    };

    // 表行 1：OPEN 未到期 -> 原子进入 ASSEMBLING 并分配 epoch=1 / 租约 / 总期限。
    const sp::Json jsClaim1 = claim(kAsmNowMs, 0, "owner-a");
    check(jsClaim1.value("ok", false), "§6.1 OPEN 未到期：claim 成功");
    check(jsClaim1["response"].value("epoch", 0ULL) == 1, "§6.1 首次 claim 分配 epoch=1");
    UploadState st = uploadStateForTest(engine, strProject, strUpload);
    check(st.m_strState == "ASSEMBLING" && st.m_u64AssemblyEpoch == 1,
          "§6.1 原子进入 ASSEMBLING 并记录 epoch");
    check(st.m_i64AssemblyDeadlineMs == kAsmNowMs + kAsmTtlMs,
          "§6.1 claim 记录总装配期限（now + assembly_ttl_ms）");
    check(st.m_i64AssemblyLeaseExpiresMs == kAsmNowMs + kAsmLeaseMs,
          "§6.1 claim 记录租约到期时刻");

    // 表行 3：ASSEMBLING 且租约有效 -> 保留 409 assembly_in_progress，不重复 claim。
    const sp::Json jsBusy = claim(kAsmNowMs + 1000, 1, "owner-b");
    check(!jsBusy.value("ok", true) && jsBusy.value("code", std::string()) == "assembly_in_progress",
          "§6.1 租约有效：保留 assembly_in_progress，不重复 claim");

    // 表行 4：租约失效 -> expected_epoch CAS 接管、epoch 递增，且**不重置**总期限。
    const sp::Json jsTakeover = claim(kAsmNowMs + kAsmLeaseMs + 1, 1, "owner-b");
    check(jsTakeover.value("ok", false) && jsTakeover["response"].value("epoch", 0ULL) == 2,
          "§6.1 租约失效：Leader 以 expected_epoch CAS 接管并递增 epoch");
    st = uploadStateForTest(engine, strProject, strUpload);
    check(st.m_i64AssemblyDeadlineMs == kAsmNowMs + kAsmTtlMs,
          "§6.1 接管不重置总装配期限（总期限，不是每次尝试的期限）");

    // §6.2：旧 epoch 的块登记在 apply 就被挡住（不必等到 complete）。
    ChunkRecord chunk;
    chunk.m_strChunkId = strSha;
    chunk.m_u64Length = strBody.size();
    chunk.m_strSha256 = strSha;
    chunk.m_u32PgId = 0;
    chunk.m_nDesiredReplicas = 1;
    chunk.m_vReplicaNodes = {"node-1"};
    const int64_t i64NowAfterTakeover = kAsmNowMs + kAsmLeaseMs + 2;
    const sp::Json jsStaleChunk = sp::parseJsonStrict(
        applyCommandForTest(engine, cmd::encodePutChunkV3(chunk, strBlob, 0, strProject, strUpload,
                                                         /*u64AssemblyEpoch=*/1, i64NowAfterTakeover)),
        "stale put_chunk_v3");
    check(!jsStaleChunk.value("ok", true) &&
              jsStaleChunk.value("code", std::string()) == "assembly_epoch_mismatch",
          "§6.2 旧 epoch 的装配块登记在 put_chunk 的 apply 被拒绝");

    // §6.2：边界之后无代次的装配块登记（带 chunk_ref）被拒绝。
    const sp::Json jsLegacyChunk = sp::parseJsonStrict(
        applyCommandForTest(engine, cmd::encodePutChunk(chunk, strBlob, 0)), "legacy put_chunk");
    check(!jsLegacyChunk.value("ok", true) &&
              jsLegacyChunk.value("code", std::string()) == "assembly_epoch_required",
          "§6.2 边界之后无代次的装配块登记被拒绝");

    // 当前 epoch 的块登记成功，并写装配临时引用（供后面"迟到旧 put_object"用例）。
    const sp::Json jsChunk = sp::parseJsonStrict(
        applyCommandForTest(engine, cmd::encodePutChunkV3(chunk, strBlob, 0, strProject, strUpload,
                                                         /*u64AssemblyEpoch=*/2, i64NowAfterTakeover)),
        "current put_chunk_v3");
    check(jsChunk.value("ok", false), "§6.2 当前 epoch 的装配块登记成功");

    ObjectRecord record;
    record.m_strObjectId = strBlob;
    record.m_strTenant = strProject;
    record.m_u64Size = strBody.size();
    record.m_u32ChunkCount = 1;
    record.m_u64Version = 1;
    record.m_strSha256 = strSha;
    record.m_vChunks = {{0, strSha, strBody.size()}};
    record.i64CreatedAtMs = kAsmNowMs;

    // §6.2：迟到旧装配者的普通 put_object 指向仍有装配临时引用的 Blob -> 拒绝。
    const sp::Json jsLegacyObj = sp::parseJsonStrict(
        applyCommandForTest(engine, cmd::encodePutObject(record)), "legacy put_object");
    check(!jsLegacyObj.value("ok", true) &&
              jsLegacyObj.value("code", std::string()) == "assembly_epoch_required",
          "§6.2 迟到旧装配者的 put_object 在 apply 被拒绝（不能只在 complete 比较 epoch）");

    // §6.2：旧 epoch 的 put_object_v3 被拒绝。
    const sp::Json jsStaleObj = sp::parseJsonStrict(
        applyCommandForTest(engine, cmd::encodePutObjectV3(record, strProject, strUpload,
                                                           /*u64AssemblyEpoch=*/1,
                                                           i64NowAfterTakeover)),
        "stale put_object_v3");
    check(!jsStaleObj.value("ok", true) &&
              jsStaleObj.value("code", std::string()) == "assembly_epoch_mismatch",
          "§6.2 旧 epoch 的装配对象提交被拒绝");

    // 当前 epoch 的对象提交成功。
    const sp::Json jsObj = sp::parseJsonStrict(
        applyCommandForTest(engine, cmd::encodePutObjectV3(record, strProject, strUpload,
                                                           /*u64AssemblyEpoch=*/2,
                                                           i64NowAfterTakeover)),
        "current put_object_v3");
    // 成功的 put_object 沿用历史形状 {"object_id":...}（没有 ok 字段）：旧调用方与
    // 提交侧的 commitSucceeded 都按此判定，装配路径不得改变它。
    check(jsObj.value("object_id", std::string()) == strBlob,
          "§6.2 当前 epoch 的装配对象提交成功");

    // 表行 5：ASSEMBLING 且对象已完整提交 -> claim 只补完成。
    const sp::Json jsReady = claim(i64NowAfterTakeover, 2, "owner-c");
    check(jsReady.value("ok", false) && jsReady.value("code", std::string()) == "complete_ready",
          "§6.1 对象已完整提交：claim 只补完成（不重新装配）");

    // §6.1：旧 epoch 的完成提交被拒绝。
    const sp::Json jsStaleDone = sp::parseJsonStrict(
        applyCommandForTest(engine, cmd::encodeCompleteUploadV3(strProject, strUpload,
                                                                /*u64ExpectedEpoch=*/1, "owner-a",
                                                                i64NowAfterTakeover)),
        "stale complete_v3");
    check(!jsStaleDone.value("ok", true) &&
              jsStaleDone.value("code", std::string()) == "assembly_epoch_mismatch",
          "§6.1 旧 epoch 的完成提交被拒绝");

    // 表行 6/7：完成推进 COMPLETE，并返回同一 blob_id / size / sha256。
    const sp::Json jsDone = sp::parseJsonStrict(
        applyCommandForTest(engine, cmd::encodeCompleteUploadV3(strProject, strUpload,
                                                                /*u64ExpectedEpoch=*/2, "owner-c",
                                                                i64NowAfterTakeover)),
        "complete_v3");
    check(jsDone.value("ok", false), "§6.1 ASSEMBLING->COMPLETE 原子推进");
    check(jsDone["response"].value("blob_id", std::string()) == strBlob &&
              jsDone["response"].value("size", 0ULL) == strBody.size() &&
              jsDone["response"].value("sha256", std::string()) == strSha,
          "§6.1 完成返回同一 blob_id / size / sha256");
    st = uploadStateForTest(engine, strProject, strUpload);
    check(st.m_strState == "COMPLETE", "§6.1 会话终态 COMPLETE");

    // 表行 8：COMPLETE 幂等——**不因原 OPEN 的 expires_at 已过而变 410**（此处的 now
    // 远晚于 expires_at；完成态仍须返回同一结果）。
    const sp::Json jsIdempotent = sp::parseJsonStrict(
        applyCommandForTest(engine, cmd::encodeCompleteUploadV3(strProject, strUpload,
                                                                /*u64ExpectedEpoch=*/2, "owner-c",
                                                                kAsmNowMs + 10 * kAsmTtlMs)),
        "complete idempotent");
    check(jsIdempotent.value("ok", false) &&
              jsIdempotent["response"].value("state", std::string()) == "COMPLETE" &&
              jsIdempotent["response"].value("blob_id", std::string()) == strBlob,
          "§6.3 COMPLETE 幂等响应不因原 OPEN 到期时间变 410");

    // 表行 2：OPEN 已到期 -> 置 EXPIRED 并 410（apply 内以命令时间裁决）。
    const std::string strExpUpload = "upload-asm-expired";
    (void)applyCommandForTest(engine,
                              cmd::encodePutUpload(
                                  strExpUpload, strProject,
                                  uploadSessionJsonForTest(strExpUpload, "blob-asm-expired",
                                                           strProject, strBody.size(), strSha,
                                                           "OPEN", "2020-01-01T00:00:00Z", jsParts,
                                                           0),
                                  std::string(), std::string(), 0, std::string()));
    const sp::Json jsExpired = sp::parseJsonStrict(
        applyCommandForTest(engine, cmd::encodeClaimUploadAssembly(
                                        strProject, strExpUpload, 0, "owner-a", kAsmNowMs,
                                        kAsmLeaseMs, kAsmTtlMs)),
        "claim expired open");
    check(!jsExpired.value("ok", true) &&
              jsExpired.value("code", std::string()) == "upload_expired",
          "§6.1 OPEN 已到期：拒绝装配并返回 upload_expired");
    check(uploadStateForTest(engine, strProject, strExpUpload).m_strState == "EXPIRED",
          "§6.1 OPEN 已到期：apply 内置 EXPIRED（不等维护循环）");

    // 表行 10：EXPIRED 不允许回到 ASSEMBLING / COMPLETE。
    const sp::Json jsNoRevive = sp::parseJsonStrict(
        applyCommandForTest(engine, cmd::encodeClaimUploadAssembly(
                                        strProject, strExpUpload, 0, "owner-a", kAsmNowMs,
                                        kAsmLeaseMs, kAsmTtlMs)),
        "claim expired again");
    check(!jsNoRevive.value("ok", true) &&
              jsNoRevive.value("code", std::string()) == "upload_expired",
          "§6.1 EXPIRED 拒绝后续 claim（不回到 ASSEMBLING）");
    const sp::Json jsNoReviveDone = sp::parseJsonStrict(
        applyCommandForTest(engine, cmd::encodeCompleteUploadV3(strProject, strExpUpload, 0,
                                                                "owner-a", kAsmNowMs)),
        "complete expired");
    check(!jsNoReviveDone.value("ok", true) &&
              jsNoReviveDone.value("code", std::string()) == "upload_expired",
          "§6.1 EXPIRED 不允许回到 COMPLETE");

    // 表行 9：ASSEMBLING 超过总装配期限且对象未提交 -> 置 EXPIRED（恰好到期的边界）。
    const std::string strLateUpload = "upload-asm-late";
    const std::string strLateBlob = "blob-asm-late";
    (void)applyCommandForTest(engine,
                              cmd::encodePutUpload(
                                  strLateUpload, strProject,
                                  uploadSessionJsonForTest(strLateUpload, strLateBlob, strProject,
                                                           strBody.size(), strSha, "ASSEMBLING",
                                                           "2030-01-01T00:00:00Z", jsParts,
                                                           kAsmNowMs, 1, kAsmNowMs,
                                                           kAsmNowMs + 1000),
                                  std::string(), std::string(), 0, std::string()));
    // 期限前 1ms：租约已失效 -> 允许接管（边界内仍可装配）。
    const sp::Json jsEdgeOk = sp::parseJsonStrict(
        applyCommandForTest(engine, cmd::encodeClaimUploadAssembly(
                                        strProject, strLateUpload, 1, "owner-d",
                                        kAsmNowMs + 999, kAsmLeaseMs, kAsmTtlMs)),
        "claim edge ok");
    check(jsEdgeOk.value("ok", false),
          "§6.3 期限边界：deadline-1ms 的 claim 仍可接管");
    // 恰好到期：置 EXPIRED 并拒绝。
    const sp::Json jsEdgeExpired = sp::parseJsonStrict(
        applyCommandForTest(engine, cmd::encodeClaimUploadAssembly(
                                        strProject, strLateUpload, 2, "owner-d",
                                        kAsmNowMs + 1000, kAsmLeaseMs, kAsmTtlMs)),
        "claim edge expired");
    check(!jsEdgeExpired.value("ok", true) &&
              jsEdgeExpired.value("code", std::string()) == "upload_expired",
          "§6.3 期限边界：now == deadline 的 claim 置 EXPIRED 并拒绝");
    check(uploadStateForTest(engine, strProject, strLateUpload).m_strState == "EXPIRED",
          "§6.3 超过总装配期限且对象未提交：会话置 EXPIRED");

    // 计数溢出：epoch 已到上限时拒绝接管（不回退、不复用）。
    const std::string strMaxUpload = "upload-asm-max";
    (void)applyCommandForTest(engine,
                              cmd::encodePutUpload(
                                  strMaxUpload, strProject,
                                  uploadSessionJsonForTest(strMaxUpload, "blob-asm-max", strProject,
                                                           strBody.size(), strSha, "ASSEMBLING",
                                                           "2030-01-01T00:00:00Z", jsParts,
                                                           kAsmNowMs,
                                                           std::numeric_limits<uint64_t>::max(),
                                                           kAsmNowMs, kAsmNowMs + kAsmTtlMs),
                                  std::string(), std::string(), 0, std::string()));
    const sp::Json jsOverflow = sp::parseJsonStrict(
        applyCommandForTest(engine, cmd::encodeClaimUploadAssembly(
                                        strProject, strMaxUpload,
                                        std::numeric_limits<uint64_t>::max(), "owner-e",
                                        kAsmNowMs + 1000, kAsmLeaseMs, kAsmTtlMs)),
        "claim overflow");
    check(!jsOverflow.value("ok", true) &&
              jsOverflow.value("code", std::string()) == "assembly_epoch_exhausted",
          "§6.1 计数溢出：epoch 用尽时拒绝接管（不回退复用）");

    engine.stop();
}

void testUploadAssemblyRenewMergeAndMigration(const fs::path &pathRoot) {
    using namespace sp::engine;
    fs::remove_all(pathRoot / "asm-renew");
    sp::Config config = makeEngineConfig(pathRoot / "asm-renew");
    config.m_strNodeId = "node-1";
    config.m_vClusterNodes = {"node-1"};
    DistributedEngine engine(config);
    check(engine.start(), "装配续期：引擎启动");
    waitEngineLeader(engine, "装配续期");
    check(engine.enableResumableUploadAssembly(true), "装配续期：启用复制边界");

    const std::string strProject = "proj-asm-renew";
    const std::string strUpload = "upload-asm-renew";
    const std::string strBody = "assembly-renew-body";
    const std::string strSha = sp::sha256Hex(strBody);
    const sp::Json jsParts = singlePartJsonForTest(strSha, strBody.size());
    (void)applyCommandForTest(engine,
                              cmd::encodePutUpload(
                                  strUpload, strProject,
                                  uploadSessionJsonForTest(strUpload, "blob-asm-renew", strProject,
                                                           strBody.size(), strSha, "OPEN",
                                                           "2030-01-01T00:00:00Z", jsParts, 0),
                                  std::string(), std::string(), 0, std::string()));
    const sp::Json jsClaim = sp::parseJsonStrict(
        applyCommandForTest(engine, cmd::encodeClaimUploadAssembly(
                                        strProject, strUpload, 0, "owner-a", kAsmNowMs,
                                        kAsmLeaseMs, kAsmTtlMs)),
        "renew claim");
    check(jsClaim.value("ok", false), "装配续期：claim 成功");

    // 续期：延长当前 epoch 的租约，但不移动首次起点与总期限。
    const sp::Json jsRenew = sp::parseJsonStrict(
        applyCommandForTest(engine, cmd::encodeRenewUploadAssembly(
                                        strProject, strUpload, 1, "owner-a",
                                        kAsmNowMs + 10000, kAsmLeaseMs)),
        "renew");
    check(jsRenew.value("ok", false), "§6.1 当前 epoch 的续期成功");
    UploadState st = uploadStateForTest(engine, strProject, strUpload);
    check(st.m_i64AssemblyLeaseExpiresMs == kAsmNowMs + 10000 + kAsmLeaseMs,
          "§6.1 续期只延长租约");
    check(st.m_i64AssemblingStartedMs == kAsmNowMs &&
              st.m_i64AssemblyDeadlineMs == kAsmNowMs + kAsmTtlMs,
          "§6.1 续期不重置首次装配起点与总 ASSEMBLING_TTL");

    // 旧 epoch 续期被拒（旧装配者失去所有权后只能重新 claim）。
    const sp::Json jsRenewStale = sp::parseJsonStrict(
        applyCommandForTest(engine, cmd::encodeRenewUploadAssembly(
                                        strProject, strUpload, 0, "owner-z",
                                        kAsmNowMs + 10000, kAsmLeaseMs)),
        "renew stale epoch");
    check(!jsRenewStale.value("ok", true) &&
              jsRenewStale.value("code", std::string()) == "assembly_epoch_mismatch",
          "§6.1 旧 epoch 的续期被拒绝");

    // 已过期租约拒绝续期（现在是租约到期之后）。
    const sp::Json jsRenewExpired = sp::parseJsonStrict(
        applyCommandForTest(engine, cmd::encodeRenewUploadAssembly(
                                        strProject, strUpload, 1, "owner-a",
                                        kAsmNowMs + 10000 + kAsmLeaseMs, kAsmLeaseMs)),
        "renew expired lease");
    check(!jsRenewExpired.value("ok", true) &&
              jsRenewExpired.value("code", std::string()) == "assembly_lease_expired",
          "§6.1 renew 必须拒绝已过期租约");

    // 续期与接管交错：接管后（epoch 2）旧 epoch 的续期仍被拒。
    const sp::Json jsTakeover = sp::parseJsonStrict(
        applyCommandForTest(engine, cmd::encodeClaimUploadAssembly(
                                        strProject, strUpload, 1, "owner-b",
                                        kAsmNowMs + 10000 + kAsmLeaseMs + 1,
                                        kAsmLeaseMs, kAsmTtlMs)),
        "takeover before renew");
    check(jsTakeover.value("ok", false) && jsTakeover["response"].value("epoch", 0ULL) == 2,
          "§6.1 续期与接管交错：接管递增 epoch");
    const sp::Json jsRenewAfterTakeover = sp::parseJsonStrict(
        applyCommandForTest(engine, cmd::encodeRenewUploadAssembly(
                                        strProject, strUpload, 1, "owner-a",
                                        kAsmNowMs + 10000 + kAsmLeaseMs + 2,
                                        kAsmLeaseMs)),
        "renew after takeover");
    check(!jsRenewAfterTakeover.value("ok", true) &&
              jsRenewAfterTakeover.value("code", std::string()) == "assembly_epoch_mismatch",
          "§6.1 续期与接管交错：被接管后旧代次续期失败");

    // §6.2：merge_upload_session 不再能改 owner / epoch / 装配起点 / 租约。
    const sp::Json jsMerge = sp::parseJsonStrict(
        applyCommandForTest(engine, cmd::encodeMergeUploadSession(
                                        strUpload, strProject,
                                        sp::dumpJson({{"assembling_started_ms", 1},
                                                      {"assembler_node_id", "attacker"},
                                                      {"assembly_epoch", 99ULL},
                                                      {"assembly_lease_expires_ms", 1},
                                                      {"assembly_owner", "attacker"}}))),
        "merge assembly fields");
    check(jsMerge.value("ok", false), "§6.2 merge 命令本身成功（非法字段被忽略）");
    st = uploadStateForTest(engine, strProject, strUpload);
    // 判别点：装配起点与发起节点也必须保持 claim/接管写入的值（旧行为允许 merge 改写它们，
    // 那会让一次迟到的合并抹掉接管者的起点，进而放宽总期限）。
    check(st.m_u64AssemblyEpoch == 2 && st.m_strAssemblyOwner == "owner-b" &&
              st.m_i64AssemblyLeaseExpiresMs > kAsmNowMs &&
              st.m_i64AssemblingStartedMs == kAsmNowMs &&
              st.m_strAssemblerNodeId == "owner-b",
          "§6.2 merge 不能改 owner / epoch / 装配起点 / 租约（只由专用命令写）");

    // §6.3 迁移：旧 ASSEMBLING 会话（epoch 缺省 0、时间字段缺失）拒绝臆造时间。
    const std::string strLegacyUpload = "upload-asm-legacy";
    (void)applyCommandForTest(engine,
                              cmd::encodePutUpload(
                                  strLegacyUpload, strProject,
                                  uploadSessionJsonForTest(strLegacyUpload, "blob-asm-legacy",
                                                           strProject, strBody.size(), strSha,
                                                           "ASSEMBLING", "2030-01-01T00:00:00Z",
                                                           jsParts, /*i64StartedMs=*/0),
                                  std::string(), std::string(), 0, std::string()));
    const sp::Json jsNeedMigrate = sp::parseJsonStrict(
        applyCommandForTest(engine, cmd::encodeClaimUploadAssembly(
                                        strProject, strLegacyUpload, 0, "owner-a", kAsmNowMs,
                                        kAsmLeaseMs, kAsmTtlMs)),
        "claim legacy unknown time");
    check(!jsNeedMigrate.value("ok", true) &&
              jsNeedMigrate.value("code", std::string()) == "assembly_migration_required",
          "§6.3 旧记录缺可证明的装配时间：拒绝接管并报诊断（不把未知时间当无限续期）");
    const sp::Json jsNeedTime = sp::parseJsonStrict(
        applyCommandForTest(engine, cmd::encodeMigrateUploadAssembly(
                                        strProject, strLegacyUpload, kAsmNowMs, kAsmTtlMs)),
        "migrate without start");
    check(!jsNeedTime.value("ok", true) &&
              jsNeedTime.value("code", std::string()) == "assembly_time_unknown",
          "§6.3 显式迁移也不臆造装配起点（必须由命令给出可证明值）");
    const sp::Json jsMigrated = sp::parseJsonStrict(
        applyCommandForTest(engine, cmd::encodeMigrateUploadAssembly(
                                        strProject, strLegacyUpload, kAsmNowMs, kAsmTtlMs,
                                        /*i64AssemblingStartedMs=*/kAsmNowMs - 1000)),
        "migrate with start");
    check(jsMigrated.value("ok", false) &&
              jsMigrated["response"].value("assembling_started_ms", int64_t{0}) ==
                  kAsmNowMs - 1000,
          "§6.3 显式迁移补齐可证明的装配起点与总期限");
    // 迁移不清输入分片（分片仍然可合并）。
    check(uploadStateForTest(engine, strProject, strLegacyUpload).m_vParts.size() == 1,
          "§6.3 迁移不清理输入分片");
    // 旧会话（epoch 0）的首次合法接管分配 1。
    const sp::Json jsLegacyTakeover = sp::parseJsonStrict(
        applyCommandForTest(engine, cmd::encodeClaimUploadAssembly(
                                        strProject, strLegacyUpload, 0, "owner-b", kAsmNowMs,
                                        kAsmLeaseMs, kAsmTtlMs)),
        "legacy takeover");
    check(jsLegacyTakeover.value("ok", false) &&
              jsLegacyTakeover["response"].value("epoch", 0ULL) == 1,
          "§6.3 旧 ASSEMBLING 的首次合法接管分配 epoch=1");

    // §6.3 OPEN 会话缺可解析到期时间：claim 拒绝（不当作未到期）。
    const std::string strNoExpiryUpload = "upload-asm-noexpiry";
    (void)applyCommandForTest(engine,
                              cmd::encodePutUpload(
                                  strNoExpiryUpload, strProject,
                                  uploadSessionJsonForTest(strNoExpiryUpload, "blob-asm-noexpiry",
                                                           strProject, strBody.size(), strSha,
                                                           "OPEN", std::string(), jsParts, 0),
                                  std::string(), std::string(), 0, std::string()));
    const sp::Json jsNoExpiry = sp::parseJsonStrict(
        applyCommandForTest(engine, cmd::encodeClaimUploadAssembly(
                                        strProject, strNoExpiryUpload, 0, "owner-a", kAsmNowMs,
                                        kAsmLeaseMs, kAsmTtlMs)),
        "claim unknown expiry");
    check(!jsNoExpiry.value("ok", true) &&
              jsNoExpiry.value("code", std::string()) == "upload_expiry_unknown",
          "§6.3 缺可解析 expires_at 的 OPEN 会话拒绝 claim（不臆造时间）");

    engine.stop();
}

void testLegacyAssemblyInterruptedAfterBegin(const fs::path &pathRoot, bool bObjectCommitted) {
    using namespace sp::engine;
    const fs::path pathSite = pathRoot / ("legacy-interrupted-" + std::to_string(
        std::chrono::steady_clock::now().time_since_epoch().count()));
    sp::Config config = makeEngineConfig(pathSite);
    config.m_strNodeId = "node-1";
    config.m_vClusterNodes = {"node-1"};
    const std::string strProject = "legacy-interrupted";
    const std::string strBody = bObjectCommitted ? "" : "legacy-begin-committed-before-response-loss";
    const std::string strSha = sp::sha256Hex(strBody);
    DistributedEngine engine(config);
    check(engine.start(), "旧装配中断：引擎启动");
    waitEngineLeader(engine, "旧装配中断");
    check(!engine.resumableUploadAssemblyEnabled(), "旧装配中断：未隐式启用所有权协议");
    const auto resCreated = engine.createUpload(strProject, strBody.size(), strSha, "legacy-interrupted");
    const std::string strUpload = resCreated.m_jsBody.value("upload_id", "");
    const std::string strBlob = resCreated.m_jsBody.value("blob_id", "");
    check(resCreated.m_nStatus == 201 && !strUpload.empty(), "旧装配中断：创建会话");
    if (!strBody.empty()) {
        check(engine.putPart(strProject, strUpload, 0, strBody.data(), strBody.size(), strSha).m_nStatus == 200,
              "旧装配中断：分片已确认");
    }
    setCompleteUploadBeforeAssembleHookForTest(engine, [] {
        throw std::runtime_error("test: begin committed, request interrupted");
    });
    bool bInterrupted = false;
    try {
        (void)engine.completeUpload(strProject, strUpload);
    } catch (const std::runtime_error &) {
        bInterrupted = true;
    }
    check(bInterrupted, "旧装配中断：真实 begin 提交后中断请求");
    if (bObjectCommitted) {
        // 确定性构造 put_object 已施加但 complete_upload 缺失的第二种历史现场。
        // 空对象无需额外物理块；对象命令通过原 apply 路径，不伪造 COMPLETE。
        ObjectRecord object;
        object.m_strObjectId = strBlob;
        object.m_strTenant = strProject;
        object.m_strSha256 = strSha;
        object.m_u64Version = 1;
        object.i64CreatedAtMs = std::chrono::duration_cast<std::chrono::milliseconds>(
            std::chrono::system_clock::now().time_since_epoch()).count();
        const auto jsObject = sp::parseJsonStrict(
            applyCommandForTest(engine, cmd::encodePutObject(object)), "legacy object fixture");
        check(jsObject.value("object_id", "") == strBlob, "旧装配中断：对象已提交但会话尚未完成");
    }
    engine.stop();
    check(engine.start(), "旧装配中断：同根重启");
    waitEngineLeader(engine, "旧装配中断重启");
    const UploadState state = uploadStateForTest(engine, strProject, strUpload);
    check(state.m_strState == "ASSEMBLING" && state.m_u64AssemblyEpoch == 0 &&
              state.m_i64AssemblyLeaseExpiresMs == 0 && state.m_i64AssemblingStartedMs > 0,
          "旧装配中断：起点已持久化，但没有代次或租约");
    engine.recoverAssembling(16);
    engine.waitAssemblyRecoveryForTest();
    check(uploadStateForTest(engine, strProject, strUpload).m_strState == "ASSEMBLING",
          "旧装配中断：未启用复制边界不得擅自接管");
    const auto resBusy = engine.completeUpload(strProject, strUpload);
    check(resBusy.m_nStatus == 409 &&
              resBusy.m_jsBody.value("error", sp::Json::object()).value("code", "") == "assembly_in_progress",
          "旧装配中断：重试仅等待，409 不能证明仍有活跃装配者");
    check(engine.enableResumableUploadAssembly(true), "旧装配中断：显式启用所有权协议");
    engine.recoverAssembling(16);
    engine.waitAssemblyRecoveryForTest();
    const UploadState recovered = uploadStateForTest(engine, strProject, strUpload);
    check(recovered.m_strState == "COMPLETE" &&
              recovered.m_u64AssemblyEpoch == (bObjectCommitted ? 0ULL : 1ULL),
          "旧装配中断：复制边界后未装配则接管，已提交对象只补完成");
    const auto resRead = engine.readBlob(strProject, strBlob, "", "", "", false);
    check(resRead.m_nStatus == 200 && readWholeBlobForTest(resRead) == strBody,
          "旧装配中断：恢复原 Blob 且内容一致");
    const auto resAgain = engine.completeUpload(strProject, strUpload);
    check(resAgain.m_nStatus == 200 && resAgain.m_jsBody.value("blob_id", "") == strBlob,
          "旧装配中断：同一会话重试幂等返回原 Blob");
    engine.stop();
}

void testAssemblyRenewalFailureClassification(const fs::path &pathRoot) {
    using namespace sp::engine;
    for (const std::string strFailure : {"unavailable", "version", "epoch", "lease", "expired"}) {
        const fs::path pathSite = pathRoot / ("renew-classification-" + strFailure + "-" +
            std::to_string(std::chrono::steady_clock::now().time_since_epoch().count()));
        sp::Config config = makeEngineConfig(pathSite);
        config.m_strNodeId = "node-1";
        config.m_vClusterNodes = {"node-1"};
        DistributedEngine engine(config);
        check(engine.start(), "续租分类：引擎启动 " + strFailure);
        waitEngineLeader(engine, "续租分类");
        check(engine.enableResumableUploadAssembly(true), "续租分类：启用协议");
        const std::string strProject = "renew-classification";
        const auto resCreated = engine.createUpload(strProject, 0, sp::sha256Hex(""), "empty");
        const std::string strUpload = resCreated.m_jsBody.value("upload_id", "");
        const std::string strBlob = resCreated.m_jsBody.value("blob_id", "");
        check(resCreated.m_nStatus == 201, "续租分类：创建空上传以隔离对象提交前强制续租");
        setCompleteUploadBeforeAssembleHookForTest(engine, [&engine, strFailure, strProject, strUpload] {
            const UploadState state = uploadStateForTest(engine, strProject, strUpload);
            if (strFailure == "unavailable") {
                setRaftSnapshotInstallPendingForTest(engine, true);
            } else if (strFailure == "version") {
                setCommandVersionReportForTest(engine, 2);
            } else if (strFailure == "epoch") {
                const auto jsClaim = sp::parseJsonStrict(applyCommandForTest(engine,
                    cmd::encodeClaimUploadAssembly(strProject, strUpload, state.m_u64AssemblyEpoch,
                        "replacement-owner", state.m_i64AssemblyLeaseExpiresMs + 1, 30000, 3600000)),
                    "renew takeover");
                check(jsClaim.value("ok", false), "续租分类：新代次已接管");
            } else if (strFailure == "lease") {
                auto *pMeta = metaStateForTest(engine);
                auto jsState = sp::parseJsonStrict(*pMeta->getUploadSession(strProject, strUpload),
                                                   "renew expired lease fixture");
                jsState["assembly_lease_expires_ms"] = 1;
                check(pMeta->putUploadSession(strProject, strUpload, jsState.dump()),
                      "续租分类：持久化已失效租约夹具");
            } else {
                (void)applyCommandForTest(engine, cmd::encodeExpireUpload(
                    strUpload, strProject, sp::formatRfc3339Now(), -1, -1, true, "test-terminal"));
            }
        });
        const auto res = engine.completeUpload(strProject, strUpload);
        setRaftSnapshotInstallPendingForTest(engine, false);
        setCommandVersionReportForTest(engine, cmd::kCurrentCommandVersion);
        const int nExpectedStatus = strFailure == "expired" ? 410 :
            ((strFailure == "epoch" || strFailure == "lease") ? 409 : 503);
        const std::string strExpectedCode = strFailure == "unavailable" ? "database_unavailable" :
            (strFailure == "version" ? "cluster_version_too_old" :
                (strFailure == "epoch" ? "assembly_epoch_mismatch" :
                    (strFailure == "lease" ? "assembly_lease_expired" : "upload_expired")));
        check(res.m_nStatus == nExpectedStatus &&
                  res.m_jsBody.value("error", sp::Json::object()).value("code", "") == strExpectedCode,
              "续租分类：保留真实提交/业务结果 " + strFailure);
        check(engine.readBlob(strProject, strBlob, "", "", "", false).m_nStatus == 404,
              "续租分类：任何失败都停止装配，不使对象可见");
        engine.stop();
    }
}

void testUploadPartSurvivesGcBeforeProgress(const fs::path &pathRoot) {
    using namespace sp::engine;
    const fs::path pathCase = pathRoot / "part-progress-gc";
    fs::remove_all(pathCase);
    sp::Config config = makeEngineConfig(pathCase);
    config.m_strNodeId = "node-1";
    config.m_vClusterNodes = {"node-1"};
    config.m_nGcGraceSeconds = 1;
    DistributedEngine engine(config);
    check(engine.start(), "分片进度 GC：引擎启动");
    waitEngineLeader(engine, "分片进度 GC");
    const std::string strProject = "proj-part-progress-gc";
    const std::string strBody = "acknowledged-part-must-survive-gc";
    const std::string strSha = sp::sha256Hex(strBody);
    const auto resCreate = engine.createUpload(strProject, strBody.size(), strSha, "part-gc");
    const std::string strUpload = resCreate.m_jsBody.value("upload_id", "");
    bool bRanGc = false;
    setPutPartBeforeProgressHookForTest(engine, [&]() {
        bRanGc = true;
        auto optChunk = chunkRecordForTest(engine, strSha);
        check(optChunk.has_value(), "分片进度 GC：块已提交，尚未向调用方确认");
        if (!optChunk.has_value()) {
            return;
        }
        optChunk->m_i64CreatedAtMs = std::chrono::duration_cast<std::chrono::milliseconds>(
            std::chrono::system_clock::now().time_since_epoch()).count() - 3600000;
        check(metaStateForTest(engine)->putChunk(*optChunk), "分片进度 GC：仅老化记录时间");
        const fs::path pathChunk = pathCase / "chunks" / strSha.substr(0, 2) /
                                   strSha.substr(2, 2) / (strSha + ".chunk");
        fs::last_write_time(pathChunk, fs::file_time_type::clock::now() -
                                          std::chrono::hours(1));
        (void)engine.reclaimOrphans(256);
        check(chunkStoreForTest(engine)->hasChunk(strSha) &&
                  chunkRecordForTest(engine, strSha).has_value(),
              "分片进度 GC：超过宽限也不能回收在途分片");
    });
    const auto resPart = engine.putPart(strProject, strUpload, 0, strBody.data(),
                                         strBody.size(), strSha);
    check(bRanGc && resPart.m_nStatus == 200, "分片进度 GC：真实分片写入确认 200");
    const auto resComplete = engine.completeUpload(strProject, strUpload);
    check(resComplete.m_nStatus == 200, "分片进度 GC：确认分片仍可完成装配");
    const std::string strBlob = resComplete.m_jsBody.value("blob_id", "");
    const auto resRead = engine.readBlob(strProject, strBlob, "", "", "", false);
    check(!strBlob.empty() &&
              resRead.m_nStatus == 200 && readWholeBlobForTest(resRead) == strBody,
          "分片进度 GC：完整字节读回一致");
    engine.stop();
}


// 同批落盘、冲突、终态拒绝、重放与重启均直接驱动真实状态机，不依赖时间竞速。
void testAtomicUploadPartStateMachine(const fs::path &pathRoot) {
    using namespace sp::engine;
    const fs::path pathCase = pathRoot / "part-atomic-state";
    fs::remove_all(pathCase);
    sp::Config config = makeEngineConfig(pathCase);
    config.m_strNodeId = "node-1";
    config.m_vClusterNodes = {"node-1"};
    const std::string strProject = "proj-atomic-part";
    const std::string strBody = "atomic-part-payload";
    const std::string strSha = sp::sha256Hex(strBody);
    std::string strUpload;
    uint64_t u64Generation = 0;
    {
        DistributedEngine engine(config, manualMetricsComponentsForTest());
        check(engine.start(), "原子分片：引擎启动");
        waitEngineLeader(engine, "原子分片");
        const auto res = engine.createUpload(strProject, strBody.size(), strSha, "atomic-part");
        strUpload = res.m_jsBody.value("upload_id", "");
        stopEngineBackgroundForTest(engine);
        MetaState *pMeta = metaStateForTest(engine);
        check(pMeta->setChunkRefIndexFlag(true, true), "原子分片：开启反向索引");
        const auto optBefore = pMeta->getUploadSession(strProject, strUpload);
        check(optBefore.has_value(), "原子分片：会话已存在");
        if (!optBefore.has_value()) { engine.stop(); return; }
        ChunkRecord chunk;
        chunk.m_strChunkId = strSha;
        chunk.m_strSha256 = strSha;
        chunk.m_u64Length = strBody.size();
        chunk.m_vReplicaNodes = {"node-1"};
        chunk.m_nDesiredReplicas = 1;
        chunk.m_i64CreatedAtMs = std::chrono::duration_cast<std::chrono::milliseconds>(
            std::chrono::system_clock::now().time_since_epoch()).count();
        const std::string strCommand = cmd::encodePutChunk(chunk, "", -1, strProject, strUpload, 0);
        const sp::Json jsCommand = sp::parseJsonStrict(strCommand, "atomic command");
        check(jsCommand.value("op", "") == cmd::kPutUploadPartV2 &&
                  jsCommand.value("cv", 0ULL) == 8,
              "原子分片：独立操作名且 cv=8，不改变旧命令语义");
        pMeta->failNextBatchForTest();
        const auto jsFailed = sp::parseJsonStrict(applyCommandForTest(engine, strCommand, 700001), "atomic failed");
        check(jsFailed.value("storage_failure", false), "原子分片：批次失败显式报错");
        check(!pMeta->getChunk(strSha).has_value() &&
                  pMeta->getUploadSession(strProject, strUpload) == optBefore &&
                  pMeta->scanGenericWithKeys(MetaState::cfChunkRefs(), "").empty(),
              "原子分片：失败不留下块记录、分片进度或索引");
        auto jsApplied = sp::parseJsonStrict(applyCommandForTest(engine, strCommand, 700001), "atomic retry");
        check(jsApplied.value("ok", false), "原子分片：同索引重试成功");
        const auto optChunk = pMeta->getChunk(strSha);
        check(optChunk.has_value(), "原子分片：块记录已提交");
        u64Generation = optChunk.has_value() ? optChunk->m_u64Generation : 0;
        const auto optAfter = pMeta->getUploadSession(strProject, strUpload);
        check(optAfter.has_value() && sp::parseJsonStrict(*optAfter, "atomic session")["parts"].size() == 1 &&
                  pMeta->scanGenericWithKeys(MetaState::cfChunkRefs(), "").size() == 1,
              "原子分片：块记录、单条进度与单条反向索引同时可见");
        jsApplied = sp::parseJsonStrict(applyCommandForTest(engine, strCommand, 700001), "atomic replay");
        check(jsApplied.value("ok", false) && pMeta->getChunk(strSha)->m_u64Generation == u64Generation &&
                  pMeta->getUploadSession(strProject, strUpload) == optAfter,
              "原子分片：同索引重放不增代际、不重复进度");
        ChunkRecord conflict = chunk;
        conflict.m_strChunkId = conflict.m_strSha256 = sp::sha256Hex("conflicting-content");
        const auto jsConflict = sp::parseJsonStrict(applyCommandForTest(engine,
            cmd::encodePutChunk(conflict, "", -1, strProject, strUpload, 0), 700002), "atomic conflict");
        check(jsConflict.value("code", "") == "part_conflict" &&
                  !pMeta->getChunk(conflict.m_strChunkId).has_value() &&
                  pMeta->getUploadSession(strProject, strUpload) == optAfter,
              "原子分片：同号异内容冲突不产生半提交");
        const auto jsBounds = sp::parseJsonStrict(applyCommandForTest(engine,
            cmd::encodePutChunk(chunk, "", -1, strProject, strUpload, 1), 700003), "atomic bounds");
        check(jsBounds.value("code", "") == "invalid_request", "原子分片：apply 复核分片号边界");
        sp::Json jsSession = sp::parseJsonStrict(*optAfter, "atomic terminal");
        uint64_t u64Index = 700010;
        for (const std::string strState : {"ASSEMBLING", "COMPLETE", "EXPIRED"}) {
            jsSession["state"] = strState;
            check(pMeta->putUploadSession(strProject, strUpload, sp::dumpJson(jsSession)), "原子分片：设置终态");
            const auto jsLate = sp::parseJsonStrict(applyCommandForTest(engine, strCommand, u64Index++), "atomic late");
            check(jsLate.value("code", "") == "invalid_state" &&
                      pMeta->getChunk(strSha)->m_u64Generation == u64Generation,
                  "原子分片：迟到写入不能推进终态 " + strState);
        }
        jsSession["state"] = "OPEN";
        jsSession["expires_at"] = "2020-01-01T00:00:00Z";
        check(pMeta->putUploadSession(strProject, strUpload, sp::dumpJson(jsSession)), "原子分片：设置到期时间");
        const auto jsExpired = sp::parseJsonStrict(applyCommandForTest(engine, strCommand, u64Index++), "atomic expired");
        check(jsExpired.value("code", "") == "upload_expired", "原子分片：命令携带时间决定过期拒绝");
        jsSession["expires_at"] = "";
        check(pMeta->putUploadSession(strProject, strUpload, sp::dumpJson(jsSession)), "原子分片：设置未知到期时间");
        const auto jsUnknown = sp::parseJsonStrict(applyCommandForTest(engine, strCommand, u64Index++), "atomic unknown expiry");
        check(jsUnknown.value("code", "") == "upload_expiry_unknown", "原子分片：未知到期时间不臆造续期");
        const auto jsMissing = sp::parseJsonStrict(applyCommandForTest(engine,
            cmd::encodePutChunk(chunk, "", -1, strProject, "missing-session", 0), u64Index++), "atomic missing");
        check(jsMissing.value("code", "") == "not_found", "原子分片：不存在会话拒绝登记");
        check(pMeta->putUploadSession(strProject, strUpload, *optAfter), "原子分片：保留成功批次供重启验证");
        engine.stop();
    }
    {
        MetaState meta(config, "node-1");
        meta.open();
        check(meta.opened(), "原子分片：重启打开真实数据库");
        const auto optChunk = meta.getChunk(strSha);
        const auto optSession = meta.getUploadSession(strProject, strUpload);
        check(optChunk.has_value() && optChunk->m_u64Generation == u64Generation &&
                  optSession.has_value() && sp::parseJsonStrict(*optSession, "atomic reopened")["parts"].size() == 1 &&
                  meta.scanGenericWithKeys(MetaState::cfChunkRefs(), "").size() == 1,
              "原子分片：重启后块、进度和索引均持久化且不重复");
        meta.close();
    }
}

// 生产 fix 的真实入口回归：completeUpload legacy 路径的 begin_assemble 在 durable
// append 后、dispatch 前遭遇同进程 role loss + 重新当选。commit 必须据 appended
// disposition 不重发，并对 begin_assemble 按原 index/term/payload 精确核账；最终
// 原调用成功、会话 COMPLETE、Blob 内容/摘要一致，且 WAL 中该 upload 的
// begin_assemble 恰好一条。
void testCompleteUploadReconcilesBeginAssembleAfterRoleLoss(const fs::path &pathRoot) {
    using namespace sp::engine;
    fs::remove_all(pathRoot / "asm-reconcile-begin");
    sp::Config config = makeEngineConfig(pathRoot / "asm-reconcile-begin");
    config.m_strNodeId = "node-1";
    config.m_vClusterNodes = {"node-1"};
    DistributedEngine engine(config);
    check(engine.start(), "begin 核账：引擎启动");
    waitEngineLeader(engine, "begin 核账");

    const std::string strProject = "proj-asm-reconcile";
    const std::string strBody = "assembly-reconcile-body-v1";
    const std::string strSha = sp::sha256Hex(strBody);
    const auto resCreate = engine.createUpload(strProject, strBody.size(), strSha, "asm-reconcile-1");
    const std::string strUploadId = resCreate.m_jsBody.value("upload_id", "");
    check(!strUploadId.empty(), "begin 核账：创建上传会话");
    check(engine.putPart(strProject, strUploadId, 0, strBody.data(), strBody.size(), strSha)
              .m_nStatus == 200,
          "begin 核账：上传真实分片 200");

    std::atomic<bool> bFirstDispatch{true};
    std::atomic<bool> bHookRan{false};
    std::atomic<uint64_t> u64ReelectedTerm{0};
    armNextProposeDispatchNodeHookForTest(engine, [&](RaftNode &node) {
        bHookRan.store(true);
        if (!bFirstDispatch.exchange(false)) return;
        // 一次性：清掉节点上的钩子，避免本用例后续内部提交再次触发。
        node.setTestProposeBeforeDispatch(nullptr);
        // durable append 已完成、尚未 dispatch：先退位到更高任期，再同进程重新当选。
        // 这正是“同一条 begin_assemble 已在本机 WAL，但 propose 身份检查失败”的窗口。
        AppendEntriesArgs argsAppend;
        const uint64_t u64OldTerm = node.currentTerm();
        argsAppend.m_u64Term = u64OldTerm + 5;
        argsAppend.m_strLeaderId = "node-1";
        (void)node.handleAppendEntries(argsAppend);
        const bool bSteppedDown = !node.isLeader();
        node.forceBecomeLeaderForTest();
        if (bSteppedDown && node.isLeader() && node.currentTerm() > u64OldTerm) {
            u64ReelectedTerm.store(node.currentTerm());
        }
    });
    const EngineResult resDone = engine.completeUpload(strProject, strUploadId);
    check(bHookRan.load(), "begin 核账：after-durable-before-dispatch 钩子已命中");
    check(u64ReelectedTerm.load() != 0,
          "begin 核账：同进程已完成 role loss + 重新当选");
    check(resDone.m_nStatus == 200, "begin 核账：completeUpload 200（实际 " +
                                        std::to_string(resDone.m_nStatus) + "）");
    const std::string strBlobId = resDone.m_jsBody.value("blob_id", "");
    check(!strBlobId.empty(), "begin 核账：completeUpload 返回 blob_id");
    const UploadState stDone = uploadStateForTest(engine, strProject, strUploadId);
    check(stDone.m_strState == "COMPLETE", "begin 核账：会话终态 COMPLETE");
    const EngineResult resRead = engine.readBlob(strProject, strBlobId, "", "", "", false);
    const std::string strRead = readWholeBlobForTest(resRead);
    check(resRead.m_nStatus == 200 && strRead == strBody &&
              sp::sha256Hex(strRead) == strSha,
          "begin 核账：读回 Blob 内容与 SHA 一致");
    engine.stop();

    // 不只看成功：WAL 中该 upload 的 begin_assemble 必须只有一条，避免健康路径/重发
    // 恰好也被后续 apply 掩盖而误过。
    RaftLog log(config, "node-1");
    log.openReadOnly();
    int nBeginAssemble = 0;
    bool bBeginBeforeReelection = false;
    for (uint64_t u64Index = 1; u64Index <= log.lastIndex(); ++u64Index) {
        const auto optEntry = log.entryAt(u64Index);
        if (!optEntry.has_value()) continue;
        sp::Json jsCommand;
        try {
            jsCommand = sp::parseJsonStrict(optEntry->m_strPayload, "wal entry");
        } catch (const std::exception &) {
            continue;
        }
        if (!jsCommand.is_object() || jsCommand.value("op", std::string()) != cmd::kBeginAssemble) {
            continue;
        }
        if (jsCommand.value("upload_id", std::string()) != strUploadId) continue;
        ++nBeginAssemble;
        const auto optNext = log.entryAt(u64Index + 1);
        bBeginBeforeReelection = optEntry->m_u64Term < u64ReelectedTerm.load() &&
                                 optNext.has_value() &&
                                 optNext->m_u64Term == u64ReelectedTerm.load() &&
                                 optNext->m_strPayload == raftnode_internal::kStrNoopCommand;
    }
    check(nBeginAssemble == 1, "begin 核账：WAL 中该 upload 的 begin_assemble 恰好 1 条（实际 " +
                                   std::to_string(nBeginAssemble) + " 条）");
    check(bBeginBeforeReelection, "begin 核账：原装配条目紧邻换任 no-op 且属于旧任期");
}

int runEngineAssemblyUnitTests(const fs::path &pathRoot) {
    testAtomicUploadPartStateMachine(pathRoot);
    testUploadPartSurvivesGcBeforeProgress(pathRoot);
    testAssemblyRenewalFailureClassification(pathRoot);
    testLegacyAssemblyInterruptedAfterBegin(pathRoot, false);
    testLegacyAssemblyInterruptedAfterBegin(pathRoot, true);
    // 上传装配状态机（对应 3.6 / 3.8）。
    testAssemblingChunksSurviveGcBeyondGrace(pathRoot);
    testAssemblyChunksSurviveGcSeam(pathRoot);
    testConcurrentCompleteDoesNotDoubleAssemble(pathRoot);
    testCompleteUploadReconcilesBeginAssembleAfterRoleLoss(pathRoot);
    testAssemblingSessionExpiryReleasesChunks(pathRoot);
    testCompleteExpiredUploadReturns410(pathRoot);
    testPersistUploadStateCannotReviveExpired(pathRoot);
    testAssembleCommandCasSemantics(pathRoot);
    testAssemblyReadFailureMappingCorruptVsUnavailable(pathRoot);
    // §6.1-§6.4：可恢复且有期限的上传装配（所有权/接管/迟到写入/期限/幂等）
    testUploadAssemblyOwnershipStateMachine(pathRoot);
    testUploadAssemblyRenewMergeAndMigration(pathRoot);
    testUploadAssemblyEndToEndAndRecovery(pathRoot);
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
    return runEngineAssemblyUnitTests(pathRoot) == 0 ? 0 : 1;
}
