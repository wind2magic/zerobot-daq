// 文件式快照 v2/v3：格式、篡改、恢复、租约与代际回收（引擎单测，P0-6 按域拆分，纯机械搬移）。
// 测试函数体逐字未改；共享 fixture 见 tests/support/（offline_fixtures 依次包含
// support 与 fixtures）。
#include "support/engine_unit_offline_fixtures.h"
#include "support/engine_unit_entrypoints.h"


// 快照把 RocksDB 原始键直接当 JSON 对象的键。keyPackageVersion、
// keyAnnotationEpisode、keyAnnotationReview、keyObjectChunk 的键里含
// encodeUint64/encodeUint32 的大端整数，数值 ≥128 时出现非 UTF-8 字节，被
// error_handler_t::replace 替换成 U+FFFD（EF BF BD，3 字节）：
//   - 两个键替换后可能相同（版本 128 与 129）→ 恢复时重复键检查失败 → 节点拒绝启动；
//   - 不撞的键被改写成错误的键 → 版本/episode/块引用静默丢失；
//   - 安装标记的 sha256 是对已损坏的 JSON 算的，校验发现不了。
// 格式 v2 用 base64 键值解决。本用例覆盖"键含 0x80/0xFF 字节"的导出→恢复→读回一致。
// 判别性：把 base64 改回原始键，本用例必须失败（键被替换成 U+FFFD）。
void testSnapshotV2BinaryKeysRoundTrip(const fs::path &pathRoot) {
    using namespace sp::engine;
    fs::remove_all(pathRoot / "snap-v2-bin");
    sp::Config config = makeEngineConfig(pathRoot / "snap-v2-bin");
    config.m_strNodeId = "node-1";

    MetaState state(config, "node-1");
    state.open();
    // 版本号 128 / 129 / 200：键尾 be64 出现 0x80、0x81、0xC8 字节（非 UTF-8）。
    // 版本 128 与 129 的键在"替换成 U+FFFD"后会**撞成同一个键**，正是最危险的现场。
    check(state.putPackageVersion("pkg-binkey", 128, "{\"v\":128}"), "快照v2：写入版本 128");
    check(state.putPackageVersion("pkg-binkey", 129, "{\"v\":129}"), "快照v2：写入版本 129");
    check(state.putPackageVersion("pkg-binkey", 200, "{\"v\":200}"), "快照v2：写入版本 200");

    const std::string strSnapshot = state.snapshotJson();
    // v2 必须带 format 字段、且**不含** U+FFFD（二进制键已被 base64 编码）。
    check(strSnapshot.find("\"format\":2") != std::string::npos,
          "快照v2：导出带 format:2");
    check(strSnapshot.find("\xEF\xBF\xBD") == std::string::npos,
          "快照v2：导出**不含** U+FFFD（二进制键已无损编码）");
    state.close();

    // 恢复后逐项读回：三个版本必须都在且内容正确（旧实现会撞键或写错键）。
    MetaState restored(config, "node-1");
    restored.open();
    check(restored.restoreSnapshotJson(strSnapshot), "快照v2：恢复成功（无重复键拒绝）");
    for (const auto &[nVersion, strWant] :
         {std::pair<uint64_t, std::string>{128, "{\"v\":128}"},
          std::pair<uint64_t, std::string>{129, "{\"v\":129}"},
          std::pair<uint64_t, std::string>{200, "{\"v\":200}"}}) {
        const auto optGot = restored.getPackageVersion("pkg-binkey", nVersion);
        check(optGot.has_value() && *optGot == strWant,
              "快照v2：恢复后版本 " + std::to_string(nVersion) + " 逐字节一致");
    }
    // 只读检测：正常数据不应报出不合法后缀键。
    const sp::Json jsReport = sp::parseJsonStrict(restored.inspectStateReport(), "inspect");
    check(jsReport.value("bad_suffix_total", 1ULL) == 0,
          "快照v2：inspect-state 报告无不合法后缀键");
    restored.close();
}

// 向后兼容策略：
//   - 旧格式（无 "format"）且**不含** U+FFFD → 可恢复（当时未发生替换，本身无损）；
//   - 旧格式且含 U+FFFD → 拒绝恢复（键已破坏，不能静默写进状态机）；
//   - 未知 format（如 3）→ 拒绝（不能按当前规则解释）。
// 判别性：撤销 U+FFFD 拒绝分支后，第三条断言失败（损坏快照被接受）。
void testSnapshotLegacyFormatPolicy(const fs::path &pathRoot) {
    using namespace sp::engine;
    fs::remove_all(pathRoot / "snap-legacy-policy");
    sp::Config config = makeEngineConfig(pathRoot / "snap-legacy-policy");
    config.m_strNodeId = "node-1";

    // (a) 干净的旧格式：可恢复。
    const std::string strCleanLegacy = sp::dumpJson(
        {{"commit_index", 1}, {"term", 1},
         {"data", sp::Json{{"meta", sp::Json{{"k", "v"}}},
                           {"chunks", sp::Json::object()},
                           {"tasks", sp::Json::object()},
                           {"idempotency", sp::Json::object()}}}});
    {
        MetaState state(config, "node-1");
        state.open();
        check(state.restoreSnapshotJson(strCleanLegacy), "旧格式策略：无 U+FFFD 的旧格式可恢复");
        check(state.getGeneric(MetaState::cfMeta(), "k") == std::optional<std::string>("v"),
              "旧格式策略：旧格式内容已写入");
        state.close();
    }

    // (b) 含 U+FFFD 的旧格式：拒绝，且不写任何键。
    std::string strCorruptLegacy = strCleanLegacy;
    // 把键替换成含 U+FFFD 的形态（模拟版本 128 的键被替换后的样子）。
    const std::string strUfffd = "\xEF\xBF\xBD";
    strCorruptLegacy.insert(strCorruptLegacy.find("\"k\""), "");
    const std::string strCorrupt =
        std::string("{\"commit_index\":1,\"term\":1,\"data\":{\"meta\":{\"pkg/seg/version/") +
        strUfffd + strUfffd + strUfffd + strUfffd + strUfffd + strUfffd + strUfffd + strUfffd +
        strUfffd + "\":\"{}\"},\"chunks\":{},\"tasks\":{},\"idempotency\":{}}}";
    {
        fs::remove_all(pathRoot / "snap-legacy-corrupt");
        MetaState state(makeEngineConfig(pathRoot / "snap-legacy-corrupt"), "node-1");
        state.open();
        check(!state.restoreSnapshotJson(strCorrupt),
              "旧格式策略：含 U+FFFD 的旧格式必须拒绝恢复（键已破坏）");
        check(!state.getGeneric(MetaState::cfMeta(), "pkg/seg/version/" + strUfffd).has_value(),
              "旧格式策略：被拒的快照未写入任何键");
        state.close();
    }

    // (c) 未知 format 版本：拒绝。
    const std::string strFuture = sp::dumpJson(
        {{"commit_index", 1}, {"term", 1}, {"format", 3},
         {"data", sp::Json{{"meta", sp::Json::object()},
                           {"chunks", sp::Json::object()},
                           {"tasks", sp::Json::object()},
                           {"idempotency", sp::Json::object()}}}});
    {
        fs::remove_all(pathRoot / "snap-legacy-future");
        MetaState state(makeEngineConfig(pathRoot / "snap-legacy-future"), "node-1");
        state.open();
        check(!state.restoreSnapshotJson(strFuture),
              "旧格式策略：未知 format 版本必须拒绝（不能按当前规则解释）");
        state.close();
    }
}

