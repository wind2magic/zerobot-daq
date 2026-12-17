// Blob GC 墓碑、判定与引用保护（引擎单测，P0-6 按域拆分，纯机械搬移）。
// 测试函数体逐字未改；共享 fixture 见 tests/support/（offline_fixtures 依次包含
// support 与 fixtures）。
#include "support/engine_unit_offline_fixtures.h"
#include "support/engine_unit_entrypoints.h"

#include "engine/lineage_report_ownership.h"


// ============================ / 「Blob 回收闭环」============================
//
// 基线回归（可在未修复的基线上编译并失败）：墓碑共享 Blob 的保留期保护。
//
// 现场：版本墓碑只表示"逻辑删除"，配置的保留期（VERSION_RETENTION_SECONDS / DAYS）
// 是运维期望的恢复窗口。旧实现用 setLiveBlobs（只收集**非墓碑**版本引用的 Blob）
// 判定"无引用"：两个墓碑都不在该集合里，于是 v1 回收时把 v2 仍在保留期内的共享
// Blob 物理删除——v2 的恢复窗口被清零，且这正是"多个墓碑共享 Blob"的常见形态
// （同一份原始数据被多个版本引用后分别删除）。
//
// 判据：保留期内的其它未 PURGED 墓碑版本必须被保守视为引用。修好后本用例通过；
// 判别性：去掉该判据（回到只按存活版本过滤），对象记录会被删掉、断言失败。
void testBlobGcTombstoneRetentionSharingIsSafe(const fs::path &pathRoot) {
    using namespace sp::engine;
    fs::remove_all(pathRoot / "blob-gc-retention");
    sp::Config config = makeEngineConfig(pathRoot / "blob-gc-retention");
    config.m_strNodeId = "node-1";
    config.m_vClusterNodes = {"node-1"};
    // 保留期 1 小时：v2 的 deleted_at 取"现在"必然仍在保留期内；v1 的取 2020 年，
    // 早已过期。判据因此是确定的，不依赖机器速度或维护周期。
    config.m_nVersionRetentionSeconds = 3600;
    DistributedEngine engine(config, manualMetricsComponentsForTest());
    check(engine.start(), "Blob 保留期：引擎启动");
    waitEngineLeader(engine, "Blob 保留期");

    const std::string strProjectId = "proj-blob-gc";
    const std::string strBlobId = "blob-shared-retention";
    ObjectRecord object;
    object.m_strObjectId = strBlobId;
    object.m_strTenant = strProjectId;
    object.m_u64Size = 0;  // 空对象：无需块即可提交
    object.m_u32ChunkCount = 0;
    object.m_u64Version = 1;
    object.m_eState = ObjectState::kCommitted;
    (void)applyCommandForTest(engine, cmd::encodePutObject(object));

    const auto fnVersionJson = [&](const std::string &strPkg, const std::string &strDeletedAt) {
        return sp::dumpJson(
            {{"package_id", strPkg},
             {"version", 1},
             {"state", "DELETED"},
             {"deleted_at", strDeletedAt},
             {"manifest_digest", "digest-" + strPkg},
             {"created_at", "2020-01-01T00:00:00Z"},
             {"manifest",
              {{"entries", sp::Json::array({sp::Json{{"blob_id", strBlobId}}})}}}});
    };
    const std::string strPkgExpired = "pkg-blob-expired";
    const std::string strPkgRetained = "pkg-blob-retained";
    (void)applyCommandForTest(
        engine, cmd::encodePutPackageMeta(
                    strPkgExpired, pkgMetaJson(strProjectId, strPkgExpired, 1)));
    (void)applyCommandForTest(engine,
                              cmd::encodePutPackageVersion(
                                  strPkgExpired, 1,
                                  fnVersionJson(strPkgExpired, "2020-01-01T00:00:00Z")));
    (void)applyCommandForTest(
        engine, cmd::encodePutPackageMeta(
                    strPkgRetained, pkgMetaJson(strProjectId, strPkgRetained, 1)));
    (void)applyCommandForTest(engine,
                              cmd::encodePutPackageVersion(
                                  strPkgRetained, 1,
                                  fnVersionJson(strPkgRetained, sp::formatRfc3339Now())));

    (void)engine.purgeDeletedVersions(256);

    check(objectStateForTest(engine, strBlobId) == "COMMITTED",
          "Blob 保留期：仍处保留期内（1h）的另一墓碑版本共享 Blob 未被先过期的墓碑回收");
    engine.stop();
}

// ============================ / 「Blob 回收闭环」============================

// §3.1 第 3/4 条：safe_blob_gc 功能标记——命令 apply、键缺失=未启用、随 v2/v3 快照往返。
// 判别性：把标记从 meta CF 挪到别的 CF（或从快照里去掉该键）时"快照往返后仍启用"失败；
// 把解码改成"键缺失视为已启用"时"键缺失 = 未启用 / 旧 v2 快照 = 未启用"失败。
void testSafeBlobGcFeatureFlagProtocol(const fs::path &pathRoot) {
    using namespace sp::engine;
    fs::remove_all(pathRoot / "blob-gc-flag");
    sp::Config config = makeEngineConfig(pathRoot / "blob-gc-flag");
    config.m_strNodeId = "node-1";
    config.m_vClusterNodes = {"node-1"};
    DistributedEngine engine(config, manualMetricsComponentsForTest());
    check(engine.start(), "safe_blob_gc 标记：引擎启动");
    waitEngineLeader(engine, "safe_blob_gc 标记");
    check(!engine.safeBlobGcEnabled(), "safe_blob_gc 标记：键缺失 = 未启用");

    const sp::Json jsEnable = sp::parseJsonStrict(
        applyCommandForTest(engine, cmd::encodeEnableSafeBlobGc(true)), "enable_safe_blob_gc");
    check(jsEnable.value("ok", false) &&
              jsEnable.value("response", sp::Json::object()).value("enabled", false),
          "safe_blob_gc 标记：enable_safe_blob_gc(cv=3) apply 成功");
    check(engine.safeBlobGcEnabled(), "safe_blob_gc 标记：启用后读到 enabled=true");
    const std::string strRaw = metaStateForTest(engine)
                                   ->getGeneric(MetaState::cfMeta(), keySafeBlobGcFeature())
                                   .value_or("");
    check(strRaw.find("\"enabled\":true") != std::string::npos,
          "safe_blob_gc 标记：meta CF 的 feature/safe_blob_gc 值至少含 {\"enabled\":true}");
    (void)applyCommandForTest(engine, cmd::encodeEnableSafeBlobGc(false));
    check(!engine.safeBlobGcEnabled(), "safe_blob_gc 标记：可再次关闭（幂等覆盖同一键）");
    (void)applyCommandForTest(engine, cmd::encodeEnableSafeBlobGc(true));

    MetaState *pMeta = metaStateForTest(engine);
    const std::string strSnapshot = pMeta->snapshotJson();
    SnapshotFileDescriptor desc;
    check(pMeta->exportSnapshotFile(1, 1, &desc), "safe_blob_gc 标记：导出 format:3 快照");
    engine.stop();

    fs::remove_all(pathRoot / "blob-gc-flag-v2");
    MetaState stateV2(makeEngineConfig(pathRoot / "blob-gc-flag-v2"), "node-2");
    stateV2.open();
    check(!stateV2.safeBlobGcEnabled(), "safe_blob_gc 标记：全新库未启用");
    check(stateV2.restoreSnapshotJson(strSnapshot), "safe_blob_gc 标记：恢复 v2 快照成功");
    check(stateV2.safeBlobGcEnabled(), "safe_blob_gc 标记：标记随 v2 快照保存与恢复");
    stateV2.close();

    fs::remove_all(pathRoot / "blob-gc-flag-old");
    MetaState stateOld(makeEngineConfig(pathRoot / "blob-gc-flag-old"), "node-3");
    stateOld.open();
    check(!stateOld.safeBlobGcEnabled(), "safe_blob_gc 标记：旧现场未启用");
    const std::string strOldSnapshot = stateOld.snapshotJson();
    stateOld.close();
    fs::remove_all(pathRoot / "blob-gc-flag-oldrestore");
    MetaState stateOldRestore(makeEngineConfig(pathRoot / "blob-gc-flag-oldrestore"), "node-4");
    stateOldRestore.open();
    check(stateOldRestore.restoreSnapshotJson(strOldSnapshot),
          "safe_blob_gc 标记：恢复旧 v2 快照成功");
    check(!stateOldRestore.safeBlobGcEnabled(),
          "safe_blob_gc 标记：旧 v2 快照缺键 = 未启用（保守方向）");
    stateOldRestore.close();

    fs::remove_all(pathRoot / "blob-gc-flag-v3");
    MetaState stateV3(makeEngineConfig(pathRoot / "blob-gc-flag-v3"), "node-5");
    stateV3.open();
    check(stateV3.restoreSnapshotFile(desc, 1, 1), "safe_blob_gc 标记：安装 format:3 快照成功");
    check(stateV3.safeBlobGcEnabled(), "safe_blob_gc 标记：标记随 format:3 快照保存与恢复");
    stateV3.close();
}

