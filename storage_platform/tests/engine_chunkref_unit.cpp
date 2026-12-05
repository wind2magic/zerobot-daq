// 块引用索引（chunkrefs）与 v2 回填/审计（引擎单测，P0-6 按域拆分，纯机械搬移）。
// 测试函数体逐字未改；共享 fixture 见 tests/support/（offline_fixtures 依次包含
// support 与 fixtures）。
#include "support/engine_unit_offline_fixtures.h"
#include "support/engine_unit_entrypoints.h"


// 用例 1：CF 隔离。索引键必须落在独立的 chunkrefs CF（不是 chunks）。判别性：
// 把写入目标 CF 改回 cfChunks → 本断言失败。
void testChunkRefsCfIsolation(const fs::path &pathRoot) {
    using namespace sp::engine;
    fs::remove_all(pathRoot / "chunkrefs-cf");
    sp::Config config = makeEngineConfig(pathRoot / "chunkrefs-cf");
    config.m_strNodeId = "node-1";
    config.m_vClusterNodes = {"node-1"};
    DistributedEngine engine(config, manualMetricsComponentsForTest());
    check(engine.start(), "CF 隔离：引擎启动");
    waitEngineLeader(engine, "CF 隔离");

    // 启用索引标记（cv=2 命令）。
    (void)applyCommandForTest(engine, cmd::encodeSetChunkRefIndexEnabled(true, false));
    const std::string strSha =
        seedChunkAndObject(engine, "cf-isolation-body", "obj-cf-iso", 1780002000000);

    MetaState *pMeta = metaStateForTest(engine);
    // 索引键在 chunkrefs CF（前缀 chunkref/）。
    const std::vector<MetaState::RawEntry> vRefs =
        pMeta->scanGenericWithKeys(MetaState::cfChunkRefs(), std::string(kPrefixChunkRef));
    check(vRefs.size() == 1, "CF 隔离：chunkrefs CF 含 1 条索引键");
    if (!vRefs.empty()) {
        check(vRefs[0].m_strKey == keyChunkRefObject(strSha, "obj-cf-iso", 0),
              "CF 隔离：索引键形状为 chunkref/<chunk>/o/<obj>/<index>");
    }
    // chunks CF 下不得有 chunkref/ 键（前缀是 chunk/、chunkgc/、chunkgen/）。
    const std::vector<MetaState::RawEntry> vInChunks =
        pMeta->scanGenericWithKeys(MetaState::cfChunks(), std::string(kPrefixChunkRef));
    check(vInChunks.empty(), "CF 隔离：chunks CF 不含 chunkref/ 键");
    engine.stop();
}

// 用例 2：门控。标记未启用时 put_object 不写索引键；启用后写。
// 判别性：撤销门控（无条件写索引）→ "未启用时不写" 断言失败。
void testChunkRefsGating(const fs::path &pathRoot) {
    using namespace sp::engine;
    fs::remove_all(pathRoot / "chunkrefs-gate");
    sp::Config config = makeEngineConfig(pathRoot / "chunkrefs-gate");
    config.m_strNodeId = "node-1";
    config.m_vClusterNodes = {"node-1"};
    DistributedEngine engine(config, manualMetricsComponentsForTest());
    check(engine.start(), "门控：引擎启动");
    waitEngineLeader(engine, "门控");

    MetaState *pMeta = metaStateForTest(engine);
    // 标记未启用：put_object 不写索引。
    const std::string strSha =
        seedChunkAndObject(engine, "gating-body", "obj-gate", 1780002000000);
    check(pMeta->scanGenericWithKeys(MetaState::cfChunkRefs(),
                                     std::string(kPrefixChunkRef))
              .empty(),
          "门控：标记未启用时 put_object 不写索引键");
    check(!pMeta->chunkRefIndexEnabled(), "门控：标记初始未启用");

    // 启用标记（cv=2）。之后写新对象即产生索引键。
    (void)applyCommandForTest(engine, cmd::encodeSetChunkRefIndexEnabled(true, false));
    check(pMeta->chunkRefIndexEnabled(), "门控：cv=2 命令启用标记");
    // 再建一个引用同一块的第二对象；启用后它必须写索引。
    ObjectRecord object2;
    object2.m_strObjectId = "obj-gate-2";
    object2.m_strTenant = "proj-cf";
    object2.m_u64Size = std::string("gating-body").size();
    object2.m_u32ChunkCount = 1;
    object2.m_u64Version = 1;
    object2.m_strSha256 = strSha;
    object2.m_vChunks = {{0, strSha, std::string("gating-body").size()}};
    object2.i64CreatedAtMs = 1780002000000;
    (void)applyCommandForTest(engine, cmd::encodePutObject(object2));
    check(pMeta->hasKeyWithPrefix(MetaState::cfChunkRefs(),
                                  keyChunkRefObjectOwnerPrefix(strSha, "obj-gate-2")),
          "门控：启用后 put_object 写索引键");
    engine.stop();
}

// 用例 3：回填前保留全量复核。v2 完成证明未成立（索引不完整）时 delete_chunks 仍正确
// 拒删被引用块——走权威引用的全量复核（collectAuthoritativeChunkRefs）。判别性：把
// delete_chunks 无条件切成点查，在"索引缺"的构造下会误删活块（deleted 变为 1）→ 失败。
void testChunkRefsFullRecheckBeforeBackfill(const fs::path &pathRoot) {
    using namespace sp::engine;
    const int64_t i64NowMs = 1780002000000;
    fs::remove_all(pathRoot / "chunkrefs-recheck");
    sp::Config config = makeEngineConfig(pathRoot / "chunkrefs-recheck");
    config.m_strNodeId = "node-1";
    config.m_vClusterNodes = {"node-1"};
    DistributedEngine engine(config, manualMetricsComponentsForTest());
    check(engine.start(), "回填前复核：引擎启动");
    waitEngineLeader(engine, "回填前复核");

    // 标记未启用：对象已提交但索引键不存在（模拟升级前历史引用）。
    const std::string strSha =
        seedChunkAndObject(engine, "recheck-body", "obj-recheck", i64NowMs);
    MetaState *pMeta = metaStateForTest(engine);
    check(pMeta->scanGenericWithKeys(MetaState::cfChunkRefs(),
                                     std::string(kPrefixChunkRef))
              .empty(),
          "回填前复核：索引为空（标记未启用）");
    check(!pMeta->chunkRefIndexReady(), "回填前复核：索引未就绪");

    // delete_chunks：仍被对象引用 → 必须拒删（全量复核兜底）。
    const sp::Json js = sp::parseJsonStrict(
        applyCommandForTest(engine, cmd::encodeDeleteChunks({{strSha, 1ULL}}, i64NowMs)),
        "recheck delete");
    check(js.value("deleted", 0ULL) == 0 && js["skipped"].size() == 1,
          "回填前复核：索引未就绪时 delete_chunks 走全量复核、拒删被引用块");
    engine.stop();
}