// 用例 1（-1）：format:3 往返。导出 → 按描述符安装 → 六 CF 键值与源一致
//（含 chunkrefs）。判别性：把恢复端的 chunkrefs CF 写入去掉 → 本用例 chunkrefs 不一致。
void testSnapshotFileV3RoundTrip(const fs::path &pathRoot) {
    using namespace sp::engine;
    const fs::path pathSeedSrc = pathRoot / "snapv3-src";
    fs::remove_all(pathSeedSrc);
    MetaState src(makeEngineConfig(pathSeedSrc), "src");
    src.open();
    seedSnapshotSourceContentsForTest(src);
    SnapshotFileDescriptor desc;
    check(src.exportSnapshotFile(7, 3, &desc), "v3 往返：导出 format:3 文件成功");
    check(!desc.m_strPath.empty() && desc.m_u64Bytes > 0 && desc.m_strSha256.size() == 64,
          "v3 往返：描述符含路径/长度/total_sha256");
    check(desc.m_strPath.find("snapshots/") != std::string::npos ||
              desc.m_strPath.find("snapshots\\") != std::string::npos,
          "v3 往返：文件位于 snapshots 目录");
    check(fs::file_size(desc.m_strPath) == desc.m_u64Bytes,
          "v3 往返：文件长度与描述符一致");
    src.close();

    // 目标库预置"快照外的残留键"，验证安装是**纯函数**（清空本地残留）。
    fs::remove_all(pathRoot / "snapv3-dst");
    MetaState dst(makeEngineConfig(pathRoot / "snapv3-dst"), "dst");
    dst.open();
    dst.putGeneric(MetaState::cfMeta(), "stale-key", "stale-value");
    dst.putGeneric(MetaState::cfChunkRefs(), keyChunkRefObject("stale-chunk", "stale-obj", 0),
                   "stale-ref");
    check(dst.restoreSnapshotFile(desc, 7, 3), "v3 往返：按描述符安装成功");
    check(!dst.getGeneric(MetaState::cfMeta(), "stale-key").has_value(),
          "v3 往返：安装是快照纯函数（清空 meta 残留键）");
    check(!dst.hasKeyWithPrefix(MetaState::cfChunkRefs(), "chunkref/stale"),
          "v3 往返：安装清空 chunkrefs 残留");
    check(dst.commitIndex() == 7 && dst.term() == 3, "v3 往返：边界随快照发布");

    // 六个 CF 键值与源逐条一致（重新打开一个源副本比对，因 src 已 close）。
    MetaState src2(makeEngineConfig(pathRoot / "snapv3-src"), "src");
    src2.open();
    const std::string strMismatch = compareAllCfsForTest(src2, dst);
    check(strMismatch.empty(), "v3 往返：六 CF 键值与源一致（不一致 CF=" + strMismatch + "）");
    check(dst.hasKeyWithPrefix(MetaState::cfChunkRefs(), keyChunkRefObjectOwnerPrefix("chunk-a", "obj-a")),
          "v3 往返：chunkrefs 索引随 v3 快照往返");
    check(dst.maxCommandVersion() == 2, "v3 往返：已应用 cv 水位随 v3 快照往返");
    src2.close();
    dst.close();

    // 空快照（record_count=0）：导出 → 安装不因"零记录"报错（边界回归）。
    fs::remove_all(pathRoot / "snapv3-empty-src");
    MetaState emptySrc(makeEngineConfig(pathRoot / "snapv3-empty-src"), "src");
    emptySrc.open();
    SnapshotFileDescriptor emptyDesc;
    check(emptySrc.exportSnapshotFile(3, 1, &emptyDesc), "v3 往返：空快照导出成功");
    check(emptySrc.lastExportRecordCountForTest() == 0, "v3 往返：空快照记录数为 0");
    emptySrc.close();
    fs::remove_all(pathRoot / "snapv3-empty-dst");
    MetaState emptyDst(makeEngineConfig(pathRoot / "snapv3-empty-dst"), "dst");
    emptyDst.open();
    check(emptyDst.restoreSnapshotFile(emptyDesc, 3, 1), "v3 往返：空快照安装成功");
    check(emptyDst.term() == 1, "v3 往返：空快照头部 term 正确发布");
    emptyDst.close();
}

// 用例 2（-2）：篡改必拒。逐项：正文、长度、CF ID、记录数、末尾 SHA-256、
// 边界不一致。判别性：撤销对应校验 → 该项断言失败。
void testSnapshotFileV3TamperRejected(const fs::path &pathRoot) {
    using namespace sp::engine;
    const fs::path pathSeedSrc = pathRoot / "snapv3-tamper-src";
    fs::remove_all(pathSeedSrc);
    MetaState src(makeEngineConfig(pathSeedSrc), "src");
    src.open();
    seedSnapshotSourceContentsForTest(src);
    SnapshotFileDescriptor desc;
    check(src.exportSnapshotFile(7, 3, &desc), "v3 篡改：导出成功");
    src.close();
    const std::string strGood = readFileBytesForTest(desc.m_strPath);
    check(strGood.size() == desc.m_u64Bytes, "v3 篡改：读回源文件长度一致");

    // 每次篡改都写到独立目标库，逐项断言拒绝。
    const auto fnTryRestore = [&](const std::string &strName, const std::string &strBytes,
                                  const SnapshotFileDescriptor &descIn,
                                  uint64_t u64Index, uint64_t u64Term) {
        const fs::path pathDst = pathRoot / strName;
        fs::remove_all(pathDst);
        const fs::path pathFile = pathDst / "tampered.sp3";
        fs::create_directories(pathDst);
        writeFileBytesForTest(pathFile.string(), strBytes);
        SnapshotFileDescriptor descTry = descIn;
        descTry.m_strPath = pathFile.string();
        descTry.m_u64Bytes = strBytes.size();
        MetaState dst(makeEngineConfig(pathDst), "dst");
        dst.open();
        const bool bOk = dst.restoreSnapshotFile(descTry, u64Index, u64Term);
        dst.close();
        return bOk;
    };

    // (a) 篡改正文（翻转一个值字节，保持长度与头/尾一致）。total_sha256 与末尾内部校验
    //     都会因内容变化而不匹配。
    {
        std::string strTampered = strGood;
        // 翻转最后一个记录区字节（末尾 32 字节是内部校验，避开它）。记录区在头之后。
        const size_t nFlip = strTampered.size() - kSnapshotTrailerBytes - 1;
        strTampered[nFlip] = static_cast<char>(strTampered[nFlip] ^ 0x01);
        check(!fnTryRestore("snapv3-t-body", strTampered, desc, 7, 3),
              "v3 篡改：正文被改必须拒绝");
    }
    // (b) 截断（长度与描述符不一致）。
    {
        const std::string strShort = strGood.substr(0, strGood.size() - 50);
        check(!fnTryRestore("snapv3-t-len", strShort, desc, 7, 3),
              "v3 篡改：长度/截断必须拒绝");
    }
    // (c) 篡改 CF ID（把首条记录的 cf_id 改成未知 9）。先定位首条记录：头之后第一字节。
    {
        std::string strTampered = strGood;
        strTampered[kSnapshotHeaderBytes] = static_cast<char>(9);  // 未知 CF ID
        check(!fnTryRestore("snapv3-t-cfid", strTampered, desc, 7, 3),
              "v3 篡改：未知 CF ID 必须拒绝");
    }
    // (d) 篡改记录数（头部 record_count 改大）。头部位移：magic8+ver4+4*8+bitmap1 = 45。
    {
        std::string strTampered = strGood;
        const size_t nCountOff = kSnapshotHeaderBytes - 8;
        for (size_t nIndex = 0; nIndex < 8; ++nIndex) {
            strTampered[nCountOff + nIndex] = 0;
        }
        strTampered[nCountOff + 7] = static_cast<char>(0xFF);
        check(!fnTryRestore("snapv3-t-count", strTampered, desc, 7, 3),
              "v3 篡改：记录数被篡改必须拒绝");
    }
    // (e) 篡改末尾内部 SHA-256（末尾字节翻转）。内部校验不匹配即拒绝。
    {
        std::string strTampered = strGood;
        strTampered[strTampered.size() - 1] = static_cast<char>(strTampered.back() ^ 0xFF);
        check(!fnTryRestore("snapv3-t-trailer", strTampered, desc, 7, 3),
              "v3 篡改：末尾内部校验被改必须拒绝");
    }
    // (f) 头部/安装请求边界不一致（请求 index 与头部不符）。
    {
        const fs::path pathDst = pathRoot / "snapv3-t-boundary";
        fs::remove_all(pathDst);
        const fs::path pathFile = pathDst / "boundary.sp3";
        fs::create_directories(pathDst);
        writeFileBytesForTest(pathFile.string(), strGood);
        SnapshotFileDescriptor descTry = desc;
        descTry.m_strPath = pathFile.string();
        MetaState dst(makeEngineConfig(pathDst), "dst");
        dst.open();
        check(!dst.restoreSnapshotFile(descTry, 99, 3),
              "v3 篡改：头部 index 与安装请求不一致必须拒绝");
        check(!dst.restoreSnapshotFile(descTry, 7, 99),
              "v3 篡改：头部 term 与安装请求不一致必须拒绝");
        dst.close();
    }
    // (g) magic/版本：改成未知 format 必须 fail-closed（不按 v2/v3 猜测）。
    {
        std::string strTampered = strGood;
        strTampered[kSnapshotMagicBytes + 3] = 9;  // version=9
        check(!fnTryRestore("snapv3-t-ver", strTampered, desc, 7, 3),
              "v3 篡改：未知 format 版本必须 fail-closed");
    }
}