// §4.1 的 apply 裁决（delete/purge_object_if_unreferenced）：四个结果码 + 失败路径。
// 判别性：把"引用扫描"换成"恒无引用"则"仍被引用 -> still_referenced 且对象不动"失败；
// 把解析/读取失败当成"无引用"则 scan_failed 两条断言失败；去掉来源复核则 source_changed
// 三条断言失败。
void testBlobGcApplyAdjudication(const fs::path &pathRoot) {
    using namespace sp::engine;
    fs::remove_all(pathRoot / "blob-gc-apply");
    sp::Config config = makeEngineConfig(pathRoot / "blob-gc-apply");
    config.m_strNodeId = "node-1";
    config.m_vClusterNodes = {"node-1"};
    DistributedEngine engine(config, manualMetricsComponentsForTest());
    check(engine.start(), "Blob 裁决：引擎启动");
    waitEngineLeader(engine, "Blob 裁决");

    const std::string strProject = "proj-blob-apply";
    const std::string strBlob = "blob-apply-shared";
    ObjectRecord object;
    object.m_strObjectId = strBlob;
    object.m_strTenant = strProject;
    object.m_u64Version = 1;
    object.m_eState = ObjectState::kCommitted;
    (void)applyCommandForTest(engine, cmd::encodePutObject(object));

    const std::string strSrcPkg = "pkg-blob-src";
    const std::string strOtherPkg = "pkg-blob-other";
    const std::string strTombPkg = "pkg-blob-tomb";
    const std::string strDraftPkg = "pkg-blob-draft";
    for (const std::string &strPkg : {strSrcPkg, strOtherPkg, strTombPkg, strDraftPkg}) {
        (void)applyCommandForTest(
            engine, cmd::encodePutPackageMeta(strPkg, pkgMetaJson(strProject, strPkg, 1)));
    }
    // 来源版本：DELETED 墓碑，清单引用目标 Blob。
    (void)applyCommandForTest(engine,
                              cmd::encodePutPackageVersion(
                                  strSrcPkg, 1,
                                  blobGcVersionJson(strSrcPkg, strBlob, "DELETED", true,
                                                    "2020-01-01T00:00:00Z")));
    // 另一个包里的 PUBLISHED 版本：证明跨包共享 Blob 也算引用。
    (void)applyCommandForTest(engine,
                              cmd::encodePutPackageVersion(
                                  strOtherPkg, 1,
                                  blobGcVersionJson(strOtherPkg, strBlob, "PUBLISHED", true)));
    // 第三个包里的 DELETED 墓碑（保留期内由它保护）。
    (void)applyCommandForTest(engine,
                              cmd::encodePutPackageVersion(
                                  strTombPkg, 1,
                                  blobGcVersionJson(strTombPkg, strBlob, "DELETED", true,
                                                    "2020-01-01T00:00:00Z")));

    // ① 来源版本不是墓碑 -> source_changed，不删除。
    sp::Json js = blobGcOutcome(applyCommandForTest(
        engine, cmd::encodeDeleteObjectIfUnreferenced(strBlob, strOtherPkg, 1)));
    check(js.value("result", std::string()) == "source_changed" &&
              objectStateForTest(engine, strBlob) == "COMMITTED",
          "Blob 裁决：来源版本非 DELETED -> source_changed 且对象不动");
    // ② 来源版本清单不引用该 Blob -> source_changed（防止用无关版本当来源越权删除）。
    (void)applyCommandForTest(
        engine, cmd::encodePutPackageVersion(
                    strOtherPkg, 1,
                    blobGcVersionJson(strOtherPkg, strBlob, "DELETED", false,
                                      "2020-01-01T00:00:00Z")));
    js = blobGcOutcome(applyCommandForTest(
        engine, cmd::encodeDeleteObjectIfUnreferenced(strBlob, strOtherPkg, 1)));
    check(js.value("result", std::string()) == "source_changed" &&
              objectStateForTest(engine, strBlob) == "COMMITTED",
          "Blob 裁决：来源版本未引用该 Blob -> source_changed 且对象不动");
    // ③ 来源版本不存在 -> source_changed。
    js = blobGcOutcome(applyCommandForTest(
        engine, cmd::encodeDeleteObjectIfUnreferenced(strBlob, "pkg-not-exist", 1)));
    check(js.value("result", std::string()) == "source_changed" &&
              objectStateForTest(engine, strBlob) == "COMMITTED",
          "Blob 裁决：来源版本不存在 -> source_changed 且对象不动");
    // ④ 缺来源上下文（旧式/畸形命令）-> source_changed，绝不当作无引用。
    js = blobGcOutcome(applyCommandForTest(
        engine, sp::dumpJson({{"op", "delete_object_if_unreferenced"}, {"object_id", strBlob}})));
    check(js.value("result", std::string()) == "source_changed" &&
              objectStateForTest(engine, strBlob) == "COMMITTED",
          "Blob 裁决：缺来源上下文 -> source_changed 且对象不动");

    // ⑤ 被其它未 PURGED 墓碑引用 -> still_referenced(protected_by=tombstone)，不删除。
    js = blobGcOutcome(applyCommandForTest(
        engine, cmd::encodeDeleteObjectIfUnreferenced(strBlob, strSrcPkg, 1)));
    check(js.value("result", std::string()) == "still_referenced" &&
              js.value("protected_by", std::string()) == "tombstone" &&
              objectStateForTest(engine, strBlob) == "COMMITTED",
          "Blob 裁决：被未 PURGED 墓碑引用 -> still_referenced(tombstone) 且对象不动");

    // ⑥ 被存活版本（PUBLISHED，另一个包）引用 -> still_referenced(protected_by=live_version)。
    (void)applyCommandForTest(
        engine, cmd::encodePutPackageVersion(
                    strOtherPkg, 1, blobGcVersionJson(strOtherPkg, strBlob, "PUBLISHED", true)));
    js = blobGcOutcome(applyCommandForTest(
        engine, cmd::encodeDeleteObjectIfUnreferenced(strBlob, strSrcPkg, 1)));
    check(js.value("result", std::string()) == "still_referenced" &&
              js.value("protected_by", std::string()) == "live_version" &&
              objectStateForTest(engine, strBlob) == "COMMITTED",
          "Blob 裁决：被存活版本引用 -> still_referenced(live_version) 且对象不动");

    // ⑦ 读取错误（迭代器失败）：不得当成"无引用"，对象一字不改。
    (void)applyCommandForTest(
        engine, cmd::encodePutPackageVersion(
                    strTombPkg, 1,
                    blobGcVersionJson(strTombPkg, strBlob, "PURGED", false)));
    (void)applyCommandForTest(
        engine, cmd::encodePutPackageVersion(
                    strOtherPkg, 1, blobGcVersionJson(strOtherPkg, strBlob, "PURGED", false)));
    metaStateForTest(engine)->failNextScanForTest();
    sp::Json jsFail = sp::parseJsonStrict(
        applyCommandForTest(engine, cmd::encodeDeleteObjectIfUnreferenced(strBlob, strSrcPkg, 1)),
        "scan failure");
    check(!jsFail.value("ok", true) && jsFail.value("code", std::string()) == "scan_failed" &&
              objectStateForTest(engine, strBlob) == "COMMITTED",
          "Blob 裁决：引用扫描读取错误 -> 不是 deleted，对象不动（失败不得当成无引用）");

    // ⑧ 记录解析失败：同样保守（损坏的版本记录可能引用该 Blob）。
    metaStateForTest(engine)->putGeneric(MetaState::cfMeta(),
                                        keyPackageVersion("pkg-blob-corrupt", 1), "{not-json");
    jsFail = sp::parseJsonStrict(
        applyCommandForTest(engine, cmd::encodeDeleteObjectIfUnreferenced(strBlob, strSrcPkg, 1)),
        "scan failure");
    check(!jsFail.value("ok", true) && jsFail.value("code", std::string()) == "scan_failed" &&
              objectStateForTest(engine, strBlob) == "COMMITTED",
          "Blob 裁决：版本记录不可解析 -> 不是 deleted，对象不动");
    metaStateForTest(engine)->applyBatch(
        {MetaState::rawDelete(MetaState::cfMeta(), keyPackageVersion("pkg-blob-corrupt", 1))});

    // ⑨ purge 在对象还不是墓碑时必须拒绝（绝不先移除记录）。
    js = blobGcOutcome(applyCommandForTest(
        engine, cmd::encodePurgeObjectIfUnreferenced(strBlob, strSrcPkg, 1)));
    check(js.value("result", std::string()) == "source_changed" &&
              js.value("reason", std::string()) == "object_not_tombstoned" &&
              objectStateForTest(engine, strBlob) == "COMMITTED",
          "Blob 裁决：对象尚未进墓碑 -> purge 拒绝（source_changed）");

    // ⑩ 引用全部消失 -> deleted；重放同一条命令幂等返回 already_deleted。
    js = blobGcOutcome(applyCommandForTest(
        engine, cmd::encodeDeleteObjectIfUnreferenced(strBlob, strSrcPkg, 1)));
    check(js.value("result", std::string()) == "deleted" &&
              objectStateForTest(engine, strBlob) == "DELETED",
          "Blob 裁决：无引用 -> deleted（对象进墓碑）");
    js = blobGcOutcome(applyCommandForTest(
        engine, cmd::encodeDeleteObjectIfUnreferenced(strBlob, strSrcPkg, 1)));
    check(js.value("result", std::string()) == "already_deleted" &&
              objectStateForTest(engine, strBlob) == "DELETED",
          "Blob 裁决：重放同一条删除命令幂等 -> already_deleted");
    // ⑪ purge：墓碑 + 无引用 -> deleted（移除记录）；重放 -> already_deleted。
    js = blobGcOutcome(applyCommandForTest(
        engine, cmd::encodePurgeObjectIfUnreferenced(strBlob, strSrcPkg, 1)));
    check(js.value("result", std::string()) == "deleted" && objectStateForTest(engine, strBlob).empty(),
          "Blob 裁决：purge 无引用的墓碑对象 -> deleted（记录移除）");
    js = blobGcOutcome(applyCommandForTest(
        engine, cmd::encodePurgeObjectIfUnreferenced(strBlob, strSrcPkg, 1)));
    check(js.value("result", std::string()) == "already_deleted",
          "Blob 裁决：purge 重放幂等 -> already_deleted");

    // ⑫ 落盘失败：purge 的批次失败必须报 storage_failure（绝不是 deleted），记录保留。
    (void)applyCommandForTest(engine, cmd::encodePutObject(object));
    (void)applyCommandForTest(engine,
                              cmd::encodeDeleteObjectIfUnreferenced(strBlob, strSrcPkg, 1));
    metaStateForTest(engine)->failNextBatchForTest();
    jsFail = sp::parseJsonStrict(
        applyCommandForTest(engine, cmd::encodePurgeObjectIfUnreferenced(strBlob, strSrcPkg, 1)),
        "purge failure");
    check(jsFail.value("storage_failure", false) && !jsFail.value("ok", true) &&
              objectStateForTest(engine, strBlob) == "DELETED",
          "Blob 裁决：purge 落盘失败 -> storage_failure 且记录保留（失败不得当成已回收）");
    engine.stop();
}

