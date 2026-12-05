// 巡检（inspect）报告、读隔离与校验缓存（引擎单测，P0-6 按域拆分，纯机械搬移）。
// 测试函数体逐字未改；共享 fixture 见 tests/support/（offline_fixtures 依次包含
// support 与 fixtures）。
#include "support/engine_unit_offline_fixtures.h"
#include "support/engine_unit_entrypoints.h"


// ============================================================================
// B5-6.3-01..06/08、B5-6.5-02..05 的判别性回归。
// ============================================================================

// B5-6.3-01：巡检全 SHA 分批/限速/去重与主循环分离。
// 判别点：① scrub 线程与 repair 主循环分离（repair 只做存在性/长度检查，不再整块哈希）；
// ② scrub 按 chunk_id 分页、游标推进、扫描不超过一页。
void testScrubPagedAndSeparatedFromRepair(const fs::path &pathRoot) {
    using namespace sp::engine;
    fs::remove_all(pathRoot / "scrub-page");
    sp::Config config = makeEngineConfig(pathRoot / "scrub-page");
    config.m_strNodeId = "node-1";
    config.m_vClusterNodes = {"node-1"};
    config.m_nGcGraceSeconds = 1;
    config.m_nChunkVerifyCacheEntries = 4096;
    DistributedEngine engine(config);
    check(engine.start(), "scrub 分页：引擎启动");

    // 造 3 个块文件（不同内容 → 不同 chunk_id），分片目录不同。
    std::vector<std::string> vIds;
    for (int n = 0; n < 3; ++n) {
        const std::string strBody = "scrub-page-body-" + std::to_string(n);
        const std::string strSha = sp::sha256Hex(strBody);
        vIds.push_back(strSha);
        const fs::path pathFile = gcChunkFilePath(config, strSha);
        fs::create_directories(pathFile.parent_path());
        std::ofstream out(pathFile, std::ios::binary | std::ios::trunc);
        out << strBody;
    }
    resetScrubCursorForTest(engine);
    // 分页上限 1：第一页只校验 1 块，且报告仍有后续。
    const size_t nFirst = scrubLocalChunksForTest(engine, 1);
    check(nFirst == 1, "scrub 分页：页大小上限生效（一页最多 1 块）");
    check(!scrubCursorForTest(engine).empty(), "scrub 分页：游标已推进到已校验的 chunk_id");
    // 继续推进：累计覆盖全部 3 块，游标最终清空（一轮扫完）。
    size_t nTotal = nFirst;
    for (int n = 0; n < 10 && !scrubCursorForTest(engine).empty(); ++n) {
        nTotal += scrubLocalChunksForTest(engine, 1);
    }
    check(nTotal == 3, "scrub 分页：游标循环覆盖全部 3 个本地块");
    check(scrubCursorForTest(engine).empty(), "scrub 分页：一轮扫完后游标复位（从头再来）");
    engine.stop();
}

// B5-6.3-02：校验缓存 + scrub 强制重验。
// 判别点：① 热缓存命中时 verifyChunk 不重读（坏文件不改身份时缓存仍命中——这是缓存
// 的已知边界，由 scrub 补充）；② scrub 强制完整校验能发现"不改身份的静默损坏"并隔离。
void testVerifyCacheAndScrubForcedRecheck(const fs::path &pathRoot) {
    using namespace sp::engine;
    fs::remove_all(pathRoot / "verify-cache");
    sp::Config config = makeEngineConfig(pathRoot / "verify-cache");
    config.m_strNodeId = "node-1";
    config.m_vClusterNodes = {"node-1"};
    DistributedEngine engine(config);
    check(engine.start(), "校验缓存：引擎启动");

    const std::string strBody = "verify-cache-body";
    const std::string strSha = sp::sha256Hex(strBody);
    // 用引擎的本地 store（经副本路径）写入，再直接定位文件。
    std::string strError;
    check(replicaStored(engine.onStoreReplicaChunk(strSha, 0, strBody.data(), strBody.size(),
                                                   strError)),
          "校验缓存：块落盘");
    const fs::path pathFile = gcChunkFilePath(config, strSha);
    check(fs::exists(pathFile), "校验缓存：文件就位");

    // ① 首次 verifyChunk 全验 → 命中缓存；文件身份不变，二次 verifyChunk 仍命中缓存。
    check(chunkStoreForTest(engine)->verifyChunk(strSha), "校验缓存：首次整块校验通过");
    check(chunkStoreForTest(engine)->verifyChunk(strSha), "校验缓存：热缓存命中后仍报告有效");

    // ② 原位改坏内容但保持文件身份（长度不变，同 inode + 目标 mtime 不变；用改内容
    //    改变 mtime/ctime）。缓存键含 mtime/ctime，会因身份变化而失效——为构造"不改
    //    身份"的静默损坏，这里直接覆盖后又把 mtime 拨回，ctime 无法回拨，因此本项只
    //    验证"scrub 强制重验可发现损坏并隔离"这一判别点。
    {
        std::ofstream out(pathFile, std::ios::binary | std::ios::trunc);
        out << "corrupted-verify-cache-body";  // 长度/摘要都不符
    }
    // scrub 强制校验：忽略热缓存，必须发现真损坏并隔离（移离原位）。
    resetScrubCursorForTest(engine);
    (void)scrubLocalChunksForTest(engine, 16);
    check(!fs::exists(pathFile), "校验缓存：scrub 强制重验发现损坏并隔离（移离原位）");
    engine.stop();
}