// 用例 3（-3）：未知 CF ID / 缺必需 CF / 重复键 → 拒绝。这些是**格式层**校验，
// 直接在 codec 层验证（恢复端对未知 CF ID 亦拒绝，见篡改用例 c）。
void testSnapshotFileV3StructuralRejected(const fs::path &pathRoot) {
    using namespace sp::engine;
    // (a) 缺必需 CF：头部 bitmap 少一位（去掉 chunkrefs）。
    {
        fs::path pathDir = pathRoot / "snapv3-missing-cf";
        fs::remove_all(pathDir);
        sp::ensureDir(pathDir);
        sp::TempFile tempFile(pathDir, ".sp3");
        SnapshotFileWriter writer(tempFile.fd());
        SnapshotFileHeader header;
        header.m_u64SnapshotIndex = 1;
        header.m_u64SnapshotTerm = 1;
        header.m_u8CfBitmap = kU8SnapshotKnownCfBitmap & static_cast<uint8_t>(~0x20);  // 去 chunkrefs
        header.m_u64RecordCount = 0;
        std::string strError;
        check(!writer.writeHeader(header, &strError),
              "v3 结构：缺必需 CF（chunkrefs）的头部必须被拒");
    }
    // (b) 未知 CF ID 位（bit6 保留位置位）。
    {
        fs::path pathDir = pathRoot / "snapv3-unknown-bit";
        fs::remove_all(pathDir);
        sp::ensureDir(pathDir);
        sp::TempFile tempFile(pathDir, ".sp3");
        SnapshotFileWriter writer(tempFile.fd());
        SnapshotFileHeader header;
        header.m_u64SnapshotIndex = 1;
        header.m_u64SnapshotTerm = 1;
        header.m_u8CfBitmap = static_cast<uint8_t>(kU8SnapshotKnownCfBitmap | 0x40);
        header.m_u64RecordCount = 0;
        std::string strError;
        check(!writer.writeHeader(header, &strError),
              "v3 结构：未知 CF 位必须被拒（fail-closed）");
    }
    // (c) 重复键（同 CF 内键非严格递增）：写第二条与第一条相同键必须被拒。
    {
        fs::path pathDir = pathRoot / "snapv3-dup-key";
        fs::remove_all(pathDir);
        sp::ensureDir(pathDir);
        sp::TempFile tempFile(pathDir, ".sp3");
        SnapshotFileWriter writer(tempFile.fd());
        SnapshotFileHeader header;
        header.m_u64SnapshotIndex = 1;
        header.m_u64SnapshotTerm = 1;
        header.m_u8CfBitmap = kU8SnapshotKnownCfBitmap;
        header.m_u64RecordCount = 2;
        std::string strError;
        check(writer.writeHeader(header, &strError), "v3 结构：重复键用例头部合法");
        check(writer.writeRecord(kU8SnapshotCfIdMeta, "dup", "v1", &strError),
              "v3 结构：写入第一条");
        check(!writer.writeRecord(kU8SnapshotCfIdMeta, "dup", "v2", &strError),
              "v3 结构：重复键必须被拒（同一 CF 键非严格递增）");
    }
}

// 用例 4（-4）：旧 v2 快照在新二进制仍可恢复；未知 format fail-closed。
void testSnapshotFileV3LegacyCoexist(const fs::path &pathRoot) {
    using namespace sp::engine;
    const fs::path pathSeedSrc = pathRoot / "snapv3-legacy-src";
    fs::remove_all(pathSeedSrc);
    MetaState src(makeEngineConfig(pathSeedSrc), "src");
    src.open();
    seedSnapshotSourceContentsForTest(src);
    // v2 快照（新二进制总是枚举六个 CF）。
    const std::string strV2 = src.snapshotJson();
    src.close();

    fs::remove_all(pathRoot / "snapv3-legacy-dst");
    MetaState dst(makeEngineConfig(pathRoot / "snapv3-legacy-dst"), "dst");
    dst.open();
    check(dst.restoreSnapshotJson(strV2), "v3 兼容：旧 v2 快照仍可恢复");
    check(dst.hasKeyWithPrefix(MetaState::cfChunkRefs(),
                               keyChunkRefObjectOwnerPrefix("chunk-a", "obj-a")),
          "v3 兼容：v2 恢复带回 chunkrefs CF");

    // 未知 format：fail-closed（不按当前规则解释）。
    sp::Json jsUnknown = sp::parseJsonStrict(strV2, "snapshot");
    jsUnknown["format"] = 99;
    check(!dst.restoreSnapshotJson(sp::dumpJson(jsUnknown)),
          "v3 兼容：未知 format 必须 fail-closed");
    dst.close();
}

// 用例 5（-5）：分批恢复中途崩溃 → 依标记从头重建、不就绪于半份。
// 本波次用测试缝 setRestoreBatchHookForTest 模拟"第 1 批后崩溃"，验证：
// (a) 恢复返回失败、边界不发布（不暴露半份 MetaState）；(b) 清除钩子后重入恢复成功且
// 六 CF 与源一致。判别性：去掉"失败即返回 false、不发布边界"→ (a) 断言失败。
void testSnapshotFileV3BatchedRestoreCrash(const fs::path &pathRoot) {
    using namespace sp::engine;
    const fs::path pathSeedSrc = pathRoot / "snapv3-batch-src";
    fs::remove_all(pathSeedSrc);
    MetaState src(makeEngineConfig(pathSeedSrc), "src");
    src.open();
    seedSnapshotSourceContentsForTest(src);
    SnapshotFileDescriptor desc;
    check(src.exportSnapshotFile(7, 3, &desc), "v3 分批：导出成功");
    src.close();

    fs::remove_all(pathRoot / "snapv3-batch-dst");
    MetaState dst(makeEngineConfig(pathRoot / "snapv3-batch-dst"), "dst");
    dst.open();
    dst.putGeneric(MetaState::cfMeta(), "k1", "old-value");  // 残留：重建后应被快照覆盖
    // 模拟"第 1 批提交后崩溃"：恢复返回失败、边界不发布。
    dst.setRestoreBatchHookForTest([](uint64_t u64BatchNo) { return u64BatchNo != 1; });
    check(!dst.restoreSnapshotFile(desc, 7, 3), "v3 分批：中途崩溃时恢复必须返回失败");
    check(dst.commitIndex() != 7, "v3 分批：崩溃后不发布快照边界（不暴露半份边界）");
    // 故障解除：从头重建（可重入），六 CF 与源一致。
    dst.setRestoreBatchHookForTest(nullptr);
    check(dst.restoreSnapshotFile(desc, 7, 3), "v3 分批：重入恢复成功（可重入）");
    check(dst.commitIndex() == 7 && dst.term() == 3, "v3 分批：重入后边界正确发布");
    MetaState src2(makeEngineConfig(pathRoot / "snapv3-batch-src"), "src");
    src2.open();
    const std::string strMismatch = compareAllCfsForTest(src2, dst);
    check(strMismatch.empty(),
          "v3 分批：重入后六 CF 与源一致（不一致 CF=" + strMismatch + "）");
    src2.close();
    dst.close();
}

// 用例 6（-6）：导出孤儿文件清理（提交前崩溃）。构造 snapshots 目录下的
// 无关文件，调用 cleanupOrphanSnapshotFiles（保留当前描述符路径）后必须被删除，
// 而被引用的文件保留。判别性：不清理 → 断言失败。
void testSnapshotFileV3OrphanCleanup(const fs::path &pathRoot) {
    using namespace sp::engine;
    const fs::path pathSeedSrc = pathRoot / "snapv3-orphan-src";
    fs::remove_all(pathSeedSrc);
    MetaState src(makeEngineConfig(pathSeedSrc), "src");
    src.open();
    seedSnapshotSourceContentsForTest(src);
    SnapshotFileDescriptor desc;
    check(src.exportSnapshotFile(7, 3, &desc), "v3 孤儿：导出成功");
    const fs::path pathDir = snapshotDirForRoot(pathRoot / "snapv3-orphan-src");
    // 造两个孤儿：一个未引用快照 + 一个残留临时文件。
    const fs::path pathOrphan = pathDir / "snapshot-99-99-deadbeefdeadbeef.sp3";
    const fs::path pathTmp = pathDir / "leftover.sp3.tmp";
    writeFileBytesForTest(pathOrphan.string(), "orphan-bytes");
    writeFileBytesForTest(pathTmp.string(), "tmp-bytes");
    check(fs::exists(pathOrphan) && fs::exists(pathTmp), "v3 孤儿：预置孤儿文件");
    const uint64_t u64Removed = src.cleanupOrphanSnapshotFiles(desc.m_strPath);
    check(u64Removed == 2, "v3 孤儿：清理删除两个未引用文件（实际 " +
                               std::to_string(u64Removed) + "）");
    check(fs::exists(desc.m_strPath), "v3 孤儿：被引用的快照文件必须保留");
    check(!fs::exists(pathOrphan) && !fs::exists(pathTmp), "v3 孤儿：孤儿已被删除");
    src.close();
}

