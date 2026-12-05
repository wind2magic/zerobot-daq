// 跨节点块 GC v2：协议矩阵、回填、退役、迁移与能力开关（引擎单测，P0-6 按域拆分，纯机械搬移）。
// 测试函数体逐字未改；共享 fixture 见 tests/support/（offline_fixtures 依次包含
// support 与 fixtures）。
#include "support/engine_unit_offline_fixtures.h"
#include "support/engine_unit_entrypoints.h"

#include <algorithm>
#include <memory>


// D4 delete_chunks_v2 的坏输入与整批原子性：坏输入整命令 invalid_request（不部分执行）、
// 同代矛盾任务在落盘前检查（整批不写）、RocksDB 写失败用既有 storage_failure（不推进
// lastApplied）。
// 判别性：把矛盾检查挪到写之后的循环里，则"整批不写"的三处状态断言失败。
void testChunkGcV2DeleteBadInputAndAtomicity(const fs::path &pathRoot) {
    using namespace sp::engine;
    fs::remove_all(pathRoot / "gc-v2-del-bad");
    sp::Config config = makeEngineConfig(pathRoot / "gc-v2-del-bad");
    config.m_strNodeId = "node-1";
    config.m_vClusterNodes = {"node-1"};
    DistributedEngine engine(config, manualMetricsComponentsForTest());
    check(engine.start(), "D4 坏输入：引擎启动");
    MetaState *pMeta = metaStateForTest(engine);
    (void)applyCommandForTest(engine, cmd::encodeEnableChunkGcV2());
    const int64_t i64NowMs = 1780003800000;
    const std::string strA = sp::sha256Hex("gc-v2-bad-a");
    const std::string strDigestA = seedChunkRecordForGcTest(*pMeta, strA, {"node-1"});
    const auto bUntouched = [&]() {
        return pMeta->getChunk(strA).has_value() && !pMeta->getChunkGc(strA).has_value() &&
               !pMeta->getChunkGcPending(strA, 1).has_value() &&
               pMeta->chunkMaxGcGeneration(strA) == 0;
    };
    const auto expectInvalid = [&](const std::string &strCommand, const std::string &strWhat) {
        const sp::Json js = sp::parseJsonStrict(applyCommandForTest(engine, strCommand), strWhat);
        check(!js.value("ok", true) &&
                  js.value("code", std::string()) == "invalid_request",
              strWhat + "：invalid_request");
        check(bUntouched(), strWhat + "：整命令不写任何键");
    };

    std::string strCommand = cmd::encodeDeleteChunksV2({{strA, 1, strDigestA}}, i64NowMs);
    sp::Json jsNoItems = sp::parseJsonStrict(strCommand, "c");
    jsNoItems.erase("items");
    expectInvalid(sp::dumpJson(jsNoItems), "D4 坏输入：缺 items");
    sp::Json jsNoTime = sp::parseJsonStrict(strCommand, "c");
    jsNoTime.erase("deleted_at_ms");
    expectInvalid(sp::dumpJson(jsNoTime), "D4 坏输入：缺 deleted_at_ms");
    expectInvalid(cmd::encodeDeleteChunksV2({{strA, 1, strDigestA}}, -1),
                  "D4 坏输入：deleted_at_ms 为负");
    expectInvalid(cmd::encodeDeleteChunksV2({{strA, 1, strDigestA}, {strA, 1, strDigestA}},
                                            i64NowMs),
                  "D4 坏输入：chunk_id 重复");
    expectInvalid(cmd::encodeDeleteChunksV2({{strA, 0, strDigestA}}, i64NowMs),
                  "D4 坏输入：expected_generation=0");
    expectInvalid(cmd::encodeDeleteChunksV2({{strA, 1, "zz"}}, i64NowMs),
                  "D4 坏输入：expected_record_digest 非摘要");
    expectInvalid(sp::dumpJson({{"op", cmd::kDeleteChunksV2},
                                {"cv", 3},
                                {"items", sp::Json::array({1})},
                                {"deleted_at_ms", i64NowMs}}),
                  "D4 坏输入：items 元素不是对象");

    // 同代矛盾任务：整批不写（含同批里那个完全合法的项）。
    const std::string strE = sp::sha256Hex("gc-v2-confl-e");
    const std::string strF = sp::sha256Hex("gc-v2-confl-f");
    const std::string strDigestE = seedChunkRecordForGcTest(*pMeta, strE, {"node-1"});
    const std::string strDigestF = seedChunkRecordForGcTest(*pMeta, strF, {"node-1"});
    ChunkGcTask otherTask;
    otherTask.m_strChunkId = strE;
    otherTask.m_u64Generation = 1;
    otherTask.m_vReplicaNodes = {"node-9"};  // 与删除时 committed 的副本集合不同
    otherTask.m_i64DeletedAtMs = 1;
    const std::string strOtherTask = encodeChunkGcTaskValue(otherTask);
    check(pMeta->putGeneric(MetaState::cfChunks(), keyChunkGcPending(strE, 1), strOtherTask),
          "D4 矛盾：预置一条同代但内容不同的任务");
    const sp::Json jsConflict = sp::parseJsonStrict(
        applyCommandForTest(engine,
                            cmd::encodeDeleteChunksV2(
                                {{strE, 1, strDigestE}, {strF, 1, strDigestF}}, i64NowMs)),
        "delete-v2-conflict");
    check(!jsConflict.value("ok", true) &&
              jsConflict.value("code", std::string()) == "pending_conflict",
          "D4 矛盾：同代矛盾任务 -> pending_conflict");
    check(pMeta->getChunk(strE).has_value() && pMeta->getChunk(strF).has_value(),
          "D4 矛盾：整批不写（含同批合法项，记录都还在）");
    check(!pMeta->getChunkGc(strE).has_value() && !pMeta->getChunkGc(strF).has_value(),
          "D4 矛盾：整批不写（没有留下墓碑）");
    check(pMeta->getChunkGcPending(strE, 1).value_or("") == strOtherTask &&
              !pMeta->getChunkGcPending(strF, 1).has_value(),
          "D4 矛盾：已有任务原样保留、合法项也没写任务");

    // RocksDB 写失败：storage_failure（不推进 lastApplied），状态不变。
    const std::string strG = sp::sha256Hex("gc-v2-storage-g");
    const std::string strDigestG = seedChunkRecordForGcTest(*pMeta, strG, {"node-1"});
    pMeta->failNextBatchForTest();
    const sp::Json jsFail = sp::parseJsonStrict(
        applyCommandForTest(
            engine, cmd::encodeDeleteChunksV2({{strG, 1, strDigestG}}, i64NowMs)),
        "delete-v2-storage");
    check(!jsFail.value("ok", true) && jsFail.value("storage_failure", false),
          "D4 落盘失败：结果带 storage_failure（apply 不得推进 lastApplied）");
    check(pMeta->getChunk(strG).has_value() && !pMeta->getChunkGc(strG).has_value() &&
              !pMeta->getChunkGcPending(strG, 1).has_value(),
          "D4 落盘失败：整批未生效（记录/墓碑/任务都不变）");
    engine.stop();
}

// D4 backfill_chunk_gc_pending：逐项**完整值** CAS（原始字节相等）、相同任务幂等、
// 墓碑变化 skipped、同代矛盾 pending_conflict 且不清墓碑、保留原 deleted_at_ms（旧单块
// 删除可为 0）、旧代/缺字段只留未迁移告警（不推断构造可删除任务）。
// 判别性：把 CAS 换成"四字段投影相等"，则"字节不同但语义相同 -> skipped"的断言失败；
// 若回填用当前时钟重写 deleted_at_ms，"保留 0/原值"的断言失败。
void testChunkGcV2BackfillMatrix(const fs::path &pathRoot) {
    using namespace sp::engine;
    fs::remove_all(pathRoot / "gc-v2-bf");
    sp::Config config = makeEngineConfig(pathRoot / "gc-v2-bf");
    config.m_strNodeId = "node-1";
    config.m_vClusterNodes = {"node-1"};
    DistributedEngine engine(config, manualMetricsComponentsForTest());
    check(engine.start(), "D4 回填：引擎启动");
    MetaState *pMeta = metaStateForTest(engine);
    (void)applyCommandForTest(engine, cmd::encodeEnableChunkGcV2());
    const auto applyBackfill = [&](const std::vector<std::pair<std::string, std::string>> &vItems,
                                   const std::string &strWhat) {
        return sp::parseJsonStrict(
            applyCommandForTest(engine, cmd::encodeBackfillChunkGcPending(vItems)), strWhat);
    };
    const std::string strA = sp::sha256Hex("gc-v2-bf-a");
    // 墓碑按"非 canonical 顺序"写：完整值 CAS 比的是原始字节，不是四字段投影。
    const std::string strTombA = "{\"generation\":1,\"chunk_id\":\"" + strA +
                                 "\",\"replica_nodes\":[\"node-b\",\"node-a\"],"
                                 "\"deleted_at_ms\":0}";
    check(pMeta->putChunkGc(strA, strTombA), "D4 回填：写入存量墓碑（键序无序、副本乱序）");
    const sp::Json jsOk = applyBackfill({{strA, strTombA}}, "backfill-ok");
    check(jsOk.value("ok", false) && jsOk["response"]["applied"].size() == 1 &&
              jsOk["response"]["applied"][0].value("chunk_id", std::string()) == strA,
          "D4 回填：完整值 CAS 命中 -> applied（身份列表）");
    const std::string strPendingA =
        "{\"chunk_id\":\"" + strA +
        "\",\"deleted_at_ms\":0,\"generation\":1,\"replica_nodes\":[\"node-a\","
        "\"node-b\"],\"schema\":1}";
    check(pMeta->getChunkGcPending(strA, 1).value_or("") == strPendingA,
          "D4 回填：任务 = canonical JSON（副本排序去重、deleted_at_ms=0 原样保留）");
    check(!pMeta->getChunkGc(strA).has_value(), "D4 回填：任务与清墓碑同一批完成");
    check(pMeta->chunkMaxGcGeneration(strA) == 0,
          "D4 回填：不推进 max_gc（推进点仍是元数据实际删除）");
    const sp::Json jsAgain = applyBackfill({{strA, strTombA}}, "backfill-again");
    check(jsAgain.value("ok", false) && jsAgain["response"]["applied"].empty() &&
              jsAgain["response"]["skipped"][0].value("reason", std::string()) ==
                  "tombstone_missing",
          "D4 回填：重复回填幂等（墓碑已清 -> skipped tombstone_missing）");

    // 墓碑变化 -> skipped，不写任务、不清墓碑。
    const std::string strB = sp::sha256Hex("gc-v2-bf-b");
    const std::string strTombB = expectedTombstoneForTest(strB, 1, {"node-1"}, 5);
    check(pMeta->putChunkGc(strB, strTombB), "D4 回填：写入墓碑 B");
    const sp::Json jsChanged =
        applyBackfill({{strB, expectedTombstoneForTest(strB, 1, {"node-1"}, 6)}}, "backfill-chg");
    check(jsChanged.value("ok", false) && jsChanged["response"]["applied"].empty() &&
              jsChanged["response"]["skipped"][0].value("reason", std::string()) ==
                  "tombstone_changed",
          "D4 回填：墓碑变化 -> skipped tombstone_changed");
    check(pMeta->getChunkGc(strB).value_or("") == strTombB &&
              !pMeta->getChunkGcPending(strB, 1).has_value(),
          "D4 回填：墓碑变化时不清墓碑、不写任务");

    // 旧墓碑（generation=0）/缺字段：只留未迁移告警，不推断可删除任务。
    const std::string strC = sp::sha256Hex("gc-v2-bf-c");
    const std::string strTombC = "{\"chunk_id\":\"" + strC +
                                 "\",\"generation\":0,\"replica_nodes\":[\"node-1\"],"
                                 "\"deleted_at_ms\":0}";
    check(pMeta->putChunkGc(strC, strTombC), "D4 回填：写入旧代际墓碑（generation=0）");
    const std::string strD = sp::sha256Hex("gc-v2-bf-d");
    const std::string strTombD = "{\"chunk_id\":\"" + strD + "\",\"generation\":1}";
    check(pMeta->putChunkGc(strD, strTombD), "D4 回填：写入缺副本集合的墓碑");
    const sp::Json jsOld = applyBackfill({{strC, strTombC}, {strD, strTombD}}, "backfill-old");
    check(jsOld.value("ok", false) && jsOld["response"]["applied"].empty() &&
              jsOld["response"]["skipped"].size() == 2 &&
              jsOld["response"]["skipped"][0].value("reason", std::string()) ==
                  "unmigrated_tombstone" &&
              jsOld["response"]["skipped"][1].value("reason", std::string()) ==
                  "unmigrated_tombstone",
          "D4 回填：旧代/缺字段 -> skipped unmigrated_tombstone（未迁移告警）");
    check(pMeta->getChunkGc(strC).value_or("") == strTombC &&
              pMeta->getChunkGc(strD).value_or("") == strTombD,
          "D4 回填：未迁移墓碑保留（不得据旧墓碑推断删除范围）");
    check(!pMeta->getChunkGcPending(strC, 1).has_value() &&
              !pMeta->getChunkGcPending(strD, 1).has_value(),
          "D4 回填：未迁移墓碑不产生任务");
    // 同值幂等：任务已在（例如 delete_chunks_v2 刚写过同一代）-> skipped already_pending，
    // 且**不动墓碑**（旧 GC 路径仍把它当授权凭据）。
    const std::string strE = sp::sha256Hex("gc-v2-bf-e");
    const std::string strTombE = expectedTombstoneForTest(strE, 1, {"node-1"}, 7);
    check(pMeta->putChunkGc(strE, strTombE), "D4 回填：写入墓碑 E");
    ChunkGcTask taskE;
    taskE.m_strChunkId = strE;
    taskE.m_u64Generation = 1;
    taskE.m_vReplicaNodes = {"node-1"};
    taskE.m_i64DeletedAtMs = 7;
    const std::string strPendingE = encodeChunkGcTaskValue(taskE);
    check(pMeta->putGeneric(MetaState::cfChunks(), keyChunkGcPending(strE, 1), strPendingE),
          "D4 回填：预置同值任务 E");
    const sp::Json jsSame = applyBackfill({{strE, strTombE}}, "backfill-same");
    check(jsSame.value("ok", false) && jsSame["response"]["applied"].empty() &&
              jsSame["response"]["skipped"][0].value("reason", std::string()) ==
                  "already_pending",
          "D4 回填：相同任务幂等（skipped already_pending）");
    check(pMeta->getChunkGc(strE).value_or("") == strTombE &&
              pMeta->getChunkGcPending(strE, 1).value_or("") == strPendingE,
          "D4 回填：相同任务幂等时任务与墓碑都不变");

    // 同代矛盾：整批不写（含同批里的合法项），且不清任何墓碑。
    const std::string strF = sp::sha256Hex("gc-v2-bf-f");
    const std::string strTombF = expectedTombstoneForTest(strF, 1, {"node-1"}, 8);
    check(pMeta->putChunkGc(strF, strTombF), "D4 回填：写入墓碑 F");
    ChunkGcTask otherTask;
    otherTask.m_strChunkId = strF;
    otherTask.m_u64Generation = 1;
    otherTask.m_vReplicaNodes = {"node-9"};
    otherTask.m_i64DeletedAtMs = 8;
    const std::string strOtherTask = encodeChunkGcTaskValue(otherTask);
    check(pMeta->putGeneric(MetaState::cfChunks(), keyChunkGcPending(strF, 1), strOtherTask),
          "D4 回填：预置同代矛盾任务 F");
    const std::string strG = sp::sha256Hex("gc-v2-bf-g");
    const std::string strTombG = expectedTombstoneForTest(strG, 1, {"node-1"}, 9);
    check(pMeta->putChunkGc(strG, strTombG), "D4 回填：写入墓碑 G");
    const sp::Json jsConflict = applyBackfill({{strG, strTombG}, {strF, strTombF}},
                                              "backfill-conflict");
    check(!jsConflict.value("ok", true) &&
              jsConflict.value("code", std::string()) == "pending_conflict",
          "D4 回填：同代矛盾任务 -> pending_conflict");
    check(pMeta->getChunkGc(strG).value_or("") == strTombG &&
              !pMeta->getChunkGcPending(strG, 1).has_value(),
          "D4 回填：矛盾时整批不写（合法项 G 的墓碑也没清、任务也没写）");
    check(pMeta->getChunkGc(strF).value_or("") == strTombF &&
              pMeta->getChunkGcPending(strF, 1).value_or("") == strOtherTask,
          "D4 回填：矛盾任务不清墓碑、不覆盖副本集合");

    // 非零 deleted_at_ms 原样保留（不凭回填时钟重新定龄）。
    const std::string strH = sp::sha256Hex("gc-v2-bf-h");
    const std::string strTombH = expectedTombstoneForTest(strH, 2, {"node-2", "node-1"},
                                                          1780003900123);
    check(pMeta->putChunkGc(strH, strTombH), "D4 回填：写入非零 deleted_at_ms 的墓碑");
    const sp::Json jsH = applyBackfill({{strH, strTombH}}, "backfill-nonzero");
    check(jsH.value("ok", false) && jsH["response"]["applied"].size() == 1,
          "D4 回填：非零 deleted_at_ms 的墓碑回填 applied");
    const auto optTaskH = decodeChunkGcTaskValue(pMeta->getChunkGcPending(strH, 2).value_or(""));
    check(optTaskH.has_value() && optTaskH->m_i64DeletedAtMs == 1780003900123 &&
              optTaskH->m_vReplicaNodes == std::vector<std::string>({"node-1", "node-2"}),
          "D4 回填：保留原 deleted_at_ms 并规范化副本集合");
    engine.stop();
}