// §4.3 确定性交错（正向）：把 GC 暂停在"取得候选集合之后、提交删除之前"，插入一份
// 新的草稿 Manifest（引用同一 Blob）→ GC 必须在 apply 内复核后跳过；随后发布与真实
// Blob 正文校验都必须成功（不能只断言响应码）。
// 判别性：把 apply 内的引用复核去掉（只信维护端候选快照）则本用例在"对象仍是 COMMITTED /
// 正文仍可读"处失败。
void testBlobGcInterleavingKeepsNewReference(const fs::path &pathRoot) {
    using namespace sp::engine;
    fs::remove_all(pathRoot / "blob-gc-interleave");
    sp::Config config = makeEngineConfig(pathRoot / "blob-gc-interleave");
    config.m_strNodeId = "node-1";
    config.m_vClusterNodes = {"node-1"};
    config.m_nVersionRetentionSeconds = 0;
    config.m_nVersionRetentionDays = 0;  // 立即回收：本用例只验证引用裁决
    DistributedEngine engine(config, manualMetricsComponentsForTest());
    check(engine.start(), "交错：引擎启动");
    waitEngineLeader(engine, "交错");

    const std::string strProject = "proj-blob-interleave";
    const std::string strPkg = "pkg-blob-interleave";
    const std::string strBody = "blob-gc-interleave-body";
    const std::string strSha = sp::sha256Hex(strBody);
    // 真实块文件 + 块记录 + 提交的对象（正文可校验）。
    const fs::path pathFile = gcChunkFilePath(config, strSha);
    fs::create_directories(pathFile.parent_path());
    {
        std::FILE *pFile = std::fopen(pathFile.string().c_str(), "wb");
        check(pFile != nullptr, "交错：写入块文件");
        if (pFile != nullptr) {
            (void)std::fwrite(strBody.data(), 1, strBody.size(), pFile);
            (void)std::fclose(pFile);
        }
    }
    ChunkRecord chunk;
    chunk.m_strChunkId = strSha;
    chunk.m_u64Length = strBody.size();
    chunk.m_strSha256 = strSha;
    chunk.m_u32PgId = 0;
    chunk.m_nDesiredReplicas = 1;
    chunk.m_vReplicaNodes = {"node-1"};
    chunk.m_u64Generation = 1;
    (void)applyCommandForTest(engine, cmd::encodePutChunk(chunk));
    ObjectRecord object;
    object.m_strObjectId = strSha;
    object.m_strTenant = strProject;
    object.m_u64Size = strBody.size();
    object.m_u32ChunkCount = 1;
    object.m_u64Version = 1;
    object.m_strSha256 = strSha;
    object.m_vChunks = {{0, strSha, strBody.size()}};
    (void)applyCommandForTest(engine, cmd::encodePutObject(object));

    // latest_version = 0：新草稿 v2 的 expected_parent 为 0，发布头校验才通过。
    (void)applyCommandForTest(
        engine, cmd::encodePutPackageMeta(strPkg, pkgMetaJson(strProject, strPkg, 0)));
    (void)applyCommandForTest(
        engine, cmd::encodePutPackageVersion(
                    strPkg, 1,
                    blobGcVersionJson(strPkg, strSha, "DELETED", true,
                                      "2020-01-01T00:00:00Z")));

    // 交错点：候选集合已取得（此时唯一引用是那个墓碑）、删除尚未提交——插入新草稿。
    bool bInjected = false;
    setPurgeAfterCandidatesHookForTest(engine, [&]() {
        if (bInjected) {
            return;
        }
        bInjected = true;
        (void)applyCommandForTest(
            engine, cmd::encodePutPackageVersion(
                        strPkg, 2,
                        blobGcVersionJson(strPkg, strSha, "DRAFT", true, std::string(), 0, 2)));
    });
    const int nPurged = engine.purgeDeletedVersions(256);
    setPurgeAfterCandidatesHookForTest(engine, nullptr);
    check(bInjected, "交错：确定性交错点已命中（候选集合已取得、删除未提交）");
    // 保护者是**存活**新草稿：本版本必须保留 DELETED 作为后续重试来源（不推进 PURGED）。
    check(nPurged == 0 && packageVersionStateForTest(engine, strPkg, 1) == "DELETED",
          "交错：存活引用保护时保留来源版本 DELETED（0 个推进 PURGED）");

    // GC 跳过：对象仍是 COMMITTED、块记录仍在、正文仍可读（apply 内复核看到新草稿引用）。
    check(objectStateForTest(engine, strSha) == "COMMITTED",
          "交错：apply 内复核发现新草稿引用，GC 必须跳过删除（对象仍 COMMITTED）");
    check(chunkRecordForTest(engine, strSha).has_value(),
          "交错：仍被引用的块记录未被回收/释放");
    bool bTooLarge = false;
    std::string strRead;
    check(readBlobFromMetadataForTest(engine, strProject, strSha, 1 << 20, &bTooLarge, strRead) &&
              strRead == strBody,
          "交错：Blob 正文逐字节可读（未被 GC 破坏）");

    // 发布与清单校验成功：新草稿必须能正常发布（引用仍有效）。
    const EngineResult resVersion = engine.getVersion(strProject, strPkg, 2);
    check(resVersion.m_nStatus == 200, "交错：读取新草稿版本成功");
    const std::string strDigest = resVersion.m_jsBody.value("manifest_digest", "");
    check(!strDigest.empty(), "交错：新草稿有清单摘要");
    const EngineResult resPublish =
        engine.publishVersion(strProject, strPkg, 2, strDigest, "interleave-publish");
    check(resPublish.m_nStatus == 200, "交错：新草稿发布成功（引用未被 GC 破坏，实际 " +
                                           std::to_string(resPublish.m_nStatus) + "）");
    check(packageVersionStateForTest(engine, strPkg, 2) == "PUBLISHED",
          "交错：发布后版本状态为 PUBLISHED");

    // 收敛：删除已发布的新版本后，两个墓碑必须能依次推进并真正回收共享 Blob
    //（不得让"保留重试来源"变成永久不回收）。
    const EngineResult resDelete = engine.deleteVersion(strProject, strPkg, 2);
    check(resDelete.m_nStatus == 204, "交错：删除新版本（进墓碑）成功");
    for (int nRound = 0; nRound < 3 && !objectStateForTest(engine, strSha).empty(); ++nRound) {
        (void)engine.purgeDeletedVersions(256);
    }
    check(packageVersionStateForTest(engine, strPkg, 1) == "PURGED" &&
              packageVersionStateForTest(engine, strPkg, 2) == "PURGED",
          "交错：两个墓碑最终都推进 PURGED（v1=" +
              packageVersionStateForTest(engine, strPkg, 1) +
              ", v2=" + packageVersionStateForTest(engine, strPkg, 2) +
              ", obj=" + objectStateForTest(engine, strSha) + "）");
    check(objectStateForTest(engine, strSha).empty(),
          "交错：全部引用消失后共享 Blob 被真正回收（obj=" +
              objectStateForTest(engine, strSha) + "）");
    engine.stop();
}