// 用例 7（-7）：导出不构造整份内存 JSON——导出路径与旧 snapshotJson 分离。
// 断言：导出记录数 = 六 CF 实际键数；导出的 format:3 文件非 JSON（magic 前缀）；
// 且旧 snapshotJson 仍可用（两条路径并存）。判别性：把导出改成先 snapshotJson 再解析
// → 迁移断言（记录数 == 键数、文件以 magic 开头）失败。
void testSnapshotFileV3ExportPathSeparation(const fs::path &pathRoot) {
    using namespace sp::engine;
    const fs::path pathSeedSrc = pathRoot / "snapv3-sep-src";
    fs::remove_all(pathSeedSrc);
    MetaState src(makeEngineConfig(pathSeedSrc), "src");
    src.open();
    seedSnapshotSourceContentsForTest(src);
    // 统计六 CF 实际键数。
    uint64_t u64Keys = 0;
    const std::vector<std::string> vCfNames = {MetaState::cfMeta(), "placement",
                                               MetaState::cfChunks(), MetaState::cfTasks(),
                                               MetaState::cfIdempotency(),
                                               MetaState::cfChunkRefs()};
    for (const std::string &strCf : vCfNames) {
        u64Keys += readCfForTest(src, strCf).size();
    }
    SnapshotFileDescriptor desc;
    check(src.exportSnapshotFile(7, 3, &desc), "v3 分离：导出成功");
    check(src.lastExportRecordCountForTest() == u64Keys,
          "v3 分离：导出记录数等于六 CF 键数（逐记录写，不构造整份 JSON）");
    const std::string strBytes = readFileBytesForTest(desc.m_strPath);
    check(strBytes.compare(0, kSnapshotMagicBytes, kSnapshotMagic) == 0,
          "v3 分离：导出文件以 format:3 magic 开头（非 JSON）");
    // 旧 v2 路径仍可用（共存）。
    check(!src.snapshotJson().empty(), "v3 分离：旧 snapshotJson 路径仍可用（共存）");
    check(static_cast<uint64_t>(desc.m_u64Bytes) > u64Keys,
          "v3 分离：文件含头/尾开销（长度 > 记录数）");
    src.close();
}

// 用例 8：Raft 库保存描述符与安装标记；按描述符安装后重开可据标记恢复。
// 覆盖"正文先 durable、元数据后发布"的顺序与标记引用文件。
void testSnapshotFileV3RaftDescriptor(const fs::path &pathRoot) {
    using namespace sp::engine;
    const fs::path pathNode = pathRoot / "snapv3-raft-desc";
    fs::remove_all(pathNode);
    sp::Config config = makeEngineConfig(pathNode);
    config.m_strNodeId = "node-1";
    config.m_vClusterNodes = {"node-1"};

    const fs::path pathSeedSrc = pathRoot / "snapv3-raft-src";
    fs::remove_all(pathSeedSrc);
    MetaState src(makeEngineConfig(pathSeedSrc), "src");
    src.open();
    seedSnapshotSourceContentsForTest(src);
    SnapshotFileDescriptor desc;
    check(src.exportSnapshotFile(5, 2, &desc), "v3 描述符：导出成功");
    src.close();

    {
        RaftLog log(config, "node-1");
        log.open();
        // 冲突后缀：本地索引 1..3 旧任期，安装 5 覆盖（后缀丢弃）。
        for (uint64_t u64Index = 1; u64Index <= 3; ++u64Index) {
            LogEntry entry;
            entry.m_u64Index = u64Index;
            entry.m_u64Term = 9;
            entry.m_strPayload = "stale";
            check(log.append({entry}), "v3 描述符：预置旧日志");
        }
        check(log.saveSnapshotFile(desc, true), "v3 描述符：保存描述符 + 安装标记");
        check(log.loadSnapshotFile().has_value(), "v3 描述符：可读回描述符");
        check(log.loadSnapshotFile()->m_desc.m_strSha256 == desc.m_strSha256,
              "v3 描述符：描述符 total_sha256 一致");
        check(log.loadSnapshotFile()->m_desc.m_u64CommitIndex == 7,
              "v3 描述符：commit_index 由文件头部回填并持久化");
        check(!log.loadSnapshot().has_value(), "v3 描述符：旧正文键已清除（不掩盖描述符）");
        check(log.snapshotIndex() == 5 && log.snapshotTerm() == 2, "v3 描述符：边界已推进");
        check(log.lastIndex() == 5, "v3 描述符：冲突后缀被丢弃");
        const auto optMarker = log.pendingSnapshotInstall();
        check(optMarker.has_value() && optMarker->isFile(),
              "v3 描述符：安装标记为文件型");
        check(optMarker->m_desc.m_strPath == desc.m_strPath,
              "v3 描述符：标记引用同一不可变文件");
        check(log.snapshotMatchesMarker(*optMarker),
              "v3 描述符：标记校验（文件存在且大小一致）通过");
        log.close();
    }
    // "提交前崩溃"：标记仍在，重启后据标记恢复 → complete 清标记。
    {
        RaftLog log(config, "node-1");
        log.open();
        const auto optMarker = log.pendingSnapshotInstall();
        check(optMarker.has_value(), "v3 描述符：重启后发现文件安装标记");
        check(log.completeSnapshotInstall(optMarker->m_u64Index),
              "v3 描述符：收尾推进边界并清标记");
        check(!log.pendingSnapshotInstall().has_value(), "v3 描述符：标记已清除");
        check(log.lastApplied() == 5, "v3 描述符：lastApplied 落在安装索引");
        log.close();
    }
}

// 用例 9（端到端）：RaftNode 的文件式安装路径。经 stageAndInstallSnapshotFile
// 安装 → resumePendingInstallLocked 的文件分支 → 六 CF 重建、lastApplied 发布。
// 再验证重启（start）按描述符恢复。判别性：把 resume 的文件分支改成走旧正文路径 →
// 安装失败（旧正文不存在）。
void testSnapshotFileV3NodeInstall(const fs::path &pathRoot) {
    using namespace sp::engine;
    const fs::path pathNode = pathRoot / "snapv3-node-install";
    const fs::path pathSrc = pathRoot / "snapv3-node-src";
    fs::remove_all(pathNode);
    fs::remove_all(pathSrc);
    sp::Config config = makeEngineConfig(pathNode);
    config.m_strNodeId = "node-1";
    config.m_vClusterNodes = {"node-1"};

    // 源：导出 format:3 正文（含 chunkrefs）。
    MetaState src(makeEngineConfig(pathSrc), "src");
    src.open();
    seedSnapshotSourceContentsForTest(src);
    // 让头部边界与安装边界一致（真实导出时快照覆盖到 lastApplied）。
    src.setCommitIndex(5);
    src.setTerm(2);
    SnapshotFileDescriptor srcDesc;
    check(src.exportSnapshotFile(5, 2, &srcDesc), "v3 节点：导出源快照文件");
    const std::string strBody = readFileBytesForTest(srcDesc.m_strPath);
    src.close();

    MetaState dst(makeEngineConfig(pathNode), "node-1");
    dst.open();
    dst.putGeneric(MetaState::cfMeta(), "k1", "old");
    RaftNode node(
        config, "node-1", nullptr,
        [](uint64_t, const std::string &) { return std::string("{}"); },
        [&]() { return dst.snapshotJson(); },
        [&](const std::string &strJson) { return dst.restoreSnapshotJson(strJson); },
        [&](uint64_t u64Index, uint64_t u64Term) { return dst.beginSnapshotExport(u64Index, u64Term); },
        [&](const std::shared_ptr<SnapshotExportHandle> &handle, SnapshotFileDescriptor *pDesc) {
            return dst.finishSnapshotExport(handle, pDesc);
        },
        [&](const SnapshotFileDescriptor &desc, uint64_t u64Index, uint64_t u64Term) {
            return dst.restoreSnapshotFile(desc, u64Index, u64Term);
        },
        [&](const std::string &strKeep) { return dst.cleanupOrphanSnapshotFiles(strKeep); });
    node.setPeers({"node-1"});
    node.start();

    // 安装：stage 正文到本地不可变文件 → 描述符 + 标记 + 分批恢复。
    check(node.stageAndInstallSnapshotFile(strBody, 2, "node-2", 5, 2),
          "v3 节点：文件式安装成功（可 ACK）");
    check(node.appliedIndex() == 5, "v3 节点：lastApplied 发布到安装索引");
    // MetaState 的 commitIndex 来自快照头部（源导出时的提交边界=5），与 v2 恢复同语义。
    check(dst.commitIndex() == 5 && dst.term() == 2, "v3 节点：边界随安装发布");
    check(dst.hasKeyWithPrefix(MetaState::cfChunkRefs(),
                               keyChunkRefObjectOwnerPrefix("chunk-a", "obj-a")),
          "v3 节点：chunkrefs 随安装重建");
    check(dst.getGeneric(MetaState::cfMeta(), "k1") == std::optional<std::string>("v1"),
          "v3 节点：安装覆盖残留键（快照纯函数）");
    check(!node.snapshotInstallPending(), "v3 节点：安装完成后退出 pending");
    node.stop();
    dst.close();

    // 重启：start 按描述符恢复（分批、校验 total_sha256）。
    MetaState dst2(makeEngineConfig(pathNode), "node-1");
    dst2.open();
    RaftNode node2(
        config, "node-1", nullptr,
        [](uint64_t, const std::string &) { return std::string("{}"); },
        [&]() { return dst2.snapshotJson(); },
        [&](const std::string &strJson) { return dst2.restoreSnapshotJson(strJson); },
        [&](uint64_t u64Index, uint64_t u64Term) { return dst2.beginSnapshotExport(u64Index, u64Term); },
        [&](const std::shared_ptr<SnapshotExportHandle> &handle, SnapshotFileDescriptor *pDesc) {
            return dst2.finishSnapshotExport(handle, pDesc);
        },
        [&](const SnapshotFileDescriptor &desc, uint64_t u64Index, uint64_t u64Term) {
            return dst2.restoreSnapshotFile(desc, u64Index, u64Term);
        },
        [&](const std::string &strKeep) { return dst2.cleanupOrphanSnapshotFiles(strKeep); });
    node2.setPeers({"node-1"});
    bool bThrew = false;
    try {
        node2.start();
    } catch (const std::exception &) {
        bThrew = true;
    }
    check(!bThrew, "v3 节点：重启按描述符恢复成功（未失败启动）");
    check(node2.appliedIndex() == 5, "v3 节点：重启后 lastApplied 来自描述符");
    check(dst2.hasKeyWithPrefix(MetaState::cfChunkRefs(),
                                keyChunkRefObjectOwnerPrefix("chunk-a", "obj-a")),
          "v3 节点：重启后 chunkrefs 由文件恢复");
    node2.stop();
    dst2.close();
}