// D4 complete_chunk_gc_pending：完整任务值 CAS（含 task_digest 自洽校验）、不存在视为已
// 完成、不同值 stale_task；仅当任务与当前墓碑的**四字段完整投影**一致且无未知字段才同批
// 清墓碑——schema 不参与比较，不比较两种格式的原始 JSON 字节。
// 判别性：把墓碑清理判据换成"原始 JSON 字节相等"，则 schema 不同/副本乱序两个用例的
// 墓碑清不掉（断言失败）；把判据换成"只比 chunk_id/generation"，未知字段用例会误清墓碑。
void testChunkGcV2CompleteMatrix(const fs::path &pathRoot) {
    using namespace sp::engine;
    fs::remove_all(pathRoot / "gc-v2-done");
    sp::Config config = makeEngineConfig(pathRoot / "gc-v2-done");
    config.m_strNodeId = "node-1";
    config.m_vClusterNodes = {"node-1"};
    DistributedEngine engine(config, manualMetricsComponentsForTest());
    check(engine.start(), "D4 完成：引擎启动");
    MetaState *pMeta = metaStateForTest(engine);
    (void)applyCommandForTest(engine, cmd::encodeEnableChunkGcV2());
    const int64_t i64NowMs = 1780004000000;
    const auto applyComplete = [&](const std::string &strChunkId, uint64_t u64Generation,
                                   const std::string &strExpected,
                                   const std::string &strWhat) {
        return sp::parseJsonStrict(
            applyCommandForTest(
                engine, cmd::encodeCompleteChunkGcPending(strChunkId, u64Generation,
                                                          strExpected,
                                                          chunkGcTaskDigest(strExpected))),
            strWhat);
    };
    const auto deleteChunksV2 = [&](const std::string &strChunkId,
                                    const std::vector<std::string> &vNodes) {
        const std::string strDigest = seedChunkRecordForGcTest(*pMeta, strChunkId, vNodes);
        return sp::parseJsonStrict(
            applyCommandForTest(engine,
                                cmd::encodeDeleteChunksV2({{strChunkId, 1, strDigest}},
                                                          i64NowMs)),
            "delete");
    };

    // ① 四字段一致：清任务 + 清墓碑（两键同批）。
    const std::string strA = sp::sha256Hex("gc-v2-done-a");
    check(deleteChunksV2(strA, {"node-b", "node-a"})
              ["response"]["applied"].size() == 1,
          "D4 完成：前置删除写墓碑+任务");
    const std::string strPendingA = pMeta->getChunkGcPending(strA, 1).value_or("");
    check(!strPendingA.empty() && pMeta->getChunkGc(strA).has_value(),
          "D4 完成：墓碑与任务同时存在");
    const sp::Json jsDone = applyComplete(strA, 1, strPendingA, "complete-ok");
    check(jsDone.value("ok", false) && jsDone["response"].value("completed", false) &&
              !jsDone["response"].value("already_completed", true) &&
              jsDone["response"].value("tombstone_deleted", false),
          "D4 完成：完整任务 CAS 命中 -> completed，且同批清墓碑");
    check(!pMeta->getChunkGcPending(strA, 1).has_value() &&
              !pMeta->getChunkGc(strA).has_value(),
          "D4 完成：任务与墓碑都已删除");
    const sp::Json jsDoneAgain = applyComplete(strA, 1, strPendingA, "complete-again");
    check(jsDoneAgain.value("ok", false) &&
              jsDoneAgain["response"].value("already_completed", false) &&
              !jsDoneAgain["response"].value("tombstone_deleted", true),
          "D4 完成：任务不存在视为已完成（幂等、不误清墓碑）");

    // ② 完整值不同 -> stale_task，任务与墓碑都保留。
    const std::string strB = sp::sha256Hex("gc-v2-done-b");
    check(deleteChunksV2(strB, {"node-1"})["response"]["applied"].size() == 1,
          "D4 完成：B 前置删除");
    ChunkGcTask staleTask;
    staleTask.m_strChunkId = strB;
    staleTask.m_u64Generation = 1;
    staleTask.m_vReplicaNodes = {"node-1"};
    staleTask.m_i64DeletedAtMs = i64NowMs - 1;  // 与真实任务只差时刻
    const sp::Json jsStale =
        applyComplete(strB, 1, encodeChunkGcTaskValue(staleTask), "complete-stale");
    check(!jsStale.value("ok", true) &&
              jsStale.value("code", std::string()) == "stale_task",
          "D4 完成：完整值不同 -> stale_task");
    check(pMeta->getChunkGcPending(strB, 1).has_value() && pMeta->getChunkGc(strB).has_value(),
          "D4 完成：stale_task 时任务与墓碑都保留");

    // ③ 摘要不自洽 -> invalid_request（不能拿对不上的摘要做 CAS）。
    const std::string strDigestBad = sp::dumpJson(
        {{"op", cmd::kCompleteChunkGcPending},
         {"cv", 3},
         {"chunk_id", strB},
         {"generation", 1},
         {"expected_task_json", pMeta->getChunkGcPending(strB, 1).value_or("")},
         {"task_digest", sp::sha256Hex("other")}});
    const sp::Json jsBadDigest =
        sp::parseJsonStrict(applyCommandForTest(engine, strDigestBad), "complete-baddigest");
    check(!jsBadDigest.value("ok", true) &&
              jsBadDigest.value("code", std::string()) == "invalid_request",
          "D4 完成：task_digest 与预期值不匹配 -> invalid_request");
    check(pMeta->getChunkGcPending(strB, 1).has_value(),
          "D4 完成：摘要不自洽时不删任务");
    // ④ 墓碑含 schema、四字段相同：必须清（schema 不参与投影比较）。
    const std::string strC = sp::sha256Hex("gc-v2-done-c");
    check(deleteChunksV2(strC, {"node-1"})["response"]["applied"].size() == 1,
          "D4 完成：C 前置删除");
    const std::string strPendingC = pMeta->getChunkGcPending(strC, 1).value_or("");
    check(pMeta->putChunkGc(
              strC, "{\"schema\":1,\"chunk_id\":\"" + strC +
                        "\",\"deleted_at_ms\":" + std::to_string(i64NowMs) +
                        ",\"generation\":1,\"replica_nodes\":[\"node-1\"]}"),
          "D4 完成：把 C 的墓碑换成含 schema 的等价投影");
    const sp::Json jsSchema = applyComplete(strC, 1, strPendingC, "complete-schema");
    check(jsSchema.value("ok", false) &&
              jsSchema["response"].value("tombstone_deleted", false),
          "D4 完成：墓碑多一个 schema 但四字段相同 -> 清墓碑");

    // ⑤ 墓碑副本集合乱序/重复：规范化后相同 -> 清墓碑。
    const std::string strD = sp::sha256Hex("gc-v2-done-d");
    check(deleteChunksV2(strD, {"node-a", "node-b"})["response"]["applied"].size() == 1,
          "D4 完成：D 前置删除");
    const std::string strPendingD = pMeta->getChunkGcPending(strD, 1).value_or("");
    check(pMeta->putChunkGc(
              strD, "{\"chunk_id\":\"" + strD +
                        "\",\"generation\":1,\"replica_nodes\":[\"node-b\",\"node-a\","
                        "\"node-b\"],\"deleted_at_ms\":" + std::to_string(i64NowMs) + "}"),
          "D4 完成：把 D 的墓碑副本集合改成乱序+重复");
    const sp::Json jsOrder = applyComplete(strD, 1, strPendingD, "complete-order");
    check(jsOrder.value("ok", false) && jsOrder["response"].value("tombstone_deleted", false),
          "D4 完成：副本集合规范化后相同 -> 清墓碑");

    // ⑥ 墓碑有未知字段：四字段虽同，也必须保留墓碑（只删任务）。
    const std::string strE = sp::sha256Hex("gc-v2-done-e");
    check(deleteChunksV2(strE, {"node-1"})["response"]["applied"].size() == 1,
          "D4 完成：E 前置删除");
    const std::string strPendingE = pMeta->getChunkGcPending(strE, 1).value_or("");
    check(pMeta->putChunkGc(
              strE, "{\"chunk_id\":\"" + strE +
                        "\",\"generation\":1,\"replica_nodes\":[\"node-1\"],"
                        "\"deleted_at_ms\":" + std::to_string(i64NowMs) +
                        ",\"future_field\":\"x\"}"),
          "D4 完成：给 E 的墓碑加未知字段");
    const sp::Json jsUnknown = applyComplete(strE, 1, strPendingE, "complete-unknown");
    check(jsUnknown.value("ok", false) &&
              !jsUnknown["response"].value("tombstone_deleted", true),
          "D4 完成：墓碑有未知字段 -> 不清墓碑");
    check(!pMeta->getChunkGcPending(strE, 1).has_value() && pMeta->getChunkGc(strE).has_value(),
          "D4 完成：未知字段时仍完成任务、保留墓碑");

    // ⑦ 同块 g1/g2：迟到的 g1 完成只能命中 g1，保护 g2 的任务与墓碑。
    const std::string strH = sp::sha256Hex("gc-v2-done-h");
    check(deleteChunksV2(strH, {"node-1"})["response"]["applied"].size() == 1,
          "D4 完成：H 的 g1 删除");
    const std::string strPendingH1 = pMeta->getChunkGcPending(strH, 1).value_or("");
    check(seedChunkRecordForGcTest(*pMeta, strH, {"node-1", "node-2"}) != std::string(),
          "D4 完成：H 复活为 g2");
    const std::string strDigestH2 = pMeta->chunkRecordValueDigest(strH).value_or("");
    check(!strDigestH2.empty(), "D4 完成：H 的 g2 记录摘要");
    const sp::Json jsH2 = sp::parseJsonStrict(
        applyCommandForTest(
            engine, cmd::encodeDeleteChunksV2({{strH, 2, strDigestH2}}, i64NowMs + 1)),
        "delete-h2");
    check(jsH2.value("ok", false) && jsH2["response"]["applied"].size() == 1,
          "D4 完成：H 的 g2 删除（两代任务共存）");
    const std::string strPendingH2 = pMeta->getChunkGcPending(strH, 2).value_or("");
    check(!strPendingH1.empty() && !strPendingH2.empty() && strPendingH1 != strPendingH2,
          "D4 完成：同块两代任务并存");
    const sp::Json jsH1 = applyComplete(strH, 1, strPendingH1, "complete-h1");
    check(jsH1.value("ok", false) && !jsH1["response"].value("tombstone_deleted", true),
          "D4 完成：迟到的 g1 完成不清 g2 的墓碑");
    check(!pMeta->getChunkGcPending(strH, 1).has_value() &&
              pMeta->getChunkGcPending(strH, 2).value_or("") == strPendingH2 &&
              pMeta->getChunkGc(strH).has_value(),
          "D4 完成：g1 完成只删 g1 任务，g2 任务与墓碑不动");
    const sp::Json jsH1Late = applyComplete(strH, 1, strPendingH1, "complete-h1-late");
    check(jsH1Late.value("ok", false) &&
              jsH1Late["response"].value("already_completed", false) &&
              pMeta->getChunkGcPending(strH, 2).value_or("") == strPendingH2,
          "D4 完成：g1 再次迟到完成视为已完成，不误命中 g2");
    engine.stop();
}

// D4 迁移状态（第二波）：启用标记后 GC **只消费 pending**。未迁移的存量墓碑由回填与
// 保留辅助函数接管，绝不能再由旧的本地 purge 逻辑处理——旧逻辑只要看到墓碑就会删本地
// 副本并清墓碑，绕过了"全部目标副本逐一确认"的跨节点协议。
// 判别性：删掉 processPendingChunkGc 的启用早退，旧循环会删文件并提交 purge 清墓碑，
// 三处断言同时失败。
void testChunkGcV2ConsumptionSwitch(const fs::path &pathRoot) {
    using namespace sp::engine;
    fs::remove_all(pathRoot / "gc-v2-consume");
    sp::Config config = makeEngineConfig(pathRoot / "gc-v2-consume");
    config.m_strNodeId = "node-1";
    config.m_vClusterNodes = {"node-1"};
    config.m_nGcGraceSeconds = 1;
    DistributedEngine engine(config, manualMetricsComponentsForTest());
    check(engine.start(), "D4 消费切换：引擎启动");
    MetaState *pMeta = metaStateForTest(engine);
    (void)applyCommandForTest(engine, cmd::encodeEnableChunkGcV2());
    const std::string strBody = "gc-v2-consume-body";
    const std::string strSha = sp::sha256Hex(strBody);
    makeReclaimableOrphan(engine, pathRoot / "gc-v2-consume", config, strSha, strBody,
                          {"node-1"}, 1780005000000);
    // 未迁移的存量墓碑（无 pending）：模拟启用前遗留、尚未回填的删除意图。
    const std::string strTombstone =
        sp::dumpJson({{"chunk_id", strSha},
                      {"generation", 1ULL},
                      {"replica_nodes", std::vector<std::string>{"node-1"}},
                      {"deleted_at_ms", int64_t{1780004900000}}});
    check(pMeta->putChunkGc(strSha, strTombstone), "D4 消费切换：写入未迁移墓碑");
    const fs::path pathFile = gcChunkFilePath(config, strSha);
    check(retryPendingChunkGcForTest(engine, 16) == 0,
          "D4 消费切换：启用后旧本地 purge 不认领墓碑");
    check(pMeta->getChunkGc(strSha).value_or("") == strTombstone,
          "D4 消费切换：未迁移墓碑保留（由回填/保留辅助接管）");
    check(fs::exists(pathFile), "D4 消费切换：旧本地 purge 不得删本地副本文件");
    engine.stop();
}