// 用例 4：回填。预置对象但删掉索引键，启用标记并审计/回填后索引补齐，回填完成标志置位。
void testChunkRefsBackfill(const fs::path &pathRoot) {
    using namespace sp::engine;
    const int64_t i64NowMs = 1780002000000;
    fs::remove_all(pathRoot / "chunkrefs-backfill");
    sp::Config config = makeEngineConfig(pathRoot / "chunkrefs-backfill");
    config.m_strNodeId = "node-1";
    config.m_vClusterNodes = {"node-1"};
    DistributedEngine engine(config, manualMetricsComponentsForTest());
    check(engine.start(), "回填：引擎启动");
    waitEngineLeader(engine, "回填");

    // 启用索引标记后建对象（产生索引键），再手工删索引键模拟"历史引用无索引"。
    (void)applyCommandForTest(engine, cmd::encodeSetChunkRefIndexEnabled(true, false));
    const std::string strSha =
        seedChunkAndObject(engine, "backfill-body", "obj-backfill", i64NowMs);
    MetaState *pMeta = metaStateForTest(engine);
    check(pMeta->hasKeyWithPrefix(MetaState::cfChunkRefs(),
                                  keyChunkRefObjectOwnerPrefix(strSha, "obj-backfill")),
          "回填：初始索引存在");
    deleteChunkRefIndexForTest(engine, strSha, "obj-backfill", 0);
    check(!pMeta->hasKeyWithPrefix(MetaState::cfChunkRefs(),
                                   keyChunkRefObjectOwnerPrefix(strSha, "obj-backfill")),
          "回填：索引键已被删（构造不一致）");
    check(!pMeta->chunkRefIndexBackfillComplete(), "回填：回填完成标志初始为假");

    // 审计/回填：分页推进若干轮后补齐缺失的索引键并置回填完成（一轮只推进一页）。
    const int nRepaired = runChunkRefAuditRounds(engine, 256, 8);
    check(nRepaired >= 1, "回填：审计检出缺失并补写（repaired>=1）");
    check(pMeta->hasKeyWithPrefix(MetaState::cfChunkRefs(),
                                  keyChunkRefObjectOwnerPrefix(strSha, "obj-backfill")),
          "回填：索引键被补齐");
    check(pMeta->chunkRefIndexBackfillComplete(), "回填：回填完成标志置位");
    check(pMeta->chunkRefIndexReady(), "回填：回填完成后索引就绪");
    engine.stop();
}

// 用例 5：审计。缺失→补写；多余索引只告警不删。
void testChunkRefsAudit(const fs::path &pathRoot) {
    using namespace sp::engine;
    const int64_t i64NowMs = 1780002000000;
    fs::remove_all(pathRoot / "chunkrefs-audit");
    sp::Config config = makeEngineConfig(pathRoot / "chunkrefs-audit");
    config.m_strNodeId = "node-1";
    config.m_vClusterNodes = {"node-1"};
    DistributedEngine engine(config, manualMetricsComponentsForTest());
    check(engine.start(), "审计：引擎启动");
    waitEngineLeader(engine, "审计");

    (void)applyCommandForTest(engine, cmd::encodeSetChunkRefIndexEnabled(true, false));
    const std::string strSha =
        seedChunkAndObject(engine, "audit-body", "obj-audit", i64NowMs);
    MetaState *pMeta = metaStateForTest(engine);

    // 缺失方向：删索引键，审计必须补回。
    deleteChunkRefIndexForTest(engine, strSha, "obj-audit", 0);
    const int nRepaired = runChunkRefAuditRounds(engine, 256, 8);
    check(nRepaired >= 1, "审计：缺失方向补写");
    check(pMeta->hasKeyWithPrefix(MetaState::cfChunkRefs(),
                                  keyChunkRefObjectOwnerPrefix(strSha, "obj-audit")),
          "审计：缺失索引已补回");

    // 多余方向：手工写入一个没有任何主记录引用的索引键（伪造 chunk_id）。
    const std::string strOrphanChunk = sp::sha256Hex("orphan-chunk-not-referenced");
    check(pMeta->putGeneric(MetaState::cfChunkRefs(),
                            keyChunkRefObject(strOrphanChunk, "obj-absent", 0),
                            sp::dumpJson({{"owner_kind", "o"}, {"owner_id", "obj-absent"}})),
          "审计：写入多余索引键");
    // 索引核对阶段（分页的最后一个阶段）需要再走完一轮全扫描才会看到这条多余索引。
    (void)runChunkRefAuditRounds(engine, 256, 8);
    check(pMeta->hasKeyWithPrefix(MetaState::cfChunkRefs(),
                                  keyChunkRefObjectOwnerPrefix(strOrphanChunk, "obj-absent")),
          "审计：多余索引只告警、绝不删除（保留）");
    check(sp::Metrics::instance().render().find("sp_chunkref_orphan_total") != std::string::npos,
          "审计：多余索引发 sp_chunkref_orphan_total 告警指标");
    engine.stop();
}