// B5-6.3-02（有真缺口补判据）：缓存键必须含**期望 SHA/长度/代际**，且验证前后文件
// 身份（dev/ino/size/mtime_ns/ctime_ns）必须一致，不一致时重试一次后按读取失败处理。
//
// 判别点：
//  ① 期望摘要不同（同一文件、同一身份）不得命中缓存：必须重新整块校验；
//  ② 代际推进（只改侧车标记、文件身份不变）不得命中缓存：必须重新整块校验；
//  ③ 声明长度不同不得命中缓存；
//  ④ 文件替换（inode 变化）不得命中缓存；
//  ⑤ 验证前后身份不一致 → 重试一次；两轮都不一致按读取失败处理（不判损坏、不隔离）；
//  ⑥ 热缓存区间读不再整块读/哈希（验证读字节计数）。
void testVerifyCacheKeyIdentityAndRetry(const fs::path &pathRoot) {
    using namespace sp::engine;
    fs::remove_all(pathRoot / "verify-key");
    ChunkStore store(makeEngineConfig(pathRoot / "verify-key"));
    store.prepare();

    const std::string strBody(256 * 1024, 'k');
    const std::string strChunkId = sp::sha256Hex(strBody);
    const fs::path pathFile = store.chunkPath(strChunkId);
    check(store.overwriteChunk("vk-1", strChunkId, strBody.data(), strBody.size(), 1).m_bOk,
          "校验键：块落盘（代际 1）");

    // 先校验一次建立缓存，再确认第二次是命中（0 字节哈希）。
    check(store.verifyChunk(strChunkId), "校验键：首次整块校验通过");
    store.resetVerifyHashedBytes();
    check(store.verifyChunk(strChunkId), "校验键：同身份同期望再校验通过");
    check(store.verifyHashedBytes() == 0, "校验键：同键命中不重复整块哈希（0 字节）");

    // ① 期望摘要不同：不得按 chunk_id 命中缓存后报告"已验证"。
    store.resetVerifyHashedBytes();
    {
        ChunkVerifyRequest request = verifyRequestForTest(store, strChunkId, 0);
        request.m_strExpectedSha256 = sp::sha256Hex("另一份期望内容");
        const ChunkOpenResult resOpen = VerifiedChunkReader::open(pathFile, request);
        check(resOpen.m_eStatus == ChunkOpenStatus::kDigestMismatch,
              "校验键：期望摘要不同必须重新校验并判摘要不符（不得命中缓存报 OK）");
        check(store.verifyHashedBytes() == strBody.size(),
              "校验键：期望摘要不同触发整块重校（期望 SHA 在缓存键里）");
    }

    // ② 代际推进：writeChunk 幂等短路只推进侧车标记、不改文件身份。
    store.resetVerifyHashedBytes();
    check(store.writeChunk("vk-2", strChunkId, strBody.data(), strBody.size(), 2).m_bOk,
          "校验键：幂等短路推进代际标记到 2");
    check(store.readChunkTag(strChunkId).value_or(0) == 2, "校验键：标记已推进");
    check(store.verifyChunk(strChunkId), "校验键：代际推进后校验仍通过");
    check(store.verifyHashedBytes() == strBody.size(),
          "校验键：代际推进必须重新整块校验（代际在缓存键里）");

    // ③ 声明长度不同：同一文件、同一身份，但期望长度不同 → 不同校验请求。
    store.resetVerifyHashedBytes();
    {
        ChunkOpenResult resLen = store.openVerifiedResult(strChunkId, strBody.size());
        check(resLen.ok(), "校验键：声明长度打开成功");
        check(store.verifyHashedBytes() == strBody.size(),
              "校验键：声明长度不同必须重新整块校验（期望长度在缓存键里）");
        store.resetVerifyHashedBytes();
        resLen = store.openVerifiedResult(strChunkId, strBody.size());
        check(resLen.ok() && store.verifyHashedBytes() == 0,
              "校验键：同声明长度二次打开命中缓存");
    }

    // ④ 文件替换（inode 变化）：内容相同也不行，必须重新校验。
    {
        const fs::path pathTmp = pathFile.parent_path() / "replace.tmp";
        {
            std::ofstream out(pathTmp, std::ios::binary | std::ios::trunc);
            out << strBody;
        }
        struct stat resOld {};
        ::stat(pathFile.c_str(), &resOld);
        (void)::rename(pathTmp.c_str(), pathFile.c_str());
        struct stat resNew {};
        ::stat(pathFile.c_str(), &resNew);
        check(resOld.st_ino != resNew.st_ino, "校验键：替换后 inode 已变化（用例前提）");
        store.resetVerifyHashedBytes();
        check(store.verifyChunk(strChunkId), "校验键：替换后内容仍完好");
        check(store.verifyHashedBytes() == strBody.size(),
              "校验键：文件替换（inode 变化）不得命中缓存");
    }

    // ⑤ 验证前后身份不一致 → 重试一次。
    {
        store.verifyCache().clear();  // 清空缓存：本轮测的是"哈希后身份变化"而非命中
        int nFaultCalls = 0;
        store.setVerifyIdentityFaultHookForTest([&] {
            ++nFaultCalls;
            if (nFaultCalls == 1) {
                bumpFileMtimeForTest(pathFile, 5);  // 只在第一轮制造身份变化
            }
        });
        store.resetVerifyHashedBytes();
        check(store.verifyChunk(strChunkId), "身份复核：第一轮不一致、重试后成功");
        check(nFaultCalls == 2, "身份复核：不一致时恰好重试一次（两轮）");
        check(store.verifyHashedBytes() == 2 * strBody.size(),
              "身份复核：两轮都做了整块校验（第一轮结果未被采信）");

        // 两轮都不一致：按读取失败处理，绝不判损坏/隔离。
        store.verifyCache().clear();
        nFaultCalls = 0;
        store.setVerifyIdentityFaultHookForTest([&] {
            ++nFaultCalls;
            bumpFileMtimeForTest(pathFile, 7);  // 每轮都变
        });
        store.resetVerifyHashedBytes();
        check(!store.verifyChunk(strChunkId), "身份复核：两轮都不一致 → 不报告有效");
        check(nFaultCalls == 2, "身份复核：再试也只重试一次（两轮，不无限重试）");
        const ChunkOpenResult resUnstable = store.openVerifiedResult(strChunkId, strBody.size());
        check(resUnstable.m_eStatus == ChunkOpenStatus::kIoError,
              "身份复核：两轮都不一致 → kIoError（不得判摘要不符）");
        check(resUnstable.m_eStatus != ChunkOpenStatus::kDigestMismatch,
              "身份复核：身份抖动不得当成内容损坏");
        check(fs::exists(pathFile), "身份复核：身份抖动不隔离副本（文件仍在原位）");
        store.setVerifyIdentityFaultHookForTest(nullptr);
    }

    // ⑥ 热缓存区间读的字节计数：冷块整块读、命中后只读目标区间。
    {
        const ChunkVerifyRequest request =
            verifyRequestForTest(store, strChunkId, static_cast<uint64_t>(strBody.size()));
        store.resetVerifyHashedBytes();
        ChunkOpenResult resCold = VerifiedChunkReader::open(pathFile, request);
        check(resCold.ok(), "字节计数：冷块打开成功");
        check(store.verifyHashedBytes() == strBody.size(), "字节计数：冷块整块校验读入整块字节");
        std::string strRange;
        check(resCold.m_upReader != nullptr &&
                  resCold.m_upReader->readRange(8, 16, strRange) &&
                  strRange == strBody.substr(8, 16),
              "字节计数：已验证句柄按区间读返回值正确");
        check(resCold.m_upReader != nullptr && resCold.m_upReader->rangeReadBytes() == 16,
              "字节计数：区间读只读取目标区间（16 字节）");

        store.resetVerifyHashedBytes();
        ChunkOpenResult resHot = VerifiedChunkReader::open(pathFile, request);
        check(resHot.ok(), "字节计数：热缓存打开成功");
        check(store.verifyHashedBytes() == 0, "字节计数：热缓存命中不整块哈希（0 增量）");
        strRange.clear();
        check(resHot.m_upReader != nullptr && resHot.m_upReader->readRange(8, 16, strRange) &&
                  strRange == strBody.substr(8, 16),
              "字节计数：热缓存区间读内容正确");
        check(resHot.m_upReader != nullptr && resHot.m_upReader->rangeReadBytes() == 16,
              "字节计数：热缓存区间读仍只读 16 字节（不放大成整块）");
    }
}