// D4 写入入口（第二波）：启用后所有在线副本写/修复入口要求**非零预约**并在块锁内复核。
// generation=0 不得再走运行期旁路——零代写会绕过 max_gc 把已确认回收的旧副本重新放回
// 在线目录。
// 判别性：去掉 onStoreReplicaChunk 的启用判据，零代写会被当成 durable 并落盘。
void testChunkGcV2RejectsZeroGenerationReplicaWrite(const fs::path &pathRoot) {
    using namespace sp::engine;
    fs::remove_all(pathRoot / "gc-v2-zero");
    sp::Config config = makeEngineConfig(pathRoot / "gc-v2-zero");
    config.m_strNodeId = "node-1";
    config.m_vClusterNodes = {"node-1"};
    DistributedEngine engine(config, manualMetricsComponentsForTest());
    check(engine.start(), "D4 零代写：引擎启动");
    (void)applyCommandForTest(engine, cmd::encodeEnableChunkGcV2());
    const std::string strBody = "gc-v2-zero-body";
    const std::string strSha = sp::sha256Hex(strBody);
    const fs::path pathFile = gcChunkFilePath(config, strSha);
    std::string strError;
    check(engine.onStoreReplicaChunk(strSha, 0, strBody.data(), strBody.size(), strError) !=
              sp::ReplicaWriteStatus::kDurable,
          "D4 零代写：启用后 generation=0 的副本写入必须被拒");
    check(!fs::exists(pathFile), "D4 零代写：被拒的零代写不落盘");
    // 非零预约（且 > max_gc）仍必须可用：判据是"零代际/已被回收"，不是把所有写入关掉。
    check(engine.onStoreReplicaChunk(strSha, 1, strBody.data(), strBody.size(), strError) ==
              sp::ReplicaWriteStatus::kDurable,
          "D4 零代写：非零且未被回收的预约照常落盘");
    check(fs::exists(pathFile), "D4 零代写：合法预约的文件在位");
    engine.stop();
}

// D4 第二波：接收端授权与本地判定的**纯判据**矩阵（不依赖网络/文件系统）。
// 判别性：把 membership 检查删掉（只信摘要与代际），“自身不在目标副本集合”一例会被判成
// granted；把 max_gc 检查删掉，“删除元数据尚未 apply”一例同样会被判成 granted。
void testChunkGcRetirePureCriteria() {
    using namespace sp::engine;
    ChunkGcTask task;
    task.m_strChunkId = sp::sha256Hex("retire-pure");
    task.m_u64Generation = 3;
    task.m_vReplicaNodes = {"node-1", "node-2"};
    task.m_i64DeletedAtMs = 1780006000000;
    const std::string strValue = encodeChunkGcTaskValue(task);
    const std::string strDigest = chunkGcTaskDigest(strValue);
    check(!strValue.empty() && !strDigest.empty(), "D4 退役纯判据：任务值可编码");

    // ① 没有同 digest 的 pending：not_applied（可重试，不是已清除）。
    ChunkRetireGrant grant = chunkRetireGrant("node-1", task.m_strChunkId, 3, strDigest,
                                             std::nullopt, 3);
    check(!grant.m_bGranted && grant.m_strReason == "not_applied",
          "D4 退役纯判据：缺 pending -> not_applied");
    // ② 摘要不符：state_conflict。
    grant = chunkRetireGrant("node-1", task.m_strChunkId, 3, chunkGcTaskDigest("other"),
                             strValue, 3);
    check(!grant.m_bGranted && grant.m_strReason == "state_conflict",
          "D4 退役纯判据：task_digest 不符 -> state_conflict");
    // ③ 自身不在目标副本集合：不得因为请求者自称 Leader 就放行。
    grant = chunkRetireGrant("node-3", task.m_strChunkId, 3, strDigest, strValue, 3);
    check(!grant.m_bGranted && grant.m_strReason == "state_conflict",
          "D4 退役纯判据：自身不在目标副本集合 -> state_conflict（自称 Leader 无效）");
    // ④ 删除元数据尚未在本节点 apply（max_gc 落后）：state_conflict。
    grant = chunkRetireGrant("node-1", task.m_strChunkId, 3, strDigest, strValue, 2);
    check(!grant.m_bGranted && grant.m_strReason == "state_conflict",
          "D4 退役纯判据：max_gc < generation -> state_conflict");
    // ⑤ 四项全满足：granted。
    grant = chunkRetireGrant("node-1", task.m_strChunkId, 3, strDigest, strValue, 3);
    check(grant.m_bGranted && grant.m_strReason.empty(),
          "D4 退役纯判据：pending + 目标集合 + max_gc 全满足 -> granted");
    // 协议枚举只按数值解释：UNKNOWN=0/…/RETRY=4，只有 1..3 构成确认。
    check(static_cast<int>(ChunkRetireOutcome::kUnknown) == 0 &&
              static_cast<int>(ChunkRetireOutcome::kDeleted) == 1 &&
              static_cast<int>(ChunkRetireOutcome::kAlreadyAbsent) == 2 &&
              static_cast<int>(ChunkRetireOutcome::kNewerPreserved) == 3 &&
              static_cast<int>(ChunkRetireOutcome::kRetry) == 4,
          "D4 退役纯判据：结果枚举数值与 proto 一一对应");
    check(!chunkRetireOutcomeIsConfirmed(ChunkRetireOutcome::kRetry) &&
              !chunkRetireOutcomeIsConfirmed(ChunkRetireOutcome::kUnknown) &&
              chunkRetireOutcomeIsConfirmed(ChunkRetireOutcome::kDeleted) &&
              chunkRetireOutcomeIsConfirmed(ChunkRetireOutcome::kAlreadyAbsent) &&
              chunkRetireOutcomeIsConfirmed(ChunkRetireOutcome::kNewerPreserved),
          "D4 退役纯判据：只有 1..3 是确认，RETRY/UNKNOWN 不是");

    // 本地判定：文件缺失 -> ALREADY_ABSENT（补同步由执行层做）；无标记有文件 -> RETRY/bad_marker；
    // 标记更新 -> NEWER_PRESERVED；更新记录但旧标记 -> RETRY/state_conflict；其余 -> DELETED。
    std::string strReason;
    ChunkRetireLocalState state;
    state.m_bFileExists = false;
    check(chunkRetireLocalDecision(state, 3, strReason) == ChunkRetireOutcome::kAlreadyAbsent,
          "D4 退役纯判据：文件缺失 -> ALREADY_ABSENT");
    state.m_bFileExists = true;
    check(chunkRetireLocalDecision(state, 3, strReason) == ChunkRetireOutcome::kRetry &&
              strReason == "bad_marker",
          "D4 退役纯判据：无标记有文件 -> RETRY/bad_marker");
    state.m_optTag = 4;
    check(chunkRetireLocalDecision(state, 3, strReason) ==
              ChunkRetireOutcome::kNewerPreserved,
          "D4 退役纯判据：标记 > 待清理代 -> NEWER_PRESERVED");
    state.m_optTag = 3;
    state.m_optRecordGeneration = 4;
    check(chunkRetireLocalDecision(state, 3, strReason) == ChunkRetireOutcome::kRetry &&
              strReason == "state_conflict",
          "D4 退役纯判据：更新 committed 记录但旧标记 -> RETRY/state_conflict");
    state.m_optRecordGeneration = std::nullopt;
    check(chunkRetireLocalDecision(state, 3, strReason) == ChunkRetireOutcome::kDeleted,
          "D4 退役纯判据：标记 <= 待清理代且无更新记录 -> DELETED");
    // 合法差 1：预约 3、committed 记录 4 时**不算坏副本**（不 NEWER_PRESERVED，也不删）。
    state.m_optTag = 3;
    state.m_optRecordGeneration = 4;
    check(chunkRetireLocalDecision(state, 3, strReason) !=
              ChunkRetireOutcome::kNewerPreserved,
          "D4 退役纯判据：预约 N 与记录 N+1 的合法差 1 不判成新副本");
}

// D4 第二波：接收端授权、本地清理与迟到旧写的判据。
// 判别性：把 onRetireChunkGeneration 里的 chunkRetireGrant 换成"只比摘要"会让
// “自身不在目标副本集合”一例删掉文件；去掉完成前的本地授权会让错误摘要把文件移走。
void testChunkGcRetireAuthorisation(const fs::path &pathRoot) {
    using namespace sp::engine;
    fs::remove_all(pathRoot / "gc-v2-retire-auth");
    sp::Config config = makeEngineConfig(pathRoot / "gc-v2-retire-auth");
    config.m_strNodeId = "node-1";
    config.m_vClusterNodes = {"node-1"};
    DistributedEngine engine(config, manualMetricsComponentsForTest());
    check(engine.start(), "D4 退役授权：引擎启动");
    MetaState *pMeta = metaStateForTest(engine);
    (void)applyCommandForTest(engine, cmd::encodeEnableChunkGcV2());
    const std::string strBody = "gc-v2-retire-auth-body";
    const std::string strSha = sp::sha256Hex(strBody);
    seedRetireChunkForTest(engine, strSha, strBody, 1, {"node-1"});
    const std::string strPending =
        deleteChunkForRetireTest(engine, *pMeta, strSha, 1, 1780006100000);
    check(!strPending.empty(), "D4 退役授权：pending 任务存在");
    const std::string strDigest = chunkGcTaskDigest(strPending);
    const fs::path pathFile = gcChunkFilePath(config, strSha);
    check(fs::exists(pathFile), "D4 退役授权：删除元数据后本地副本仍在");

    // ① 摘要不符：RETRY/state_conflict，文件不动。
    std::string strReason;
    check(engine.onRetireChunkGeneration(strSha, 1, chunkGcTaskDigest("bogus"), strReason) ==
                  ChunkRetireOutcome::kRetry &&
              strReason == "state_conflict",
          "D4 退役授权：task_digest 不符 -> RETRY/state_conflict");
    check(fs::exists(pathFile), "D4 退役授权：摘要不符时文件不动");
    // ② 代际没有 pending：RETRY/not_applied（不以 RPC 缺键代替确认）。
    strReason.clear();
    check(engine.onRetireChunkGeneration(strSha, 2, strDigest, strReason) ==
                  ChunkRetireOutcome::kRetry &&
              strReason == "not_applied",
          "D4 退役授权：该代 pending 尚不存在 -> RETRY/not_applied");
    // ③ 自身不在目标副本集合：即便摘要正确也不得删（请求者自称 Leader 无效）。
    ChunkGcTask otherTask;
    otherTask.m_strChunkId = strSha;
    otherTask.m_u64Generation = 5;
    otherTask.m_vReplicaNodes = {"node-2"};
    otherTask.m_i64DeletedAtMs = 1780006100000;
    const std::string strOtherPending = encodeChunkGcTaskValue(otherTask);
    check(!strOtherPending.empty(), "D4 退役授权：构造其他目标集合的任务");
    check(pMeta->applyBatch({MetaState::rawPut(
              MetaState::cfChunks(), keyChunkGcPending(strSha, 5), strOtherPending)}),
          "D4 退役授权：写入 node-2 目标的任务");
    strReason.clear();
    check(engine.onRetireChunkGeneration(strSha, 5, chunkGcTaskDigest(strOtherPending),
                                        strReason) == ChunkRetireOutcome::kRetry &&
              strReason == "state_conflict",
          "D4 退役授权：自身不在目标副本集合 -> RETRY/state_conflict");
    check(fs::exists(pathFile), "D4 退役授权：非目标副本不得删别人的文件");
    // ④ 四项满足：DELETED，文件离开在线目录、旧标记删除、任务本身仍保留（完成是另一条命令）。
    strReason.clear();
    check(engine.onRetireChunkGeneration(strSha, 1, strDigest, strReason) ==
              ChunkRetireOutcome::kDeleted,
          "D4 退役授权：授权成立 -> DELETED");
    check(!fs::exists(pathFile), "D4 退役授权：旧在线副本已移入 trash");
    check(!pMeta->getChunkGcPending(strSha, 1).has_value() ||
              chunkGcTaskDigest(pMeta->getChunkGcPending(strSha, 1).value_or("")) ==
                  strDigest,
          "D4 退役授权：退役本身不完成/不改动任务");
    // ⑤ 迟到旧写：该代已被实际回收（max_gc=1），旧预约再写必须被水位拒绝。
    std::string strError;
    check(engine.onStoreReplicaChunk(strSha, 1, strBody.data(), strBody.size(), strError) !=
              sp::ReplicaWriteStatus::kDurable,
          "D4 退役授权：确认后迟到的旧预约写被 max_gc 拒绝");
    check(!fs::exists(pathFile), "D4 退役授权：被拒的迟到旧写不落盘");

    // ⑥ 更新 committed 记录但本地旧标记：RETRY/state_conflict（不删、也不断言新副本）。
    const std::string strBody2 = "gc-v2-retire-auth-body-2";
    const std::string strSha2 = sp::sha256Hex(strBody2);
    seedRetireChunkForTest(engine, strSha2, strBody2, 1, {"node-1"});
    const std::string strPending2 =
        deleteChunkForRetireTest(engine, *pMeta, strSha2, 1, 1780006200000);
    check(!strPending2.empty(), "D4 退役授权：第二块 pending 存在");
    ChunkRecord recordNew;
    recordNew.m_strChunkId = strSha2;
    recordNew.m_u64Length = strBody2.size();
    recordNew.m_strSha256 = strSha2;
    recordNew.m_u32PgId = 0;
    recordNew.m_nDesiredReplicas = 1;
    recordNew.m_vReplicaNodes = {"node-1"};
    recordNew.m_u64Generation = 2;
    recordNew.m_i64CreatedAtMs = 1780006200000;
    (void)applyCommandForTest(engine, cmd::encodePutChunk(recordNew));
    strReason.clear();
    check(engine.onRetireChunkGeneration(strSha2, 1, chunkGcTaskDigest(strPending2),
                                        strReason) == ChunkRetireOutcome::kRetry &&
              strReason == "state_conflict",
          "D4 退役授权：更新记录但旧标记 -> RETRY/state_conflict");
    check(fs::exists(gcChunkFilePath(config, strSha2)),
          "D4 退役授权：无法证明新副本时不删文件");
    engine.stop();
}

// D4 第二波：rename 成功但目录同步失败必须 RETRY，且下一轮先补同步才 ALREADY_ABSENT。
// 判别性：把 syncDir 失败吞掉并返回 DELETED，首轮就会 ACK（断言失败）；把"文件缺失"直接
// 当 ALREADY_ABSENT 而不补同步，则第二轮记录的同步路径里没有块目录。
void testChunkGcRetireSyncFailureRetries(const fs::path &pathRoot) {
    using namespace sp::engine;
    fs::remove_all(pathRoot / "gc-v2-retire-sync");
    sp::Config config = makeEngineConfig(pathRoot / "gc-v2-retire-sync");
    config.m_strNodeId = "node-1";
    config.m_vClusterNodes = {"node-1"};
    DistributedEngine engine(config, manualMetricsComponentsForTest());
    check(engine.start(), "D4 退役同步：引擎启动");
    MetaState *pMeta = metaStateForTest(engine);
    ChunkStore *pStore = chunkStoreForTest(engine);
    check(pStore != nullptr, "D4 退役同步：可取本地 ChunkStore");
    (void)applyCommandForTest(engine, cmd::encodeEnableChunkGcV2());
    const std::string strBody = "gc-v2-retire-sync-body";
    const std::string strSha = sp::sha256Hex(strBody);
    seedRetireChunkForTest(engine, strSha, strBody, 1, {"node-1"});
    const std::string strPending =
        deleteChunkForRetireTest(engine, *pMeta, strSha, 1, 1780006300000);
    const std::string strDigest = chunkGcTaskDigest(strPending);
    const fs::path pathFile = gcChunkFilePath(config, strSha);
    check(fs::exists(pathFile), "D4 退役同步：清理前文件在位");
    // 让 trash 目录的同步失败：rename 已生效，但本轮不得 ACK。
    pStore->setDirSyncHookForTest([](const fs::path &pathDir) {
        if (pathDir.string().find("/trash") != std::string::npos) {
            throw std::runtime_error("injected trash dir sync failure");
        }
    });
    std::string strReason;
    check(engine.onRetireChunkGeneration(strSha, 1, strDigest, strReason) ==
                  ChunkRetireOutcome::kRetry &&
              strReason == "io_error",
          "D4 退役同步：trash 目录同步失败 -> RETRY/io_error（不 ACK）");
    check(!fs::exists(pathFile), "D4 退役同步：rename 已生效（文件离开原位）");
    check(pStore->readChunkTag(strSha).has_value(),
          "D4 退役同步：同步失败时不删旧标记（删除标记在同步之后）");
    // 下一轮：文件缺失，必须先补做块目录同步才能 ALREADY_ABSENT。
    std::vector<std::string> vSyncedDirs;
    pStore->setDirSyncHookForTest([&vSyncedDirs](const fs::path &pathDir) {
        vSyncedDirs.push_back(pathDir.string());
    });
    strReason.clear();
    check(engine.onRetireChunkGeneration(strSha, 1, strDigest, strReason) ==
              ChunkRetireOutcome::kAlreadyAbsent,
          "D4 退役同步：补做同步后确认 ALREADY_ABSENT");
    bool bChunkDirSynced = false;
    const std::string strChunkDir = pathFile.parent_path().string();
    for (const std::string &strDir : vSyncedDirs) {
        if (strDir == strChunkDir) {
            bChunkDirSynced = true;
        }
    }
    check(bChunkDirSynced, "D4 退役同步：缺失文件也先补做原块目录同步");
    check(!fs::exists(pathFile), "D4 退役同步：ALREADY_ABSENT 时文件确实不在");
    engine.stop();
}