// §4.1 多个墓碑互保：不得形成永久循环。两个墓碑共享同一 Blob 且都已过保留期：
// 先处理的版本确认"被其它未 PURGED 墓碑保护"后推进 PURGED，该版本随即不再保护；
// 后续版本在同一轮/下一轮必须能真正回收数据。
// 判别性：把"被墓碑保护"也当成不了结（不推进 PURGED）则两个墓碑互相保护，对象永远
// 收不掉，本用例的有界轮次断言失败。
void testBlobGcMutualTombstonesNoDeadlock(const fs::path &pathRoot) {
    using namespace sp::engine;
    fs::remove_all(pathRoot / "blob-gc-mutual");
    sp::Config config = makeEngineConfig(pathRoot / "blob-gc-mutual");
    config.m_strNodeId = "node-1";
    config.m_vClusterNodes = {"node-1"};
    config.m_nVersionRetentionSeconds = 1;
    DistributedEngine engine(config, manualMetricsComponentsForTest());
    check(engine.start(), "墓碑互保：引擎启动");
    waitEngineLeader(engine, "墓碑互保");

    const std::string strProject = "proj-blob-mutual";
    const std::string strBlob = "blob-mutual-shared";
    const std::string strPkgA = "pkg-mutual-a";
    const std::string strPkgB = "pkg-mutual-b";
    ObjectRecord object;
    object.m_strObjectId = strBlob;
    object.m_strTenant = strProject;
    object.m_u64Version = 1;
    object.m_eState = ObjectState::kCommitted;
    (void)applyCommandForTest(engine, cmd::encodePutObject(object));
    for (const std::string &strPkg : {strPkgA, strPkgB}) {
        (void)applyCommandForTest(
            engine, cmd::encodePutPackageMeta(strPkg, pkgMetaJson(strProject, strPkg, 1)));
        (void)applyCommandForTest(
            engine, cmd::encodePutPackageVersion(
                        strPkg, 1,
                        blobGcVersionJson(strPkg, strBlob, "DELETED", true,
                                          "2020-01-01T00:00:00Z")));
    }

    // 有界轮次内必须收敛：不得两个墓碑永久互保。
    for (int nRound = 0; nRound < 3 && !objectStateForTest(engine, strBlob).empty(); ++nRound) {
        (void)engine.purgeDeletedVersions(256);
    }
    check(objectStateForTest(engine, strBlob).empty(),
          "墓碑互保：有界轮次内必须真正回收共享 Blob（不得永久互保）");
    check(packageVersionStateForTest(engine, strPkgA, 1) == "PURGED" &&
              packageVersionStateForTest(engine, strPkgB, 1) == "PURGED",
          "墓碑互保：两个墓碑最终都推进 PURGED（回收流程完成）");
    engine.stop();
}

// §4.1 启用边界：safe_blob_gc 未启用时历史 delete_object / purge_object 语义不变；
// 启用后这两条**无来源上下文**的旧命令必须保守跳过（不得保留可绕过新判据的无条件删除
// 路径）。新命令在任何时候都走新判据。
// 判别性：去掉启用后的保守跳过则第二段的"对象仍 COMMITTED"断言失败。
void testBlobGcLegacyCommandsBoundary(const fs::path &pathRoot) {
    using namespace sp::engine;
    const auto fnMakeObject = [&](DistributedEngine &engine, const std::string &strProject,
                                  const std::string &strBlob) {
        ObjectRecord object;
        object.m_strObjectId = strBlob;
        object.m_strTenant = strProject;
        object.m_u64Version = 1;
        object.m_eState = ObjectState::kCommitted;
        (void)applyCommandForTest(engine, cmd::encodePutObject(object));
    };

    // ① 未启用标记：旧命令维持历史语义（无条件墓碑 + 无条件移除记录）。
    fs::remove_all(pathRoot / "blob-gc-legacy-off");
    sp::Config configOff = makeEngineConfig(pathRoot / "blob-gc-legacy-off");
    configOff.m_strNodeId = "node-1";
    configOff.m_vClusterNodes = {"node-1"};
    {
        DistributedEngine engine(configOff, manualMetricsComponentsForTest());
        check(engine.start(), "启用边界：未启用引擎启动");
        waitEngineLeader(engine, "启用边界（未启用）");
        const std::string strBlob = "blob-legacy-off";
        fnMakeObject(engine, "proj-legacy-off", strBlob);
        (void)applyCommandForTest(engine, cmd::encodeDeleteObject(strBlob, 0));
        check(objectStateForTest(engine, strBlob) == "DELETED",
              "启用边界：未启用标记时 delete_object 维持历史语义（写墓碑）");
        (void)applyCommandForTest(engine, cmd::encodePurgeObject(strBlob));
        check(objectStateForTest(engine, strBlob).empty(),
              "启用边界：未启用标记时 purge_object 维持历史语义（移除记录）");
        check(!engine.safeBlobGcEnabled(), "启用边界：该现场标记确实未启用");
        engine.stop();
    }

    // ② 启用标记后：旧命令保守跳过，对象/记录一字不改。
    fs::remove_all(pathRoot / "blob-gc-legacy-on");
    sp::Config configOn = makeEngineConfig(pathRoot / "blob-gc-legacy-on");
    configOn.m_strNodeId = "node-1";
    configOn.m_vClusterNodes = {"node-1"};
    {
        DistributedEngine engine(configOn, manualMetricsComponentsForTest());
        check(engine.start(), "启用边界：已启用引擎启动");
        waitEngineLeader(engine, "启用边界（已启用）");
        check(engine.enableSafeBlobGc(true), "启用边界：enable_safe_blob_gc 提交成功");
        check(engine.safeBlobGcEnabled(), "启用边界：标记已启用");
        const std::string strBlob = "blob-legacy-on";
        fnMakeObject(engine, "proj-legacy-on", strBlob);
        sp::Json js = blobGcOutcome(applyCommandForTest(engine, cmd::encodeDeleteObject(strBlob, 0)));
        check(js.value("result", std::string()) == "source_changed" &&
                  objectStateForTest(engine, strBlob) == "COMMITTED",
              "启用边界：启用后迟到的旧 delete_object 保守跳过（对象仍 COMMITTED）");
        js = blobGcOutcome(applyCommandForTest(engine, cmd::encodePurgeObject(strBlob)));
        check(js.value("result", std::string()) == "source_changed" &&
                  objectStateForTest(engine, strBlob) == "COMMITTED",
              "启用边界：启用后迟到的旧 purge_object 保守跳过（记录仍在）");
        // 新命令不受影响：有来源上下文且无引用时仍能回收。
        const std::string strPkg = "pkg-legacy-on";
        (void)applyCommandForTest(
            engine, cmd::encodePutPackageMeta(strPkg, pkgMetaJson("proj-legacy-on", strPkg, 1)));
        (void)applyCommandForTest(
            engine, cmd::encodePutPackageVersion(
                        strPkg, 1,
                        blobGcVersionJson(strPkg, strBlob, "DELETED", true,
                                          "2020-01-01T00:00:00Z")));
        js = blobGcOutcome(applyCommandForTest(
            engine, cmd::encodeDeleteObjectIfUnreferenced(strBlob, strPkg, 1)));
        check(js.value("result", std::string()) == "deleted",
              "启用边界：新命令（带来源上下文）仍按新判据回收");
        engine.stop();
    }
}