// 用例 6：快照。chunkrefs 随 v2 快照往返；旧格式快照（无该 CF）恢复后该 CF 被清空、
// 索引未就绪。判别性：不做"清空本地 chunkrefs"→ 恢复后仍残留旧索引（断言失败）。
void testChunkRefsSnapshot(const fs::path &pathRoot) {
    using namespace sp::engine;
    const int64_t i64NowMs = 1780002000000;
    fs::remove_all(pathRoot / "chunkrefs-snap-src");
    sp::Config configSrc = makeEngineConfig(pathRoot / "chunkrefs-snap-src");
    configSrc.m_strNodeId = "node-1";
    configSrc.m_vClusterNodes = {"node-1"};
    DistributedEngine engine(configSrc, manualMetricsComponentsForTest());
    check(engine.start(), "快照：引擎启动");
    waitEngineLeader(engine, "快照");
    (void)applyCommandForTest(engine, cmd::encodeSetChunkRefIndexEnabled(true, true));
    const std::string strSha =
        seedChunkAndObject(engine, "snap-body", "obj-snap", i64NowMs);
    MetaState *pMeta = metaStateForTest(engine);
    check(pMeta->hasKeyWithPrefix(MetaState::cfChunkRefs(),
                                  keyChunkRefObjectOwnerPrefix(strSha, "obj-snap")),
          "快照：源节点有索引键");
    const std::string strSnapshot = pMeta->snapshotJson();
    engine.stop();

    // 新库恢复同一快照：索引键随快照往返。
    fs::remove_all(pathRoot / "chunkrefs-snap-dst");
    MetaState restored(makeEngineConfig(pathRoot / "chunkrefs-snap-dst"), "node-2");
    restored.open();
    check(restored.restoreSnapshotJson(strSnapshot), "快照：恢复成功");
    check(restored.hasKeyWithPrefix(MetaState::cfChunkRefs(),
                                    keyChunkRefObjectOwnerPrefix(strSha, "obj-snap")),
          "快照：chunkrefs 随 v2 快照往返");
    check(restored.chunkRefIndexReady(), "快照：回填完成标志随快照往返（索引就绪）");

    // 旧 v2 快照（无 chunkrefs CF、也无功能标记）：恢复后清空本地残留索引、索引未就绪。
    // 由一台"从未启用索引的旧节点"导出：对象直接写入（不写索引键），故快照的 meta 里
    // 没有 feature/chunkref_index、data 里没有 chunkrefs——正是裁决描述的旧产物。
    MetaState oldSrc(makeEngineConfig(pathRoot / "chunkrefs-snap-oldsrc"), "node-old");
    oldSrc.open();
    ObjectRecord oldObj;
    oldObj.m_strObjectId = "obj-old";
    oldObj.m_strTenant = "proj-cf";
    oldObj.m_u64Size = std::string("snap-body").size();
    oldObj.m_u32ChunkCount = 1;
    oldObj.m_u64Version = 1;
    oldObj.m_strSha256 = strSha;
    oldObj.m_eState = ObjectState::kCommitted;
    oldObj.m_vChunks = {{0, strSha, std::string("snap-body").size()}};
    oldSrc.putObject(oldObj);
    // 新二进制导出**总是**枚举全部六个 CF（含空的 chunkrefs 数组）；"缺 chunkrefs"的
    // 快照只可能来自旧二进制。这里删掉该数组以精确模拟旧产物（其余字段保持合法 v2）。
    sp::Json jsOld = sp::parseJsonStrict(oldSrc.snapshotJson(), "snapshot");
    jsOld["data"].erase("chunkrefs");
    check(!jsOld["data"].contains("chunkrefs"), "快照：构造的旧快照确无 chunkrefs");
    const std::string strOldSnapshot = sp::dumpJson(jsOld);
    oldSrc.close();

    MetaState target(makeEngineConfig(pathRoot / "chunkrefs-snap-old"), "node-3");
    target.open();
    // 先写入"残留索引"（模拟旧节点本地已有索引）。
    check(target.putGeneric(MetaState::cfChunkRefs(),
                            keyChunkRefObject(strSha, "obj-old", 0),
                            sp::dumpJson({{"owner_kind", "o"}, {"owner_id", "obj-old"}})),
          "快照：目标库预置残留索引键");
    check(target.hasKeyWithPrefix(MetaState::cfChunkRefs(),
                                  keyChunkRefObjectOwnerPrefix(strSha, "obj-old")),
          "快照：目标库确有残留索引键");
    check(target.restoreSnapshotJson(strOldSnapshot), "快照：旧格式（无 chunkrefs）恢复成功");
    check(!target.hasKeyWithPrefix(MetaState::cfChunkRefs(),
                                   keyChunkRefObjectOwnerPrefix(strSha, "obj-old")),
          "快照：旧格式恢复清空本地残留 chunkrefs（不合并本地索引）");
    check(!target.chunkRefIndexReady(), "快照：旧格式恢复后索引未就绪");
    target.close();

    // 未知 CF 名必须拒绝（不可静默跳过）。判别性：把校验改回静默跳过 → 本断言失败
    //（恢复会"成功"并把未知 CF 悄悄丢弃）。用一个**合法 v2 快照**派生，只多出未知 CF 名，
    // 确保拒绝的原因是未知 CF（而非条目形状）。
    MetaState target2(makeEngineConfig(pathRoot / "chunkrefs-snap-unknown"), "node-4");
    target2.open();
    sp::Json jsUnknown = sp::parseJsonStrict(strSnapshot, "snapshot");
    jsUnknown["data"]["mystery_cf"] = sp::Json::array();
    const std::string strUnknownSnapshot = sp::dumpJson(jsUnknown);
    check(!target2.restoreSnapshotJson(strUnknownSnapshot),
          "快照：未知 CF 名必须拒绝恢复（不静默跳过）");
    target2.close();
}

// 用例 7：cv=2。set_chunkref_index_enabled 命令带 cv=2；旧业务命令仍 cv=1。
void testChunkRefCommandVersion(const fs::path &pathRoot) {
    using namespace sp::engine;
    fs::remove_all(pathRoot / "chunkrefs-cv");
    sp::Config config = makeEngineConfig(pathRoot / "chunkrefs-cv");
    config.m_strNodeId = "node-1";
    config.m_vClusterNodes = {"node-1"};
    DistributedEngine engine(config, manualMetricsComponentsForTest());
    check(engine.start(), "cv=2：引擎启动");
    waitEngineLeader(engine, "cv=2");

    // 本节点支持到 cv=3（cv=2 命令集仍是 2，见 testCommandVersionPerOpMinimumNotGlobal）。
    check(cmd::kCurrentCommandVersion >= 4,
          ("cv=2：本节点可理解的最高命令版本不低于 4（当前 " +
           std::to_string(cmd::kCurrentCommandVersion) + "）").c_str());
    check(cmd::kAdminIndexCommandVersion == 2, "cv=2：cv=2 命令集的登记值固定为 2");
    // 标记命令显式带 cv=2。
    const std::string strFlagCmd = cmd::encodeSetChunkRefIndexEnabled(true, false);
    check(sp::parseJsonStrict(strFlagCmd, "flag cmd").value("cv", 0ULL) == 2ULL,
          "cv=2：set_chunkref_index_enabled 带 cv=2");
    // 补偿写命令也 cv=2。
    const std::string strRepairCmd = cmd::encodeRepairChunkRefs({});
    check(sp::parseJsonStrict(strRepairCmd, "repair cmd").value("cv", 0ULL) == 2ULL,
          "cv=2：repair_chunk_refs 带 cv=2");
    // 旧业务命令仍 cv=1（不因常量升到 2 而误标）。
    const std::string strOldCmd = cmd::encodePutObject(ObjectRecord{});
    check(sp::parseJsonStrict(strOldCmd, "old cmd").value("cv", 0ULL) == 1ULL,
          "cv=2：旧业务命令仍以 cv=1 编码");
    // cv=2 命令可以正常 apply（本节点支持）。
    const std::string strApplied =
        applyCommandForTest(engine, cmd::encodeSetChunkRefIndexEnabled(true, true));
    check(strApplied.find("apply_halted") == std::string::npos,
          "cv=2：本节点可施加 cv=2 命令（不 halt）");
    check(metaStateForTest(engine)->chunkRefIndexReady(), "cv=2：标记命令生效");
    engine.stop();
}