// D4 第二波：收齐确认后才完成、无 RPC 时任务保留、同块 g1/g2 的迟到完成只命中 g1。
// 判别性：把"全部目标确认"改成"本节点确认即完成"，g2 会在 node-2 未确认时被完成；
// 把完成命令的完整值 CAS 换成只按 chunk_id 删除，g2 的任务与墓碑会被 g1 的完成清掉。
void testChunkGcRetireCompletionWindow(const fs::path &pathRoot) {
    using namespace sp::engine;
    fs::remove_all(pathRoot / "gc-v2-retire-done");
    sp::Config config = makeEngineConfig(pathRoot / "gc-v2-retire-done");
    config.m_strNodeId = "node-1";
    config.m_vClusterNodes = {"node-1"};  // 单节点：远端副本永远没有 RPC
    DistributedEngine engine(config, manualMetricsComponentsForTest());
    check(engine.start(), "D4 退役完成：引擎启动");
    waitEngineLeader(engine, "D4 退役完成");
    MetaState *pMeta = metaStateForTest(engine);
    (void)applyCommandForTest(engine, cmd::encodeEnableChunkGcV2());
    const std::string strBody = "gc-v2-retire-done-body";
    const std::string strSha = sp::sha256Hex(strBody);
    // g1：本地目标。
    seedRetireChunkForTest(engine, strSha, strBody, 1, {"node-1"});
    const std::string strPendingG1 =
        deleteChunkForRetireTest(engine, *pMeta, strSha, 1, 1780006400000);
    check(!strPendingG1.empty(), "D4 退役完成：g1 任务存在");
    // g2：目标含 node-2（本进程没有 RPC，永远无法确认）。
    seedRetireChunkForTest(engine, strSha, strBody, 2, {"node-1", "node-2"});
    const std::string strPendingG2 =
        deleteChunkForRetireTest(engine, *pMeta, strSha, 2, 1780006500000);
    check(!strPendingG2.empty(), "D4 退役完成：g2 任务存在");
    const fs::path pathFile = gcChunkFilePath(config, strSha);
    check(fs::exists(pathFile), "D4 退役完成：g2 文件在位");

    // ① 本地确认已收齐但完成命令尚未提交（换 Leader/提交前崩溃窗口）：任务继续可用。
    std::string strReason;
    check(engine.onRetireChunkGeneration(strSha, 1, chunkGcTaskDigest(strPendingG1),
                                        strReason) == ChunkRetireOutcome::kNewerPreserved,
          "D4 退役完成：g1 本地确认 = 保留新代（不删 g2 文件）");
    check(pMeta->getChunkGcPending(strSha, 1).value_or("") == strPendingG1,
          "D4 退役完成：只确认不提交时任务仍保留（换 Leader 可重试）");
    check(fs::exists(pathFile), "D4 退役完成：确认保留新代后文件仍在");

    // ② 完成循环：g1 收齐 -> 完成；g2 因 node-2 无 RPC 未确认 -> 保留。
    check(retirePendingChunkGcForTest(engine, 16) == 1,
          "D4 退役完成：只有收齐确认的 g1 完成");
    check(!pMeta->getChunkGcPending(strSha, 1).has_value(),
          "D4 退役完成：g1 任务已完成（只命中 g1）");
    check(pMeta->getChunkGcPending(strSha, 2).value_or("") == strPendingG2,
          "D4 退役完成：g2 未确认 -> 任务保留");
    check(pMeta->getChunkGc(strSha).has_value(),
          "D4 退役完成：g1 完成不清 g2 的墓碑（完整值不匹配）");
    // ③ 新代 g3 写入（文件标记前进到 3，记录更新到 3）：旧代任务不得删它。
    seedRetireChunkForTest(engine, strSha, strBody, 3, {"node-1"});
    check(fs::exists(pathFile) &&
              chunkStoreForTest(engine)->readChunkTag(strSha).value_or(0) == 3,
          "D4 退役完成：新代 g3 文件标记为 3");
    // ④ 再跑一轮：仍无 RPC 可确认；任务不清，新代文件被保护（幂等、不误清另一代）。
    check(retirePendingChunkGcForTest(engine, 16) == 0,
          "D4 退役完成：未确认副本仍 pending（下一轮不误报完成）");
    check(pMeta->getChunkGcPending(strSha, 2).value_or("") == strPendingG2 &&
              fs::exists(pathFile),
          "D4 退役完成：重试不误清 g2 任务，也不删 g3 文件");
    // ④ 已确认回收的那一代：迟到旧写被水位拒绝（不能把旧副本放回在线目录）。
    std::string strError;
    check(engine.onStoreReplicaChunk(strSha, 2, strBody.data(), strBody.size(), strError) !=
              sp::ReplicaWriteStatus::kDurable,
          "D4 退役完成：已回收代的迟到写被 max_gc 拒绝");
    check(chunkStoreForTest(engine)->readChunkTag(strSha).value_or(0) == 3,
          "D4 退役完成：迟到写被拒后新代标记不变");
    engine.stop();
}

// D4 第二波观测：pending 任务数与最老任务年龄；未知时刻单独计数；查询失败报 NaN 而不是 0。
// 判别性：把查询失败分支改成 setGauge(...,0)，"读不到"会被误读成"没有积压"（断言失败）；
// 把未知时刻任务算进年龄，最老年龄会变成从 1970 年起的假值。
void testChunkGcPendingMetrics(const fs::path &pathRoot) {
    using namespace sp::engine;
    fs::remove_all(pathRoot / "gc-v2-metrics");
    sp::Config config = makeEngineConfig(pathRoot / "gc-v2-metrics");
    config.m_strNodeId = "node-1";
    config.m_vClusterNodes = {"node-1"};
    DistributedEngine engine(config, manualMetricsComponentsForTest());
    check(engine.start(), "D4 观测：引擎启动");
    MetaState *pMeta = metaStateForTest(engine);
    (void)applyCommandForTest(engine, cmd::encodeEnableChunkGcV2());
    const std::string strA = sp::sha256Hex("gc-v2-metrics-a");
    const std::string strB = sp::sha256Hex("gc-v2-metrics-b");
    ChunkGcTask taskA;
    taskA.m_strChunkId = strA;
    taskA.m_u64Generation = 1;
    taskA.m_vReplicaNodes = {"node-1"};
    taskA.m_i64DeletedAtMs = 1000;  // 已知时刻（很老）
    ChunkGcTask taskB;
    taskB.m_strChunkId = strB;
    taskB.m_u64Generation = 1;
    taskB.m_vReplicaNodes = {"node-1"};
    taskB.m_i64DeletedAtMs = 0;  // 时刻未知（旧单块删除）
    check(pMeta->applyBatch(
              {MetaState::rawPut(MetaState::cfChunks(), keyChunkGcPending(strA, 1),
                                 encodeChunkGcTaskValue(taskA)),
               MetaState::rawPut(MetaState::cfChunks(), keyChunkGcPending(strB, 1),
                                 encodeChunkGcTaskValue(taskB))}),
          "D4 观测：写入两个 pending 任务（一个时刻未知）");
    refreshStorageMetricsForTest(engine);
    (void)engine.collectMetrics();
    const std::string strRender = sp::Metrics::instance().render();
    const auto has = [&strRender](const std::string &strNeedle) {
        return strRender.find(strNeedle) != std::string::npos;
    };
    check(has("sp_chunk_gc_pending_tasks 2"),
          "D4 观测：sp_chunk_gc_pending_tasks = 当前任务数 2");
    check(has("sp_chunk_gc_pending_unknown_time_tasks 1"),
          "D4 观测：未知时刻任务单独计数（1）");
    check(has("sp_chunk_gc_oldest_pending_age_seconds ") &&
              !has("sp_chunk_gc_oldest_pending_age_seconds NaN"),
          "D4 观测：最老年龄只用已知时刻（不是 NaN）");
    check(strRender.find("sp_chunk_gc_pending_tasks{") == std::string::npos,
          "D4 观测：pending 指标不加 chunk/node 标签");
    // 查询失败：gauge 必须置 NaN（不是 0），并计入有界失败计数器。
    pMeta->failNextScanForTest();
    refreshStorageMetricsForTest(engine);
    (void)engine.collectMetrics();
    const std::string strRenderFailed = sp::Metrics::instance().render();
    check(strRenderFailed.find("sp_chunk_gc_pending_tasks NaN") != std::string::npos,
          "D4 观测：查询失败 -> pending 报 NaN 而不是 0");
    check(strRenderFailed.find("sp_chunk_gc_pending_query_failures_total") !=
              std::string::npos,
          "D4 观测：查询失败计入计数器");
    engine.stop();
}

// D4 保留意图辅助函数：标记 false 时旧路径逐字节保持历史语义（不产生任何任务键）；
// 标记 true 时，旧 delete_chunk/delete_chunks 的新墓碑、put_chunk 清墓碑、旧 purge 清墓碑
// 都必须把"墓碑 -> pending"与其余业务写进**同一批**。无法规范化的墓碑保留并告警。
// 判别性：把辅助函数退回"直接清墓碑"（或把 pending 写挪到另一个 WriteBatch），则
// "标记 true 后旧删除产生任务"与"整批失败时墓碑也不落盘"的断言失败。
void testChunkGcV2RetentionHelperWiring(const fs::path &pathRoot) {
    using namespace sp::engine;
    fs::remove_all(pathRoot / "gc-v2-retain");
    sp::Config config = makeEngineConfig(pathRoot / "gc-v2-retain");
    config.m_strNodeId = "node-1";
    config.m_vClusterNodes = {"node-1"};
    DistributedEngine engine(config, manualMetricsComponentsForTest());
    check(engine.start(), "D4 保留：引擎启动");
    MetaState *pMeta = metaStateForTest(engine);
    const int64_t i64NowMs = 1780004100000;
    const auto apply = [&](const std::string &strCommand, const std::string &strWhat) {
        return sp::parseJsonStrict(applyCommandForTest(engine, strCommand), strWhat);
    };
    const auto makeChunk = [](const std::string &strChunkId) {
        ChunkRecord chunk;
        chunk.m_strChunkId = strChunkId;
        chunk.m_eState = ChunkState::kCommitted;
        chunk.m_u64Length = 16;
        chunk.m_strSha256 = strChunkId;
        chunk.m_nDesiredReplicas = 1;
        chunk.m_vReplicaNodes = {"node-1"};
        chunk.m_i64CreatedAtMs = 1780004100000;
        return chunk;
    };

    // ---- 标记 false：历史语义（不写任何任务键）----
    const std::string strR1 = sp::sha256Hex("gc-v2-retain-r1");
    check(!seedChunkRecordForGcTest(*pMeta, strR1, {"node-1"}).empty(),
          "D4 保留(false)：块记录就位");
    (void)apply(cmd::encodeDeleteChunk(strR1), "old-delete-chunk");
    check(pMeta->getChunkGc(strR1).has_value() &&
              pMeta->listChunkGcPendingForChunk(strR1).empty(),
          "D4 保留(false)：旧 delete_chunk 只写墓碑、不写任务");
    (void)apply(cmd::encodePutChunk(makeChunk(strR1)), "old-put-chunk");
    check(!pMeta->getChunkGc(strR1).has_value() &&
              pMeta->listChunkGcPendingForChunk(strR1).empty(),
          "D4 保留(false)：put_chunk 清墓碑且不写任务（历史语义）");
    const std::string strR2 = sp::sha256Hex("gc-v2-retain-r2");
    check(!seedChunkRecordForGcTest(*pMeta, strR2, {"node-1"}).empty(),
          "D4 保留(false)：R2 就位");
    (void)apply(cmd::encodeDeleteChunks({{strR2, 1}}, i64NowMs), "old-delete-chunks");
    check(pMeta->getChunkGc(strR2).has_value() &&
              pMeta->listChunkGcPendingForChunk(strR2).empty(),
          "D4 保留(false)：旧 delete_chunks 只写墓碑、不写任务");
    (void)apply(cmd::encodePurgeChunkGc(strR2), "old-purge");
    check(!pMeta->getChunkGc(strR2).has_value() &&
              pMeta->listChunkGcPendingForChunk(strR2).empty(),
          "D4 保留(false)：旧 purge 清墓碑且不写任务");

    // ---- 标记 true：同一批保留意图 ----
    check(apply(cmd::encodeEnableChunkGcV2(), "enable").value("ok", false),
          "D4 保留：启用新协议");
    const std::string strR3 = sp::sha256Hex("gc-v2-retain-r3");
    check(!seedChunkRecordForGcTest(*pMeta, strR3, {"node-1"}).empty(),
          "D4 保留(true)：R3 就位");
    (void)apply(cmd::encodeDeleteChunk(strR3), "new-delete-chunk");
    check(pMeta->getChunkGc(strR3).has_value() &&
              pMeta->getChunkGcPending(strR3, 1).has_value(),
          "D4 保留(true)：旧 delete_chunk 的新墓碑同批产生任务（deleted_at_ms=0 保留）");
    check(decodeChunkGcTaskValue(pMeta->getChunkGcPending(strR3, 1).value_or(""))
              .value_or(ChunkGcTask())
              .m_i64DeletedAtMs == 0,
          "D4 保留(true)：旧单块删除的任务保留 deleted_at_ms=0（不凭 apply 时钟定龄）");
    (void)apply(cmd::encodePutChunk(makeChunk(strR3)), "new-put-chunk");
    check(!pMeta->getChunkGc(strR3).has_value() &&
              pMeta->getChunkGcPending(strR3, 1).has_value(),
          "D4 保留(true)：put_chunk 清墓碑前同批保留任务（任务仍在、墓碑已清）");
    const std::string strR4 = sp::sha256Hex("gc-v2-retain-r4");
    check(!seedChunkRecordForGcTest(*pMeta, strR4, {"node-1"}).empty(),
          "D4 保留(true)：R4 就位");
    (void)apply(cmd::encodeDeleteChunks({{strR4, 1}}, i64NowMs), "new-delete-chunks");
    check(pMeta->getChunkGc(strR4).has_value() &&
              pMeta->getChunkGcPending(strR4, 1).has_value(),
          "D4 保留(true)：旧 delete_chunks 的新墓碑同批产生任务");
    (void)apply(cmd::encodePurgeChunkGc(strR4), "new-purge");
    check(!pMeta->getChunkGc(strR4).has_value() &&
              pMeta->getChunkGcPending(strR4, 1).has_value(),
          "D4 保留(true)：旧 purge 先保留任务再清墓碑");

    // 无法规范化的墓碑：保留墓碑、不构造任务、不假装清掉。
    const std::string strR5 = sp::sha256Hex("gc-v2-retain-r5");
    const std::string strOldTomb = "{\"chunk_id\":\"" + strR5 +
                                   "\",\"generation\":0,\"replica_nodes\":[\"node-1\"],"
                                   "\"deleted_at_ms\":0}";
    check(pMeta->putChunkGc(strR5, strOldTomb), "D4 保留(true)：写入旧代际墓碑 R5");
    const sp::Json jsPurgeOld = apply(cmd::encodePurgeChunkGc(strR5), "purge-old");
    check(jsPurgeOld.value("ok", false) &&
              !jsPurgeOld["response"].value("tombstone_deleted", true),
          "D4 保留(true)：旧代际墓碑无法规范化 -> 不清墓碑（告警）");
    check(pMeta->getChunkGc(strR5).value_or("") == strOldTomb &&
              pMeta->listChunkGcPendingForChunk(strR5).empty(),
          "D4 保留(true)：无法规范化的墓碑原样保留、不构造可删除任务");
    const std::string strR6 = sp::sha256Hex("gc-v2-retain-r6");
    check(!seedChunkRecordForGcTest(*pMeta, strR6, {"node-1"}).empty(),
          "D4 保留(true)：R6 就位");
    check(pMeta->putChunkGc(strR6, "{\"chunk_id\":\"" + strR6 + "\",\"generation\":0}"),
          "D4 保留(true)：给 R6 写旧代际墓碑");
    (void)apply(cmd::encodePutChunk(makeChunk(strR6)), "put-chunk-old-tomb");
    check(pMeta->getChunkGc(strR6).has_value() &&
              pMeta->listChunkGcPendingForChunk(strR6).empty(),
          "D4 保留(true)：put_chunk 遇无法规范化的墓碑时不清墓碑（不丢意图）");

    // 同代矛盾任务：保留现状、不覆盖副本集合、也不清墓碑。
    const std::string strR7 = sp::sha256Hex("gc-v2-retain-r7");
    const std::string strTombR7 = "{\"chunk_id\":\"" + strR7 +
                                  "\",\"generation\":1,\"replica_nodes\":[\"node-1\"],"
                                  "\"deleted_at_ms\":0}";
    check(pMeta->putChunkGc(strR7, strTombR7), "D4 保留(true)：写入墓碑 R7");
    ChunkGcTask conflictTask;
    conflictTask.m_strChunkId = strR7;
    conflictTask.m_u64Generation = 1;
    conflictTask.m_vReplicaNodes = {"node-9"};
    conflictTask.m_i64DeletedAtMs = 0;
    const std::string strConflictTask = encodeChunkGcTaskValue(conflictTask);
    check(pMeta->putGeneric(MetaState::cfChunks(), keyChunkGcPending(strR7, 1),
                            strConflictTask),
          "D4 保留(true)：预置同代矛盾任务 R7");
    const sp::Json jsPurgeConflict = apply(cmd::encodePurgeChunkGc(strR7), "purge-conflict");
    check(jsPurgeConflict.value("ok", false) &&
              !jsPurgeConflict["response"].value("tombstone_deleted", true) &&
              pMeta->getChunkGc(strR7).value_or("") == strTombR7 &&
              pMeta->getChunkGcPending(strR7, 1).value_or("") == strConflictTask,
          "D4 保留(true)：同代矛盾时保留现状（墓碑与已有任务都不动）");

    // 同一批的判别性证据：整批落盘失败时墓碑也不存在（若任务与墓碑分两批写，
    // 第一批会成功，这里就能看到只写了一半）。
    const std::string strR8 = sp::sha256Hex("gc-v2-retain-r8");
    check(!seedChunkRecordForGcTest(*pMeta, strR8, {"node-1"}).empty(),
          "D4 保留(true)：R8 就位");
    pMeta->failNextBatchForTest();
    const sp::Json jsFail = apply(cmd::encodeDeleteChunk(strR8), "delete-batch-fail");
    check(!jsFail.value("ok", true) && jsFail.value("storage_failure", false),
          "D4 保留(true)：整批落盘失败 -> storage_failure");
    check(pMeta->getChunk(strR8).has_value() && !pMeta->getChunkGc(strR8).has_value() &&
              pMeta->listChunkGcPendingForChunk(strR8).empty(),
          "D4 保留(true)：墓碑/任务/删记录同一批（失败则三者都不落盘）");
    engine.stop();
}