// §4.2 Manifest 与发布复核：apply 边界内复核每个 Blob（存在、属本项目、COMMITTED），
// 拒绝映射 422 invalid_manifest；错误路径不写 PUBLISHED / latest_version / 成功缓存。
// 删除先 apply 与 Manifest 先 apply 两种交错顺序都必须正确。
// 判别性：去掉 apply 内复核（只留 Leader 预读）则"直接投喂 apply 也拒绝"与
// "发布失败后 latest/幂等缓存未写"两条断言失败。
void testManifestAndPublishBlobRecheck(const fs::path &pathRoot) {
    using namespace sp::engine;
    const std::string strProject = "proj-manifest-recheck";
    // setManifest 的真实前置：条件写（require_state=DRAFT）要求版本记录**已经存在**且状态
    // 匹配——先投喂一个无可用的空草稿版本。
    const auto fnDraftVersion = [](const std::string &strPkg) {
        return blobGcVersionJson(strPkg, std::string(), "DRAFT", false);
    };

    // ① 启用标记后：apply 边界内拒绝引用缺失 / 墓碑 / 他项目 Blob 的 Manifest。
    //    判别性：去掉 apply 内复核（只留 Leader 预读）则这三条直接投喂 apply 的断言失败。
    fs::remove_all(pathRoot / "blob-gc-manifest");
    sp::Config config = makeEngineConfig(pathRoot / "blob-gc-manifest");
    config.m_strNodeId = "node-1";
    config.m_vClusterNodes = {"node-1"};
    {
        DistributedEngine engine(config, manualMetricsComponentsForTest());
        check(engine.start(), "Manifest 复核：引擎启动");
        waitEngineLeader(engine, "Manifest 复核");
        const std::string strPkg = "pkg-manifest";
        const std::string strBlobTomb = "blob-manifest-tomb";
        const std::string strBlobMissing = "blob-manifest-missing";
        const std::string strBlobForeign = "blob-manifest-foreign";
        (void)applyCommandForTest(
            engine, cmd::encodePutPackageMeta(strPkg, pkgMetaJson(strProject, strPkg, 1)));
        (void)applyCommandForTest(engine,
                                  cmd::encodePutPackageVersion(strPkg, 1, fnDraftVersion(strPkg)));
        ObjectRecord object;
        object.m_strObjectId = strBlobTomb;
        object.m_strTenant = strProject;
        object.m_u64Version = 1;
        object.m_eState = ObjectState::kCommitted;
        (void)applyCommandForTest(engine, cmd::encodePutObject(object));
        // 删除先 apply：对象进墓碑（此时没有任何清单引用它）。**在启用标记之前**用旧命令
        // 完成——启用后旧命令就按新规则保守跳过了（见 testBlobGcLegacyCommandsBoundary）。
        (void)applyCommandForTest(engine, cmd::encodeDeleteObject(strBlobTomb, 0));
        check(objectStateForTest(engine, strBlobTomb) == "DELETED",
              "Manifest 复核：启用前旧 delete_object 已把 Blob 置为墓碑");
        check(engine.enableSafeBlobGc(true), "Manifest 复核：启用 safe_blob_gc");
        // 现在 Manifest 先 apply —— 必须失败且不落盘。
        sp::Json js = sp::parseJsonStrict(
            applyCommandForTest(engine, cmd::encodePutPackageVersionIfState(
                                            strPkg, 1,
                                            blobGcVersionJson(strPkg, strBlobTomb, "DRAFT", true),
                                            "DRAFT")),
            "manifest recheck");
        check(!js.value("ok", true) && js.value("code", std::string()) == "invalid_manifest",
              "Manifest 复核：引用已删 Blob 的 Manifest -> apply 返回 invalid_manifest");
        check(metaStateForTest(engine)->getPackageVersion(strPkg, 1).value_or("").find(strBlobTomb) ==
                  std::string::npos,
              "Manifest 复核：被拒绝的 Manifest 未落盘（检查与写入同一 apply 边界）");
        // 缺失的 Blob 同样拒绝。
        js = sp::parseJsonStrict(
            applyCommandForTest(engine, cmd::encodePutPackageVersionIfState(
                                            strPkg, 1,
                                            blobGcVersionJson(strPkg, strBlobMissing, "DRAFT", true),
                                            "DRAFT")),
            "manifest recheck");
        check(!js.value("ok", true) && js.value("code", std::string()) == "invalid_manifest",
              "Manifest 复核：引用缺失 Blob 的 Manifest -> invalid_manifest");
        // 属他项目的 Blob 同样拒绝。
        ObjectRecord foreign;
        foreign.m_strObjectId = strBlobForeign;
        foreign.m_strTenant = "proj-other";
        foreign.m_u64Version = 1;
        foreign.m_eState = ObjectState::kCommitted;
        (void)applyCommandForTest(engine, cmd::encodePutObject(foreign));
        js = sp::parseJsonStrict(
            applyCommandForTest(engine, cmd::encodePutPackageVersionIfState(
                                            strPkg, 1,
                                            blobGcVersionJson(strPkg, strBlobForeign, "DRAFT", true),
                                            "DRAFT")),
            "manifest recheck");
        check(!js.value("ok", true) && js.value("code", std::string()) == "invalid_manifest",
              "Manifest 复核：引用他项目 Blob -> invalid_manifest");

        // ② "Manifest 先 apply 则删除跳过"：新草稿引用一个健康的 Blob 后，带来源上下文的
        //    新删除命令必须在 apply 内看到这个存活引用并跳过。
        const std::string strLiveBlob = "blob-manifest-live";
        ObjectRecord liveObject;
        liveObject.m_strObjectId = strLiveBlob;
        liveObject.m_strTenant = strProject;
        liveObject.m_u64Version = 1;
        liveObject.m_eState = ObjectState::kCommitted;
        (void)applyCommandForTest(engine, cmd::encodePutObject(liveObject));
        js = sp::parseJsonStrict(
            applyCommandForTest(engine, cmd::encodePutPackageVersionIfState(
                                            strPkg, 1,
                                            blobGcVersionJson(strPkg, strLiveBlob, "DRAFT", true),
                                            "DRAFT")),
            "manifest live");
        check(js.value("ok", true), "Manifest 先 apply：引用健康 Blob 的清单正常落盘");
        const std::string strSrcPkg = "pkg-manifest-src";
        (void)applyCommandForTest(
            engine, cmd::encodePutPackageMeta(strSrcPkg, pkgMetaJson(strProject, strSrcPkg, 1)));
        (void)applyCommandForTest(
            engine, cmd::encodePutPackageVersion(
                        strSrcPkg, 1,
                        blobGcVersionJson(strSrcPkg, strLiveBlob, "DELETED", true,
                                          "2020-01-01T00:00:00Z")));
        js = blobGcOutcome(applyCommandForTest(
            engine, cmd::encodeDeleteObjectIfUnreferenced(strLiveBlob, strSrcPkg, 1)));
        check(js.value("result", std::string()) == "still_referenced" &&
                  js.value("protected_by", std::string()) == "live_version" &&
                  objectStateForTest(engine, strLiveBlob) == "COMMITTED",
              "Manifest 先 apply：新删除命令复核到存活清单引用 -> 跳过（对象仍 COMMITTED）");
        engine.stop();
    }

    // ③ 发布 apply 复核：启用边界**之前**就已存在的"草稿清单引用已删 Blob"现场
    //    （预检窗口/旧语义产物），启用后发布必须 422 invalid_manifest，且错误路径不写
    //    PUBLISHED / latest_version / 成功缓存。
    fs::remove_all(pathRoot / "blob-gc-publish");
    sp::Config configPub = makeEngineConfig(pathRoot / "blob-gc-publish");
    configPub.m_strNodeId = "node-1";
    configPub.m_vClusterNodes = {"node-1"};
    {
        DistributedEngine engine(configPub, manualMetricsComponentsForTest());
        check(engine.start(), "发布复核：引擎启动");
        waitEngineLeader(engine, "发布复核");
        const std::string strPkg = "pkg-publish-recheck";
        const std::string strPublishBlob = "blob-publish-recheck";
        // latest_version = 0：草稿的 expected_parent 为 0，发布头校验先通过，才能验证
        // 发布 apply 的 Blob 复核确实拦下了这次发布。
        (void)applyCommandForTest(
            engine, cmd::encodePutPackageMeta(strPkg, pkgMetaJson(strProject, strPkg, 0)));
        ObjectRecord publishObject;
        publishObject.m_strObjectId = strPublishBlob;
        publishObject.m_strTenant = strProject;
        publishObject.m_u64Version = 1;
        publishObject.m_eState = ObjectState::kCommitted;
        (void)applyCommandForTest(engine, cmd::encodePutObject(publishObject));
        const sp::Json jsManifest = {
            {"metadata", sp::Json::object()},
            {"entries", sp::Json::array({sp::Json{{"path", "raw/r.bin"},
                                                 {"role", "raw"},
                                                 {"blob_id", strPublishBlob}}})}};
        sp::Json jsVersion = sp::parseJsonStrict(
            blobGcVersionJson(strPkg, strPublishBlob, "DRAFT", true), "version");
        jsVersion["manifest"] = jsManifest;
        jsVersion["manifest_digest"] = sp::sha256Hex(sp::canonicalJson(jsManifest));
        const std::string strVersionJson = sp::dumpJson(jsVersion);
        // 未启用标记时写入（历史语义）：清单先落盘。
        (void)applyCommandForTest(
            engine, cmd::encodePutPackageVersion(strPkg, 1, fnDraftVersion(strPkg)));
        const sp::Json jsWrite = sp::parseJsonStrict(
            applyCommandForTest(engine, cmd::encodePutPackageVersionIfState(
                                            strPkg, 1, strVersionJson, "DRAFT")),
            "manifest ok");
        check(jsWrite.value("ok", true), "发布复核：启用前清单正常落盘（历史语义）");
        // 删除先 apply：启用前旧命令仍无条件写墓碑（历史语义）。
        (void)applyCommandForTest(engine, cmd::encodeDeleteObject(strPublishBlob, 0));
        check(objectStateForTest(engine, strPublishBlob) == "DELETED",
              "发布复核：启用前旧 delete_object 维持历史语义");
        // 启用边界之后发布：apply 复核 Blob 条件失败。
        check(engine.enableSafeBlobGc(true), "发布复核：启用 safe_blob_gc");
        const EngineResult resPublish = engine.publishVersion(
            strProject, strPkg, 1, jsVersion.value("manifest_digest", std::string()),
            "publish-recheck-key");
        check(resPublish.m_nStatus == 422, "发布复核：引用已删 Blob -> 422（实际 " +
                                               std::to_string(resPublish.m_nStatus) + "）");
        check(resPublish.m_jsBody.value("error", sp::Json::object())
                      .value("code", std::string()) == "invalid_manifest",
              "发布复核：错误码为 invalid_manifest");
        check(packageVersionStateForTest(engine, strPkg, 1) == "DRAFT",
              "发布复核：失败路径不写 PUBLISHED（版本仍 DRAFT）");
        const auto optPackage = metaStateForTest(engine)->getPackageMeta(strPkg);
        check(optPackage.has_value() && sp::parseJsonStrict(*optPackage, "PackageStore")
                                                .value("latest_version", 0ULL) == 0ULL,
              "发布复核：失败路径不推进 latest_version");
        check(metaStateForTest(engine)
                  ->scanGenericWithKeys(MetaState::cfIdempotency(),
                                        keyIdempotencyPrefix(strProject))
                  .empty(),
              "发布复核：失败路径不写成功缓存（该项目的幂等记录为空）");
        engine.stop();
    }

    // ④ 未启用标记时，同一 Manifest 条件写维持历史语义（引用墓碑 Blob 也照旧落盘）。
    fs::remove_all(pathRoot / "blob-gc-manifest-off");
    sp::Config configOff = makeEngineConfig(pathRoot / "blob-gc-manifest-off");
    configOff.m_strNodeId = "node-1";
    configOff.m_vClusterNodes = {"node-1"};
    {
        DistributedEngine engine(configOff, manualMetricsComponentsForTest());
        check(engine.start(), "Manifest 复核（未启用）：引擎启动");
        waitEngineLeader(engine, "Manifest 复核（未启用）");
        const std::string strPkg = "pkg-manifest-off";
        const std::string strBlob = "blob-manifest-off";
        (void)applyCommandForTest(
            engine, cmd::encodePutPackageMeta(strPkg, pkgMetaJson(strProject, strPkg, 1)));
        ObjectRecord object;
        object.m_strObjectId = strBlob;
        object.m_strTenant = strProject;
        object.m_u64Version = 1;
        object.m_eState = ObjectState::kCommitted;
        (void)applyCommandForTest(engine, cmd::encodePutObject(object));
        (void)applyCommandForTest(engine, cmd::encodeDeleteObject(strBlob, 0));
        (void)applyCommandForTest(engine,
                                  cmd::encodePutPackageVersion(strPkg, 1, fnDraftVersion(strPkg)));
        const sp::Json js = sp::parseJsonStrict(
            applyCommandForTest(engine, cmd::encodePutPackageVersionIfState(
                                            strPkg, 1,
                                            blobGcVersionJson(strPkg, strBlob, "DRAFT", true),
                                            "DRAFT")),
            "manifest off");
        check(js.value("ok", true) &&
                  metaStateForTest(engine)->getPackageVersion(strPkg, 1).value_or("").find(strBlob) !=
                      std::string::npos,
              "Manifest 复核：未启用标记时维持历史语义（照旧落盘）");
        engine.stop();
    }
}