// B5-6.3-02：引擎 Range/GET 读路径（readObjectCached）的热/冷字节计数——小 Range 不再
// 被放大成"整块读 + 哈希"两次。
void testVerifyCacheRangeReadViaEngine(const fs::path &pathRoot) {
    using namespace sp::engine;
    fs::remove_all(pathRoot / "verify-range");
    sp::Config config = makeEngineConfig(pathRoot / "verify-range");
    config.m_strNodeId = "node-1";
    config.m_vClusterNodes = {"node-1"};
    // scrub 首轮在一个周期之后：测试窗口内不触发，字节计数只反映本次读路径。
    config.m_nExpireSweepSeconds = 3600;
    DistributedEngine engine(config);
    check(engine.start(), "读放大：引擎启动");
    waitEngineLeader(engine, "读放大");

    const std::string strProject = "proj-verify-range";
    const std::string strBody(96 * 1024, 'v');
    const std::string strSha = sp::sha256Hex(strBody);
    const auto resCreate = engine.createUpload(strProject, strBody.size(), strSha, "vr-1");
    const std::string strUploadId = resCreate.m_jsBody.value("upload_id", "");
    check(!strUploadId.empty(), "读放大：创建上传会话");
    check(engine.putPart(strProject, strUploadId, 0, strBody.data(), strBody.size(), strSha)
                  .m_nStatus == 200,
          "读放大：分片上传 200");
    const auto resDone = engine.completeUpload(strProject, strUploadId);
    check(resDone.m_nStatus == 200, "读放大：完成上传 200");
    const std::string strBlobId = resDone.m_jsBody.value("blob_id", "");
    check(!strBlobId.empty(), "读放大：blob_id 非空");

    ChunkStore *pStore = chunkStoreForTest(engine);
    const auto optRecord = metaStateForTest(engine)->getObject(strBlobId);
    check(optRecord.has_value(), "读放大：对象记录存在");
    if (!optRecord.has_value() || pStore == nullptr) {
        engine.stop();
        return;
    }
    pStore->resetVerifyHashedBytes();
    std::string strOut;
    check(readObjectLocalForTest(engine, *optRecord, 0, 16, strOut) && strOut.size() == 16,
          "读放大：冷块区间读成功");
    check(pStore->verifyHashedBytes() == strBody.size(),
          "读放大：冷块区间读整块校验一次（放大只在冷缓存）");
    pStore->resetVerifyHashedBytes();
    strOut.clear();
    check(readObjectLocalForTest(engine, *optRecord, 0, 16, strOut) && strOut.size() == 16,
          "读放大：热缓存区间读成功");
    check(pStore->verifyHashedBytes() == 0, "读放大：热缓存区间读不整块哈希（0 增量）");
    engine.stop();
}