// D4 delete_chunks_v2 的 apply 内复核：完整记录值 CAS（代际 + 原始值摘要）、引用复核，
// 同一 WriteBatch 写墓碑/任务/删记录/max_gc；变化或仍被引用的项 skipped 不删。
// 判别性：去掉摘要复核（只比代际），"内容变了 -> record_changed" 与"旧代际不得误删新
// 记录"的断言失败。
void testChunkGcV2DeleteMatrix(const fs::path &pathRoot) {
    using namespace sp::engine;
    fs::remove_all(pathRoot / "gc-v2-del");
    sp::Config config = makeEngineConfig(pathRoot / "gc-v2-del");
    config.m_strNodeId = "node-1";
    config.m_vClusterNodes = {"node-1"};
    DistributedEngine engine(config, manualMetricsComponentsForTest());
    check(engine.start(), "D4 删除：引擎启动");
    MetaState *pMeta = metaStateForTest(engine);
    check(sp::parseJsonStrict(applyCommandForTest(engine, cmd::encodeEnableChunkGcV2()), "enable")
              .value("ok", false),
          "D4 删除：新协议已启用");
    const int64_t i64NowMs = 1780003700000;

    // ① 满足条件项：墓碑 + pending + 删记录 + max_gc 同一批；applied 给出身份。
    const std::string strA = sp::sha256Hex("gc-v2-del-a");
    const std::string strDigestA = seedChunkRecordForGcTest(*pMeta, strA, {"node-b", "node-a"});
    check(!strDigestA.empty(), "D4 删除：已提交块记录就位（副本乱序）");
    const sp::Json jsOk = sp::parseJsonStrict(
        applyCommandForTest(
            engine, cmd::encodeDeleteChunksV2({{strA, 1, strDigestA}}, i64NowMs)),
        "delete-v2");
    check(jsOk.value("ok", false) && jsOk["response"]["applied"].size() == 1 &&
              jsOk["response"]["applied"][0].value("chunk_id", std::string()) == strA &&
              jsOk["response"]["skipped"].empty(),
          "D4 删除：满足条件项 applied（response.applied 给出 chunk_id 身份列表）");
    check(!pMeta->getChunk(strA).has_value(), "D4 删除：块记录已移除");
    check(pMeta->chunkMaxGcGeneration(strA) == 1, "D4 删除：max_gc 推进到被删代际");
    const std::string strTombstoneExpected =
        expectedTombstoneForTest(strA, 1, {"node-a", "node-b"}, i64NowMs);
    check(pMeta->getChunkGc(strA).value_or("") == strTombstoneExpected,
          "D4 删除：墓碑是规范化四字段值（replica_nodes 排序去重、deleted_at_ms 来自命令）");
    const std::string strPendingExpected =
        "{\"chunk_id\":\"" + strA + "\",\"deleted_at_ms\":" +
        std::to_string(i64NowMs) +
        ",\"generation\":1,\"replica_nodes\":[\"node-a\",\"node-b\"],\"schema\":1}";
    check(pMeta->getChunkGcPending(strA, 1).value_or("") == strPendingExpected,
          "D4 删除：pending 值 = canonical JSON（schema=1 + 四字段，deleted_at_ms 来自命令）");
    const auto vPendingKeys = pMeta->listChunkGcPendingForChunk(strA);
    std::string strKeyId;
    uint64_t u64KeyGen = 0;
    check(vPendingKeys.size() == 1 &&
              decodeChunkGcPendingKey(vPendingKeys[0].m_strKey, strKeyId, u64KeyGen) &&
              strKeyId == strA && u64KeyGen == 1,
          "D4 删除：任务键落在 chunkgc_pending/<chunk_id>/<be64 1>");

    // ② 重放/幂等：记录已不在 -> skipped record_absent，任务与墓碑不变。
    const sp::Json jsReplay = sp::parseJsonStrict(
        applyCommandForTest(
            engine, cmd::encodeDeleteChunksV2({{strA, 1, strDigestA}}, i64NowMs)),
        "delete-v2-replay");
    check(jsReplay.value("ok", false) && jsReplay["response"]["applied"].empty() &&
              jsReplay["response"]["skipped"].size() == 1 &&
              jsReplay["response"]["skipped"][0].value("reason", std::string()) ==
                  "record_absent",
          "D4 删除：重放幂等（applied 空、skipped=record_absent）");
    check(pMeta->getChunkGcPending(strA, 1).value_or("") == strPendingExpected,
          "D4 删除：重放不改已有任务");
    // ③ 旧代际不得误删新记录：块复活后新代际是 2，带旧代际/旧摘要的声明必须 skipped。
    const std::string strB = sp::sha256Hex("gc-v2-del-b");
    const std::string strDigestB1 = seedChunkRecordForGcTest(*pMeta, strB, {"node-1"});
    check(seedChunkRecordForGcTest(*pMeta, strB, {"node-1", "node-2"}) != strDigestB1,
          "D4 删除：同块复活后记录值变化（代际 2、副本集合不同）");
    const std::string strDigestB2 = pMeta->chunkRecordValueDigest(strB).value_or("");
    const sp::Json jsOldGen = sp::parseJsonStrict(
        applyCommandForTest(
            engine, cmd::encodeDeleteChunksV2({{strB, 1, strDigestB1}}, i64NowMs)),
        "delete-v2-oldgen");
    check(jsOldGen.value("ok", false) && jsOldGen["response"]["applied"].empty() &&
              jsOldGen["response"]["skipped"][0].value("reason", std::string()) ==
                  "generation_mismatch",
          "D4 删除：旧代际声明被 skipped（generation_mismatch）");
    check(pMeta->getChunk(strB).has_value() && !pMeta->getChunkGc(strB).has_value() &&
              !pMeta->getChunkGcPending(strB, 1).has_value(),
          "D4 删除：旧代际不得误删新记录（记录仍在、无墓碑/任务）");

    // ④ 摘要不符（代际对、内容变了）-> skipped record_changed。
    const sp::Json jsDigest = sp::parseJsonStrict(
        applyCommandForTest(engine,
                            cmd::encodeDeleteChunksV2({{strB, 2, strDigestB1}}, i64NowMs)),
        "delete-v2-digest");
    check(jsDigest.value("ok", false) && jsDigest["response"]["applied"].empty() &&
              jsDigest["response"]["skipped"][0].value("reason", std::string()) ==
                  "record_changed",
          "D4 删除：记录值摘要不符 -> skipped record_changed（不删）");
    check(pMeta->getChunk(strB).has_value(), "D4 删除：摘要不符时记录仍在");

    // ⑤ 仍被引用 -> skipped referenced。
    const std::string strC = sp::sha256Hex("gc-v2-del-c");
    const std::string strDigestC = seedChunkRecordForGcTest(*pMeta, strC, {"node-1"});
    check(pMeta->putGeneric(MetaState::cfMeta(), keyObjectChunk("gc-v2-ref-object", 0),
                            sp::dumpJson({{"chunk_id", strC}, {"index", 0}, {"length", 16}})),
          "D4 删除：写入权威块引用（对象 ChunkRef）");
    const sp::Json jsRef = sp::parseJsonStrict(
        applyCommandForTest(
            engine, cmd::encodeDeleteChunksV2({{strC, 1, strDigestC}}, i64NowMs)),
        "delete-v2-ref");
    check(jsRef.value("ok", false) && jsRef["response"]["applied"].empty() &&
              jsRef["response"]["skipped"][0].value("reason", std::string()) == "referenced",
          "D4 删除：仍被引用 -> skipped referenced（不删）");
    check(pMeta->getChunk(strC).has_value() && !pMeta->getChunkGc(strC).has_value(),
          "D4 删除：被引用项记录与墓碑都不动");

    // ⑥ 空副本集合：不能清理也不能猜当前 PG -> skipped bad_replica_nodes。
    const std::string strD = sp::sha256Hex("gc-v2-del-d");
    const std::string strDigestD = seedChunkRecordForGcTest(*pMeta, strD, {});
    const sp::Json jsNoNodes = sp::parseJsonStrict(
        applyCommandForTest(
            engine, cmd::encodeDeleteChunksV2({{strD, 1, strDigestD}}, i64NowMs)),
        "delete-v2-nonodes");
    check(jsNoNodes.value("ok", false) && jsNoNodes["response"]["applied"].empty() &&
              jsNoNodes["response"]["skipped"][0].value("reason", std::string()) ==
                  "bad_replica_nodes",
          "D4 删除：空/坏副本集合 -> skipped bad_replica_nodes（告警、不清理）");
    check(pMeta->getChunk(strD).has_value() && !pMeta->getChunkGcPending(strD, 1).has_value(),
          "D4 删除：坏副本集合项既不留墓碑也不写任务");

    // ⑦ 两项同批：都满足条件时整批生效（各自 applied）。
    const std::string strE = sp::sha256Hex("gc-v2-del-e");
    const std::string strF = sp::sha256Hex("gc-v2-del-f");
    const std::string strDigestE = seedChunkRecordForGcTest(*pMeta, strE, {"node-1"});
    const std::string strDigestF = seedChunkRecordForGcTest(*pMeta, strF, {"node-1", "node-2"});
    const sp::Json jsTwo = sp::parseJsonStrict(
        applyCommandForTest(engine,
                            cmd::encodeDeleteChunksV2(
                                {{strE, 1, strDigestE}, {strF, 1, strDigestF}}, i64NowMs)),
        "delete-v2-two");
    check(jsTwo.value("ok", false) && jsTwo["response"]["applied"].size() == 2,
          "D4 删除：两条项同批生效（同一 WriteBatch）");
    check(pMeta->getChunkGcPending(strE, 1).has_value() &&
              pMeta->getChunkGcPending(strF, 1).has_value(),
          "D4 删除：两条项各写一条代际任务");
    engine.stop();
}