void testDerivedCarryUsesPublishedSourceManifest(const fs::path &pathRoot) {
    using namespace sp::engine;
    fs::remove_all(pathRoot / "derived-carry");
    sp::Config config = makeEngineConfig(pathRoot / "derived-carry");
    config.m_strNodeId = "node-1";
    config.m_vClusterNodes = {"node-1"};
    DistributedEngine engine(config, manualMetricsComponentsForTest());
    check(engine.start(), "派生 carry：启动");
    waitEngineLeader(engine, "派生 carry");
    const std::string strProject = "carry-project";
    for (const std::string strBlob : {"carry-x", "carry-y"}) {
        ObjectRecord object;
        object.m_strObjectId = strBlob;
        object.m_strTenant = strProject;
        object.m_eState = ObjectState::kCommitted;
        (void)applyCommandForTest(engine, cmd::encodePutObject(object));
    }
    const auto fnManifest = [](const std::vector<std::string> &vBlobs) {
        sp::Json jsEntries = sp::Json::array();
        for (const std::string &strBlob : vBlobs) {
            jsEntries.push_back({{"path", strBlob}, {"role", "raw"}, {"blob_id", strBlob}});
        }
        return sp::Json{{"entries", jsEntries}, {"metadata", sp::Json::object()}};
    };
    const auto fnDraft = [&](const std::string &strKey, const std::optional<sp::Json> &optSource) {
        const auto resPkg = engine.createPackage(strProject, strKey);
        const std::string strPkg = resPkg.m_jsBody.at("package_id").get<std::string>();
        const auto resVer = engine.createVersion(strProject, strPkg, strKey, 0, optSource, "");
        check(resVer.m_nStatus == 201, "派生 carry：创建输入版本");
        return strPkg;
    };
    const auto fnPublish = [&](const std::string &strPkg, const sp::Json &jsManifest) {
        const auto resManifest = engine.setManifest(strProject, strPkg, 1, jsManifest);
        check(resManifest.m_nStatus == 200, "派生 carry：写清单");
        const auto res = engine.publishVersion(strProject, strPkg, 1,
            resManifest.m_jsBody.value("manifest_digest", ""), strPkg);
        check(res.m_nStatus == 200, "派生 carry：发布");
    };
    const std::string strA = fnDraft("carry-a", std::nullopt);
    fnPublish(strA, fnManifest({"carry-x", "carry-y"}));
    const std::string strB = fnDraft("carry-b", sp::Json{{"package_id", strA}, {"version", 1}});
    fnPublish(strB, fnManifest({"carry-x"}));
    const sp::Json jsSourceB = {{"package_id", strB}, {"version", 1}};
    const std::string strC = fnDraft("carry-c", jsSourceB);
    fnPublish(strC, fnManifest({"carry-x"}));
    check(sp::parseJsonStrict(metaStateForTest(engine)->getGeneric(MetaState::cfMeta(),
        MetaState::keyBlobOwner("carry-x")).value(), "owner").value("package_id", "") == strA,
        "多代 carry：原始归属不改变");

    const std::string strBad = fnDraft("carry-bad", jsSourceB);
    check(engine.setManifest(strProject, strBad, 1, fnManifest({"carry-y"})).m_nStatus == 422,
          "carry 不允许引用输入版本未携带的根包 Blob");
    const std::string strSourceBRecord = metaStateForTest(engine)->getPackageVersion(strB, 1).value();
    sp::Json jsUnreadableSource = sp::parseJsonStrict(strSourceBRecord, "source");
    jsUnreadableSource["manifest"]["entries"] = sp::Json::array({{{"path", "missing-blob"}}});
    (void)applyCommandForTest(engine, cmd::encodePutPackageVersion(strB, 1, sp::dumpJson(jsUnreadableSource)));
    check(engine.setManifest(strProject, strBad, 1, fnManifest({"carry-x"})).m_nStatus == 422,
          "carry：来源清单字段损坏时确定性拒绝，不放行或抛出 JSON 异常");
    (void)applyCommandForTest(engine, cmd::encodePutPackageVersion(strB, 1, strSourceBRecord));
    // 绕过请求预检的日志仍须在 apply 内拒绝，且不改变版本/归属。
    sp::Json jsBad = sp::parseJsonStrict(
        metaStateForTest(engine)->getPackageVersion(strBad, 1).value(), "draft");
    jsBad["manifest"] = fnManifest({"carry-y"});
    jsBad["manifest_digest"] = "bad-digest";
    (void)applyCommandForTest(engine, cmd::encodePutPackageVersion(strBad, 1, sp::dumpJson(jsBad)));
    jsBad["published_at"] = "2026-10-22T00:00:00Z";
    const auto fnCommand = [&](bool bNew) {
        const auto fnEncode = bNew ? cmd::encodePublishVersionV3 : cmd::encodePublishVersionV2;
        return fnEncode(strProject, strBad, 1, "bad-digest", sp::dumpJson(jsBad),
                        metaStateForTest(engine)->getPackageMeta(strBad).value(), "");
    };
    const sp::Json jsDenied = sp::parseJsonStrict(applyCommandForTest(engine, fnCommand(true)), "deny");
    check(!jsDenied.value("ok", true) && jsDenied.value("code", "") == "blob_owned",
          "cv=6 apply 复核实际输入清单，拒绝未授权 Blob");

    // 已通过预检后输入版本被删除，发布也必须拒绝。
    jsBad["manifest"] = fnManifest({"carry-x"});
    (void)applyCommandForTest(engine, cmd::encodePutPackageVersion(strBad, 1, sp::dumpJson(jsBad)));
    const auto jsLegacyDenied = sp::parseJsonStrict(
        applyCommandForTest(engine, fnCommand(false)), "legacy deny");
    check(!jsLegacyDenied.value("ok", true) && jsLegacyDenied.value("code", "") == "blob_owned",
          "历史 cv=3 发布重放保持原始归属判据，不采用多代 carry 语义");
    (void)applyCommandForTest(engine, cmd::encodeDeletePackageVersion(
        strProject, strB, 1, "2026-10-22T00:00:00Z"));
    const auto jsDeletedSource = sp::parseJsonStrict(
        applyCommandForTest(engine, fnCommand(true)), "deleted source");
    check(!jsDeletedSource.value("ok", true), "carry：输入删除与发布交错不放行");
    check(engine.getVersion(strProject, strBad, 1).m_jsBody.value("state", "") == "DRAFT",
          "carry：拒绝发布不推进版本状态");

    // 旧发布日志曾只比对 source.package_id；升级不能追溯改变其 apply 结果。
    const std::string strLegacy = fnDraft("carry-legacy", sp::Json{{"package_id", strA}, {"version", 99}});
    check(engine.setManifest(strProject, strLegacy, 1, fnManifest({"carry-y"})).m_nStatus == 422,
          "新请求不能仅声明原始归属包加不存在版本来获得 carry 授权");
    sp::Json jsLegacy = sp::parseJsonStrict(
        metaStateForTest(engine)->getPackageVersion(strLegacy, 1).value(), "legacy draft");
    jsLegacy["manifest"] = fnManifest({"carry-y"});
    jsLegacy["manifest_digest"] = "legacy-digest";
    jsLegacy["published_at"] = "2026-10-22T00:00:00Z";
    (void)applyCommandForTest(engine, cmd::encodePutPackageVersion(strLegacy, 1, sp::dumpJson(jsLegacy)));
    const auto fnLegacyCommand = [&](bool bNew) {
        const auto fnEncode = bNew ? cmd::encodePublishVersionV3 : cmd::encodePublishVersionV2;
        return fnEncode(strProject, strLegacy, 1, "legacy-digest", sp::dumpJson(jsLegacy),
                        metaStateForTest(engine)->getPackageMeta(strLegacy).value(), "");
    };
    check(!sp::parseJsonStrict(applyCommandForTest(engine, fnLegacyCommand(true)), "new deny")
               .value("ok", true), "cv=6 apply 拒绝不存在的来源版本");
    check(sp::parseJsonStrict(applyCommandForTest(engine, fnLegacyCommand(false)), "old replay")
              .value("ok", false), "历史 cv=3 发布重放保持既有成功结果");
    check(metaStateForTest(engine)->maxCommandVersion() == 6, "新发布命令推进持久化协议水位到 6");
    setCommandVersionReportForTest(engine, 5);
    std::string strMembershipError;
    check(!engine.changeMembership({"node-1"}, {}, strMembershipError).has_value() &&
              strMembershipError == "cluster_version_too_old",
          "水位到 6 后不能将仅支持 cv=5 的成员纳入目标配置");
    setCommandVersionReportForTest(engine, 0);
    engine.stop();
}