// 用例 9：能力门控。未全体确认支持时仍走旧方法；确认后才走 v3 分块。
// 判别性：撤销门控（恒走分块）→ "未确认时旧方法被调用/分块未被调用"断言失败。
// 用两个独立节点实例分阶段：导出格式也随门控（未确认导出 v2，确认后导出 v3 文件）。
void testSnapshotCapabilityGating(const fs::path &pathRoot) {
    using namespace sp::engine;
    SnapshotCapabilities caps;
    caps.m_u32MaxFormat = kSnapshotLocalMaxFormat;
    caps.m_bSupportsChunked = true;
    caps.m_u32CfSchemaVersion = kSnapshotCfSchemaVersion;

    // 阶段一（门控关闭）：只有 node-2 确认，node-3 未上报 → 走旧格式与旧方法。
    {
        const fs::path pathNodeA = pathRoot / "chunked-gate-off";
        fs::remove_all(pathNodeA);
        sp::Config config = makeEngineConfig(pathNodeA);
        config.m_strNodeId = "node-1";
        config.m_vClusterNodes = {"node-1", "node-2", "node-3"};
        config.m_u64SnapshotThreshold = 1;
        config.m_u64SnapshotMinIntervalMs = 0;
        config.m_u32SnapshotSendFormat = 3;  // 允许切换到 v3，但能力未齐 → 仍走旧方法
        config.m_u64SnapshotChunkBytes = 64;

        MetaState src(makeEngineConfig(pathRoot / "chunked-gate-off-src"), "node-1");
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
                      [&](const std::string &strKeep) {
                          return src.cleanupOrphanSnapshotFiles(strKeep);
                      });
        node.setPeers({"node-1", "node-2", "node-3"});
        node.start();
        for (int nWaited = 0; nWaited < 6000 && !node.isLeader(); nWaited += 20) {
            node.tick();
            std::this_thread::sleep_for(std::chrono::milliseconds(20));
        }
        for (int nWaited = 0; nWaited < 6000 && node.appliedIndex() == 0; nWaited += 20) {
            node.tick();
            std::this_thread::sleep_for(std::chrono::milliseconds(20));
        }
        node.setPeerSnapshotCapabilitiesForTest("node-2", caps);  // node-3 未上报
        check(!node.chunkedSnapshotSendEnabledForTest(),
              "能力门控：部分成员未确认时门控关闭");
        (void)node.maybeSnapshot();
        check(node.snapshotIndexForTest() > 0, "能力门控（关）：已生成快照");
        node.forcePeerNextIndexForTest("node-2", 1);
        node.forcePeerNextIndexForTest("node-3", 1);
        transport.resetSnapshotCalls();
        transport.resetChunkedCalls();
        transport.m_bBlockSnapshot.store(true);  // 阻塞旧发送以免立刻完成
        (void)node.propose("{\"op\":\"gate1\"}");
        for (int nWaited = 0; nWaited < 200 && transport.snapshotCalls() == 0; nWaited += 5) {
            std::this_thread::sleep_for(std::chrono::milliseconds(5));
        }
        check(transport.snapshotCalls() >= 1, "能力门控：未全体确认时走旧 InstallSnapshot");
        check(transport.chunkedCalls() == 0, "能力门控：未全体确认时不走分块 RPC");
        transport.m_bBlockSnapshot.store(false);
        node.stop();
        src.close();
    }

    // 阶段二（门控开启）：两 peer 都在导出前确认支持 → 导出 v3 并走分块 RPC。
    {
        const fs::path pathNodeB = pathRoot / "chunked-gate-on";
        fs::remove_all(pathNodeB);
        sp::Config config = makeEngineConfig(pathNodeB);
        config.m_strNodeId = "node-1";
        config.m_vClusterNodes = {"node-1", "node-2", "node-3"};
        config.m_u64SnapshotThreshold = 1;
        config.m_u64SnapshotMinIntervalMs = 0;
        config.m_u32SnapshotSendFormat = 3;
        config.m_u64SnapshotChunkBytes = 64;

        MetaState src(makeEngineConfig(pathRoot / "chunked-gate-on-src"), "node-1");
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
                      [&](const std::string &strKeep) {
                          return src.cleanupOrphanSnapshotFiles(strKeep);
                      });
        node.setPeers({"node-1", "node-2", "node-3"});
        node.start();
        for (int nWaited = 0; nWaited < 6000 && !node.isLeader(); nWaited += 20) {
            node.tick();
            std::this_thread::sleep_for(std::chrono::milliseconds(20));
        }
        for (int nWaited = 0; nWaited < 6000 && node.appliedIndex() == 0; nWaited += 20) {
            node.tick();
            std::this_thread::sleep_for(std::chrono::milliseconds(20));
        }
        node.setPeerSnapshotCapabilitiesForTest("node-2", caps);
        node.setPeerSnapshotCapabilitiesForTest("node-3", caps);
        check(node.chunkedSnapshotSendEnabledForTest(), "能力门控：全体确认后门控开启");
        (void)node.maybeSnapshot();
        check(node.snapshotIndexForTest() > 0, "能力门控（开）：已生成 v3 快照");
        node.forcePeerNextIndexForTest("node-2", 1);
        node.forcePeerNextIndexForTest("node-3", 1);
        transport.resetSnapshotCalls();
        transport.resetChunkedCalls();
        transport.m_bBlockChunked.store(true);
        (void)node.propose("{\"op\":\"gate2\"}");
        for (int nWaited = 0; nWaited < 200 && transport.chunkedCalls() == 0; nWaited += 5) {
            std::this_thread::sleep_for(std::chrono::milliseconds(5));
        }
        check(transport.chunkedCalls() >= 1, "能力门控：全体确认后走分块 RPC");
        check(transport.snapshotCalls() == 0, "能力门控：全体确认后不再走旧 InstallSnapshot");
        transport.m_bBlockChunked.store(false);
        node.stop();
        src.close();
    }
}

// ============================================================================
// §5.1/§5.2 快照导出与文件生命周期。
// ============================================================================