// D4 键族与任务值的编码判据（纯编解码，无引擎）：键必须用 be64 代际（字典序==数值序），
// 任务值必须是确定性 canonical JSON，墓碑四字段投影只认已知字段。
// 判别性：把 keyChunkGcPending 的代际改成十进制串，则"字典序"断言与"十进制串被拒绝"断言失败。
void testChunkGcV2KeyAndTaskEncoding() {
    using namespace sp::engine;
    const std::string strChunkId = sp::sha256Hex("gc-v2-codec-body");
    const std::string strKey9 = keyChunkGcPending(strChunkId, 9);
    const std::string strKey10 = keyChunkGcPending(strChunkId, 10);
    check(strKey9.rfind(std::string(kPrefixChunkGcPending) + strChunkId + "/", 0) == 0,
          "D4 键族：chunkgc_pending/<chunk_id>/<be64 generation>");
    check(strKey9.size() == strKey10.size(), "D4 键族：代际定长（键长与数值无关）");
    check(strKey9 < strKey10, "D4 键族：字典序 == 数值序（9 排在 10 之前）");
    std::string strExpectedTail(8, 0);
    strExpectedTail[7] = static_cast<char>(9);
    check(strKey9.size() >= 8 && strKey9.compare(strKey9.size() - 8, 8, strExpectedTail) == 0,
          "D4 键族：代际是大端 8 字节");
    std::string strId;
    uint64_t u64Gen = 0;
    check(decodeChunkGcPendingKey(strKey10, strId, u64Gen) && strId == strChunkId && u64Gen == 10,
          "D4 键族：规范键解码回 chunk_id/generation");
    check(!decodeChunkGcPendingKey(std::string(kPrefixChunkGcPending) + strChunkId + "/10",
                                   strId, u64Gen),
          "D4 键族：十进制串键被拒绝（不能用字典序错误的编码）");
    check(!decodeChunkGcPendingKey(std::string(kPrefixChunkGcPending) + strChunkId, strId,
                                   u64Gen),
          "D4 键族：缺代际的键被拒绝");
    check(keyChunkGcPendingPrefix(strChunkId).back() == '/', "D4 键族：块前缀以 / 结尾");
    check(keyChunkGcV2Feature() == "feature/chunk_gc_v2", "D4 标记键：feature/chunk_gc_v2");
    const std::string strTombstoneKey = std::string(kPrefixChunkGc) + strChunkId;
    check(strTombstoneKey.rfind(kPrefixChunkGcPending, 0) != 0 &&
              keyChunkGcPending(strChunkId, 1).rfind(kPrefixChunkGc, 0) != 0,
          "D4 键族：chunkgc/ 与 chunkgc_pending/ 前缀互不命中");

    ChunkGcTask task;
    task.m_strChunkId = strChunkId;
    task.m_u64Generation = 3;
    task.m_vReplicaNodes = {"node-b", "node-a", "node-b"};  // 乱序 + 重复
    task.m_i64DeletedAtMs = 0;
    const std::string strValue = encodeChunkGcTaskValue(task);
    check(strValue == "{\"chunk_id\":\"" + strChunkId +
                          "\",\"deleted_at_ms\":0,\"generation\":3,"
                          "\"replica_nodes\":[\"node-a\",\"node-b\"],\"schema\":1}",
          "D4 任务值：canonical（键升序、紧凑、schema=1、副本排序去重、deleted_at_ms=0 保留）");
    check(chunkGcTaskDigest(strValue) == sp::sha256Hex(strValue),
          "D4 任务值：task_digest = 完整 canonical 值的 SHA-256");
    const auto optDecoded = decodeChunkGcTaskValue(strValue);
    check(optDecoded.has_value() && optDecoded->m_u64Generation == 3 &&
              optDecoded->m_vReplicaNodes == std::vector<std::string>({"node-a", "node-b"}) &&
              optDecoded->m_i64DeletedAtMs == 0,
          "D4 任务值：规范值可严格解码");
    check(!decodeChunkGcTaskValue(strValue + "\n").has_value(),
          "D4 任务值：非规范字节（尾部空白）被拒绝");
    ChunkGcTask badTask = task;
    badTask.m_vReplicaNodes.clear();
    check(encodeChunkGcTaskValue(badTask).empty(),
          "D4 任务值：空副本集合不能编码（不能清理）");
    badTask = task;
    badTask.m_u64Generation = 0;
    check(encodeChunkGcTaskValue(badTask).empty(), "D4 任务值：generation=0 不能编码");
    // 墓碑四字段投影：schema 允许出现但不参与比较；未知字段/缺字段/代际 0 一律拒绝。
    ChunkGcTask projection;
    std::string strReason;
    const std::string strTombstoneValue = encodeChunkGcTombstoneValue(task);
    check(!strTombstoneValue.empty() &&
              strTombstoneValue.find("schema") == std::string::npos,
          "D4 墓碑值：历史四字段（无 schema）编码");
    check(chunkGcTombstoneProjection(sp::parseJsonStrict(strTombstoneValue, "tombstone"),
                                     projection, &strReason) &&
              projection.m_strChunkId == strChunkId && projection.m_u64Generation == 3 &&
              projection.m_vReplicaNodes == std::vector<std::string>({"node-a", "node-b"}),
          "D4 墓碑投影：四字段投影成功并规范化副本集合");
    check(chunkGcTombstoneProjection(sp::parseJsonStrict(strValue, "task"), projection,
                                     &strReason),
          "D4 墓碑投影：schema 字段允许出现（不参与比较）");
    sp::Json jsUnknown = sp::parseJsonStrict(strTombstoneValue, "tombstone");
    jsUnknown["extra_field"] = 1;
    check(!chunkGcTombstoneProjection(jsUnknown, projection, &strReason) &&
              strReason.rfind("unknown_field", 0) == 0,
          "D4 墓碑投影：未知字段被拒绝（不得据此清墓碑）");
    sp::Json jsZeroGen = sp::parseJsonStrict(strTombstoneValue, "tombstone");
    jsZeroGen["generation"] = 0;
    check(!chunkGcTombstoneProjection(jsZeroGen, projection, &strReason) &&
              strReason == "zero_generation",
          "D4 墓碑投影：generation=0（旧墓碑）被拒绝，不推断可删除任务");
    sp::Json jsEmptyNodes = sp::parseJsonStrict(strTombstoneValue, "tombstone");
    jsEmptyNodes["replica_nodes"] = sp::Json::array();
    check(!chunkGcTombstoneProjection(jsEmptyNodes, projection, &strReason) &&
              strReason == "bad_replica_nodes",
          "D4 墓碑投影：空副本集合被拒绝（不能清理）");

    // 四条命令的 cv 门控：独立字面常量 3、登记进 minimumCommandVersionForOp、编码器
    // 显式写 cv=3（混跑窗口里"只支持 cv=2 的成员"不得被误判为支持）。
    check(cmd::kChunkGcV2CommandVersion == 3, "D4 命令版本：独立字面常量 = 3");
    check(cmd::minimumCommandVersionForOp(cmd::kEnableChunkGcV2) == 3 &&
              cmd::minimumCommandVersionForOp(cmd::kDeleteChunksV2) == 3 &&
              cmd::minimumCommandVersionForOp(cmd::kBackfillChunkGcPending) == 3 &&
              cmd::minimumCommandVersionForOp(cmd::kCompleteChunkGcPending) == 3,
          "D4 命令版本：四条 op 都登记且最低 cv=3");
    const auto u64VersionOf = [](const std::string &strCommand) {
        return sp::parseJsonStrict(strCommand, "command").value("cv", uint64_t{0});
    };
    check(u64VersionOf(cmd::encodeEnableChunkGcV2()) == 3 &&
              u64VersionOf(cmd::encodeDeleteChunksV2({}, 0)) == 3 &&
              u64VersionOf(cmd::encodeBackfillChunkGcPending({})) == 3 &&
              u64VersionOf(cmd::encodeCompleteChunkGcPending(strChunkId, 1, "{}",
                                                             sp::sha256Hex("{}"))) == 3,
          "D4 命令版本：编码器显式写 cv=3");
}

// ===== B5-6.3-07（D4 第三波）：回填分页、快照携带、崩溃交错、cv 混跑、不可规范化墓碑 =====

// 交错点（任务 1）：回填分页驱动。
// 判据：按**复制墓碑键顺序**分页、每页 ≤128；换 Leader/重启从头续做；同值 CAS 幂等
//（不改变 deleted_at_ms 与副本集合）；全量扫描后未迁移数量必须为 0（可查询/可测试的
// 计数路径：chunkGcMigrationCountsForTest + inspect-state 的 chunk_gc_v2 分项）。
// 判别性：把游标从"页尾键"改成"页序号"（每轮重读第 1 页）会永不前进，passComplete/
// remaining==0 断言失败；把每页上限改成 256 会让"每页 ≤128"断言失败。
void testChunkGcBackfillPaginationAndReconcile(const fs::path &pathRoot) {
    using namespace sp::engine;
    fs::remove_all(pathRoot / "gc-v3-backfill-page");
    sp::Config config = makeEngineConfig(pathRoot / "gc-v3-backfill-page");
    config.m_strNodeId = "node-1";
    config.m_vClusterNodes = {"node-1"};
    std::vector<std::string> vIds;
    // 300 条 > 2 页：分页与"全量扫描结束"判定都必须成立。
    for (int nIndex = 0; nIndex < 300; ++nIndex) {
        vIds.push_back(sp::sha256Hex("gc-v3-page-" + std::to_string(nIndex)));
    }
    {
        DistributedEngine engine(config, manualMetricsComponentsForTest());
        check(engine.start(), "D4 回填分页：引擎启动");
        waitEngineLeader(engine, "D4 回填分页");
        MetaState *pMeta = metaStateForTest(engine);
        for (size_t nIndex = 0; nIndex < vIds.size(); ++nIndex) {
            check(pMeta->putChunkGc(vIds[nIndex],
                                    expectedTombstoneForTest(vIds[nIndex], 1, {"node-1"},
                                                             static_cast<int64_t>(1000 + nIndex))),
                  "D4 回填分页：预置存量墓碑（启用前语义：只有墓碑、没有任务）");
        }
        // 标记未启用：驱动显式拒绝（旧 purge 仍认领墓碑，迁移顺序是 启用→回填）。
        const auto reportDisabled = backfillChunkGcPendingForTest(engine, 1);
        check(!reportDisabled.m_bRan && reportDisabled.m_strRefused == "not_enabled",
              "D4 回填分页：标记未启用时驱动拒绝（不抢旧语义的墓碑）");
        check(chunkGcMigrationCountsForTest(engine).m_u64PendingTasks == 0,
              "D4 回填分页：拒绝时不写任何任务");
        (void)applyCommandForTest(engine, cmd::encodeEnableChunkGcV2());
        const auto reportPage1 = backfillChunkGcPendingForTest(engine, 1);
        check(reportPage1.m_bRan && reportPage1.m_u64Pages == 1 &&
                  reportPage1.m_u64Items == kChunkGcBackfillPageSize &&
                  reportPage1.m_u64Applied == kChunkGcBackfillPageSize,
              "D4 回填分页：第一页恰好 128 条（每页上限）");
        check(!reportPage1.m_bPassComplete && !reportPage1.m_bReconciled,
              "D4 回填分页：一页未扫尽 -> 不宣称完成、不做核对");
        const std::string strCursorAfterPage1 = chunkGcBackfillCursorForTest(engine);
        check(!strCursorAfterPage1.empty() && strCursorAfterPage1.find("chunkgc/") == 0,
              "D4 回填分页：游标是复制墓碑键（键序），不是页序号");
        const auto reportPage2 = backfillChunkGcPendingForTest(engine, 1);
        check(reportPage2.m_u64Items == kChunkGcBackfillPageSize &&
                  chunkGcBackfillCursorForTest(engine) > strCursorAfterPage1,
              "D4 回填分页：第二页 128 条、游标严格前进（键序）");
        engine.stop();
    }
    {
        // 换 Leader/重启：本地游标不持久化，从头重扫；已迁移的墓碑不复存在（回填把
        // 墓碑与任务同批处理），因此续做无重复写、剩余 44 条补齐。
        DistributedEngine engine(config, manualMetricsComponentsForTest());
        check(engine.start(), "D4 回填分页：换 Leader/重启后重启引擎");
        waitEngineLeader(engine, "D4 回填分页（重启）");
        check(chunkGcBackfillCursorForTest(engine).empty(),
              "D4 回填分页：换 Leader/重启后游标从头开始");
        const auto reportRest = backfillChunkGcPendingForTest(engine, 4);
        check(reportRest.m_bPassComplete && reportRest.m_u64Items == 44,
              "D4 回填分页：续做补齐剩余 44 条并到达末尾");
        check(reportRest.m_bReconciled && reportRest.m_u64Remaining == 0,
              "D4 回填分页：全量扫描后未迁移数量为 0");
        check(reportRest.m_u64Unrepresentable == 0, "D4 回填分页：没有不可规范化墓碑");
        const MetaState::ChunkGcMigrationCounts counts = chunkGcMigrationCountsForTest(engine);
        check(counts.m_bOk && counts.m_u64Tombstones == 0 && counts.m_u64Remaining == 0 &&
                  counts.m_u64PendingTasks == 300,
              "D4 回填分页：核对路径给出 0 墓碑 / 0 未迁移 / 300 任务");
        check(chunkGcBackfillCursorForTest(engine).empty(),
              "D4 回填分页：全量扫描结束即重置游标（下一轮从头再核对）");
        // 观测：核对结论可查询（gauge 不是 NaN，且值确实是 0）。
        refreshStorageMetricsForTest(engine);
        (void)engine.collectMetrics();
        const std::string strRendered = sp::Metrics::instance().render();
        check(strRendered.find("sp_chunk_gc_backfill_remaining_tombstones 0") !=
                  std::string::npos,
              "D4 回填分页：剩余未迁移墓碑 gauge 可查询且为 0");
        engine.stop();
    }
}

// 交错点（任务 1 + 任务 4）：回填驱动不得在能力门控未通过时提交（对端只支持 cv=2 时
// 提交侧拒绝且不落半状态）。再用直接提交验证"提交侧返回 cluster_version_too_old"，
// 并核对"禁止直接降级"的水位证据（cv=3 已应用后水位=3，回滚只能走备份恢复）。
// 判别性：去掉驱动里的 commandVersionAcceptedByPeers 前置后，本次回填会走到 commit()、
// 被门控拒为 cluster_version_too_old 并报 commit_failed——"refused=version_gate"断言失败。
void testChunkGcBackfillVersionGateAndDowngrade(const fs::path &pathRoot) {
    using namespace sp::engine;
    // ① 驱动侧：本节点是 Leader，但自报能力只到 cv=2（等价于"集群里没有成员确认支持
    //    cv=3"）：显式拒绝，不提交任何命令、不落半状态。
    fs::remove_all(pathRoot / "gc-v3-version-gate");
    sp::Config config = makeEngineConfig(pathRoot / "gc-v3-version-gate");
    config.m_strNodeId = "node-1";
    config.m_vClusterNodes = {"node-1"};
    {
        DistributedEngine engine(config, manualMetricsComponentsForTest());
        check(engine.start(), "D4 混跑：引擎启动");
        waitEngineLeader(engine, "D4 混跑");
        MetaState *pMeta = metaStateForTest(engine);
        const std::string strChunkId = sp::sha256Hex("gc-v3-gate");
        const std::string strTombstone =
            expectedTombstoneForTest(strChunkId, 1, {"node-1"}, 7000);
        check(pMeta->putChunkGc(strChunkId, strTombstone), "D4 混跑：写入存量墓碑");
        // 启用标记（本波只验证驱动门控；标记本身由 cv=3 门控保护，见提交侧用例）。
        (void)applyCommandForTest(engine, cmd::encodeEnableChunkGcV2());
        setCommandVersionReportForTest(engine, 2);  // 本节点只支持 cv=2
        const auto report = backfillChunkGcPendingForTest(engine, 4);
        check(!report.m_bRan && report.m_strRefused == "version_gate",
              "D4 混跑：能力门控未通过时回填驱动拒绝（不提交、不落半状态）");
        check(pMeta->getChunkGc(strChunkId).value_or("") == strTombstone &&
                  !pMeta->getChunkGcPending(strChunkId, 1).has_value(),
              "D4 混跑：拒绝后墓碑原样、没有写下任何任务");
        setCommandVersionReportForTest(engine, 0);
        engine.stop();
    }
    // ② 提交侧：对端只上报 cv=2（凑不齐多数派）时，回填命令被拒为
    //    cluster_version_too_old——这是"新 op 只在成员能力确认后提交"的第一防线。
    fs::remove_all(pathRoot / "gc-v3-submit-gate");
    sp::Config gateConfig = makeEngineConfig(pathRoot / "gc-v3-submit-gate");
    gateConfig.m_strNodeId = "node-1";
    gateConfig.m_vClusterNodes = {"node-1", "node-2"};
    DistributedEngine gateEngine(gateConfig, manualMetricsComponentsForTest());
    const std::string strChunkId = sp::sha256Hex("gc-v3-gate-2");
    const std::string strTombstone =
        expectedTombstoneForTest(strChunkId, 1, {"node-1"}, 7001);
    setPeerCommandVersionForTest(gateEngine, "node-2", 2);
    const auto optRejected = commitForTest(
        gateEngine, cmd::encodeBackfillChunkGcPending({{strChunkId, strTombstone}}));
    check(optRejected.has_value() &&
              sp::parseJsonStrict(*optRejected, "gate").value("code", std::string()) ==
                  "cluster_version_too_old",
          "D4 混跑：对端只支持 cv=2 时回填命令提交侧拒绝（cluster_version_too_old）");
    // ③ 禁止直接降级：cv=3 命令 apply 后水位=3（回滚检查的唯一载体），旧二进制无法
    //    以"忽略新键"的方式回滚——回滚必须走已验证的备份恢复流程。
    fs::remove_all(pathRoot / "gc-v3-watermark");
    sp::Config waterConfig = makeEngineConfig(pathRoot / "gc-v3-watermark");
    waterConfig.m_strNodeId = "node-1";
    waterConfig.m_vClusterNodes = {"node-1"};
    DistributedEngine waterEngine(waterConfig, manualMetricsComponentsForTest());
    check(waterEngine.start(), "D4 混跑：水位用例引擎启动");
    waitEngineLeader(waterEngine, "D4 混跑：水位");
    (void)applyCommandForTest(waterEngine, cmd::encodeEnableChunkGcV2());
    check(metaStateForTest(waterEngine)->maxCommandVersion() == 3,
          "D4 混跑：cv=3 命令已应用 -> 水位=3（禁止直接降级）");
    waterEngine.stop();
}