// inspect-state 的 MetaState 分项必须用真实常量扫描 annotation/episode/ 与
// annotation/review/，按偏移解析校验实际布局并分别报告计数；U+FFFD 只作可疑信号；
// 坏键、损坏值与无法判定分别报告，样本数量受限且不输出业务值正文。
// 判别性：把 rfind('/') + 后缀长度判定或 "anno/" 前缀放回，下列计数与判定必须失败。
void testInspectKeyLayoutReport(const fs::path &pathRoot) {
    using namespace sp::engine;
    const fs::path pathData = pathRoot / "inspect-layout";
    fs::remove_all(pathData);
    MetaState state(makeEngineConfig(pathData), "node-1");
    state.open();

    const std::string strValue = sp::dumpJson({{"v", 1}});
    // 合法数值键的取值边界 0/47/128/129/200（be32/be64 的 0x00 / '/' / 0x80 / 0x81 / 0xC8
    // 末字节），外加 0xFF 与原始 U+FFFD（EF BF BD）字节序列的合法数值。
    const std::vector<uint64_t> vValues = {0, 47, 128, 129, 200, 255, 0xEFBFBDULL, 0x0100FF00ULL};
    uint64_t u64VersionKeys = 0;
    uint64_t u64ChunkKeys = 0;
    for (const uint64_t u64KeyValue : vValues) {
        check(state.putPackageVersion("pkg-bound", u64KeyValue, strValue),
              "报告：写入合法版本键");
        ++u64VersionKeys;
        check(state.putGeneric(MetaState::cfMeta(),
                               keyObjectChunk("obj-bound", static_cast<uint32_t>(u64KeyValue)),
                               strValue),
              "报告：写入合法块引用键");
        ++u64ChunkKeys;
    }
    // 对象 id 内含 '/' 与 0xFF，块序号 47（be32 末字节 '/'）。
    std::string strTrickyObject = "o/b";
    strTrickyObject.push_back(static_cast<char>(0xFF));
    check(state.putGeneric(MetaState::cfMeta(), keyObjectChunk(strTrickyObject, 47), strValue),
          "报告：写入段内含 '/' 的合法块引用键");
    ++u64ChunkKeys;
    // 计数边界：同一对象恰好 128 条块引用。
    for (uint32_t u32Index = 0; u32Index < 128; ++u32Index) {
        check(state.putGeneric(MetaState::cfMeta(), keyObjectChunk("obj-128", u32Index), strValue),
              "报告：写入 128 条块引用");
        ++u64ChunkKeys;
    }

    // 标注族分别计数；项目 id 内含 '/'（段内分隔符不得被当路径分隔符）。
    const std::string strProj = "proj/1";
    const std::string strPkg = "pkg-a";
    uint64_t u64EpisodeKeys = 0;
    uint64_t u64ReviewKeys = 0;
    for (const uint64_t u64Episode : {0ULL, 47ULL, 200ULL, 0xEFBFBDULL}) {
        check(state.putGeneric(MetaState::cfMeta(),
                               keyAnnotationEpisode(strProj, strPkg, u64Episode), strValue),
              "报告：写入合法 episode 键");
        ++u64EpisodeKeys;
    }
    for (const uint64_t u64Seq : {1ULL, 2ULL}) {
        check(state.putGeneric(MetaState::cfMeta(),
                               keyAnnotationReview(strProj, strPkg, 47, u64Seq), strValue),
              "报告：写入合法 review 键");
        ++u64ReviewKeys;
    }

    // 坏键：截断 / 多余后缀 / 已替换（0x80 → U+FFFD）/ review 缺中间分隔符。
    const std::string strChunkBad = keyObjectChunk("obj-bad", 1);
    check(state.putGeneric(MetaState::cfMeta(), strChunkBad.substr(0, strChunkBad.size() - 1),
                           strValue),
          "报告：写入截断的块引用键");
    const uint64_t u64BadChunk = 1;
    check(state.putGeneric(MetaState::cfMeta(), keyPackageVersion("pkg-bad", 3) + "x", strValue),
          "报告：写入多余后缀的版本键");
    std::string strReplaced = keyPackageVersion("pkg-bad", 128);
    strReplaced.replace(strReplaced.size() - 1, 1, "\xEF\xBF\xBD");
    check(state.putGeneric(MetaState::cfMeta(), strReplaced, strValue),
          "报告：写入被 U+FFFD 替换的版本键");
    const uint64_t u64BadVersion = 2;
    const std::string strEpisodeBad = keyAnnotationEpisode(strProj, strPkg, 7);
    check(state.putGeneric(MetaState::cfMeta(), strEpisodeBad.substr(0, strEpisodeBad.size() - 1),
                           strValue),
          "报告：写入截断的 episode 键");
    const uint64_t u64BadEpisode = 1;
    const std::string strReviewBad = std::string(kPrefixAnnotationReview) +
                                     encodeSegment(strProj) + "/" + encodeSegment(strPkg) + "/" +
                                     encodeUint64(5) + encodeUint64(6);
    check(state.putGeneric(MetaState::cfMeta(), strReviewBad, strValue),
          "报告：写入缺中间分隔符的 review 键");
    const uint64_t u64BadReview = 1;

    // 损坏值：布局合法但值不是可解析的 JSON 记录（报告不得输出该值正文）。
    check(state.putGeneric(MetaState::cfMeta(), keyAnnotationEpisode("proj-bad", "pkg-bad", 9),
                           "not-json{"),
          "报告：写入损坏值的 episode 键");
    // 无法判定：同前缀，但既不是数值键族、也不是已知记录形状。
    check(state.putGeneric(MetaState::cfMeta(),
                           std::string(kPrefixObject) + encodeSegment("obj-x") + "/garbage",
                           strValue),
          "报告：写入无法判定的键");
    // 同前缀下的普通记录键：不得被算作坏键。
    check(state.putGeneric(MetaState::cfMeta(), keyObject("obj-x"), strValue),
          "报告：写入对象记录键");
    check(state.putGeneric(MetaState::cfMeta(), keyPackageMeta("pkg-x"), strValue),
          "报告：写入包元数据键");

    const std::string strReport = state.inspectStateReport();
    const sp::Json jsReport = sp::parseJsonStrict(strReport, "inspect");
    const sp::Json jsKeys = jsReport.value("meta_keys", sp::Json::object());
    const sp::Json jsChunk = jsKeys.value("object_chunk_ref", sp::Json::object());
    const sp::Json jsVersion = jsKeys.value("package_version", sp::Json::object());
    const sp::Json jsEpisode = jsKeys.value("annotation_episode", sp::Json::object());
    const sp::Json jsReview = jsKeys.value("annotation_review", sp::Json::object());

    check(jsChunk.value("keys", 0ULL) == u64ChunkKeys + u64BadChunk,
          "报告：object/chunk 族计数（含 128 条计数边界）");
    check(jsChunk.value("bad_keys", 0ULL) == u64BadChunk,
          "报告：块引用族只把截断键记为坏键");
    check(jsVersion.value("keys", 0ULL) == u64VersionKeys + u64BadVersion,
          "报告：package/version 族计数");
    check(jsVersion.value("bad_keys", 0ULL) == u64BadVersion,
          "报告：版本族只把多余后缀与已替换键记为坏键");
    check(jsEpisode.value("keys", 0ULL) == u64EpisodeKeys + u64BadEpisode + 1,
          "报告：annotation/episode 族计数（不与 review 混计）");
    check(jsEpisode.value("bad_keys", 0ULL) == u64BadEpisode,
          "报告：episode 族只把截断键记为坏键（47/200/U+FFFD 合法值不算坏）");
    check(jsReview.value("keys", 0ULL) == u64ReviewKeys + u64BadReview,
          "报告：annotation/review 族计数（两段整数各 8 字节）");
    check(jsReview.value("bad_keys", 0ULL) == u64BadReview,
          "报告：review 族只把缺中间分隔符的键记为坏键");
    check(jsKeys.value("annotation_episode_or_review", sp::Json::object()).value("keys", 0ULL) ==
              jsEpisode.value("keys", 0ULL) + jsReview.value("keys", 0ULL),
          "报告：兼容字段 annotation_episode_or_review = episode + review");
    check(jsReport.value("bad_suffix_total", 0ULL) ==
              u64BadChunk + u64BadVersion + u64BadEpisode + u64BadReview,
          "报告：坏键总数精确（0/47/128/129/200 与 0xFF/'/'/U+FFFD 合法值不被算坏）");
    check(jsReport.value("bad_values_total", 0ULL) == 1,
          "报告：损坏值与坏键分开计数");
    check(jsReport.value("undecidable_keys_total", 0ULL) == 1,
          "报告：无法判定的键单独计数");
    check(jsReport.value("keys_with_ufffd_total", 0ULL) >= 2,
          "报告：含 U+FFFD 原始字节的键作可疑信号计数");
    check(jsEpisode.value("suspect_ufffd", 0ULL) == 1,
          "报告：合法 U+FFFD 字节的 episode 键记为可疑而非坏键");
    // 版本族的可疑键有两个：取值 0xEFBFBD 的**合法**版本键（be64 本来就含该字节序列）
    // 与被 U+FFFD 替换的坏键——“可疑”不等于“坏了”，两者必须分别判定。
    check(jsVersion.value("suspect_ufffd", 0ULL) == 2,
          "报告：版本族可疑键 = 合法 0xEFBFBD 值键 + 已替换坏键");
    const sp::Json jsSamples = jsReport.value("bad_keys_sample", sp::Json::array());
    check(jsSamples.size() <= 16, "报告：坏键样本数量受限");
    check(!jsSamples.empty() && jsSamples[0].value("key_hex", std::string()).size() > 0,
          "报告：坏键以 hex 输出");
    check(strReport.find("not-json") == std::string::npos, "报告：不输出损坏值正文/业务值");
    check(jsReport.value("status", std::string()) == "abnormal",
          "报告：存在坏键/损坏值/无法判定时总体判定异常");

    // 干净现场：只含合法键时判定健康、坏键为 0。
    const fs::path pathClean = pathRoot / "inspect-layout-clean";
    fs::remove_all(pathClean);
    MetaState clean(makeEngineConfig(pathClean), "node-2");
    clean.open();
    for (const uint64_t u64KeyValue : vValues) {
        check(clean.putPackageVersion("pkg-ok", u64KeyValue, strValue),
              "报告：干净现场写入版本键");
    }
    const sp::Json jsClean = sp::parseJsonStrict(clean.inspectStateReport(), "inspect");
    check(jsClean.value("bad_suffix_total", 0ULL) == 0, "报告：干净现场坏键为 0");
    check(jsClean.value("status", std::string()) == "healthy", "报告：干净现场判定健康");
    clean.close();
    state.close();
}