// §5.2：统一引用持有/待删除状态的类型语义。同路径引用合并计数、一个持有者
// 释放不影响其它持有者、待删除路径不得被新任务复活、未标记路径不得被回收。
void testSnapshotFileRegistryLeaseSemantics(const fs::path &pathRoot) {
    using namespace sp::engine;
    SnapshotFileRegistry registry;
    const std::string strPathA = (pathRoot / "registry-lease-a.sp3").string();
    const std::string strPathB = (pathRoot / "registry-lease-b.sp3").string();
    writeFileBytesForTest(strPathA, "snapshot-bytes-a");
    writeFileBytesForTest(strPathB, "snapshot-bytes-b");

    SnapshotFileLease leaseA1 = registry.acquire(strPathA);
    SnapshotFileLease leaseA2 = registry.acquire(strPathA);
    check(leaseA1.valid() && leaseA2.valid(), "§5.2 登记：同一路径可被多个持有者登记");
    check(registry.refCount(strPathA) == 2, "§5.2 登记：同路径引用合并计数");
    // 一个持有者释放不得删掉其它持有者正在用的文件。
    check(!leaseA1.release(false), "§5.2 登记：仍有其它引用时不进入可回收状态");
    check(registry.refCount(strPathA) == 1, "§5.2 登记：释放只减自己的引用");
    check(!registry.pendingDelete(strPathA), "§5.2 登记：未标记待删除的路径不在删除流程");
    check(leaseA2.release(true), "§5.2 登记：标记待删除且引用归零 → 可回收");
    check(registry.pendingDelete(strPathA), "§5.2 登记：待删除状态已记录");
    // 待删除路径不得被新的持有者取得：否则"检查后判定无人引用"与"新任务又取得该
    // 路径"会交错，unlink 掉别人正在读的文件。
    SnapshotFileLease leaseRevive = registry.acquire(strPathA);
    check(!leaseRevive.valid(), "§5.2 登记：待删除路径不得被新的 acquire 复活");
    check(registry.drainablePaths().size() == 1, "§5.2 登记：回收队列只含待删除且引用归零的路径");
    // 未标记的路径即便引用归零也不得被回收。
    SnapshotFileLease leaseB = registry.acquire(strPathB);
    check(leaseB.valid() && registry.referenced(strPathB), "§5.2 登记：未标记路径仍被引用");
    check(leaseB.release(false) == false, "§5.2 登记：未标记待删除的路径不进入可回收状态");
    check(!leaseB.reclaim(), "§5.2 回收：未标记待删除的路径不得被回收");
    check(fs::exists(strPathB), "§5.2 回收：未标记路径的文件仍在");
    // 标记 + 归零后的锁外回收（unlink）必须真正删除并清除记账。
    check(leaseA2.reclaim(), "§5.2 回收：待删除且无引用 → 锁外 unlink 成功");
    check(!fs::exists(strPathA), "§5.2 回收：文件已删除");
    check(!registry.pendingDelete(strPathA), "§5.2 回收：记账已清除");
    check(!registry.acquire(std::string()).valid(), "§5.2 登记：空路径不得登记");
}

// §4 矩阵 R10 行：连续三代文件快照在**运行中**收敛到应保留的数量。
// 这里只有"最新一代"有引用（无安装、无在途发送），因此稳态文件数 = 1。
// 判别性：撤销"发布新描述符后解除旧代根持有并交给锁外回收队列" → 三个文件全被保留。
void testSnapshotFileGenerationsConvergeOnline(const fs::path &pathRoot) {
    using namespace sp::engine;
    const fs::path pathNode = pathRoot / "r10-converge";
    fs::remove_all(pathNode);
    sp::Config config = makeEngineConfig(pathNode);
    config.m_strNodeId = "node-1";
    config.m_vClusterNodes = {"node-1"};
    config.m_u64SnapshotThreshold = 1;
    config.m_u64SnapshotMinIntervalMs = 0;
    config.m_u32SnapshotSendFormat = 3;  // 单成员 → 走 format:3 文件导出

    MetaState meta(makeEngineConfig(pathNode), "node-1");
    meta.open();
    seedSnapshotSourceContentsForTest(meta);
    auto upNode = makeReceiverNodeForTest(config, meta);
    upNode->setSnapshotFileRegistry(&meta.snapshotFileRegistry());
    upNode->start();
    upNode->forceBecomeLeaderForTest();
    for (int nWaited = 0; nWaited < 4000 && upNode->appliedIndex() == 0; nWaited += 20) {
        upNode->tick();
        std::this_thread::sleep_for(std::chrono::milliseconds(20));
    }
    check(upNode->appliedIndex() > 0, "§5.2 收敛：已施加 no-op（有可导出的边界）");

    const fs::path pathSnapDir = snapshotDirForRoot(pathNode);
    std::vector<std::string> vPreviousGens;
    uint64_t u64Applied = upNode->appliedIndex();
    for (int nGen = 1; nGen <= 3; ++nGen) {
        u64Applied = advanceAppliedForTest(*upNode, "r10-gen" + std::to_string(nGen), u64Applied);
        check(u64Applied > upNode->snapshotIndexForTest(),
              "§5.2 收敛：第 " + std::to_string(nGen) + " 代有新的已应用边界");
        check(upNode->maybeSnapshot(),
              "§5.2 收敛：第 " + std::to_string(nGen) + " 代文件快照已发布");
        const std::vector<std::string> vFiles = listSnapshotFilesForTest(pathSnapDir);
        check(vFiles.size() == 1,
              "§5.2 收敛：第 " + std::to_string(nGen) + " 代发布后只剩被引用的快照文件（实际 " +
                  std::to_string(vFiles.size()) + " 个）");
        // 保留的必须是当前描述符引用的那一代，而不是"碰巧剩下的旧代"。
        SnapshotFileHeader header;
        std::string strHeaderError;
        if (!vFiles.empty()) {
            check(readSnapshotFileHeaderFromPath(vFiles.front(), &header, &strHeaderError),
                  "§5.2 收敛：保留文件的头部可读");
            check(header.m_u64SnapshotIndex == upNode->snapshotIndexForTest(),
                  "§5.2 收敛：保留的正是当前描述符引用的那一代");
        }
        for (const std::string &strOld : vPreviousGens) {
            check(!fs::exists(strOld),
                  "§5.2 收敛：旧代文件在运行中已被回收（未重启）");
        }
        vPreviousGens = vFiles;
    }
    upNode->stop();
    meta.close();
}

// §5.2：有人持有保留引用（例如慢 Follower 的在途发送、迟到导出）时该文件绝不能被删；
// 引用归还后由锁外回收队列删除。判别性：让回收忽略引用数（或忽略根保护/待删除状态）
// → "有 lease 时不得删除"与"归还后立即回收"两项断言失败。
void testSnapshotFileLeaseBlocksOnlineReclaim(const fs::path &pathRoot) {
    using namespace sp::engine;
    const fs::path pathNode = pathRoot / "r10-lease";
    fs::remove_all(pathNode);
    sp::Config config = makeEngineConfig(pathNode);
    config.m_strNodeId = "node-1";
    config.m_vClusterNodes = {"node-1"};
    config.m_u64SnapshotThreshold = 1;
    config.m_u64SnapshotMinIntervalMs = 0;
    config.m_u32SnapshotSendFormat = 3;

    MetaState meta(makeEngineConfig(pathNode), "node-1");
    meta.open();
    seedSnapshotSourceContentsForTest(meta);
    auto upNode = makeReceiverNodeForTest(config, meta);
    upNode->setSnapshotFileRegistry(&meta.snapshotFileRegistry());
    upNode->start();
    upNode->forceBecomeLeaderForTest();
    for (int nWaited = 0; nWaited < 4000 && upNode->appliedIndex() == 0; nWaited += 20) {
        upNode->tick();
        std::this_thread::sleep_for(std::chrono::milliseconds(20));
    }
    const fs::path pathSnapDir = snapshotDirForRoot(pathNode);
    uint64_t u64Applied = advanceAppliedForTest(*upNode, "r10-lease-1", upNode->appliedIndex());
    check(upNode->maybeSnapshot(), "§5.2 引用：第 1 代已发布");
    const std::vector<std::string> vGen1 = listSnapshotFilesForTest(pathSnapDir);
    check(vGen1.size() == 1, "§5.2 引用：第 1 代只有一个文件");
    if (vGen1.empty()) {
        upNode->stop();
        meta.close();
        return;
    }
    const std::string strGen1 = vGen1.front();
    // 模拟"这一代正被某个慢 Follower 发送任务使用"。
    SnapshotFileLease leaseHeld = meta.snapshotFileRegistry().acquire(strGen1);
    check(leaseHeld.valid(), "§5.2 引用：在途使用方已持有保留引用");

    u64Applied = advanceAppliedForTest(*upNode, "r10-lease-2", u64Applied);
    check(upNode->maybeSnapshot(), "§5.2 引用：第 2 代已发布");
    check(meta.snapshotFileRegistry().pendingDelete(strGen1),
          "§5.2 引用：旧代已被标记待删除");
    check(fs::exists(strGen1), "§5.2 引用：仍有 lease 的文件不得被回收");
    check(listSnapshotFilesForTest(pathSnapDir).size() == 2,
          "§5.2 引用：持有期间两代文件并存");
    // 再驱动一轮（tick 内锁外 drain）：仍不得删除。
    upNode->tick();
    check(fs::exists(strGen1), "§5.2 引用：驱动回收后仍保留被引用的文件");

    check(leaseHeld.release(false), "§5.2 引用：最后一个持有者释放后进入可回收状态");
    check(upNode->snapshotFileReclaimQueueSizeForTest() == 1,
          "§5.2 引用：释放后的任务进入锁外回收队列");
    upNode->tick();  // 锁外 drain
    check(!fs::exists(strGen1), "§5.2 引用：引用归零后由锁外队列删除");
    check(upNode->snapshotFileReclaimQueueSizeForTest() == 0, "§5.2 引用：回收成功后出队");
    check(listSnapshotFilesForTest(pathSnapDir).size() == 1,
          "§5.2 引用：回收后回到稳态文件数");
    upNode->stop();
    meta.close();
}