// 用例 V2-1（§4.1）：权威引用枚举覆盖四类来源。判别性：审计只按"已 COMMITTED
// 对象的内嵌引用"补写（旧实现）→ 独立引用记录 / 未 purge 墓碑 / 会话分片 / 重叠 owner
// 四类断言全部失败。
void testChunkRefsV2UnifiedSources(const fs::path &pathRoot) {
    using namespace sp::engine;
    const int64_t i64NowMs = 1780002000000;
    fs::remove_all(pathRoot / "chunkrefs-v2-sources");
    sp::Config config = makeEngineConfig(pathRoot / "chunkrefs-v2-sources");
    config.m_strNodeId = "node-1";
    config.m_vClusterNodes = {"node-1"};
    DistributedEngine engine(config, manualMetricsComponentsForTest());
    check(engine.start(), "V2-1：引擎启动");
    waitEngineLeader(engine, "V2-1");
    MetaState *pMeta = metaStateForTest(engine);

    // 存量现场（启用前写入，索引键一律缺失）。
    const std::string strAsm = seedLegacyChunkOnly(engine, "v2-src-asm", i64NowMs);
    seedStandaloneChunkRef(engine, "obj-asm", 0, strAsm, 11);  // 独立引用、无对象记录
    const std::string strTomb = seedLegacyChunkOnly(engine, "v2-src-tomb", i64NowMs);
    seedLegacyObject(engine, "obj-tomb", strTomb, 12, ObjectState::kDeleted);  // 未 purge 墓碑
    const std::string strSession = seedLegacyChunkOnly(engine, "v2-src-session", i64NowMs);
    check(pMeta->putUploadSession("proj-cf", "up-v2",
                                  sp::dumpJson(
                                      {{"upload_id", "up-v2"},
                                       {"project_id", "proj-cf"},
                                       {"state", "OPEN"},
                                       {"expires_at", "2099-01-01T00:00:00Z"},
                                       {"parts", sp::Json::array({sp::Json{{"number", 0},
                                                                           {"size", 14},
                                                                           {"sha256", strSession}}})}})),
          "V2-1：预置 OPEN 会话（分片引用无索引）");
    // 重叠 owner：同一 (object, index) 由内嵌引用与独立记录指向**不同**块。
    const std::string strEmbed = seedLegacyChunkOnly(engine, "v2-src-embed", i64NowMs);
    const std::string strStandalone = seedLegacyChunkOnly(engine, "v2-src-standalone", i64NowMs);
    seedLegacyObject(engine, "obj-overlap", strEmbed, 15, ObjectState::kCommitted);
    seedStandaloneChunkRef(engine, "obj-overlap", 0, strStandalone, 16);

    check(!chunkRefV2EnabledForTest(engine), "V2-1：v2 标记初始未启用");
    static_cast<void>(applyCommandForTest(
        engine, chunkRefV2Cmd(kEnableChunkRefIndexV2, {{"generation", 1ULL}})));
    check(chunkRefV2EnabledForTest(engine) && chunkRefV2GenerationForTest(engine) == 1ULL,
          "V2-1：启用命令建立 v2 schema 与回填代次 1");
    check(!chunkRefV2CompleteForTest(engine), "V2-1：启用后完成标记为假（回填中）");

    const int nRounds = drainChunkRefAuditV2(engine, 64, 40);
    check(nRounds > 0, "V2-1：有限轮次内完成 v2 回填");
    check(objectChunkRefIndexPresent(engine, strAsm, "obj-asm", 0),
          "V2-1：独立对象块引用（无对象记录 / 装配中间阶段）被回填");
    check(objectChunkRefIndexPresent(engine, strTomb, "obj-tomb", 0),
          "V2-1：未 purge 的 DELETED 对象内嵌引用被回填");
    check(sessionChunkRefIndexPresent(engine, strSession, "proj-cf", "up-v2", 0),
          "V2-1：OPEN 会话分片引用被回填");
    check(objectChunkRefIndexPresent(engine, strEmbed, "obj-overlap", 0) &&
              objectChunkRefIndexPresent(engine, strStandalone, "obj-overlap", 0),
          "V2-1：重叠 owner 取并集（一个来源缺失不抵消另一个仍有效的引用）");
    engine.stop();
}

// 用例 V2-2（§4.1）：真分页 + 收敛。判别性：先全量 listObjects()/扫描成 vector 再
// 截断（旧实现）→ 单轮扫描条目 = 全量（> 256）且每轮重回头部，完成标记永不置位。
void testChunkRefsV2PaginatedConvergence(const fs::path &pathRoot) {
    using namespace sp::engine;
    constexpr int kObjects = 300;
    const int64_t i64NowMs = 1780002000000;
    fs::remove_all(pathRoot / "chunkrefs-v2-page");
    sp::Config config = makeEngineConfig(pathRoot / "chunkrefs-v2-page");
    config.m_strNodeId = "node-1";
    config.m_vClusterNodes = {"node-1"};
    DistributedEngine engine(config, manualMetricsComponentsForTest());
    check(engine.start(), "V2-2：引擎启动");
    waitEngineLeader(engine, "V2-2");
    MetaState *pMeta = metaStateForTest(engine);

    for (int nIndex = 0; nIndex < kObjects; ++nIndex) {
        const std::string strSuffix = std::to_string(1000 + nIndex);
        const std::string strSha =
            seedLegacyChunkOnly(engine, "v2-page-body-" + strSuffix, i64NowMs);
        seedLegacyObject(engine, "obj-page-" + strSuffix, strSha, 1, ObjectState::kCommitted);
    }
    static_cast<void>(applyCommandForTest(
        engine, chunkRefV2Cmd(kEnableChunkRefIndexV2, {{"generation", 7ULL}})));

    int nRounds = 0;
    uint64_t u64MaxPerRound = 0;
    uint64_t u64TotalScans = 0;
    for (; nRounds < 60 && !chunkRefV2CompleteForTest(engine); ++nRounds) {
        pMeta->resetScanCounter();
        static_cast<void>(auditChunkRefsForTest(engine, 64));
        const uint64_t u64Delta = pMeta->scanCounter();
        u64TotalScans += u64Delta;
        u64MaxPerRound = std::max(u64MaxPerRound, u64Delta);
    }
    check(chunkRefV2CompleteForTest(engine), "V2-2：分页审计在有限轮次内收敛并置完成标记");
    check(nRounds >= 2, "V2-2：300 对象 + 每轮 64 上限必须跨多轮（不是一次全量对账）");
    check(u64MaxPerRound <= 256,
          "V2-2：单轮扫描条目有界（RocksDB Seek 真分页，不全量扫描后截断）");
    check(u64TotalScans <=
              6ULL * static_cast<uint64_t>(kObjects) + 32ULL * static_cast<uint64_t>(nRounds),
          "V2-2：累计扫描不随轮数线性增长（游标推进，不每轮重回头部）");
    check(chunkRefV2GenerationForTest(engine) == 7ULL, "V2-2：完成标记属于当前回填代次");
    engine.stop();
}

// 用例 V2-3（§4.1 门控，判别性 ①）：旧 backfill_complete=true **不是**新 schema 的
// 完整性证明。判别性：把点查门控降级回旧 chunkRefIndexReady() → 本用例 deleted=1（误删仍被
// 引用的块）→ 断言失败。
void testChunkRefsV2GateIgnoresLegacyReady(const fs::path &pathRoot) {
    using namespace sp::engine;
    const int64_t i64NowMs = 1780002000000;
    fs::remove_all(pathRoot / "chunkrefs-v2-gate");
    sp::Config config = makeEngineConfig(pathRoot / "chunkrefs-v2-gate");
    config.m_strNodeId = "node-1";
    config.m_vClusterNodes = {"node-1"};
    DistributedEngine engine(config, manualMetricsComponentsForTest());
    check(engine.start(), "V2-3：引擎启动");
    waitEngineLeader(engine, "V2-3");
    MetaState *pMeta = metaStateForTest(engine);

    // 存量：对象引用块，索引键缺失；随后旧审计（或旧节点）把旧 ready 错误置真。
    const std::string strSha = seedLegacyChunkOnly(engine, "v2-gate-body", i64NowMs);
    seedLegacyObject(engine, "obj-v2-gate", strSha, 12, ObjectState::kCommitted);
    static_cast<void>(applyCommandForTest(engine, cmd::encodeSetChunkRefIndexEnabled(true, true)));
    check(pMeta->chunkRefIndexReady(), "V2-3：旧 ready 已置位（模拟旧审计的错误完成）");
    check(!chunkRefV2EnabledForTest(engine), "V2-3：v2 schema 尚未启用");

    const sp::Json js = sp::parseJsonStrict(
        applyCommandForTest(engine, cmd::encodeDeleteChunks({{strSha, 1ULL}}, i64NowMs)),
        "v2 gate delete");
    check(js.value("deleted", 0ULL) == 0,
          "V2-3：v2 未激活时不得信任旧 ready，仍被引用的块必须跳过删除");
    check(pMeta->getChunk(strSha).has_value(), "V2-3：块记录保留（未误删）");
    engine.stop();
}