// §13.3.1 窄接入：`lineage/report-stage/<seg(blob)>` 与
// `lineage/report-owner/<seg(blob)>` 是权威保留/归属。上传删除、包驱动删除与 purge 在
// 破坏性写入前必须点查这两族键：任一存在（值即使是坏 JSON/未知格式）都保留字节并返回现有
// 保护结果；两族都不存在时维持历史行为。
// 判别性：去掉 apply 内的 hold 点查则“hold 存在仍删除”两条路径失败；把普通包路径的
// protected_by 记成 tombstone 则来源版本会被推进 PURGED，DELETED 重试断言失败；只点查
// 目标 Blob 之外的对象则无关 Blob 的 hold 会误保护本次删除。
void testBlobGcReportHoldGuard(const fs::path &pathRoot) {
    using namespace sp::engine;
    fs::remove_all(pathRoot / "blob-gc-report-hold");
    sp::Config config = makeEngineConfig(pathRoot / "blob-gc-report-hold");
    config.m_strNodeId = "node-1";
    config.m_vClusterNodes = {"node-1"};
    config.m_nVersionRetentionSeconds = 0;
    config.m_nVersionRetentionDays = 0;  // 立即回收：本用例只验证 hold 裁决
    DistributedEngine engine(config, manualMetricsComponentsForTest());
    check(engine.start(), "报告保护：引擎启动");
    waitEngineLeader(engine, "报告保护");

    MetaState *pMeta = metaStateForTest(engine);
    const auto fnSeedHold = [&](const std::string &strKey) {
        // 值故意不是合法 stage/owner JSON：存在性本身就是权威保护，不依赖能否解码。
        check(pMeta->putGeneric(MetaState::cfMeta(), strKey, "{hand-seeded-malformed-hold"),
              "报告保护：手工写入权威 hold（坏值也必须保护）");
    };
    const auto fnDropKey = [&](const std::string &strKey) {
        check(pMeta->applyBatch({MetaState::rawDelete(MetaState::cfMeta(), strKey)}),
              "报告保护：移除手工 hold");
    };
    const auto fnSeedCommittedObject = [&](const std::string &strProject,
                                           const std::string &strBlob) {
        ObjectRecord object;
        object.m_strObjectId = strBlob;
        object.m_strTenant = strProject;
        object.m_u64Version = 1;
        object.m_eState = ObjectState::kCommitted;
        (void)applyCommandForTest(engine, cmd::encodePutObject(object));
        check(objectStateForTest(engine, strBlob) == "COMMITTED",
              "报告保护：预置 COMMITTED 对象 " + strBlob);
    };

    // ① 上传删除：stage 或 owner 任一存在都按既有 blob_owned 拒绝，会话与对象保留。
    const std::string strUploadProject = "proj-report-upload";
    const std::string strUploadBlob = "blob-report-upload";
    const std::string strUploadId = "upload-report-hold";
    fnSeedCommittedObject(strUploadProject, strUploadBlob);
    const sp::Json jsParts = sp::Json::array();
    (void)applyCommandForTest(
        engine, cmd::encodePutUpload(
                    strUploadId, strUploadProject,
                    uploadSessionJsonForTest(strUploadId, strUploadBlob, strUploadProject, 0, "",
                                             "OPEN", "2030-01-01T00:00:00Z", jsParts, 0),
                    "", "", 0, ""));
    check(!uploadStateForTest(engine, strUploadProject, strUploadId).m_strUploadId.empty(),
          "报告保护：上传会话已预置");

    fnSeedHold(lineage_report_ownership::ownerKey(strUploadBlob));
    sp::Json jsDelete = sp::parseJsonStrict(
        applyCommandForTest(engine, cmd::encodeDeleteUpload(strUploadProject, strUploadId)),
        "delete upload owner hold");
    check(!jsDelete.value("ok", true) &&
              jsDelete.value("code", std::string()) == "blob_owned" &&
              objectStateForTest(engine, strUploadBlob) == "COMMITTED" &&
              !uploadStateForTest(engine, strUploadProject, strUploadId).m_strUploadId.empty(),
          "报告保护：owner hold 存在时 delete_upload 拒绝且会话/对象保留");

    fnDropKey(lineage_report_ownership::ownerKey(strUploadBlob));
    fnSeedHold(lineage_report_ownership::stageKey(strUploadBlob));
    jsDelete = sp::parseJsonStrict(
        applyCommandForTest(engine, cmd::encodeDeleteUpload(strUploadProject, strUploadId)),
        "delete upload stage hold");
    check(!jsDelete.value("ok", true) &&
              jsDelete.value("code", std::string()) == "blob_owned" &&
              objectStateForTest(engine, strUploadBlob) == "COMMITTED" &&
              !uploadStateForTest(engine, strUploadProject, strUploadId).m_strUploadId.empty(),
          "报告保护：stage hold 存在时 delete_upload 拒绝且会话/对象保留");

    // 无关 Blob 的 hold 不得保护本次目标；两族键都缺席时恢复历史删除。
    fnDropKey(lineage_report_ownership::stageKey(strUploadBlob));
    fnSeedHold(lineage_report_ownership::ownerKey("blob-report-upload-other"));
    jsDelete = sp::parseJsonStrict(
        applyCommandForTest(engine, cmd::encodeDeleteUpload(strUploadProject, strUploadId)),
        "delete upload absent hold");
    check(jsDelete.value("ok", false) &&
              jsDelete.value("response", sp::Json::object()).value("deleted", false) &&
              objectStateForTest(engine, strUploadBlob).empty() &&
              uploadStateForTest(engine, strUploadProject, strUploadId).m_strUploadId.empty(),
          "报告保护：无关 Blob 的 hold 不阻挡删除（两族缺席走 legacy 路径）");
    fnDropKey(lineage_report_ownership::ownerKey("blob-report-upload-other"));

    // ② 包驱动删除：hold 存在时返回现有 still_referenced，且 protected_by 不是 tombstone。
    const std::string strGcProject = "proj-report-gc";
    const std::string strGcBlob = "blob-report-gc";
    const std::string strGcPkg = "pkg-report-gc-src";
    const std::string strOtherGcBlob = "blob-report-gc-other";
    const std::string strOtherGcPkg = "pkg-report-gc-other";
    fnSeedCommittedObject(strGcProject, strGcBlob);
    fnSeedCommittedObject(strGcProject, strOtherGcBlob);
    for (const auto &[strPkg, strBlob] :
         {std::pair<std::string, std::string>{strGcPkg, strGcBlob},
          std::pair<std::string, std::string>{strOtherGcPkg, strOtherGcBlob}}) {
        (void)applyCommandForTest(
            engine,
            cmd::encodePutPackageMeta(strPkg, pkgMetaJson(strGcProject, strPkg, 1)));
        (void)applyCommandForTest(
            engine,
            cmd::encodePutPackageVersion(
                strPkg, 1,
                blobGcVersionJson(strPkg, strBlob, "DELETED", true, "2020-01-01T00:00:00Z")));
    }

    fnSeedHold(lineage_report_ownership::stageKey(strGcBlob));
    sp::Json jsGc = blobGcOutcome(applyCommandForTest(
        engine, cmd::encodeDeleteObjectIfUnreferenced(strGcBlob, strGcPkg, 1)));
    check(jsGc.value("result", std::string()) == "still_referenced" &&
              jsGc.value("protected_by", std::string()) != "tombstone" &&
              objectStateForTest(engine, strGcBlob) == "COMMITTED",
          "报告保护：包驱动删除命中 stage hold -> still_referenced 且对象不动");

    // 普通包路径：目标 Blob 受 hold 保护时来源版本必须保持 DELETED 供重试；无关 Blob
    //（没有 hold、也没有其它引用）仍可回收，证明判定按目标对象逐个成立。
    const int nPurgedProtected = engine.purgeDeletedVersions(256);
    check(nPurgedProtected == 1 &&
              packageVersionStateForTest(engine, strGcPkg, 1) == "DELETED" &&
              objectStateForTest(engine, strGcBlob) == "COMMITTED",
          "报告保护：普通包路径保留受保护来源 DELETED 供重试（不按墓碑保护推进 PURGED）");
    check(packageVersionStateForTest(engine, strOtherGcPkg, 1) == "PURGED" &&
              objectStateForTest(engine, strOtherGcBlob).empty(),
          "报告保护：无关 Blob 未被 hold 误保护，仍按既有引用裁决回收");

    // ③ purge：对象已是墓碑时 owner hold 仍必须保留记录，且来源版本不推进 PURGED。
    (void)applyCommandForTest(engine, cmd::encodeDeleteObject(strGcBlob, 0));
    check(objectStateForTest(engine, strGcBlob) == "DELETED",
          "报告保护：预置目标对象墓碑");
    fnDropKey(lineage_report_ownership::stageKey(strGcBlob));
    fnSeedHold(lineage_report_ownership::ownerKey(strGcBlob));
    jsGc = blobGcOutcome(applyCommandForTest(
        engine, cmd::encodePurgeObjectIfUnreferenced(strGcBlob, strGcPkg, 1)));
    check(jsGc.value("result", std::string()) == "still_referenced" &&
              jsGc.value("protected_by", std::string()) != "tombstone" &&
              objectStateForTest(engine, strGcBlob) == "DELETED",
          "报告保护：purge 命中 owner hold -> still_referenced 且墓碑记录保留");
    check(pMeta->getGeneric(MetaState::cfMeta(),
                            lineage_report_ownership::ownerKey(strGcBlob))
              .has_value(),
          "报告保护：保护判定不删除权威 owner 记录（retire 不属本切片）");

    const int nPurgedHeld = engine.purgeDeletedVersions(256);
    check(nPurgedHeld == 0 &&
              packageVersionStateForTest(engine, strGcPkg, 1) == "DELETED" &&
              objectStateForTest(engine, strGcBlob) == "DELETED",
          "报告保护：对象已墓碑时 purge 路径仍保留来源 DELETED 重试");

    // ④ 两族键都移除后，legacy absent path 恢复：来源可推进 PURGED，对象记录被回收。
    fnDropKey(lineage_report_ownership::ownerKey(strGcBlob));
    const int nPurgedReleased = engine.purgeDeletedVersions(256);
    check(nPurgedReleased == 1 &&
              packageVersionStateForTest(engine, strGcPkg, 1) == "PURGED" &&
              objectStateForTest(engine, strGcBlob).empty(),
          "报告保护：hold 移除后 legacy absent path 恢复回收");
    engine.stop();
}