// 只读离线检测必须把 **MetaState 健康**与**快照健康**分开报告，
// 并且检测本身不改变现场（文件字节、目录清单、MetaState 分项都不变）。
// 判别性：把检测换回 MetaState::open / RaftLog::open（create_if_missing）→ 目录清单
// 断言失败；去掉快照体检（只看 snapshot_index）→ "MetaState 完好但快照损坏"断言失败。
void testInspectOfflineSnapshotSplit(const fs::path &pathRoot) {
    using namespace sp::engine;
    const auto fnReadFile = [](const std::string &strPath) {
        std::ifstream inStream(strPath, std::ios::binary);
        std::string strOut;
        char arrBuffer[4096];
        while (inStream.read(arrBuffer, sizeof(arrBuffer)) || inStream.gcount() > 0) {
            strOut.append(arrBuffer, static_cast<size_t>(inStream.gcount()));
        }
        return strOut;
    };
    const auto fnTree = [](const fs::path &pathRootIn) {
        std::vector<std::string> vOut;
        for (const auto &iterEntry : fs::recursive_directory_iterator(pathRootIn)) {
            vOut.push_back(iterEntry.path().string());
        }
        std::sort(vOut.begin(), vOut.end());
        return vOut;
    };

    const fs::path pathData = pathRoot / "offline-inspect";
    fs::remove_all(pathData);
    fs::create_directories(pathData);
    const sp::Config config = makeEngineConfig(pathData);

    SnapshotFileDescriptor desc;
    {
        MetaState state(config, "node-1");
        state.open();
        check(state.putPackageVersion("pkg-inspect", 47, sp::dumpJson({{"v", 47}})),
              "离线检测：写入合法版本 47");
        check(state.exportSnapshotFile(1, 1, &desc), "离线检测：导出 format:3 快照");
        state.close();
    }
    check(!desc.m_strPath.empty() && fs::is_regular_file(desc.m_strPath),
          "离线检测：快照文件已落盘");
    {
        RaftLog log(config, "node-1");
        log.open();
        check(log.saveSnapshotFile(desc, false), "离线检测：发布快照描述符");
        log.close();
    }

    const std::string strSnapshotBefore = fnReadFile(desc.m_strPath);
    const std::vector<std::string> vTreeBefore = fnTree(pathData);

    // ① 健康现场：完成且健康，MetaState 与快照分别 healthy。
    const OfflineInspection inspectOk = inspectOfflineState(config);
    check(inspectOk.m_bComplete && inspectOk.m_bHealthy, "离线检测：健康现场判定完成且健康");
    check(inspectOk.m_nExitCode == 0, "离线检测：健康现场退出码 0");
    check(inspectOk.m_jsSections["meta_state"].value("status", std::string()) == "healthy",
          "离线检测：MetaState 分项健康");
    check(inspectOk.m_jsSections["snapshot"].value("status", std::string()) == "healthy",
          "离线检测：快照分项健康（format:3 流式校验通过）");
    check(inspectOk.m_jsSections["snapshot"].value("source", std::string()) == "descriptor",
          "离线检测：快照来源为描述符");
    check(inspectOk.m_jsSections["snapshot"].value("format", 0ULL) == 3,
          "离线检测：快照格式为 3");
    // 只读：快照文件字节与数据目录清单（不新增目录/文件）逐项不变。
    check(fnReadFile(desc.m_strPath) == strSnapshotBefore, "离线检测：只读不改快照文件");
    check(fnTree(pathData) == vTreeBefore, "离线检测：只读不新增目录/文件");

    // ② MetaState 完好但快照损坏：MetaState 分项必须仍为 healthy，快照分项 abnormal，
    //    总体 abnormal（退出码 2）——绝不能由 snapshot_index 非零推断快照健康。
    std::string strCorrupted = strSnapshotBefore;
    check(strCorrupted.size() > 100, "离线检测：快照文件足够大以便改坏一个字节");
    // 改坏末尾校验区的一个字节：内部校验与 total_sha256 都必须发现。
    strCorrupted[strCorrupted.size() - 1] =
        static_cast<char>(strCorrupted[strCorrupted.size() - 1] ^ 0x5A);
    {
        std::ofstream outStream(desc.m_strPath, std::ios::binary | std::ios::trunc);
        outStream.write(strCorrupted.data(), static_cast<std::streamsize>(strCorrupted.size()));
    }
    const OfflineInspection inspectBad = inspectOfflineState(config);
    check(inspectBad.m_bComplete && !inspectBad.m_bHealthy,
          "离线检测：快照损坏判定为完成但异常");
    check(inspectBad.m_nExitCode == 2, "离线检测：完成但异常退出码 2");
    check(inspectBad.m_jsSections["meta_state"].value("status", std::string()) == "healthy",
          "离线检测：快照损坏不影响 MetaState 分项判定（分开报告）");
    check(inspectBad.m_jsSections["snapshot"].value("status", std::string()) == "abnormal",
          "离线检测：快照分项异常（total_sha256/内部校验不匹配）");
    // 只读诊断：损坏的快照文件不得被检测修改或清理（不自动 repair/rebuild）。
    check(fnReadFile(desc.m_strPath) == strCorrupted,
          "离线检测：检测不修改（更不修复）损坏的快照文件");

    // ③ 旧正文快照（v2）：按正文路径体检，格式与编码判定独立于 format:3。
    const fs::path pathLegacy = pathRoot / "offline-inspect-legacy";
    fs::remove_all(pathLegacy);
    const sp::Config configLegacy = makeEngineConfig(pathLegacy);
    std::string strV2;
    {
        MetaState state(configLegacy, "node-2");
        state.open();
        check(state.putPackageVersion("pkg-legacy", 128, sp::dumpJson({{"v", 128}})),
              "离线检测：旧正文现场写入版本 128");
        strV2 = state.snapshotJson();
        state.close();
    }
    check(strV2.find("\"format\":2") != std::string::npos, "离线检测：旧正文为 v2 格式");
    {
        RaftLog log(configLegacy, "node-2");
        log.open();
        check(log.saveSnapshot(strV2, 1, 1), "离线检测：写入 v2 快照正文");
        log.close();
    }
    const OfflineInspection inspectV2 = inspectOfflineState(configLegacy);
    check(inspectV2.m_bComplete && inspectV2.m_bHealthy, "离线检测：v2 正文现场健康");
    check(inspectV2.m_jsSections["snapshot"].value("source", std::string()) == "raft_body",
          "离线检测：v2 快照来源为 Raft 正文");
    check(inspectV2.m_jsSections["snapshot"].value("format", 0ULL) == 2,
          "离线检测：v2 快照格式为 2");
    check(inspectV2.m_jsSections["snapshot"].value("duplicate_keys", std::string()) == "none",
          "离线检测：v2 快照重复键判定可用且无重复");

    // ④ 旧格式（无 format 字段）含 U+FFFD：与恢复策略一致判为损坏（键已被替换破坏）。
    // 十六进制转义后不能紧跟十六进制字母（'b'），否则转义会吃掉它并超出范围。
    const std::string strLegacyBad =
        std::string("{\"commit_index\":1,\"term\":1,\"data\":{\"meta\":{\"a\xEF\xBF\xBD") +
        "b\":\"v\"}}}";
    {
        RaftLog log(configLegacy, "node-2");
        log.open();
        check(log.saveSnapshot(strLegacyBad, 1, 1), "离线检测：写入含 U+FFFD 的旧格式正文");
        log.close();
    }
    const OfflineInspection inspectLegacyBad = inspectOfflineState(configLegacy);
    check(inspectLegacyBad.m_bComplete && !inspectLegacyBad.m_bHealthy,
          "离线检测：旧格式含 U+FFFD 判为异常");
    check(inspectLegacyBad.m_jsSections["snapshot"].value("status", std::string()) == "abnormal",
          "离线检测：旧格式 U+FFFD 键替换被识别为损坏");
    check(inspectLegacyBad.m_jsSections["snapshot"].value("duplicate_keys", std::string()) ==
              "unknown",
          "离线检测：旧格式重复键无法判定时标 unknown（不假装检查过）");

    // ⑤ 数据目录不存在：明确失败（退出码 1），且不得创建目录。
    const fs::path pathAbsent = pathRoot / "offline-inspect-absent";
    fs::remove_all(pathAbsent);
    const OfflineInspection inspectAbsent = inspectOfflineState(makeEngineConfig(pathAbsent));
    check(!inspectAbsent.m_bComplete && inspectAbsent.m_nExitCode == 1,
          "离线检测：数据目录不存在 → 未完成（退出码 1）");
    check(inspectAbsent.m_jsSections["meta_state"].value("status", std::string()) ==
              "not_completed",
          "离线检测：未完成时 MetaState 分项显式 not_completed（不报全零健康）");
    check(!fs::exists(pathAbsent), "离线检测：数据目录不存在时不得创建目录");
}