// 用例 V2-4（§4.1 游标，判别性 ②）：代次变化必须废弃本地游标并从头重扫。
// 判别性：去掉游标的"回填代次 + Leader 代次"复核 → 游标从旧位置继续，头部重新缺失的索引
// 永不被补齐（本断言失败），而完成标记仍会被置位——正是"本地游标被当成复制完成证据"。
void testChunkRefsV2CursorGenerationRecheck(const fs::path &pathRoot) {
    using namespace sp::engine;
    const int64_t i64NowMs = 1780002000000;
    fs::remove_all(pathRoot / "chunkrefs-v2-cursor");
    sp::Config config = makeEngineConfig(pathRoot / "chunkrefs-v2-cursor");
    config.m_strNodeId = "node-1";
    config.m_vClusterNodes = {"node-1"};
    DistributedEngine engine(config, manualMetricsComponentsForTest());
    check(engine.start(), "V2-4：引擎启动");
    waitEngineLeader(engine, "V2-4");

    // 键序最前的独立引用记录 + 两个对象记录：首轮（每轮 1 条）只补第一个 owner。
    const std::string strHead = seedLegacyChunkOnly(engine, "v2-cursor-head", i64NowMs);
    seedStandaloneChunkRef(engine, "obj-cur-a", 0, strHead, 13);
    const std::string strMid = seedLegacyChunkOnly(engine, "v2-cursor-mid", i64NowMs);
    seedLegacyObject(engine, "obj-cur-b", strMid, 14, ObjectState::kCommitted);
    const std::string strTail = seedLegacyChunkOnly(engine, "v2-cursor-tail", i64NowMs);
    seedLegacyObject(engine, "obj-cur-c", strTail, 15, ObjectState::kCommitted);

    static_cast<void>(applyCommandForTest(
        engine, chunkRefV2Cmd(kEnableChunkRefIndexV2, {{"generation", 1ULL}})));
    static_cast<void>(auditChunkRefsForTest(engine, 1));
    check(objectChunkRefIndexPresent(engine, strHead, "obj-cur-a", 0),
          "V2-4：首轮按页上限只处理第一条记录（分页生效）");
    check(!chunkRefV2CompleteForTest(engine), "V2-4：首轮远未完成");

    // 头部索引再次缺失 + 回填代次提升：本地游标不是复制完成证据，必须作废重扫。
    deleteChunkRefIndexForTest(engine, strHead, "obj-cur-a", 0);
    static_cast<void>(applyCommandForTest(
        engine, chunkRefV2Cmd(kEnableChunkRefIndexV2, {{"generation", 2ULL}})));
    check(chunkRefV2GenerationForTest(engine) == 2ULL, "V2-4：回填代次提升到 2");
    check(!chunkRefV2CompleteForTest(engine), "V2-4：新一代次重新回到回填中");

    const int nRounds = drainChunkRefAuditV2(engine, 64, 40);
    check(nRounds > 0, "V2-4：代次 2 的扫描在有限轮次内完成");
    check(chunkRefV2GenerationForTest(engine) == 2ULL, "V2-4：完成标记属于当前代次 2");
    check(objectChunkRefIndexPresent(engine, strHead, "obj-cur-a", 0),
          "V2-4：代次变化必须废弃本地游标并从头重扫（否则头部缺失索引永不被补齐）");
    engine.stop();
}

// 用例 V2-5（§4.1）：修复命令携带代次/owner/预期主引用，apply 复核当前复制状态后
// 才补写；重放幂等。判别性：apply 不做复核（只看命令携带的 owner）→ 已被 purge 的 owner
// 会被写回孤立索引 → "不得写回孤立索引"断言失败。
void testChunkRefsV2RepairApplyRecheck(const fs::path &pathRoot) {
    using namespace sp::engine;
    const int64_t i64NowMs = 1780002000000;
    fs::remove_all(pathRoot / "chunkrefs-v2-repair");
    sp::Config config = makeEngineConfig(pathRoot / "chunkrefs-v2-repair");
    config.m_strNodeId = "node-1";
    config.m_vClusterNodes = {"node-1"};
    DistributedEngine engine(config, manualMetricsComponentsForTest());
    check(engine.start(), "V2-5：引擎启动");
    waitEngineLeader(engine, "V2-5");

    static_cast<void>(applyCommandForTest(
        engine, chunkRefV2Cmd(kEnableChunkRefIndexV2, {{"generation", 3ULL}})));

    // 编码器与最低版本登记必须同批一致（§3.1）：新命令是 cv=3，登记表用**字面** 3（不引用
    // "当前版本常量"）。wire 契约不只靠手工构造的字符串自证——这里直接断言被测编码器。
    check(cmd::kChunkRefIndexV2CommandVersion == 3ULL, "V2-5：v2 命令集登记值为字面 3");
    check(cmd::minimumCommandVersionForOp(cmd::kEnableChunkRefIndexV2) == 3ULL &&
              cmd::minimumCommandVersionForOp(cmd::kRepairChunkRefsV2) == 3ULL &&
              cmd::minimumCommandVersionForOp(cmd::kCompleteChunkRefBackfillV2) == 3ULL,
          "V2-5：三条 v2 命令在登记表里都是 cv=3（不随最高版本常量漂移）");
    check(sp::parseJsonStrict(cmd::encodeEnableChunkRefIndexV2(3), "enc").value("cv", 0ULL) == 3ULL &&
              sp::parseJsonStrict(cmd::encodeRepairChunkRefsV2(3, {}), "enc").value("cv", 0ULL) ==
                  3ULL &&
              sp::parseJsonStrict(cmd::encodeCompleteChunkRefBackfillV2(3), "enc").value("cv", 0ULL) ==
                  3ULL,
          "V2-5：三条 v2 命令编码为 cv=3");
    check(sp::parseJsonStrict(cmd::encodeCompleteChunkRefBackfillV2(11), "enc")
                  .value("generation", 0ULL) == 11ULL,
          "V2-5：完成命令携带预期代次");
    // 旧 cv=2 完成命令绝不能让新代次"被完成"（§3.2：旧 complete=true 不提升新索引进度）。
    static_cast<void>(applyCommandForTest(engine, cmd::encodeSetChunkRefIndexEnabled(true, true)));
    check(!chunkRefV2CompleteForTest(engine), "V2-5：旧 cv=2 完成命令不得设置 v2 代次完成");

    // (a) owner 已被 purge（既无对象记录、也无独立引用记录）：不得补写孤立索引。
    const std::string strGhost = seedLegacyChunkOnly(engine, "v2-repair-ghost", i64NowMs);
    const sp::Json jsGhost = {{"chunk_id", strGhost},
                              {"owner_kind", "o"},
                              {"owner_id", "obj-purged"},
                              {"index", 0},
                              {"expected_chunk_id", strGhost}};
    static_cast<void>(applyCommandForTest(
        engine, chunkRefV2Cmd(kRepairChunkRefsV2,
                              {{"generation", 3ULL}, {"owners", sp::Json::array({jsGhost})}})));
    check(!objectChunkRefIndexPresent(engine, strGhost, "obj-purged", 0),
          "V2-5：apply 复核后拒绝为已 purge 的 owner 写回孤立索引");

    // (b) 有效 owner：独立引用记录在 → 补写；同一条命令重放两次结果一致（幂等）。
    const std::string strLive = seedLegacyChunkOnly(engine, "v2-repair-live", i64NowMs);
    seedStandaloneChunkRef(engine, "obj-live", 0, strLive, 17);
    const sp::Json jsLive = {{"chunk_id", strLive},
                             {"owner_kind", "o"},
                             {"owner_id", "obj-live"},
                             {"index", 0},
                             {"expected_chunk_id", strLive}};
    const std::string strRepair = chunkRefV2Cmd(
        kRepairChunkRefsV2, {{"generation", 3ULL}, {"owners", sp::Json::array({jsLive})}});
    static_cast<void>(applyCommandForTest(engine, strRepair));
    check(objectChunkRefIndexPresent(engine, strLive, "obj-live", 0),
          "V2-5：主记录仍声明该引用时补写索引");
    const std::string strReplay = applyCommandForTest(engine, strRepair);
    check(strReplay.find("apply_halted") == std::string::npos,
          "V2-5：同一条修复命令重放不 halt（幂等）");
    check(objectChunkRefIndexPresent(engine, strLive, "obj-live", 0),
          "V2-5：重放后索引键仍唯一存在");

    // (c) 代次不匹配：整条命令不写（避免旧代次扫描的迟到补偿污染新代次索引）。
    const std::string strStale = seedLegacyChunkOnly(engine, "v2-repair-stale", i64NowMs);
    seedStandaloneChunkRef(engine, "obj-stale", 0, strStale, 18);
    const sp::Json jsStale = {{"chunk_id", strStale},
                              {"owner_kind", "o"},
                              {"owner_id", "obj-stale"},
                              {"index", 0},
                              {"expected_chunk_id", strStale}};
    static_cast<void>(applyCommandForTest(
        engine, chunkRefV2Cmd(kRepairChunkRefsV2,
                              {{"generation", 99ULL}, {"owners", sp::Json::array({jsStale})}})));
    check(!objectChunkRefIndexPresent(engine, strStale, "obj-stale", 0),
          "V2-5：代次不匹配的补偿命令不得写入");

    // (d) 完成标记携带预期代次：不一致必须拒绝，一致才置位。
    static_cast<void>(applyCommandForTest(
        engine, chunkRefV2Cmd(kCompleteChunkRefBackfillV2, {{"generation", 7ULL}})));
    check(!chunkRefV2CompleteForTest(engine), "V2-5：预期代次不一致的完成命令被拒绝");
    static_cast<void>(applyCommandForTest(
        engine, chunkRefV2Cmd(kCompleteChunkRefBackfillV2, {{"generation", 3ULL}})));
    check(chunkRefV2CompleteForTest(engine), "V2-5：预期代次一致的完成命令置位");
    engine.stop();
}