// §5.2：回收失败（EBUSY/权限/瞬时 IO）必须进锁外回收队列并按退避重试——不丢任务、
// 也不在持锁路径里忙等重试。判别性：取消退避（每轮都立即重试）→ "未到期不重试"
// 断言失败；取消入队（失败即丢弃）→ "队列长度仍为 1" 断言失败。
void testSnapshotFileReclaimBackoffRetry(const fs::path &pathRoot) {
    using namespace sp::engine;
    SnapshotFileRegistry registry;
    const std::string strPath = (pathRoot / "r10-backoff.sp3").string();
    writeFileBytesForTest(strPath, "snapshot-bytes");
    SnapshotFileLease lease = registry.acquire(strPath);
    check(lease.release(true), "§5.2 退避：待删除且引用归零 → 进入可回收状态");
    check(registry.reclaimQueueSize() == 1, "§5.2 退避：任务进入锁外回收队列");

    registry.setReclaimFaultHookForTest([](const std::string &) { return true; });
    const int64_t i64Now = reclaimNowMsForTest();
    check(registry.drainReclaimQueue(i64Now) == 0, "§5.2 退避：删除失败不报告成功");
    check(fs::exists(strPath), "§5.2 退避：失败后文件仍在");
    check(registry.reclaimQueueSize() == 1, "§5.2 退避：失败任务不丢失");
    check(registry.reclaimAttempts(strPath) == 1, "§5.2 退避：失败次数已记录");
    const int64_t i64Next = registry.reclaimNextAttemptMs(strPath);
    check(i64Next > i64Now, "§5.2 退避：下一次尝试被推迟（指数退避）");
    // 未到期：同一时刻再驱动也不重试（证明是退避，而不是每轮无脑重试）。
    check(registry.drainReclaimQueue(i64Now) == 0, "§5.2 退避：未到期不重试");
    check(registry.reclaimAttempts(strPath) == 1, "§5.2 退避：未到期不增加失败计数");
    // 故障解除且到期后重试成功。
    registry.setReclaimFaultHookForTest(nullptr);
    check(registry.drainReclaimQueue(i64Next) == 1, "§5.2 退避：到期重试成功");
    check(!fs::exists(strPath), "§5.2 退避：重试后文件已删除");
    check(registry.reclaimQueueSize() == 0, "§5.2 退避：成功后出队");
    check(registry.reclaimAttempts(strPath) == 0, "§5.2 退避：成功后记账清除");
}

// §5.2：迟到导出**不按路径删除**可能已被当前描述符持有的同名文件；只有根持有释放
// 之后才能回收，且同名文件被重新产出时根持有可取消尚未执行的待删除。
// 判别性：允许"有人持有根保护时仍按路径标记删除" → "受根保护的文件不得被标记待删除"
// 与"同名文件未被删除"两项断言失败。
void testSnapshotFileLateExportKeepsForeignFile(const fs::path &pathRoot) {
    using namespace sp::engine;
    SnapshotFileRegistry registry;
    const std::string strPath = (pathRoot / "r10-late-export.sp3").string();
    writeFileBytesForTest(strPath, "snapshot-bytes");

    // 当前描述符持有根引用（发布成功后的状态）。
    SnapshotFileLease leaseRoot = registry.protectRoot(strPath);
    check(leaseRoot.valid(), "§5.2 迟到导出：当前描述符已持有根引用");
    // 迟到导出产出**同名**文件（同 index/term/sha → 同路径）并持有自己的引用。
    SnapshotFileLease leaseLate = registry.acquire(strPath);
    check(leaseLate.valid(), "§5.2 迟到导出：迟到导出可持有同名文件的引用");
    // 迟到导出未被接管：只能释放自己的引用，不得把被描述的路径标记待删除。
    check(!leaseLate.release(true), "§5.2 迟到导出：有人持有根引用时不得进入删除流程");
    check(!registry.pendingDelete(strPath), "§5.2 迟到导出：受根保护的文件不得被标记待删除");
    check(registry.drainReclaimQueue(reclaimNowMsForTest()) == 0, "§5.2 迟到导出：队列无到期项");
    check(fs::exists(strPath), "§5.2 迟到导出：同名文件未被删除");

    // 描述符改指向新一代后，根引用释放，才允许回收；但此时同名文件可能刚被重新产出，
    // 新款根持有必须能取消尚未执行的待删除。
    check(leaseRoot.release(true), "§5.2 迟到导出：根引用释放后进入可回收状态");
    check(registry.pendingDelete(strPath), "§5.2 迟到导出：旧代已待删除");
    SnapshotFileLease leaseRevived = registry.protectRoot(strPath);
    check(leaseRevived.valid(), "§5.2 迟到导出：根持有可取消尚未执行的待删除");
    check(!registry.pendingDelete(strPath), "§5.2 迟到导出：复活后不再待删除");
    check(registry.drainReclaimQueue(reclaimNowMsForTest()) == 0,
          "§5.2 迟到导出：复活后队列不删该路径");
    check(fs::exists(strPath), "§5.2 迟到导出：复活后文件仍在");
    // 再次释放（真正的换代）后才回收。
    check(leaseRevived.release(true), "§5.2 迟到导出：再次释放后进入可回收状态");
    check(registry.drainReclaimQueue(reclaimNowMsForTest()) == 1, "§5.2 迟到导出：锁外队列删除");
    check(!fs::exists(strPath), "§5.2 迟到导出：文件已删除");
}

// §5.2：换任与并发安装期间不误删——安装成功后新描述符引用的文件必须保留（安装前
// 换任也不得删除任何快照文件），被取代的旧代在运行中回收。
void testSnapshotFileInstallKeepsReferencedFile(const fs::path &pathRoot) {
    using namespace sp::engine;
    const fs::path pathNode = pathRoot / "r10-install";
    const fs::path pathSrc = pathRoot / "r10-install-src";
    fs::remove_all(pathNode);
    fs::remove_all(pathSrc);
    sp::Config config = makeEngineConfig(pathNode);
    config.m_strNodeId = "node-1";
    config.m_vClusterNodes = {"node-1"};
    config.m_u64SnapshotThreshold = 1;
    config.m_u64SnapshotMinIntervalMs = 0;
    config.m_u32SnapshotSendFormat = 3;

    MetaState meta(makeEngineConfig(pathNode), "node-1");
    meta.open();
    seedSnapshotSourceContentsForTest(meta);
    auto upNode = makeReceiverNodeForTest(config, meta);
    upNode->setSnapshotFileRegistry(&meta.snapshotFileRegistry());
    upNode->start();
    upNode->forceBecomeLeaderForTest();
    for (int nWaited = 0; nWaited < 4000 && upNode->appliedIndex() == 0; nWaited += 20) {
        upNode->tick();
        std::this_thread::sleep_for(std::chrono::milliseconds(20));
    }
    const fs::path pathSnapDir = snapshotDirForRoot(pathNode);
    (void)advanceAppliedForTest(*upNode, "r10-install-1", upNode->appliedIndex());
    check(upNode->maybeSnapshot(), "§5.2 安装：本节点已发布第 1 代");
    const std::vector<std::string> vLocal = listSnapshotFilesForTest(pathSnapDir);
    check(vLocal.size() == 1, "§5.2 安装：本地第 1 代只有一个文件");
    if (vLocal.empty()) {
        upNode->stop();
        meta.close();
        return;
    }
    const std::string strLocalGen = vLocal.front();

    // 换任不得删除快照文件（换任不改变已应用状态，也不改变描述符）。
    RequestVoteArgs args;
    args.m_u64Term = upNode->currentTerm() + 5;
    args.m_strCandidateId = "node-9";
    args.m_u64LastLogIndex = 1;
    args.m_u64LastLogTerm = upNode->currentTerm();
    (void)upNode->handleRequestVote(args);
    upNode->tick();
    check(fs::exists(strLocalGen), "§5.2 安装：换任期间不误删快照文件");

    // 更高的外来文件快照：安装成功后新描述符引用的文件必须保留。
    MetaState src(makeEngineConfig(pathSrc), "src");
    src.open();
    src.putGeneric(MetaState::cfMeta(), "installed", "yes");
    SnapshotFileDescriptor descNew;
    check(src.exportSnapshotFile(9, 4, &descNew), "§5.2 安装：准备更高 index 的安装文件");
    src.close();
    check(upNode->installSnapshotFile(descNew, upNode->currentTerm(), "node-9", 9, 4),
          "§5.2 安装：更高 index 的文件快照安装成功");
    check(fs::exists(descNew.m_strPath), "§5.2 安装：新描述符引用的文件仍在");
    check(!fs::exists(strLocalGen), "§5.2 安装：被取代的旧代在运行中回收");
    // 安装后再驱动若干轮：安装出的文件不得被后续回收删掉。
    for (int nRound = 0; nRound < 3; ++nRound) {
        upNode->tick();
    }
    check(fs::exists(descNew.m_strPath), "§5.2 安装：多次驱动回收后仍保留被引用的文件");
    upNode->stop();
    meta.close();
}