// 交错点 ⑧（任务 2）：启用中/回填中的快照导出与安装。
// 判据：标记、旧墓碑与**全部 pending** 随快照携带（不升格式号、不加 CF）；安装不把历史
// 墓碑当新 RPC/新任务写入（不推断任务、不写块文件）；安装后能继续回填与确认。
// 判别性：把回填中的 pending 任务排除出快照（或安装时按墓碑重建任务），则"安装后
// pending 集合一致"与"不可规范化墓碑仍未迁移"的断言失败。
void testChunkGcV2SnapshotCarriesMigrationState(const fs::path &pathRoot) {
    using namespace sp::engine;
    fs::remove_all(pathRoot / "gc-v3-snap-src");
    sp::Config configSrc = makeEngineConfig(pathRoot / "gc-v3-snap-src");
    configSrc.m_strNodeId = "node-1";
    configSrc.m_vClusterNodes = {"node-1"};
    std::vector<std::string> vLegacy;
    for (int nIndex = 0; nIndex < 200; ++nIndex) {
        vLegacy.push_back(sp::sha256Hex("gc-v3-snap-" + std::to_string(nIndex)));
    }
    const std::string strUnrepresentable = sp::sha256Hex("gc-v3-snap-unrepresentable");
    const std::string strTombUnrepresentable =
        "{" + std::string("\"chunk_id\":\"") + strUnrepresentable +
        "\",\"generation\":0,\"replica_nodes\":[\"node-1\"],\"deleted_at_ms\":0}";
    std::string strSnapshotPath;
    SnapshotFileDescriptor desc;
    uint64_t u64MigratedAtExport = 0;
    uint64_t u64AppliedAtExport = 0;
    {
        DistributedEngine engine(configSrc, manualMetricsComponentsForTest());
        check(engine.start(), "D4 快照：源引擎启动");
        waitEngineLeader(engine, "D4 快照：源");
        MetaState *pMeta = metaStateForTest(engine);
        for (size_t nIndex = 0; nIndex < vLegacy.size(); ++nIndex) {
            check(pMeta->putChunkGc(vLegacy[nIndex],
                                    expectedTombstoneForTest(vLegacy[nIndex], 1, {"node-1"},
                                                             static_cast<int64_t>(2000 + nIndex))),
                  "D4 快照：预置存量墓碑");
        }
        check(pMeta->putChunkGc(strUnrepresentable, strTombUnrepresentable),
              "D4 快照：预置不可规范化墓碑（generation=0）");
        (void)applyCommandForTest(engine, cmd::encodeEnableChunkGcV2());
        // 回填推进一页：此时的现场 = 标记 true + 128 个 pending + 73 条旧墓碑（含 1 条
        // 不可规范化）+ 72 条可迁移旧墓碑。
        const auto report = backfillChunkGcPendingForTest(engine, 1);
        check(report.m_u64Items == kChunkGcBackfillPageSize &&
                  report.m_u64Applied + report.m_u64Skipped ==
                      kChunkGcBackfillPageSize &&
                  !report.m_bPassComplete,
              "D4 快照：回填中（一页已处理、其余仍待迁移）");
        u64MigratedAtExport = report.m_u64Applied;
        u64AppliedAtExport = report.m_u64Applied;
        check(pMeta->exportSnapshotFile(9, 4, &desc), "D4 快照：回填中导出 format:3 快照");
        strSnapshotPath = desc.m_strPath;
        check(!strSnapshotPath.empty(), "D4 快照：导出产出快照文件");
        engine.stop();
    }
    // 安装到新目录：标记、旧墓碑、全部 pending 必须原样携带。
    fs::remove_all(pathRoot / "gc-v3-snap-dst");
    sp::Config configDst = makeEngineConfig(pathRoot / "gc-v3-snap-dst");
    configDst.m_strNodeId = "node-2";
    configDst.m_vClusterNodes = {"node-2"};
    {
        MetaState restored(configDst, "node-2");
        restored.open();
        check(restored.restoreSnapshotFile(desc, 9, 4), "D4 快照：安装成功");
        check(restored.chunkGcV2Enabled(), "D4 快照：启用标记随快照携带");
        std::vector<MetaState::RawEntry> vPending;
        check(restored.listAllChunkGcPending(vPending) &&
                  vPending.size() == u64MigratedAtExport,
              "D4 快照：已迁移的 pending 全部随快照携带（不只墓碑）");
        const MetaState::ChunkGcMigrationCounts counts = restored.countChunkGcMigration();
        // 已回填的墓碑随"任务写入同批清墓碑"消失；不可规范化那条即使在本页也不会被清，
        // 因此剩余墓碑数 = 201 - 本页已 applied 数。
        check(counts.m_bOk && counts.m_u64Tombstones == 201 - u64AppliedAtExport &&
                  counts.m_u64Unrepresentable == 1 &&
                  counts.m_u64Remaining == 201 - u64AppliedAtExport - 1 &&
                  counts.m_u64Migrated == 0,
              "D4 快照：尚未迁移的旧墓碑原样携带（安装不把墓碑当新任务）");
        check(restored.getChunkGc(strUnrepresentable).has_value(),
              "D4 快照：不可规范化墓碑原样携带（不推断任务）");
        check(!restored.getChunkGcPending(strUnrepresentable, 1).has_value(),
              "D4 快照：安装不把历史墓碑当新任务写入");
        restored.close();
    }
    // 安装不写任何块文件（历史墓碑不得被当作新 RPC/新副本的材料）。
    bool bAnyChunkFile = false;
    if (fs::is_directory(configDst.m_pathRoot / "chunks")) {
        for (const auto &iterEntry : fs::recursive_directory_iterator(configDst.m_pathRoot / "chunks")) {
            if (iterEntry.is_regular_file() && iterEntry.path().filename().string().size() > 0 &&
                iterEntry.path().extension() == ".chunk") {
                bAnyChunkFile = true;
            }
        }
    }
    check(!bAnyChunkFile, "D4 快照：安装后没有写出任何块文件（不把历史文件当新 RPC）");
    // 恢复后继续回填与确认：旧墓碑补齐为任务、不可规范化墓碑留给审计、pending 可完成。
    {
        DistributedEngine engine(configDst, manualMetricsComponentsForTest());
        check(engine.start(), "D4 快照：安装后引擎启动");
        waitEngineLeader(engine, "D4 快照：目标");
        MetaState *pMeta = metaStateForTest(engine);
        const auto report = backfillChunkGcPendingForTest(engine, 4);
        check(report.m_bPassComplete && report.m_u64Remaining == 0,
              "D4 快照：安装后继续回填，未迁移数量为 0");
        check(report.m_u64Unrepresentable == 1,
              "D4 快照：不可规范化墓碑仍留在审计面（不被推断成任务）");
        check(chunkGcMigrationCountsForTest(engine).m_u64PendingTasks == 200,
              "D4 快照：200 条旧墓碑全部迁移为任务（含随快照携带的 pending）");
        // 确认路径：对随快照携带的 pending 提交完成命令（本地文件不存在 -> 已不在 = 确认）。
        const auto optTask = pMeta->getChunkGcPending(vLegacy[0], 1);
        check(optTask.has_value(), "D4 快照：取到随快照携带的任务原文");
        const std::string strDigest = chunkGcTaskDigest(optTask.value_or(""));
        const sp::Json jsComplete = sp::parseJsonStrict(
            applyCommandForTest(engine, cmd::encodeCompleteChunkGcPending(
                                            vLegacy[0], 1, optTask.value_or(""), strDigest)),
            "complete-after-snapshot");
        check(jsComplete.value("ok", false) &&
                  jsComplete["response"].value("completed", false),
              "D4 快照：安装后能继续确认（完成随快照携带的任务）");
        engine.stop();
    }
}

// D4 启用标记协议（meta CF / feature/chunk_gc_v2）：键缺失/损坏=未启用、启用命令单向
// 幂等、拒绝关闭参数、标记与任务随既有 CF 快照往返（不新增 CF、不升格式号）。
// 判别性：让 chunkGcV2Enabled 在键缺失时返回 true，则"缺失=false"与"被拒关闭命令不改
// 标记"两处断言失败。
void testChunkGcV2FlagProtocol(const fs::path &pathRoot) {
    using namespace sp::engine;
    fs::remove_all(pathRoot / "gc-v2-flag");
    sp::Config config = makeEngineConfig(pathRoot / "gc-v2-flag");
    config.m_strNodeId = "node-1";
    config.m_vClusterNodes = {"node-1"};
    DistributedEngine engine(config, manualMetricsComponentsForTest());
    check(engine.start(), "D4 标记：引擎启动");
    MetaState *pMeta = metaStateForTest(engine);
    check(!pMeta->chunkGcV2Enabled(), "D4 标记：键缺失 = 未启用");

    const sp::Json jsEnable = sp::parseJsonStrict(
        applyCommandForTest(engine, cmd::encodeEnableChunkGcV2()), "enable");
    check(jsEnable.value("ok", false) && jsEnable.value("code", std::string()) == "ok" &&
              jsEnable["response"].value("enabled", false) &&
              jsEnable["response"].value("changed", false),
          "D4 标记：false/缺失 -> true（same batch 写标记，结果含 ok/code/response）");
    check(pMeta->chunkGcV2Enabled(), "D4 标记：启用后读回 true");
    check(pMeta->getGeneric(MetaState::cfMeta(), keyChunkGcV2Feature()).value_or("") ==
              MetaState::encodeChunkGcV2FlagValue(true),
          "D4 标记：标记值与唯一编码器逐字节一致");

    const sp::Json jsAgain = sp::parseJsonStrict(
        applyCommandForTest(engine, cmd::encodeEnableChunkGcV2()), "enable-again");
    check(jsAgain.value("ok", false) && !jsAgain["response"].value("changed", true),
          "D4 标记：已 true 时幂等（ok=true, changed=false）");

    const std::string strDisableFalse = sp::dumpJson(
        {{"op", cmd::kEnableChunkGcV2}, {"cv", 3}, {"enabled", false}});
    const sp::Json jsDisableFalse = sp::parseJsonStrict(
        applyCommandForTest(engine, strDisableFalse), "enable-off");
    check(!jsDisableFalse.value("ok", true) &&
              jsDisableFalse.value("code", std::string()) == "invalid_request",
          "D4 标记：不接受关闭参数（enabled=false -> invalid_request）");
    check(pMeta->chunkGcV2Enabled(), "D4 标记：被拒的关闭命令不改标记");
    const std::string strDisableTrue = sp::dumpJson(
        {{"op", cmd::kEnableChunkGcV2}, {"cv", 3}, {"disable", true}});
    const sp::Json jsDisableTrue = sp::parseJsonStrict(
        applyCommandForTest(engine, strDisableTrue), "enable-disable");
    check(!jsDisableTrue.value("ok", true) &&
              jsDisableTrue.value("code", std::string()) == "invalid_request",
          "D4 标记：disable=true 同样被拒绝");
    engine.stop();

    // 快照往返（独立状态机）：标记与待清理任务都随既有 CF 全量快照携带。
    fs::remove_all(pathRoot / "gc-v2-snap");
    MetaState state(makeEngineConfig(pathRoot / "gc-v2-snap"), "node-1");
    state.open();
    check(!state.chunkGcV2Enabled(), "D4 标记：全新库未启用（历史语义）");
    check(state.setChunkGcV2Flag(true), "D4 标记：写标记成功");
    const std::string strChunkId = sp::sha256Hex("gc-v2-snap-body");
    ChunkGcTask task;
    task.m_strChunkId = strChunkId;
    task.m_u64Generation = 2;
    task.m_vReplicaNodes = {"node-1"};
    task.m_i64DeletedAtMs = 1780003600000;
    check(state.putChunkGc(strChunkId, encodeChunkGcTombstoneValue(task)),
          "D4 标记：写墓碑");
    const std::string strPending = encodeChunkGcTaskValue(task);
    check(state.applyChunkGcBackfill({{strChunkId, 2, strPending}}) ==
              MetaState::ChunkGcWriteOutcome::kApplied,
          "D4 标记：回填写任务（同批清墓碑）");
    const std::string strSnapshot = state.snapshotJson();
    check(state.setChunkGcV2Flag(false), "D4 标记：快照后临时关标记（仅本用例）");
    check(!state.chunkGcV2Enabled(), "D4 标记：临时关闭后读回 false");
    check(state.restoreSnapshotJson(strSnapshot), "D4 标记：恢复快照");
    check(state.chunkGcV2Enabled(), "D4 标记：标记随快照往返");
    check(state.getChunkGcPending(strChunkId, 2).value_or("") == strPending,
          "D4 任务：待清理任务随快照原样往返");
    check(state.putGeneric(MetaState::cfMeta(), keyChunkGcV2Feature(), "not-a-json"),
          "D4 标记：写入损坏标记");
    check(!state.chunkGcV2Enabled(), "D4 标记：标记损坏按未启用处理（保守方向）");
    state.close();
}