// 用例 V2-6（§4.1）：完成证明成立后才从全量复核切到点查；多余索引保留并诊断。
void testChunkRefsV2PointQueryAfterCompletion(const fs::path &pathRoot) {
    using namespace sp::engine;
    const int64_t i64NowMs = 1780002000000;
    fs::remove_all(pathRoot / "chunkrefs-v2-point");
    sp::Config config = makeEngineConfig(pathRoot / "chunkrefs-v2-point");
    config.m_strNodeId = "node-1";
    config.m_vClusterNodes = {"node-1"};
    DistributedEngine engine(config, manualMetricsComponentsForTest());
    check(engine.start(), "V2-6：引擎启动");
    waitEngineLeader(engine, "V2-6");
    MetaState *pMeta = metaStateForTest(engine);

    // 50 个存量对象（索引缺）+ 1 个无引用块。
    for (int nIndex = 0; nIndex < 50; ++nIndex) {
        const std::string strSuffix = std::to_string(2000 + nIndex);
        const std::string strSha =
            seedLegacyChunkOnly(engine, "v2-point-body-" + strSuffix, i64NowMs);
        seedLegacyObject(engine, "obj-point-" + strSuffix, strSha, 1, ObjectState::kCommitted);
    }
    const std::string strOrphan = seedLegacyChunkOnly(engine, "v2-point-orphan", i64NowMs);
    static_cast<void>(applyCommandForTest(
        engine, chunkRefV2Cmd(kEnableChunkRefIndexV2, {{"generation", 5ULL}})));
    const int nRounds = drainChunkRefAuditV2(engine, 64, 40);
    check(nRounds > 0, "V2-6：回填完成");

    // 完成后点查：删除无引用块成功；且本次 apply 的扫描代价与仓库规模无关（点查）。
    pMeta->resetScanCounter();
    const sp::Json jsOrphan = sp::parseJsonStrict(
        applyCommandForTest(engine, cmd::encodeDeleteChunks({{strOrphan, 1ULL}}, i64NowMs)),
        "v2 point delete");
    const uint64_t u64ApplyScans = pMeta->scanCounter();
    check(jsOrphan.value("deleted", 0ULL) == 1ULL, "V2-6：完成证明成立后无引用块可回收");
    check(u64ApplyScans <= 8,
          "V2-6：apply 走 chunkrefs 点查（扫描条目 O(命令块数)，与仓库规模无关）");

    // 仍被引用的块：点查判定必须跳过（不得因索引少而误删）。
    const std::string strKept = sp::sha256Hex("v2-point-body-2000");
    const sp::Json jsKept = sp::parseJsonStrict(
        applyCommandForTest(engine, cmd::encodeDeleteChunks({{strKept, 1ULL}}, i64NowMs)),
        "v2 point keep");
    check(jsKept.value("deleted", 0ULL) == 0ULL, "V2-6：点查判定跳过仍被引用的块");

    // 多余索引（无任何主记录声明）：保留 + 诊断，不阻塞完成。
    const std::string strExtra = sp::sha256Hex("v2-point-extra-index");
    check(pMeta->putGeneric(MetaState::cfChunkRefs(), keyChunkRefObject(strExtra, "obj-absent", 0),
                            sp::dumpJson({{"owner_kind", "o"}, {"owner_id", "obj-absent"}})),
          "V2-6：写入多余索引键");
    static_cast<void>(auditChunkRefsForTest(engine, 64));
    check(pMeta->hasKeyWithPrefix(MetaState::cfChunkRefs(),
                                  keyChunkRefObjectOwnerPrefix(strExtra, "obj-absent")),
          "V2-6：多余引用保留（只诊断不删除）");
    engine.stop();
}

// 用例 V2-7（§4.1）：无法解码的权威记录必须阻止完成并报告原因（保留块）。
void testChunkRefsV2DecodeFailureBlocksCompletion(const fs::path &pathRoot) {
    using namespace sp::engine;
    const int64_t i64NowMs = 1780002000000;
    fs::remove_all(pathRoot / "chunkrefs-v2-decode");
    sp::Config config = makeEngineConfig(pathRoot / "chunkrefs-v2-decode");
    config.m_strNodeId = "node-1";
    config.m_vClusterNodes = {"node-1"};
    DistributedEngine engine(config, manualMetricsComponentsForTest());
    check(engine.start(), "V2-7：引擎启动");
    waitEngineLeader(engine, "V2-7");
    MetaState *pMeta = metaStateForTest(engine);

    const std::string strGood = seedLegacyChunkOnly(engine, "v2-decode-good", i64NowMs);
    seedStandaloneChunkRef(engine, "obj-decode-good", 0, strGood, 14);
    // 坏记录：声明属于 object/<id>/chunk/<index> 族，但值不是合法 ChunkRef。
    check(pMeta->putGeneric(MetaState::cfMeta(), keyObjectChunk("obj-decode-bad", 0),
                            "not-a-chunkref"),
          "V2-7：预置无法解码的权威记录");

    static_cast<void>(applyCommandForTest(
        engine, chunkRefV2Cmd(kEnableChunkRefIndexV2, {{"generation", 1ULL}})));
    static_cast<void>(drainChunkRefAuditV2(engine, 64, 10));
    check(objectChunkRefIndexPresent(engine, strGood, "obj-decode-good", 0),
          "V2-7：可解码的引用仍被回填");
    check(!chunkRefV2CompleteForTest(engine),
          "V2-7：存在无法解码的权威记录时不得宣称回填完成");
    engine.stop();
}