// §4.3 启用前只读检查：存活 Manifest 引用缺失 / DELETED 的 Blob 必须被报出（脱敏、
// 不自动回收、不改墓碑、不找回字节）。
// 判别性：去掉 blob_gc 分项则"分项存在且 abnormal"失败；把报告改成输出 Blob 明文则
// "报告不含 Blob 明文"失败。
void testInspectBlobGcPrecheckReadOnly(const fs::path &pathRoot) {
    using namespace sp::engine;
    const auto fnTree = [](const fs::path &pathRootIn) {
        std::vector<std::string> vOut;
        for (const auto &iterEntry : fs::recursive_directory_iterator(pathRootIn)) {
            vOut.push_back(iterEntry.path().string());
        }
        std::sort(vOut.begin(), vOut.end());
        return vOut;
    };

    // 现场：存活（DRAFT）版本引用一个缺失的 Blob 与一个已删（DELETED）的 Blob。
    const fs::path pathData = pathRoot / "blob-gc-inspect";
    fs::remove_all(pathData);
    fs::create_directories(pathData);
    const sp::Config config = makeEngineConfig(pathData);
    const std::string strProject = "proj-blob-inspect";
    const std::string strPkg = "pkg-blob-inspect";
    const std::string strBlobMissing = "blob-inspect-absent-xyz";
    const std::string strBlobDeleted = "blob-inspect-deleted-xyz";
    {
        MetaState state(config, "node-1");
        state.open();
        state.putPackageMeta(strPkg, pkgMetaJson(strProject, strPkg, 1));
        ObjectRecord object;
        object.m_strObjectId = strBlobDeleted;
        object.m_strTenant = strProject;
        object.m_u64Version = 1;
        object.m_eState = ObjectState::kDeleted;  // 已删墓碑
        check(state.putObject(object), "只读检查：写入墓碑对象");
        sp::Json jsVersion = sp::parseJsonStrict(
            blobGcVersionJson(strPkg, strBlobMissing, "DRAFT", true), "version");
        jsVersion["manifest"]["entries"].push_back(
            sp::Json{{"path", "raw/b.bin"}, {"role", "raw"}, {"blob_id", strBlobDeleted}});
        check(state.putPackageVersion(strPkg, 1, sp::dumpJson(jsVersion)),
              "只读检查：写入存活版本记录");
        state.close();
    }
    const std::vector<std::string> vTreeBefore = fnTree(pathData);

    const OfflineInspection inspectBad = inspectOfflineState(config);
    check(inspectBad.m_jsSections.contains("blob_gc"), "只读检查：报告含 blob_gc 分项");
    const sp::Json &jsBlobGc = inspectBad.m_jsSections["blob_gc"];
    check(jsBlobGc.value("status", std::string()) == "abnormal",
          "只读检查：存活 Manifest 引用缺失/非 COMMITTED Blob -> abnormal");
    check(jsBlobGc.value("problems_count", 0ULL) == 2ULL,
          "只读检查：两个问题（缺失 + 已删墓碑）都被报出");
    check(inspectBad.m_nExitCode == 2, "只读检查：完成但异常 -> 退出码 2");
    check(inspectBad.m_jsSections["overall"].value("status", std::string()) == "abnormal",
          "只读检查：总体判定异常");
    check(jsBlobGc.value("action", std::string()) == "preserve_metadata_and_files",
          "只读检查：损坏现场的处置指引是保留元数据与文件");
    // 脱敏：报告里不得出现 Blob 明文标识或清单路径。
    const std::string strReport = sp::dumpJson(jsBlobGc);
    check(strReport.find(strBlobMissing) == std::string::npos &&
              strReport.find(strBlobDeleted) == std::string::npos,
          "只读检查：报告不含 Blob 明文标识（只给摘要）");
    check(strReport.find("raw/b.bin") == std::string::npos,
          "只读检查：报告不含清单路径等业务值");
    // 只读：不新增/删除文件，也不把墓碑改回 COMMITTED、不找回缺失字节。
    check(fnTree(pathData) == vTreeBefore, "只读检查：不新增/删除任何文件");
    {
        MetaState state(config, "node-1");
        state.openReadOnly();
        check(state.getObject(strBlobDeleted).has_value() &&
                  state.getObject(strBlobDeleted)->m_eState == ObjectState::kDeleted,
              "只读检查：不自动把墓碑改回 COMMITTED");
        check(!state.getObject(strBlobMissing).has_value(),
              "只读检查：不自动找回已删除/缺失的字节");
        state.close();
    }

    // 健康现场：存活版本引用的 Blob 存在且 COMMITTED -> healthy。
    const fs::path pathHealthy = pathRoot / "blob-gc-inspect-ok";
    fs::remove_all(pathHealthy);
    const sp::Config configOk = makeEngineConfig(pathHealthy);
    {
        MetaState state(configOk, "node-2");
        state.open();
        state.putPackageMeta(strPkg, pkgMetaJson(strProject, strPkg, 1));
        ObjectRecord object;
        object.m_strObjectId = "blob-inspect-ok";
        object.m_strTenant = strProject;
        object.m_u64Version = 1;
        object.m_eState = ObjectState::kCommitted;
        check(state.putObject(object), "只读检查：写入健康对象");
        check(state.putPackageVersion(
                  strPkg, 1,
                  blobGcVersionJson(strPkg, "blob-inspect-ok", "DRAFT", true)),
              "只读检查：写入健康版本记录");
        state.close();
    }
    const OfflineInspection inspectOk = inspectOfflineState(configOk);
    check(inspectOk.m_jsSections["blob_gc"].value("status", std::string()) == "healthy" &&
              inspectOk.m_jsSections["blob_gc"].value("problems_count", 1ULL) == 0ULL,
          "只读检查：健康现场 blob_gc 分项 healthy 且问题数为 0");
    check(inspectOk.m_nExitCode == 0, "只读检查：健康现场退出码 0");
}