// §8：恢复后索引完整性。package/conversion 完整性**分别**维护；每次整体恢复
// 先把两者置为未知；安装 pending 期间由恢复后的主记录确定性重建全部派生索引，完成后才
// 随恢复成功一起发布；重建失败保持 pending/unready；索引未证实完整时消费者走主记录回退；
// 异常主记录必须报错，不得静默跳过得出"完整"。
void testSnapshotRestoreRebuildsIndexesSeparately(const fs::path &pathRoot) {
    using namespace sp::engine;
    // 源：主记录含 package/conversion，但**没有任何派生索引键**（无索引旧快照）。
    const fs::path pathSrc = pathRoot / "r06-src";
    fs::remove_all(pathSrc);
    MetaState src(makeEngineConfig(pathSrc), "src");
    src.open();
    src.putGeneric(MetaState::cfMeta(), keyPackageMeta("pkg-a"),
                   sp::dumpJson({{"package_id", "pkg-a"}, {"project_id", "proj-a"}}));
    src.putGeneric(MetaState::cfMeta(), keyPackageMeta("pkg-b"),
                   sp::dumpJson({{"package_id", "pkg-b"}, {"project_id", "proj-b"}}));
    src.putGeneric(MetaState::cfMeta(), keyConversion("task-a"),
                   sp::dumpJson({{"task_id", "task-a"},
                                 {"project_id", "proj-a"},
                                 {"state", "QUEUED"}}));
    src.putGeneric(MetaState::cfMeta(), keyConversion("task-b"),
                   sp::dumpJson({{"task_id", "task-b"},
                                 {"project_id", "proj-b"},
                                 {"state", "RUNNING"},
                                 {"lease_expires_ms", 1}}));
    check(src.scanGenericWithKeys(MetaState::cfMeta(), kPrefixPkgIdx).empty(),
          "§8 完整性：源快照不含包索引（无索引旧快照）");
    check(src.scanGenericWithKeys(MetaState::cfMeta(), kPrefixConvIdx).empty(),
          "§8 完整性：源快照不含转换索引");
    SnapshotFileDescriptor desc;
    check(src.exportSnapshotFile(7, 3, &desc), "§8 完整性：导出无索引快照");
    src.close();

    const fs::path pathDst = pathRoot / "r06-dst";
    fs::remove_all(pathDst);
    MetaState dst(makeEngineConfig(pathDst), "dst");
    dst.open();
    // 目标先有"本地陈旧索引"：安装是快照的纯函数，这两条不得残留。
    dst.putGeneric(MetaState::cfMeta(), keyPkgIndex("proj-stale", "pkg-stale"), "");
    dst.putGeneric(MetaState::cfMeta(), keyConvIndex("proj-stale", "task-stale"), "");
    check(dst.rebuildIndexes() >= 0 && dst.packageIndexComplete() &&
              dst.conversionIndexComplete(),
          "§8 完整性：确定性重建成功后两族完整性发布");

    // 恢复中途失败（第 1 批后模拟崩溃）：两族完整性必须回到**未知**，不继承恢复前状态。
    dst.setRestoreBatchHookForTest([](uint64_t) { return false; });
    check(!dst.restoreSnapshotFile(desc, 7, 3), "§8 完整性：恢复失败返回失败");
    check(!dst.packageIndexComplete() && !dst.conversionIndexComplete(),
          "§8 完整性：恢复未完成时两族完整性均为未知（不继承恢复前状态）");

    // 故障解除后重入恢复：主记录替换完成 → 确定性重建 → 才发布完整性。
    dst.setRestoreBatchHookForTest(nullptr);
    check(dst.restoreSnapshotFile(desc, 7, 3), "§8 完整性：重入恢复成功");
    check(dst.packageIndexComplete() && dst.conversionIndexComplete(),
          "§8 完整性：恢复完成后两族完整性分别发布");
    const auto vPkgIdx = dst.scanGenericWithKeys(MetaState::cfMeta(), kPrefixPkgIdx);
    check(vPkgIdx.size() == 2,
          "§8 完整性：按恢复后的主记录重建出 2 条包索引（实际 " +
              std::to_string(vPkgIdx.size()) + "）");
    check(dst.listPackageIdsByProject("proj-a", "", 10).m_vIds ==
              std::vector<std::string>{"pkg-a"},
          "§8 完整性：重建后的包索引按项目分页正确");
    check(dst.listConversionIdsByProject("proj-b", "", 10).m_vIds ==
              std::vector<std::string>{"task-b"},
          "§8 完整性：重建后的转换索引按项目分页正确");
    check(dst.listAllConversionIndexEntries().size() == 2,
          "§8 完整性：租约恢复的全量转换索引枚举含两个任务");

    // 运行中安装旧快照后新增记录与分页：新增包可见、页序稳定、不重不漏。
    dst.putGeneric(MetaState::cfMeta(), keyPackageMeta("pkg-a0"),
                   sp::dumpJson({{"package_id", "pkg-a0"}, {"project_id", "proj-a"}}));
    check(dst.rebuildIndexes() >= 0, "§8 完整性：新增记录后重建成功");
    const MetaState::IdPage pageOne = dst.listPackageIdsByProject("proj-a", "", 1);
    check(pageOne.m_vIds.size() == 1 && pageOne.m_bHasMore,
          "§8 完整性：分页第一页 1 条且 has_more");
    const MetaState::IdPage pageTwo =
        dst.listPackageIdsByProject("proj-a", pageOne.m_vIds[0], 1);
    check(pageTwo.m_vIds.size() == 1 && pageTwo.m_vIds[0] != pageOne.m_vIds[0],
          "§8 完整性：分页第二页不重不漏");

    // 逐族独立维护：手工删光转换索引（完整性标志仍为已发布）时转换消费者走回退，
    // 包索引消费者不受影响。
    std::vector<MetaState::RawWrite> vDeletes;
    for (const MetaState::RawEntry &entry :
         dst.scanGenericWithKeys(MetaState::cfMeta(), kPrefixConvIdx)) {
        vDeletes.push_back(MetaState::rawDelete(MetaState::cfMeta(), entry.m_strKey));
    }
    check(dst.applyBatch(vDeletes) && dst.conversionIndexEmpty(),
          "§8 完整性：手工删光转换索引");
    check(dst.listConversionIdsByProject("proj-a", "", 10).m_vIds ==
              std::vector<std::string>{"task-a"},
          "§8 完整性：转换索引缺失时走主记录回退（不漏任务）");
    check(dst.listPackageIdsByProject("proj-a", "", 10).m_vIds.size() == 2,
          "§8 完整性：转换索引缺失不影响包索引");

    // 异常主记录必须报错，不得静默跳过得出"完整"。
    dst.putGeneric(MetaState::cfMeta(), keyPackageMeta("pkg-bad"), "not-json");
    check(dst.rebuildIndexes() < 0, "§8 完整性：异常主记录使重建报错（不静默跳过）");
    check(!dst.packageIndexComplete() && !dst.conversionIndexComplete(),
          "§8 完整性：重建失败保持完整性未知（unready）");
    dst.close();
}

int runEngineSnapshotUnitTests(const fs::path &pathRoot) {
    testSnapshotV2BinaryKeysRoundTrip(pathRoot);
    testSnapshotLegacyFormatPolicy(pathRoot);
    // format:3 文件式快照的格式与存储（2026-10-14 裁决，不含分块 RPC）。
    testSnapshotFileV3RoundTrip(pathRoot);
    testSnapshotFileV3TamperRejected(pathRoot);
    testSnapshotFileV3StructuralRejected(pathRoot);
    testSnapshotFileV3LegacyCoexist(pathRoot);
    testSnapshotFileV3BatchedRestoreCrash(pathRoot);
    testSnapshotFileV3OrphanCleanup(pathRoot);
    testSnapshotFileV3ExportPathSeparation(pathRoot);
    testSnapshotFileV3RaftDescriptor(pathRoot);
    testSnapshotFileV3NodeInstall(pathRoot);
    testSnapshotCapabilityGating(pathRoot);
    // §5.1/§5.2 快照导出与文件生命周期。
    testSnapshotFileRegistryLeaseSemantics(pathRoot);
    // §5.2（R10）：v3 历史快照文件的在线回收与稳态收敛。
    testSnapshotFileGenerationsConvergeOnline(pathRoot);
    testSnapshotFileLeaseBlocksOnlineReclaim(pathRoot);
    testSnapshotFileReclaimBackoffRetry(pathRoot);
    testSnapshotFileLateExportKeepsForeignFile(pathRoot);
    testSnapshotFileInstallKeepsReferencedFile(pathRoot);
    // §8 恢复后索引完整性。
    testSnapshotRestoreRebuildsIndexesSeparately(pathRoot);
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
    return runEngineSnapshotUnitTests(pathRoot) == 0 ? 0 : 1;
}