// 用例 V2-9（§4.1 大对象/大会话分段）：单条记录本身就超过单页字节预算时，扫描
// 必须仍能在有限轮次内收敛——游标不得停在同一键上。判别性：去掉"字节上限命中时的前瞻
// Seek"（把游标设为最后一条自身）→ 阶段永远推不进，本用例在轮数上限内无法完成。
void testChunkRefsV2ByteBudgetLiveness(const fs::path &pathRoot) {
    using namespace sp::engine;
    constexpr int kRefs = 5;
    const int64_t i64NowMs = 1780002000000;
    fs::remove_all(pathRoot / "chunkrefs-v2-bytes");
    sp::Config config = makeEngineConfig(pathRoot / "chunkrefs-v2-bytes");
    config.m_strNodeId = "node-1";
    config.m_vClusterNodes = {"node-1"};
    DistributedEngine engine(config, manualMetricsComponentsForTest());
    check(engine.start(), "V2-9：引擎启动");
    waitEngineLeader(engine, "V2-9");

    // 一个含 5 个块引用的对象记录（索引全缺）；把单页字节预算压到远小于该记录。
    ObjectRecord record;
    record.m_strObjectId = "obj-bytes";
    record.m_strTenant = "proj-cf";
    record.m_u64Size = static_cast<uint64_t>(kRefs);
    record.m_u32ChunkCount = static_cast<uint32_t>(kRefs);
    record.m_u64Version = 1;
    record.m_eState = ObjectState::kCommitted;
    record.i64CreatedAtMs = i64NowMs;
    std::vector<std::string> vShas;
    for (int nIndex = 0; nIndex < kRefs; ++nIndex) {
        const std::string strSha =
            seedLegacyChunkOnly(engine, "v2-bytes-body-" + std::to_string(nIndex), i64NowMs);
        vShas.push_back(strSha);
        record.m_vChunks.push_back({static_cast<uint32_t>(nIndex), strSha, 1});
    }
    check(metaStateForTest(engine)->putObject(record), "V2-9：预置含多个块引用的对象记录");
    setChunkRefPageByteBudgetForTest(engine, 16);  // 16 字节 << 单条记录体积
    static_cast<void>(applyCommandForTest(
        engine, chunkRefV2Cmd(kEnableChunkRefIndexV2, {{"generation", 9ULL}})));

    const int nRounds = drainChunkRefAuditV2(engine, 64, 60);
    check(nRounds > 0, "V2-9：单条记录超过字节预算时扫描仍能在有限轮次内收敛");
    bool bAllRepaired = true;
    for (int nIndex = 0; nIndex < kRefs; ++nIndex) {
        bAllRepaired = bAllRepaired &&
                       objectChunkRefIndexPresent(engine, vShas[static_cast<size_t>(nIndex)],
                                                  "obj-bytes", static_cast<uint32_t>(nIndex));
    }
    check(bAllRepaired, "V2-9：大对象内部的每条引用都被回填（owner 偏移分段）");
    check(chunkRefV2CompleteForTest(engine), "V2-9：字节预算触顶不阻止完成证明");
    engine.stop();
}

// 用例 V2-8（§4.1 持久化/重放边界）：v2 标记随快照往返、随引擎重启保留；旧快照缺键 =
// 未启用（点查门控回到全量复核）。
void testChunkRefsV2Persistence(const fs::path &pathRoot) {
    using namespace sp::engine;
    fs::remove_all(pathRoot / "chunkrefs-v2-persist");
    sp::Config config = makeEngineConfig(pathRoot / "chunkrefs-v2-persist");
    config.m_strNodeId = "node-1";
    config.m_vClusterNodes = {"node-1"};
    {
        DistributedEngine engine(config, manualMetricsComponentsForTest());
        check(engine.start(), "V2-8：引擎启动");
        waitEngineLeader(engine, "V2-8");
        static_cast<void>(applyCommandForTest(
            engine, chunkRefV2Cmd(kEnableChunkRefIndexV2, {{"generation", 11ULL}})));
        static_cast<void>(applyCommandForTest(
            engine, chunkRefV2Cmd(kCompleteChunkRefBackfillV2, {{"generation", 11ULL}})));
        check(chunkRefV2CompleteForTest(engine), "V2-8：完成标记已置位");
        // v2 快照（JSON）往返：代次与完成标记同批迁移。
        const std::string strSnapshot = metaStateForTest(engine)->snapshotJson();
        MetaState restored(makeEngineConfig(pathRoot / "chunkrefs-v2-persist-snap"), "node-2");
        restored.open();
        check(restored.restoreSnapshotJson(strSnapshot), "V2-8：v2 快照恢复成功");
        const auto optFlag = restored.getGeneric(MetaState::cfMeta(), kChunkRefIndexV2Key);
        bool bRoundTrip = false;
        if (optFlag.has_value()) {
            const sp::Json js = sp::parseJsonStrict(*optFlag, "flag");
            bRoundTrip = js.value("generation", 0ULL) == 11ULL &&
                         js.value("backfill_complete", false) &&
                         js.value("enabled", false);
        }
        check(bRoundTrip, "V2-8：v2 标记（启用 + 代次 + 完成）随快照往返");
        check(!restored.chunkRefIndexReady(), "V2-8：旧 v1 标记未随之伪造");
        // 旧快照缺该键 = 未启用（点查门控必须回到全量复核）。
        MetaState legacy(makeEngineConfig(pathRoot / "chunkrefs-v2-persist-legacy"), "node-3");
        legacy.open();
        check(!legacy.getGeneric(MetaState::cfMeta(), kChunkRefIndexV2Key).has_value(),
              "V2-8：全新库缺 v2 标记 = 未启用");
        engine.stop();
    }
    // 重启同根：标记是复制状态（meta CF + Raft 日志），必须原样恢复。
    {
        DistributedEngine engine(config, manualMetricsComponentsForTest());
        check(engine.start(), "V2-8：重启引擎");
        waitEngineLeader(engine, "V2-8-重启");
        check(chunkRefV2EnabledForTest(engine) && chunkRefV2CompleteForTest(engine) &&
                  chunkRefV2GenerationForTest(engine) == 11ULL,
              "V2-8：重启后 v2 标记（启用 + 代次 + 完成）原样恢复");
        engine.stop();
    }
}