int runEngineBlobGcUnitTests(const fs::path &pathRoot) {
    testDerivedCarryUsesPublishedSourceManifest(pathRoot);
    // Blob 回收闭环。
    // cv=3 协议基础：常量与登记表、功能标记与快照往返。
    testSafeBlobGcFeatureFlagProtocol(pathRoot);
    // §4.1 apply 裁决：四类结果 + 失败（读取/解析/落盘）不得当成无引用。
    testBlobGcApplyAdjudication(pathRoot);
    // §4.3 确定性交错：候选之后插入新引用 -> GC 跳过、发布与正文校验成功。
    testBlobGcInterleavingKeepsNewReference(pathRoot);
    // §4.1 多个墓碑互保不得永久循环。
    testBlobGcMutualTombstonesNoDeadlock(pathRoot);
    // §4.1 启用边界：旧 delete/purge 命令启用后保守跳过。
    testBlobGcLegacyCommandsBoundary(pathRoot);
    // §4.2 Manifest 与发布在 apply 内复核 Blob（422 invalid_manifest）。
    testManifestAndPublishBlobRecheck(pathRoot);
    // §4.1 基线回归：墓碑共享 Blob 的保留期保护。
    testBlobGcTombstoneRetentionSharingIsSafe(pathRoot);
    // §13.3.1 窄接入：typed 报告 stage/owner hold 的删除/purge 保护与 legacy absent path。
    testBlobGcReportHoldGuard(pathRoot);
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
    return runEngineBlobGcUnitTests(pathRoot) == 0 ? 0 : 1;
}