// D4 引用点查读故障：同一条 delete_chunks_v2 在等价的两个库上应用，健康库整批生效；
// 故障库在**累计了第一条块的删除计划之后**第二条点查失败，必须整条命令返回
// storage_failure、丢弃已累计的写集（不写墓碑/任务/删记录/max_gc），恢复后重放同一条
// 编码命令与健康库得到逐键相同的块/墓碑/索引状态。
// 判别性：把读失败改回"当作仍有引用并跳过"，故障库会返回成功且不删块，
// 与健康库分叉；把失败当 storage_failure 但在失败前已写半批，则失败后的原始键比较失败。
// 直接 apply 入口不经过 Raft，因此本用例断言"不执行落盘批次"；lastApplied/commitIndex
// 的提交路径证据由 testChunkGcV2ReferenceReadFailureBlocksRaftApply 单独覆盖。
void testChunkGcV2ReferenceReadFailureDiscardsWholeCommand(const fs::path &pathRoot) {
    using namespace sp::engine;
    const int64_t i64NowMs = 1780007000000;
    const std::string strA = sp::sha256Hex("gc-v2-replay-a");
    const std::string strB = sp::sha256Hex("gc-v2-replay-b");

    const auto fnPrepare = [&](const fs::path &pathDir,
                               std::unique_ptr<DistributedEngine> &upEngine) {
        fs::remove_all(pathDir);
        sp::Config config = makeEngineConfig(pathDir);
        config.m_strNodeId = "node-1";
        config.m_vClusterNodes = {"node-1"};
        upEngine = std::make_unique<DistributedEngine>(config, manualMetricsComponentsForTest());
        if (!upEngine->start()) {
            return false;
        }
        MetaState *pMeta = metaStateForTest(*upEngine);
        (void)applyCommandForTest(*upEngine, cmd::encodeEnableChunkGcV2());
        (void)applyCommandForTest(*upEngine, cmd::encodeEnableChunkRefIndexV2(1));
        (void)applyCommandForTest(*upEngine, cmd::encodeCompleteChunkRefBackfillV2(1));
        return pMeta->chunkRefIndexV2Ready();
    };
    // 收集完整原始键值：块记录、墓碑、pending 任务、代际水位与反向索引。
    const auto fnRawState = [](MetaState &meta, const std::string &strWhat) {
        std::vector<std::pair<std::string, std::string>> vOut;
        const std::vector<std::pair<const std::string *, const char *>> vSpecs = {
            {&MetaState::cfChunks(), "chunk/"},
            {&MetaState::cfChunks(), "chunkgc/"},
            {&MetaState::cfChunks(), "chunkgc_pending/"},
            {&MetaState::cfChunks(), "chunkgen/"},
            {&MetaState::cfChunkRefs(), "chunkref/"}};
        for (const auto &[pCf, szPrefix] : vSpecs) {
            std::vector<MetaState::RawEntry> vEntries;
            if (!meta.scanGenericWithKeysChecked(*pCf, szPrefix, vEntries)) {
                check(false, strWhat + "：原始键扫描失败 " + szPrefix);
                return vOut;
            }
            for (const MetaState::RawEntry &entry : vEntries) {
                vOut.emplace_back(entry.m_strKey, entry.m_strValue);
            }
        }
        std::sort(vOut.begin(), vOut.end());
        return vOut;
    };

    std::unique_ptr<DistributedEngine> upHealthy;
    check(fnPrepare(pathRoot / "gc-v2-replay-healthy", upHealthy),
          "D4 读故障：健康库就绪（v2 索引点查已启用）");
    MetaState *pMetaHealthy = metaStateForTest(*upHealthy);
    const std::string strDigestA = seedChunkRecordForGcTest(*pMetaHealthy, strA, {"node-1"});
    const std::string strDigestB = seedChunkRecordForGcTest(*pMetaHealthy, strB, {"node-1"});
    check(!strDigestA.empty() && !strDigestB.empty(), "D4 读故障：健康库预置两个块");
    const std::string strCommand =
        cmd::encodeDeleteChunksV2({{strA, 1, strDigestA}, {strB, 1, strDigestB}}, i64NowMs);
    const sp::Json jsHealthy =
        sp::parseJsonStrict(applyCommandForTest(*upHealthy, strCommand), "healthy-delete");
    check(jsHealthy.value("ok", false) && jsHealthy["response"]["applied"].size() == 2,
          "D4 读故障：健康库整批删除成功");
    const auto vHealthy = fnRawState(*pMetaHealthy, "健康库");
    upHealthy->stop();

    std::unique_ptr<DistributedEngine> upFaulty;
    check(fnPrepare(pathRoot / "gc-v2-replay-faulty", upFaulty),
          "D4 读故障：故障库就绪（与健康库同一初始状态）");
    MetaState *pMetaFaulty = metaStateForTest(*upFaulty);
    check(seedChunkRecordForGcTest(*pMetaFaulty, strA, {"node-1"}) == strDigestA &&
              seedChunkRecordForGcTest(*pMetaFaulty, strB, {"node-1"}) == strDigestB,
          "D4 读故障：故障库预置相同块记录（同一条编码命令可直接应用）");
    const auto vBefore = fnRawState(*pMetaFaulty, "故障前");
    const uint64_t u64BatchesBefore = pMetaFaulty->batchWriteCountForTest();
    // 第一次点查（块 A）成功并已累计删除计划；第二次（块 B）读取失败。
    pMetaFaulty->failPrefixCheckOnCallForTest(2);
    const sp::Json jsFault =
        sp::parseJsonStrict(applyCommandForTest(*upFaulty, strCommand), "faulty-delete");
    check(!jsFault.value("ok", true) && jsFault.value("storage_failure", false),
          "D4 读故障：第二次引用点查失败 -> storage_failure（不执行落盘批次）");
    check(pMetaFaulty->batchWriteCountForTest() == u64BatchesBefore,
          "D4 读故障：失败命令没有执行任何落盘批次");
    check(fnRawState(*pMetaFaulty, "故障后") == vBefore,
          "D4 读故障：失败后块/墓碑/任务/水位/索引原始键与故障前逐项相同");
    check(pMetaFaulty->getChunk(strA).has_value() && pMetaFaulty->getChunk(strB).has_value() &&
              !pMetaFaulty->getChunkGc(strA).has_value() &&
              !pMetaFaulty->getChunkGcPending(strA, 1).has_value() &&
              pMetaFaulty->chunkMaxGcGeneration(strA) == 0,
          "D4 读故障：失败批不写墓碑/任务，也不推进 max_gc（不安排物理删除）");

    const sp::Json jsReplay =
        sp::parseJsonStrict(applyCommandForTest(*upFaulty, strCommand), "faulty-replay");
    check(jsReplay.value("ok", false) && jsReplay["response"]["applied"].size() == 2,
          "D4 读故障：恢复后重放同一条编码命令整批成功");
    check(fnRawState(*pMetaFaulty, "重放后") == vHealthy,
          "D4 读故障：重放后的块/墓碑/任务/水位/索引原始键与健康库逐项相同");
    upFaulty->stop();
}

// 索引未就绪时的权威全量复核走 scanGenericWithKeysChecked：迭代器读失败同样必须把整条
// 命令按 storage_failure 丢弃，而不是"仍有引用"跳过并推进 lastApplied。
void testChunkGcV2FallbackScanReadFailureDiscardsWholeCommand(const fs::path &pathRoot) {
    using namespace sp::engine;
    fs::remove_all(pathRoot / "gc-v2-fallback-scan");
    sp::Config config = makeEngineConfig(pathRoot / "gc-v2-fallback-scan");
    config.m_strNodeId = "node-1";
    config.m_vClusterNodes = {"node-1"};
    DistributedEngine engine(config, manualMetricsComponentsForTest());
    check(engine.start(), "D4 兜底读故障：引擎启动");
    MetaState *pMeta = metaStateForTest(engine);
    (void)applyCommandForTest(engine, cmd::encodeEnableChunkGcV2());
    // 不启用/不完成 v2 索引，强制走 collectAuthoritativeChunkRefs 全量复核。
    check(!pMeta->chunkRefIndexV2Ready(), "D4 兜底读故障：索引点查未就绪");
    const std::string strA = sp::sha256Hex("gc-v2-fallback-a");
    const std::string strDigest = seedChunkRecordForGcTest(*pMeta, strA, {"node-1"});
    const std::string strCommand =
        cmd::encodeDeleteChunksV2({{strA, 1, strDigest}}, 1780007200000);
    const uint64_t u64BatchesBefore = pMeta->batchWriteCountForTest();
    pMeta->failNextScanForTest();
    const sp::Json jsFault =
        sp::parseJsonStrict(applyCommandForTest(engine, strCommand), "fallback-scan-fault");
    check(!jsFault.value("ok", true) && jsFault.value("storage_failure", false),
          "D4 兜底读故障：全量复核读取失败 -> storage_failure");
    check(pMeta->batchWriteCountForTest() == u64BatchesBefore &&
              pMeta->getChunk(strA).has_value() && !pMeta->getChunkGc(strA).has_value() &&
              !pMeta->getChunkGcPending(strA, 1).has_value() &&
              pMeta->chunkMaxGcGeneration(strA) == 0,
          "D4 兜底读故障：整条命令不落盘（无墓碑/任务/水位）");
    const sp::Json jsReplay =
        sp::parseJsonStrict(applyCommandForTest(engine, strCommand), "fallback-scan-replay");
    check(jsReplay.value("ok", false) && jsReplay["response"]["applied"].size() == 1,
          "D4 兜底读故障：恢复后重放整批成功");
    engine.stop();
}

// 同一条 GC 命令走真实 Raft 提交路径：引用点查持续失败（故障注入保持到显式释放）时，
// 命令可被提交（commitIndex 前进）但不得推进 lastApplied；释放后同一日志被重放并追平。
// 判别性：把失败当业务成功跳过会让 applied 越过该条；一次性故障配合自动重试则无法区分
// "失败后未推进"与"重试后已成功"，因此这里使用保持型注入，不依赖单次重试时序。
void testChunkGcV2ReferenceReadFailureBlocksRaftApply(const fs::path &pathRoot) {
    using namespace sp::engine;
    fs::remove_all(pathRoot / "gc-v2-replay-raft");
    sp::Config config = makeEngineConfig(pathRoot / "gc-v2-replay-raft");
    config.m_strNodeId = "node-1";
    config.m_vClusterNodes = {"node-1"};
    DistributedEngine engine(config, manualMetricsComponentsForTest());
    check(engine.start(), "D4 Raft 读故障：引擎启动");
    waitEngineLeader(engine, "D4 Raft 读故障");
    MetaState *pMeta = metaStateForTest(engine);
    (void)applyCommandForTest(engine, cmd::encodeEnableChunkGcV2());
    (void)applyCommandForTest(engine, cmd::encodeEnableChunkRefIndexV2(1));
    (void)applyCommandForTest(engine, cmd::encodeCompleteChunkRefBackfillV2(1));
    check(pMeta->chunkRefIndexV2Ready(), "D4 Raft 读故障：索引点查已启用");
    const std::string strA = sp::sha256Hex("gc-v2-raft-a");
    const std::string strB = sp::sha256Hex("gc-v2-raft-b");
    const std::string strDigestA = seedChunkRecordForGcTest(*pMeta, strA, {"node-1"});
    const std::string strDigestB = seedChunkRecordForGcTest(*pMeta, strB, {"node-1"});
    check(!strDigestA.empty() && !strDigestB.empty(), "D4 Raft 读故障：预置两个块");
    const std::string strCommand =
        cmd::encodeDeleteChunksV2({{strA, 1, strDigestA}, {strB, 1, strDigestB}},
                                  1780007100000);
    // 先让本任期 no-op 提交并施加，建立 commit>0 且 applied==commit 的稳定基线。
    // 停掉引擎后台维护，避免测试期间有其它提交把 applied 推过基线、掩盖目标命令的失败。
    for (int nWaited = 0; nWaited < 500 && raftCommitIndexForTest(engine) == 0; ++nWaited) {
        std::this_thread::sleep_for(std::chrono::milliseconds(10));
    }
    for (int nWaited = 0;
         nWaited < 500 && raftAppliedIndexForTest(engine) < raftCommitIndexForTest(engine);
         ++nWaited) {
        std::this_thread::sleep_for(std::chrono::milliseconds(10));
    }
    check(raftCommitIndexForTest(engine) > 0 &&
              raftAppliedIndexForTest(engine) == raftCommitIndexForTest(engine),
          "D4 Raft 读故障：基线 applied == commit 且已越过本任期 no-op");
    stopEngineBackgroundForTest(engine);
    check(raftApplyCommittedForTest(engine), "D4 Raft 读故障：停后台后追平残余已提交条目");
    const uint64_t u64AppliedBefore = raftAppliedIndexForTest(engine);
    const uint64_t u64CommitBefore = raftCommitIndexForTest(engine);
    check(u64AppliedBefore == u64CommitBefore, "D4 Raft 读故障：停后台后 applied == commit");
    // 保持型注入：直到显式清零前，每次引用点查都失败。
    pMeta->setFailPrefixChecksForTest(true);
    const auto optResult = commitForTest(engine, strCommand);
    check(!optResult.has_value(),
          "D4 Raft 读故障：施加失败，提交等待超时且不返回业务成功");
    for (int nWaited = 0;
         nWaited < 500 && raftCommitIndexForTest(engine) <= u64CommitBefore; ++nWaited) {
        std::this_thread::sleep_for(std::chrono::milliseconds(10));
    }
    check(raftCommitIndexForTest(engine) > u64CommitBefore,
          "D4 Raft 读故障：命令已提交（commitIndex 前进）");
    const uint64_t u64AppliedAfter = raftAppliedIndexForTest(engine);
    check(u64AppliedAfter == u64AppliedBefore,
          "D4 Raft 读故障：失败命令未推进 lastApplied（before=" +
              std::to_string(u64AppliedBefore) + " after=" + std::to_string(u64AppliedAfter) +
              " commit=" + std::to_string(raftCommitIndexForTest(engine)) + " result=" +
              (optResult.has_value() ? *optResult : std::string("<none>")) + "）");
    check(pMeta->getChunk(strA).has_value() && pMeta->getChunk(strB).has_value() &&
              !pMeta->getChunkGc(strA).has_value() &&
              !pMeta->getChunkGcPending(strA, 1).has_value() &&
              pMeta->chunkMaxGcGeneration(strA) == 0,
          "D4 Raft 读故障：已提交未施加期间没有墓碑/任务/水位写入");
    // 释放注入：手动驱动一次已提交日志的重放（后台 ticker 已停，避免自动重试时序）。
    pMeta->setFailPrefixChecksForTest(false);
    check(raftApplyCommittedForTest(engine),
          "D4 Raft 读故障：恢复后重放已提交日志成功");
    check(raftAppliedIndexForTest(engine) == raftCommitIndexForTest(engine) &&
              raftAppliedIndexForTest(engine) > u64AppliedBefore,
          "D4 Raft 读故障：恢复后重放推进 lastApplied 并追平 commit");
    check(!pMeta->getChunk(strA).has_value() && pMeta->getChunkGc(strA).has_value() &&
              pMeta->getChunkGcPending(strA, 1).has_value() &&
              pMeta->chunkMaxGcGeneration(strA) == 1,
          "D4 Raft 读故障：重放后块删除、墓碑/任务/水位一致");
    engine.stop();
}

int runEngineChunkGcV2UnitTests(const fs::path &pathRoot) {
    // B5-6.3-07（D4 第一波）：跨节点 GC 的键族、启用标记、四条 cv=3 命令与保留辅助函数。
    testChunkGcV2KeyAndTaskEncoding();
    testChunkGcV2FlagProtocol(pathRoot);
    testChunkGcV2DeleteMatrix(pathRoot);
    testChunkGcV2DeleteBadInputAndAtomicity(pathRoot);
    testChunkGcV2ReferenceReadFailureDiscardsWholeCommand(pathRoot);
    testChunkGcV2FallbackScanReadFailureDiscardsWholeCommand(pathRoot);
    testChunkGcV2ReferenceReadFailureBlocksRaftApply(pathRoot);
    testChunkGcV2BackfillMatrix(pathRoot);
    testChunkGcV2CompleteMatrix(pathRoot);
    testChunkGcV2RetentionHelperWiring(pathRoot);
    // B5-6.3-07（D4 第二波）：消费切换与零代写入口。
    testChunkGcV2ConsumptionSwitch(pathRoot);
    testChunkGcV2RejectsZeroGenerationReplicaWrite(pathRoot);
    // B5-6.3-07（D4 第二波）：逐副本退役、接收端判据、持久化交错、完成 CAS 与观测。
    testChunkGcRetirePureCriteria();
    testChunkGcRetireAuthorisation(pathRoot);
    testChunkGcRetireSyncFailureRetries(pathRoot);
    testChunkGcRetireCompletionWindow(pathRoot);
    testChunkGcPendingMetrics(pathRoot);
    // B5-6.3-07（D4 第三波，收口）：回填分页与核对、快照携带、8 个崩溃交错、cv 混跑、
    // 不可规范化墓碑的退出路径。
    testChunkGcBackfillPaginationAndReconcile(pathRoot);
    testChunkGcBackfillVersionGateAndDowngrade(pathRoot);
    testChunkGcV2SnapshotCarriesMigrationState(pathRoot);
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
    return runEngineChunkGcV2UnitTests(pathRoot) == 0 ? 0 : 1;
}