// 用例 V2-10（§4.2 确定性交错）：GC 取得候选集合之后、提交删除之前插入新引用 → 同代际
// 删除必须在 apply 内复核后跳过；反方向（删除已提交后才有迟到引用）不得让块记录复活。
void testChunkRefsV2InterleavedReference(const fs::path &pathRoot) {
    using namespace sp::engine;
    const int64_t i64NowMs = 1780002000000;
    fs::remove_all(pathRoot / "chunkrefs-v2-interleave");
    sp::Config config = makeEngineConfig(pathRoot / "chunkrefs-v2-interleave");
    config.m_strNodeId = "node-1";
    config.m_vClusterNodes = {"node-1"};
    DistributedEngine engine(config, manualMetricsComponentsForTest());
    check(engine.start(), "V2-10：引擎启动");
    waitEngineLeader(engine, "V2-10");
    MetaState *pMeta = metaStateForTest(engine);

    // 正向交错：v2 完成（点查路径）后，"候选已取、删除未提交"之间经**写路径**插入一条
    // 会话分片引用（索引与主记录同一 WriteBatch）→ 删除必须跳过。
    const std::string strRef = seedLegacyChunkOnly(engine, "v2-interleave-ref", i64NowMs);
    static_cast<void>(applyCommandForTest(
        engine, chunkRefV2Cmd(kEnableChunkRefIndexV2, {{"generation", 4ULL}})));
    const int nRounds = drainChunkRefAuditV2(engine, 64, 40);
    check(nRounds > 0, "V2-10：先完成回填（此后点查判定成立）");
    // 新会话 + 分片：apply 内同批写索引键（这就是"候选之后插入的引用"）。
    check(pMeta->putUploadSession("proj-cf", "up-interleave",
                                  sp::dumpJson({{"upload_id", "up-interleave"},
                                                {"project_id", "proj-cf"},
                                                {"state", "OPEN"},
                                                {"expires_at", "2099-01-01T00:00:00Z"},
                                                {"parts", sp::Json::array()}})),
          "V2-10：预置 OPEN 会话");
    static_cast<void>(applyCommandForTest(
        engine, cmd::encodePutUploadPart("up-interleave", "proj-cf", 1, 7, strRef)));
    check(sessionChunkRefIndexPresent(engine, strRef, "proj-cf", "up-interleave", 1),
          "V2-10：分片引用与索引同批写入");
    const sp::Json jsKeep = sp::parseJsonStrict(
        applyCommandForTest(engine, cmd::encodeDeleteChunks({{strRef, 1ULL}}, i64NowMs)),
        "v2 interleave keep");
    check(jsKeep.value("deleted", 0ULL) == 0ULL,
          "V2-10：候选之后插入的新引用必须在 apply 内被看到（点查判定跳过删除）");
    check(pMeta->getChunk(strRef).has_value(), "V2-10：被新引用的块记录保留");

    // 反向交错：先提交删除，再出现迟到引用 → 块记录绝不复活。
    const std::string strLate = seedLegacyChunkOnly(engine, "v2-interleave-late", i64NowMs);
    const sp::Json jsGone = sp::parseJsonStrict(
        applyCommandForTest(engine, cmd::encodeDeleteChunks({{strLate, 1ULL}}, i64NowMs)),
        "v2 interleave gone");
    check(jsGone.value("deleted", 0ULL) == 1ULL, "V2-10：无引用块先被回收");
    check(!pMeta->getChunk(strLate).has_value(), "V2-10：回收后块记录确已移除");
    static_cast<void>(applyCommandForTest(
        engine, cmd::encodePutUploadPart("up-interleave", "proj-cf", 2, 7, strLate)));
    static_cast<void>(runChunkRefAuditRounds(engine, 64, 8));
    check(!pMeta->getChunk(strLate).has_value(),
          "V2-10：迟到的引用不得让已回收的块记录复活（删除是终态，补写只补索引）");
    engine.stop();
}

// 用例 V2-11（§4.1/§4.2 读取错误）：引用扫描读取失败绝不能被当成"没有引用"。判别性：把
// 扫描失败当成空集合 → 本用例 deleted=1（误删仍被引用的块）→ 断言失败。
void testChunkRefsV2ScanErrorKeepsReferences(const fs::path &pathRoot) {
    using namespace sp::engine;
    const int64_t i64NowMs = 1780002000000;
    fs::remove_all(pathRoot / "chunkrefs-v2-scanerr");
    sp::Config config = makeEngineConfig(pathRoot / "chunkrefs-v2-scanerr");
    config.m_strNodeId = "node-1";
    config.m_vClusterNodes = {"node-1"};
    DistributedEngine engine(config, manualMetricsComponentsForTest());
    check(engine.start(), "V2-11：引擎启动");
    waitEngineLeader(engine, "V2-11");
    MetaState *pMeta = metaStateForTest(engine);

    // 存量：对象引用块，索引缺，v2 未完成 → delete_chunks 走权威引用全量复核。
    const std::string strSha = seedLegacyChunkOnly(engine, "v2-scanerr-body", i64NowMs);
    seedLegacyObject(engine, "obj-scanerr", strSha, 15, ObjectState::kCommitted);
    metaStateForTest(engine)->failNextScanForTest();
    const sp::Json js = sp::parseJsonStrict(
        applyCommandForTest(engine, cmd::encodeDeleteChunks({{strSha, 1ULL}}, i64NowMs)),
        "v2 scan error");
    check(js.value("deleted", 0ULL) == 0ULL,
          "V2-11：引用扫描读取失败时不得当成无引用（整条跳过，绝不删）");
    check(!js["skipped"].empty() && js["skipped"][0].value("reason", std::string()) ==
                                         "reference_scan_failed",
          "V2-11：跳过原因标注为 reference_scan_failed");
    check(pMeta->getChunk(strSha).has_value(), "V2-11：块记录保留");

    // 读错误只失败一次：恢复后仍被引用 → 仍然跳过（引用真实存在，不是侥幸）。
    const sp::Json js2 = sp::parseJsonStrict(
        applyCommandForTest(engine, cmd::encodeDeleteChunks({{strSha, 1ULL}}, i64NowMs)),
        "v2 scan error retry");
    check(js2.value("deleted", 0ULL) == 0ULL && !js2["skipped"].empty() &&
              js2["skipped"][0].value("reason", std::string()) == "referenced",
          "V2-11：读错误恢复后按真实引用判定（referenced）");
    engine.stop();
}

int runEngineChunkrefUnitTests(const fs::path &pathRoot) {
    // Blob 反向索引 / chunkrefs 独立 CF（2026-10-14 裁决）。
    testChunkRefsCfIsolation(pathRoot);
    testChunkRefsGating(pathRoot);
    testChunkRefsFullRecheckBeforeBackfill(pathRoot);
    testChunkRefsBackfill(pathRoot);
    testChunkRefsAudit(pathRoot);
    testChunkRefsSnapshot(pathRoot);
    testChunkRefCommandVersion(pathRoot);
    // 完整引用回填与可推进审计。
    testChunkRefsV2UnifiedSources(pathRoot);
    testChunkRefsV2PaginatedConvergence(pathRoot);
    testChunkRefsV2GateIgnoresLegacyReady(pathRoot);
    testChunkRefsV2CursorGenerationRecheck(pathRoot);
    testChunkRefsV2RepairApplyRecheck(pathRoot);
    testChunkRefsV2PointQueryAfterCompletion(pathRoot);
    testChunkRefsV2DecodeFailureBlocksCompletion(pathRoot);
    testChunkRefsV2Persistence(pathRoot);
    testChunkRefsV2ByteBudgetLiveness(pathRoot);
    testChunkRefsV2InterleavedReference(pathRoot);
    testChunkRefsV2ScanErrorKeepsReferences(pathRoot);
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
    return runEngineChunkrefUnitTests(pathRoot) == 0 ? 0 : 1;
}