// §9：既有 FAILED + cancel_requested=true 的存量记录**仅诊断**，不批量改写历史结果。
// 判别性：把诊断改成"顺手把历史记录改成 CANCELED"则"记录逐字节不变"失败；把这些记录计为
// 异常则"分项 healthy / overall 退出码 0"失败；报告带明文 task_id 则脱敏断言失败。
void testInspectCancelHistoryIsDiagnosticOnly(const fs::path &pathRoot) {
    using namespace sp::engine;
    fs::remove_all(pathRoot / "cancel-inspect");
    const sp::Config config = makeEngineConfig(pathRoot / "cancel-inspect");
    const std::string strProject = "proj-cancel-inspect";
    const std::string strTaskLegacy = "task-legacy-failed-cancel";
    const std::string strTaskCancelled = "task-already-cancelled";
    {
        MetaState state(config, "node-1");
        state.open();
        // 旧语义留下的形态：FAILED 且 cancel_requested=true（启用边界之前的日志重放结果）。
        state.putConversion(strTaskLegacy,
                            conversionRecordJson(strProject, strTaskLegacy, "FAILED", "worker-x",
                                                 true, 0, 100));
        // 正常取消终态：不应被计入。
        state.putConversion(strTaskCancelled,
                            conversionRecordJson(strProject, strTaskCancelled, "CANCELED",
                                                 "worker-x", true, 0, 100));
        state.close();
    }
    std::string strBefore;
    {
        MetaState state(config, "node-1");
        state.openReadOnly();
        strBefore = state.getConversion(strTaskLegacy).value_or("");
        state.close();
    }

    const OfflineInspection inspection = inspectOfflineState(config);
    const sp::Json jsSection = inspection.m_jsSections["cancel_resolution"];
    check(inspection.m_bComplete && inspection.m_jsSections.contains("cancel_resolution"),
          "取消诊断：检测完成且分项存在");
    check(jsSection.value("status", std::string()) == "healthy", "取消诊断：分项 healthy");
    check(jsSection.value("scanned_tasks", 0ULL) == 2ULL, "取消诊断：扫描到全部转换任务主记录");
    check(jsSection.value("legacy_failed_cancel_requested", 0ULL) == 1ULL,
          "取消诊断：只统计 FAILED + cancel_requested=true 的存量记录");
    check(!jsSection.value("conversion_cancel_resolution_enabled", true),
          "取消诊断：报告标记未启用（键缺失 = 未启用）");
    check(jsSection.value("action", std::string()) == "diagnose_only",
          "取消诊断：处置指引是仅诊断");
    check(inspection.m_nExitCode == 0,
          "取消诊断：存量记录是旧语义下的期望形态，不改变整体退出码");
    // 脱敏：报告不含任务明文 ID（只给 sha256 前缀）。
    check(sp::dumpJson(jsSection).find(strTaskLegacy) == std::string::npos,
          "取消诊断：报告不含任务明文 ID（只给摘要）");

    std::string strAfter;
    {
        MetaState state(config, "node-1");
        state.openReadOnly();
        strAfter = state.getConversion(strTaskLegacy).value_or("");
        state.close();
    }
    check(!strBefore.empty() && strBefore == strAfter,
          "取消诊断：只读——历史记录逐字节不变（不擅自批量改历史结果）");
}

int runEngineInspectUnitTests(const fs::path &pathRoot) {
    // B5-6.3-01..06/08、B5-6.5-02..05 的判别性回归。
    testScrubPagedAndSeparatedFromRepair(pathRoot);
    testVerifyCacheAndScrubForcedRecheck(pathRoot);
    testVerifyCacheKeyIdentityAndRetry(pathRoot);
    testVerifyCacheRangeReadViaEngine(pathRoot);
    testInspectKeyLayoutReport(pathRoot);
    testInspectOfflineSnapshotSplit(pathRoot);
    // §4.3 启用前只读检查（脱敏、只读、不自动修复）。
    testInspectBlobGcPrecheckReadOnly(pathRoot);
    // §9：既有 FAILED + cancel_requested=true 的存量记录仅诊断，不批量改写。
    testInspectCancelHistoryIsDiagnosticOnly(pathRoot);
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
    return runEngineInspectUnitTests(pathRoot) == 0 ? 0 : 1;
}
