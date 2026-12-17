// 命令版本门控、未知 op fail-stop 与提交门控（引擎单测，P0-6 按域拆分，纯机械搬移）。
// 测试函数体逐字未改；共享 fixture 见 tests/support/（offline_fixtures 依次包含
// support 与 fixtures）。
#include "support/engine_unit_offline_fixtures.h"
#include "support/engine_unit_entrypoints.h"
#include "engine/keycodec.h"
#include "engine/lineage_activation_binding.h"
#include "engine/lineage_activation_pair.h"
#include "engine/lineage_activation_snapshot.h"
#include "engine/raftlog.h"
#include "engine/request_authorization.h"
#include "engine/feedback_reservation.h"

#ifdef SP_HAVE_NODE_RPC
#include "support/lineage_probe_append_test_fixture.h"
#include "support/lineage_probe_loopback.h"
#include "support/lineage_probe_test_certs.h"

#include <grpcpp/grpcpp.h>
#endif

#include <atomic>
#include <array>
#include <cerrno>
#include <chrono>
#include <cstdint>
#include <functional>
#include <future>
#include <memory>
#include <mutex>
#include <optional>
#include <shared_mutex>
#include <string>
#include <string_view>
#include <thread>
#include <utility>
#include <vector>

#if defined(__linux__)
#include <rocksdb/db.h>
#include <sys/wait.h>
#include <unistd.h>
#endif


// ---- 「命令版本与滚动升级（fail-stop）」 ----
// 关键不变量：无 cv 字段的存量日志按 cv=1 处理，全部现有 op 都在 cv=1 集合内，
// 因此升级后重放全部历史日志**不会 halt**。其余用例覆盖两个静默终点（解析失败 /
// 未知 op）改为 fail-stop、noop 显式豁免、高 cv halt、提交侧门控与崩溃重放确定性。

void testReportRetirementAndReadinessDispatch(const fs::path &pathRoot) {
    using namespace sp::engine;
    struct DispatchCase {
        const char *m_szOp;
        uint64_t m_u64Version;
        const char *m_szCode;
    };
    const DispatchCase vCases[] = {
        {cmd::kLineageReportBlobRetire, 47, "authorization_context_missing"},
        {cmd::kLineageReportBlobRetireComplete, 47, "authorization_context_missing"},
        {cmd::kLineageReportBlobAdoptScan, 47, "authorization_context_missing"},
        {cmd::kLineageReportBlobRetireScan, 47, "authorization_context_missing"},
        {cmd::kQcWorkerReadinessSetV1, 48, "invalid_request"},
        {cmd::kQcWorkerHeartbeatV1, 48, "invalid_request"},
    };
    {
        DistributedEngine engine(makeEngineConfig(pathRoot / "cv47-cv48-dispatch"),
                                 manualMetricsComponentsForTest());
        check(engine.start(), "cv47/48 dispatch: engine started");
        for (const DispatchCase &test : vCases) {
            const std::string strResult = applyCommandForTest(
                engine, sp::dumpJson({{"op", test.m_szOp}, {"cv", test.m_u64Version}}));
            check(!engine.applyHalted() &&
                      sp::parseJsonStrict(strResult, "command result").value("code", "") ==
                          test.m_szCode,
                  std::string("cv47/48: reaches exact apply handler: ") + test.m_szOp);
        }
        engine.stop();
    }
    const DispatchCase vWrongVersions[] = {
        {cmd::kLineageReportBlobRetireScan, 46, "apply_halted"},
        {cmd::kQcWorkerHeartbeatV1, 47, "apply_halted"},
        {"purge_object", 48, "apply_halted"},
    };
    for (const DispatchCase &test : vWrongVersions) {
        DistributedEngine engine(makeEngineConfig(pathRoot / test.m_szOp),
                                 manualMetricsComponentsForTest());
        check(engine.start(), "cv47/48 wrong version: engine started");
        const std::string strResult = applyCommandForTest(
            engine, sp::dumpJson({{"op", test.m_szOp}, {"cv", test.m_u64Version}}));
        check(engine.applyHalted() && strResult.find(test.m_szCode) != std::string::npos,
              std::string("cv47/48: wrong op/version pairing halts: ") + test.m_szOp);
        engine.stop();
    }
}

// 用例 1：存量日志不 halt。重放**无 cv 字段**的现有 op 全部成功、apply 前进。
void testCommandVersionLegacyReplayDoesNotHalt(const fs::path &pathRoot) {
    using namespace sp::engine;
    fs::remove_all(pathRoot / "cv-legacy");
    sp::Config config = makeEngineConfig(pathRoot / "cv-legacy");
    config.m_strNodeId = "node-1";
    config.m_vClusterNodes = {"node-1"};
    DistributedEngine engine(config, manualMetricsComponentsForTest());
    check(engine.start(), "cv 存量日志：引擎启动");
    waitEngineLeader(engine, "cv 存量日志");

    // 直接投喂"无 cv 字段"的旧格式命令（模拟升级前写入的日志），逐一断言成功。
    // put_node / purge_object / delete_object 都是幂等命令，重放也返回成功形状。
    const std::string strLegacyPutNode =
        "{\"op\":\"put_node\",\"node_id\":\"node-1\",\"endpoint\":\"127.0.0.1:9090\","
        "\"state\":\"ACTIVE\",\"voter\":1}";
    const std::string strLegacyPurgeObject = "{\"op\":\"purge_object\",\"object_id\":\"nope\"}";
    const std::string strLegacyDeleteObject =
        "{\"op\":\"delete_object\",\"object_id\":\"nope\",\"commit_index\":0}";
    for (const std::string &strLegacy : {strLegacyPutNode, strLegacyPurgeObject,
                                         strLegacyDeleteObject}) {
        const std::string strResult = applyCommandForTest(engine, strLegacy);
        check(strResult.find("apply_halted") == std::string::npos,
              "cv 存量日志：无 cv 的历史命令重放不 halt: " + strLegacy);
        check(!engine.applyHalted(), "cv 存量日志：引擎未进入 halt 状态");
    }
    check(!engine.applyHalted(), "cv 存量日志：重放结束后仍可推进 apply");
    std::string strDetail;
    check(engine.ready(strDetail), "cv 存量日志：重放后引擎仍就绪（未 halt）");
    // 关键不变量（§5.9.2）：本节点可理解的最高版本已升到 10，但**旧业务 op 仍标 cv=1**，
    // 不随常量升级被一起抬高——否则混跑门控会误挡全部写入。旧业务命令的注入版本必须
    // 等于基线，而非 kCurrentCommandVersion（判别性：改回"全升当前版本"此处失败）。
    // 守门断言只要求"已经抬到基线之上"，不钉死具体数字：每抬一次版本都要改测试，
    // 会让这类不变量用例变成噪音（历史上已经因为 4→5 漏改而红过）。
    check(cmd::kCurrentCommandVersion >= 4,
          ("cv 存量日志：二进制可理解的最高命令版本不低于 4（当前 " +
           std::to_string(cmd::kCurrentCommandVersion) + "）").c_str());
    check(cmd::minimumCommandVersionForOp(cmd::kPutObject) ==
              cmd::kCommandVersionBaseline,
          "cv 存量日志：put_object 的最低所需版本为基线 cv=1（不随常量升级）");
    check(cmd::minimumCommandVersionForOp(cmd::kPurgeObject) ==
              cmd::kCommandVersionBaseline,
          "cv 存量日志：purge_object 的最低所需版本为基线 cv=1");
    // 新编码的旧业务命令必须带 **cv=1**（按操作标最低所需版本，注入生效）。
    const std::string strEncoded = cmd::encodePurgeObject("x");
    check(sp::parseJsonStrict(strEncoded, "encoded").value("cv", 0ULL) ==
              cmd::kCommandVersionBaseline,
          "cv 存量日志：旧业务命令带 cv=1（按操作标最低版本，非最高版本）");
    check(applyCommandForTest(engine, strEncoded).find("apply_halted") == std::string::npos,
          "cv 存量日志：带 cv=1 的旧命令不 halt");
    engine.stop();
}

// 用例 2：未知 op fail-stop（判别性核心）。测试缝提交 {"op":"put_foo","cv":1}，
// 断言 apply 停止（applyCommitted 返回 false / ready() 为 false / 指标置位 / 日志含 op 名）。
// 判别性：把链尾改回 `return "{}"` 的旧代码下本用例必须失败（见报告实测）。
void testUnknownOpFailStop(const fs::path &pathRoot) {
    using namespace sp::engine;
    fs::remove_all(pathRoot / "cv-unknown");
    sp::Config config = makeEngineConfig(pathRoot / "cv-unknown");
    config.m_strNodeId = "node-1";
    config.m_vClusterNodes = {"node-1"};
    // 捕获结构化日志：断言 engine.apply_halted 事件含 op 名（设计 §5.8.3 第 4 条要求）。
    const fs::path pathLog = pathRoot / "cv-unknown" / "engine.log";
    fs::create_directories(pathLog.parent_path());
    sp::logConfigure(pathLog.string(), pathLog.string() + ".audit", sp::LogLevel::kWarn);
    DistributedEngine engine(config, manualMetricsComponentsForTest());
    check(engine.start(), "未知 op halt：引擎启动");
    waitEngineLeader(engine, "未知 op halt");

    // 前置：一条合法命令先成功，确保后续停顿确实由未知命令引起。
    check(applyCommandForTest(engine, cmd::encodePurgeObject("no-such-object"))
                  .find("apply_halted") == std::string::npos,
          "未知 op halt：前置合法命令成功");

    // 测试缝提交未知 op（cv=1，版本对得上但 op 不认识 -> 同样必须 halt）。
    const std::string strResult = applyCommandForTest(engine, R"({"op":"put_foo","cv":1})");
    check(strResult.find("apply_halted") != std::string::npos,
          "未知 op halt：apply 返回结构化失败 apply_halted");
    check(strResult.find("put_foo") != std::string::npos,
          "未知 op halt：结果含未知 op 名（便于定位）");
    check(engine.applyHalted(), "未知 op halt：引擎成员 m_bApplyHalted 置位");
    check(engine.applyHaltedOp() == "put_foo", "未知 op halt：记录致停的 op 名");
    check(engine.applyHaltedIndex() > 0, "未知 op halt：记录致停的日志索引");

    // 入口解析失败（§5.8.3 的第二个静默终点）也必须 fail-stop。用独立引擎验证，
    // 避免污染上面的状态。
    {
        fs::remove_all(pathRoot / "cv-parsefail");
        sp::Config configParse = makeEngineConfig(pathRoot / "cv-parsefail");
        configParse.m_strNodeId = "node-1";
        configParse.m_vClusterNodes = {"node-1"};
        DistributedEngine engineParse(configParse, manualMetricsComponentsForTest());
        check(engineParse.start(), "解析失败 halt：引擎启动");
        waitEngineLeader(engineParse, "解析失败 halt");
        const std::string strParseResult = applyCommandForTest(engineParse, "not json at all");
        check(strParseResult.find("apply_halted") != std::string::npos,
              "解析失败 halt：非 JSON 命令返回结构化失败 apply_halted");
        check(engineParse.applyHalted(), "解析失败 halt：引擎进入 halt 状态");
        std::string strParseDetail;
        check(!engineParse.ready(strParseDetail), "解析失败 halt：ready() 为 false");
        engineParse.stop();
    }

    // apply 短路：applyCommitted 直接返回 false（Raft 层不再推进 lastApplied）。
    check(!raftApplyCommittedForTest(engine), "未知 op halt：applyCommitted 返回 false（短路）");
    // ready() 为 false，detail 指明原因（编排器可见）。
    std::string strDetail;
    check(!engine.ready(strDetail), "未知 op halt：ready() 返回 false");
    check(strDetail.find("apply") != std::string::npos, "未知 op halt：detail 说明 apply 已停止");
    // 指标置位（/metrics 可见）。
    check(sp::Metrics::instance().render().find("sp_apply_halted 1") != std::string::npos,
          "未知 op halt：sp_apply_halted 指标置位");

    // Q3（设计未决问题）：halt 后 Leader 不退位，但 propose 不再提交（apply 不前进）。
    // 行为正确但日志难懂——本实现采用设计原样：只停 apply + ready false，不显式退位。
    {
        uint64_t u64Index = 0;
        std::string strProposeResult;
        std::string strLeaderId;
        const bool bProposed =
            engine.onPropose(cmd::encodePurgeObject("after-halt"), u64Index, strProposeResult,
                             strLeaderId);
        check(!bProposed, "未知 op halt：halt 后 propose 不再提交（apply 不前进）");
    }

    engine.stop();
    // 日志含 op 名与索引、本节点 supported_command_version（结构化 WARN）。
    sp::logShutdown();
    {
        std::ifstream inLog(pathLog);
        const std::string strLog((std::istreambuf_iterator<char>(inLog)),
                                 std::istreambuf_iterator<char>());
        check(strLog.find("engine.apply_halted") != std::string::npos,
              "未知 op halt：日志含 engine.apply_halted 事件");
        check(strLog.find("put_foo") != std::string::npos, "未知 op halt：日志含 op 名");
        check(strLog.find("supported_command_version") != std::string::npos,
              "未知 op halt：日志含本节点 supported_command_version");
    }
    sp::logConfigure("", "", sp::LogLevel::kInfo);  // 恢复默认（stderr）
}

// 用例 3：高 cv fail-stop。{"op":"<已知op>","cv":999} 也 halt（命令版本高于本节点）。
void testHighCommandVersionFailStop(const fs::path &pathRoot) {
    using namespace sp::engine;
    fs::remove_all(pathRoot / "cv-high");
    sp::Config config = makeEngineConfig(pathRoot / "cv-high");
    config.m_strNodeId = "node-1";
    config.m_vClusterNodes = {"node-1"};
    DistributedEngine engine(config, manualMetricsComponentsForTest());
    check(engine.start(), "高 cv halt：引擎启动");
    waitEngineLeader(engine, "高 cv halt");

    // 已知 op（put_node 幂等）但 cv=999：版本对不上，必须 halt——即便本节点认识这个 op。
    const std::string strResult = applyCommandForTest(
        engine,
        R"({"op":"put_node","node_id":"node-1","endpoint":"e","state":"ACTIVE","voter":1,"cv":999})");
    check(strResult.find("apply_halted") != std::string::npos,
          "高 cv halt：cv=999 的已知 op 也 halt");
    check(engine.applyHalted(), "高 cv halt：引擎成员置位");
    check(!engine.applyHaltedOp().empty(), "高 cv halt：记录 op 名（已知 op）");
    std::string strDetail;
    check(!engine.ready(strDetail), "高 cv halt：ready() 为 false");
    engine.stop();
}

// 用例 4：noop 豁免。{"op":"noop"} 在任意 cv 下都成功（becomeLeader 追加的空条目）。
void testNoopExemptFromFailStop(const fs::path &pathRoot) {
    using namespace sp::engine;
    fs::remove_all(pathRoot / "cv-noop");
    sp::Config config = makeEngineConfig(pathRoot / "cv-noop");
    config.m_strNodeId = "node-1";
    config.m_vClusterNodes = {"node-1"};
    DistributedEngine engine(config, manualMetricsComponentsForTest());
    check(engine.start(), "noop 豁免：引擎启动");
    waitEngineLeader(engine, "noop 豁免");

    // 三个形态：无 cv、cv=1、cv=999（甚至高版本）都必须成功——noop 是唯一合法例外。
    for (const std::string strNoop :
         {R"({"op":"noop"})", R"({"op":"noop","cv":1})", R"({"op":"noop","cv":999})"}) {
        const std::string strResult = applyCommandForTest(engine, strNoop);
        check(strResult.find("apply_halted") == std::string::npos,
              "noop 豁免：任意 cv 下 noop 均成功: " + strNoop);
        check(!engine.applyHalted(), "noop 豁免：noop 不置 halt 标记: " + strNoop);
    }
    std::string strDetail;
    check(engine.ready(strDetail), "noop 豁免：after noop 引擎仍就绪");
    engine.stop();
}

// 用例 5：提交侧门控（第一防线）。mock 一个 peer 版本为旧，提交新 cv 命令被拒
// （cluster_version_too_old），而非 nullopt（区分"版本门控"与"多数派不可达"）。
void testCommitGateRejectsWhenPeerVersionOld(const fs::path &pathRoot) {
    using namespace sp::engine;
    fs::remove_all(pathRoot / "cv-gate");
    sp::Config config = makeEngineConfig(pathRoot / "cv-gate");
    config.m_strNodeId = "node-1";
    config.m_vClusterNodes = {"node-1", "node-2"};
    DistributedEngine engine(config, manualMetricsComponentsForTest());
    // 多节点但无 gRPC 端点：本用例只测**门控**（在 propose 之前的纯判定），
    // 不依赖 Raft quorum；门控拒绝时 commit 不会触及 Raft。

    // peer node-2 未上报 -> 按基线（最低）处理，新命令（cv > 基线）必须被拒。
    const auto optRejected = commitForTest(
        engine,
        R"({"op":"put_node","node_id":"node-1","endpoint":"e","state":"ACTIVE","voter":1,"cv":999})");
    check(optRejected.has_value(), "提交门控：peer 未上报时返回明确业务错误（非 nullopt）");
    if (optRejected.has_value()) {
        const sp::Json jsRejected = sp::parseJsonStrict(*optRejected, "gate result");
        check(jsRejected.value("code", "") == "cluster_version_too_old",
              "提交门控：未上报的 peer 导致 cluster_version_too_old");
    }

    // 注入 peer=基线版本：cv=999 仍被拒。
    setPeerCommandVersionForTest(engine, "node-2", cmd::kCommandVersionBaseline);
    const auto optStillRejected = commitForTest(
        engine,
        R"({"op":"put_node","node_id":"node-1","endpoint":"e","state":"ACTIVE","voter":1,"cv":999})");
    check(optStillRejected.has_value() &&
              sp::parseJsonStrict(*optStillRejected, "gate2").value("code", "") ==
                  "cluster_version_too_old",
          "提交门控：peer 版本为基线时高 cv 命令仍被拒");

    setPeerCommandVersionForTest(engine, "node-2", 5);
    const std::string strPublishV3 = cmd::encodePublishVersionV3("p", "a", 1, "d", "{}", "{}", "");
    const auto optPublishRejected = commitForTest(engine, strPublishV3);
    check(optPublishRejected.has_value() &&
              sp::parseJsonStrict(*optPublishRejected, "publish gate").value("code", "") ==
                  "cluster_version_too_old",
          "多代 carry：cv=5 节点阻止新发布命令提交");

    // peer 升到当前版本：门控放行（命令进入 Raft 路径；无 quorum 时返回 nullopt，
    // 但**不再**是 cluster_version_too_old——门控已通过）。
    setPeerCommandVersionForTest(engine, "node-2", cmd::kCurrentCommandVersion);
    const auto optPublishPassed = commitForTest(engine, strPublishV3);
    check(!optPublishPassed.has_value() ||
              sp::parseJsonStrict(*optPublishPassed, "publish passed").value("code", "") !=
                  "cluster_version_too_old",
          "多代 carry：全体支持 cv=6 后新发布命令通过能力门控");
    const auto optPassed = commitForTest(
        engine,
        R"({"op":"put_node","node_id":"node-1","endpoint":"e","state":"ACTIVE","voter":1,"cv":1})");
    if (optPassed.has_value()) {
        check(sp::parseJsonStrict(*optPassed, "gate3").value("code", "") != "cluster_version_too_old",
              "提交门控：peer 已升级后命令不再被版本门控拒绝");
    } else {
        check(true, "提交门控：peer 已升级后未被版本门控拒绝（无 quorum，返回 nullopt）");
    }
}

// 用例 6：崩溃/重放确定性。halt 状态下重启重放同一条仍 halt，不产生"跳过那条日志"的错觉。
void testFailStopSurvivesRestart(const fs::path &pathRoot) {
    using namespace sp::engine;
    const fs::path pathNode = pathRoot / "cv-restart";
    fs::remove_all(pathNode);
    sp::Config config = makeEngineConfig(pathNode);
    config.m_strNodeId = "node-1";
    config.m_vClusterNodes = {"node-1"};

    // 预置：日志里有一条**已提交**的未知命令（模拟升级前/回滚后写入的日志）。
    {
        RaftLog log(config, "node-1");
        log.open();
        LogEntry entryUnknown;
        entryUnknown.m_u64Term = 1;
        entryUnknown.m_u64Index = 1;
        entryUnknown.m_strPayload = R"({"op":"future_op","cv":1})";
        check(log.append({entryUnknown}), "halt 重启：预置未知命令日志");
        check(log.setCommitIndex(1), "halt 重启：提交索引 1");
        check(log.setLastApplied(0), "halt 重启：已应用索引 0（重启需重放）");
        log.close();
    }

    // 第一次启动：重放该条 -> halt，apply 停住（lastApplied 不前进）。
    {
        DistributedEngine engine(config, manualMetricsComponentsForTest());
        check(engine.start(), "halt 重启：第一次启动");
        check(engine.applyHalted(), "halt 重启：第一次启动即 halt（重放未知命令）");
        check(engine.applyHaltedOp() == "future_op", "halt 重启：记录 op 为 future_op");
        check(engine.applyHaltedIndex() == 1, "halt 重启：第一次 halt 记录 index 为 1");
        std::string strDetail;
        check(!engine.ready(strDetail), "halt 重启：第一次启动 ready() 为 false");
        engine.stop();
    }

    // 停机后只读取证：持久化游标不得越过致停条目，否则第二次启动会「跳过」该条日志。
    // 判别性：把带任期 apply 回退成普通 apply（不抛异常）后，lastApplied 会推进到 1，本检查失败。
    {
        RaftLog log(config, "node-1");
        log.openReadOnly();
        check(log.lastApplied() == 0,
              "halt 重启：第一次停机后持久化 lastApplied 仍为 0（未越过致停条目）");
        check(log.commitIndex() >= 1,
              "halt 重启：第一次停机后持久化提交索引仍覆盖致停条目（>= 1）");
        log.close();
    }

    // 第二次启动：同一条日志仍 halt（确定性），绝不"跳过那条日志"继续服务。
    {
        DistributedEngine engine(config, manualMetricsComponentsForTest());
        check(engine.start(), "halt 重启：第二次启动");
        check(engine.applyHalted(), "halt 重启：第二次启动仍 halt（确定性，无自动跳过）");
        check(engine.applyHaltedOp() == "future_op", "halt 重启：第二次仍记录同一 op");
        check(engine.applyHaltedIndex() == 1, "halt 重启：第二次仍记录同一 index");
        std::string strDetail;
        check(!engine.ready(strDetail), "halt 重启：第二次启动 ready() 仍为 false");
        engine.stop();
    }
}

// 用例（2026-10-15 裁决，batch4 §10）：提交侧版本门控的同意门槛 = **投票成员多数派**。
// 永久缺席的投票成员不再一票否决（否则一个永不参与的成员会阻塞整个集群的引导），但
// 凑不齐多数时仍然 fail-closed；未上报成员计 0 票（不按基线虚报、不视为支持）。
// 判别性：把计票改回"未上报按基线支持、且要求全体"后，本用例的多数派放行断言失败。
// cv39/40：选项目存在性复核与训练冻结唯一来源的编码/登记/混合版本门控。
// 判别性：把新 op 登记漏掉或把 cv 写回基线 → 编码/门控断言失败；把旧 op 最低版本抬高 →
// "旧 select 仍为基线"失败。
void testSelectProjectV2AndTrainingFreezeCommitGate(const fs::path &pathRoot) {
    using namespace sp::engine;
    check(cmd::kSelectWebProjectV2CommandVersion == 39 &&
              cmd::kTrainingFreezeUniqueSourceCommandVersion == 40 &&
              cmd::kCurrentCommandVersion >= 40,
          "cv 边界：select_web_project_v2=39，训练冻结=40，当前最高不低于 40");
    const sp::Json jsOld = sp::parseJsonStrict(
        cmd::encodeSelectWebProject("digest-old", "proj-1"), "old select");
    check(jsOld.value("op", std::string()) == cmd::kSelectWebProject &&
              jsOld.value("cv", uint64_t{0}) == cmd::kCommandVersionBaseline,
          "cv 边界：旧 select_web_project 编码仍是 op/基线 cv=1（字节语义不变）");
    const sp::Json jsNew = sp::parseJsonStrict(
        cmd::encodeSelectWebProjectV2("digest-new", "proj-1"), "new select");
    check(jsNew.value("op", std::string()) == cmd::kSelectWebProjectV2 &&
              jsNew.value("cv", uint64_t{0}) == cmd::kSelectWebProjectV2CommandVersion,
          "cv 边界：select_web_project_v2 编码 op/cv39");
    check(cmd::minimumCommandVersionForOp(cmd::kSelectWebProjectV2) == 39 &&
              cmd::minimumCommandVersionForOp(cmd::kSelectWebProject) ==
                  cmd::kCommandVersionBaseline,
          "cv 边界：新 op 登记 39、旧 op 仍为基线");
    const std::string strNewSelect = cmd::encodeSelectWebProjectV2("digest-new", "proj-1");
    const std::string strFreeze = sp::dumpJson(
        {{"op", "quality_workflow"},
         {"operation", "snapshot-freeze"},
         {"cv", cmd::kTrainingFreezeUniqueSourceCommandVersion},
         {"project_id", "proj-1"},
         {"input", sp::Json::object()}});

    auto fnCode = [](const std::optional<std::string> &optResult) -> std::string {
        if (!optResult.has_value()) return std::string();
        try {
            return sp::parseJsonStrict(*optResult, "gate result")
                .value("code", std::string());
        } catch (const std::exception &) {
            return std::string();
        }
    };

    fs::remove_all(pathRoot / "cv-select-freeze-gate");
    sp::Config config = makeEngineConfig(pathRoot / "cv-select-freeze-gate");
    config.m_strNodeId = "node-1";
    config.m_vClusterNodes = {"node-1", "node-2"};  // 无 RPC 端点：只测提交前门控。
    DistributedEngine engine(config, manualMetricsComponentsForTest());

    // peer 只支持 cv38：cv39 选项目命令必须在 append 前被版本门控拒绝。
    setPeerCommandVersionForTest(engine, "node-2", cmd::kAnnotationRebindPreviewCommandVersion);
    check(fnCode(commitForTest(engine, strNewSelect)) == "cluster_version_too_old",
          "cv 门控：peer=38 时 cv39 select_web_project_v2 被拒");
    // peer 升到 39：不再被版本门控拒绝（无 quorum 时允许返回 nullopt）。
    setPeerCommandVersionForTest(engine, "node-2", cmd::kSelectWebProjectV2CommandVersion);
    const auto optSelectPassed = commitForTest(engine, strNewSelect);
    check(!optSelectPassed.has_value() || fnCode(optSelectPassed) != "cluster_version_too_old",
          "cv 门控：peer=39 时 cv39 选项目命令通过版本门控");

    // peer 仍为 39：cv40 训练冻结命令必须被拒；peer=40 后通过。
    check(fnCode(commitForTest(engine, strFreeze)) == "cluster_version_too_old",
          "cv 门控：peer=39 时 cv40 训练冻结被拒");
    setPeerCommandVersionForTest(engine, "node-2",
                                cmd::kTrainingFreezeUniqueSourceCommandVersion);
    const auto optFreezePassed = commitForTest(engine, strFreeze);
    check(!optFreezePassed.has_value() || fnCode(optFreezePassed) != "cluster_version_too_old",
          "cv 门控：peer=40 时 cv40 训练冻结命令通过版本门控");

    const std::string strProposal = sp::dumpJson(
        {{"op", cmd::kActiveLearningProposalV1}, {"operation", "plan-confirm"},
         {"cv", cmd::kActiveLearningProposalCommandVersion}, {"input", sp::Json::object()}});
    check(fnCode(commitForTest(engine, strProposal)) == "cluster_version_too_old",
          "cv 门控：peer=40 时 cv41 复采提案被拒");
    setPeerCommandVersionForTest(engine, "node-2", cmd::kActiveLearningProposalCommandVersion);
    const auto optProposalPassed = commitForTest(engine, strProposal);
    check(!optProposalPassed.has_value() || fnCode(optProposalPassed) != "cluster_version_too_old",
          "cv 门控：peer=41 时 cv41 复采提案通过版本门控");

    const std::string strAnnotationProposal = sp::dumpJson(
        {{"op", cmd::kActiveLearningAnnotationProposalV1},
         {"operation", "plan-confirm"},
         {"cv", cmd::kActiveLearningAnnotationProposalCommandVersion},
         {"input", sp::Json::object()}});
    check(fnCode(commitForTest(engine, strAnnotationProposal)) == "cluster_version_too_old",
          "cv 门控：peer=41 时 cv43 待标注提案被拒");
    setPeerCommandVersionForTest(engine, "node-2", 42);
    check(fnCode(commitForTest(engine, strAnnotationProposal)) == "cluster_version_too_old",
          "cv 门控：peer=42 时 cv43 待标注提案被拒");
    setPeerCommandVersionForTest(
        engine, "node-2", cmd::kActiveLearningAnnotationProposalCommandVersion);
    const auto optAnnotationProposalPassed = commitForTest(engine, strAnnotationProposal);
    check(!optAnnotationProposalPassed.has_value() ||
              fnCode(optAnnotationProposalPassed) != "cluster_version_too_old",
          "cv 门控：peer=43 时 cv43 待标注提案通过版本门控");

    for (const auto &[szOp, szOperation] : {
             std::pair{cmd::kActiveLearningRecollectionCancelV1, "plan-cancel"},
             std::pair{cmd::kCollectionTaskRecollectionSettlementV1, "close"}}) {
        const uint64_t u64Settlement = cmd::kRecollectionSettlementCommandVersion;
        check(u64Settlement == 42 && cmd::minimumCommandVersionForOp(szOp) == 42,
              "cv 边界：复采结算固定 cv42");
        const std::string strSettlement = sp::dumpJson({{"op", szOp},
            {"operation", szOperation}, {"cv", u64Settlement}, {"input", sp::Json::object()}});
        setPeerCommandVersionForTest(engine, "node-2", cmd::kActiveLearningProposalCommandVersion);
        check(fnCode(commitForTest(engine, strSettlement)) == "cluster_version_too_old",
              "cv 门控：peer=41 时 cv42 复采结算被拒");
        setPeerCommandVersionForTest(engine, "node-2", u64Settlement);
        const auto optSettlementPassed = commitForTest(engine, strSettlement);
        check(!optSettlementPassed || fnCode(optSettlementPassed) != "cluster_version_too_old",
              "cv 门控：peer=42 时复采结算通过版本门控");
    }
}

void testCommitGateQuorumAllowsWithAbsentVoter(const fs::path &pathRoot) {
    using namespace sp::engine;
    fs::remove_all(pathRoot / "cv-quorum");
    sp::Config config = makeEngineConfig(pathRoot / "cv-quorum");
    config.m_strNodeId = "node-1";
    config.m_vClusterNodes = {"node-1", "node-2", "node-3"};
    DistributedEngine engine(config, manualMetricsComponentsForTest());

    // 3 投票成员（quorum=2）：自己(cv=3) + node-2 上报 3 + node-3 **永久缺席**
    // → 恰好多数 → cv=3 命令必须放行。
    setPeerCommandVersionForTest(engine, "node-2", cmd::kCurrentCommandVersion);
    const auto optMajority =
        commitForTest(engine, R"({"op":"enable_safe_blob_gc","enabled":true,"cv":3})");
    if (optMajority.has_value()) {
        check(sp::parseJsonStrict(*optMajority, "quorum").value("code", std::string()) !=
                  "cluster_version_too_old",
              "提交门控（多数派）：一个投票成员永久缺席不阻塞 cv=3 提交（2/3 多数）");
    } else {
        check(true, "提交门控（多数派）：cv=3 未被版本门控拒绝（无 quorum 时返回 nullopt）");
    }

    // 同一个缺席成员在场：node-2 只上报 2（旧版本）→ 只有自己 1 票 → 1 < 2 → 仍然拒绝。
    setPeerCommandVersionForTest(engine, "node-2", 2);
    const auto optMinority =
        commitForTest(engine, R"({"op":"enable_safe_blob_gc","enabled":true,"cv":3})");
    check(optMinority.has_value() &&
              sp::parseJsonStrict(*optMinority, "quorum2").value("code", std::string()) ==
                  "cluster_version_too_old",
          "提交门控（多数派）：上报旧版本的成员不构成支持票，凑不齐多数时 cv=3 仍被拒");
}

// 用例（2026-10-15 裁决）：多数派票数按 N/2+1 计（5 投票成员 → 3 票），且**基线命令
// （cv ≤ 1）不参与能力门控**——否则新 Leader 上任、peer 版本表尚未收敛的窗口里，连普通
// 业务写入都会拿到 cluster_version_too_old（可用性回归，且与"每个二进制至少支持 cv=1"
// 的安全下界矛盾）。
// 判别性：去掉基线短路后，"cv=1 在无人上报时仍放行"断言失败。
void testCommitGateQuorumBaselineAndMajority(const fs::path &pathRoot) {
    using namespace sp::engine;
    fs::remove_all(pathRoot / "cv-quorum5");
    sp::Config config = makeEngineConfig(pathRoot / "cv-quorum5");
    config.m_strNodeId = "node-1";
    config.m_vClusterNodes = {"node-1", "node-2", "node-3", "node-4", "node-5"};
    DistributedEngine engine(config, manualMetricsComponentsForTest());

    // 基线命令：无人上报也必须放行（cv=1 是定义上的下界）。
    const auto optBaseline = commitForTest(
        engine, R"({"op":"put_node","node_id":"node-1","endpoint":"e","state":"ACTIVE","voter":1})");
    if (optBaseline.has_value()) {
        check(sp::parseJsonStrict(*optBaseline, "baseline").value("code", std::string()) !=
                  "cluster_version_too_old",
              "提交门控（基线）：无人上报时 cv=1 业务命令仍放行（不参与能力门控）");
    } else {
        check(true, "提交门控（基线）：cv=1 未被版本门控拒绝（无 quorum 时返回 nullopt）");
    }

    // 5 投票成员（quorum=3）：只有自己 + 1 个上报 3 → 2 < 3 → cv=3 仍拒绝。
    setPeerCommandVersionForTest(engine, "node-2", cmd::kCurrentCommandVersion);
    const auto optOne =
        commitForTest(engine, R"({"op":"enable_safe_blob_gc","enabled":true,"cv":3})");
    check(optOne.has_value() &&
              sp::parseJsonStrict(*optOne, "five1").value("code", std::string()) ==
                  "cluster_version_too_old",
          "提交门控（多数派）：5 成员只有 2 票时 cv=3 被拒（quorum=3）");

    // 再加一个上报 3 → 自己 + 2 = 3 票 → 放行（另外两个成员缺席也不再阻塞）。
    setPeerCommandVersionForTest(engine, "node-3", cmd::kCurrentCommandVersion);
    const auto optTwo =
        commitForTest(engine, R"({"op":"enable_safe_blob_gc","enabled":true,"cv":3})");
    if (optTwo.has_value()) {
        check(sp::parseJsonStrict(*optTwo, "five2").value("code", std::string()) !=
                  "cluster_version_too_old",
              "提交门控（多数派）：5 成员 3 票（含自己）即放行，缺席成员不阻塞");
    } else {
        check(true, "提交门控（多数派）：5 成员 3 票时未被版本门控拒绝（无 quorum 时 nullopt）");
    }
}

// 用例 7（§5.8.4/§5.9.2）：编码器按**操作**标最低所需版本，不把旧业务命令一起升到当前
// 版本。kCurrentCommandVersion 表示"本节点可理解的最高版本"（已升到 10），但所有现有
// 业务 op 仍注入 cv=1——否则混跑门控会误挡全部写入。
// 判别性：把 withCommandVersion 改回"对所有命令注入 kCurrentCommandVersion"后，
// put_object 的 cv 会变成 2，本用例的 cv==1 断言必然失败。
void testCommandVersionPerOpMinimumNotGlobal(const fs::path &pathRoot) {
    using namespace sp::engine;
    // 前置：二进制最高版本已明显高于历史 op 的登记值（§3.1 第 1 条），否则本用例失去判别意义。
    check(cmd::kCurrentCommandVersion >= 4,
          ("按操作标版本：可理解的最高命令版本不低于 4（当前 " +
           std::to_string(cmd::kCurrentCommandVersion) + "）").c_str());
    // cv39/40 的独立边界：旧 select_web_project 仍为基线 cv=1；新 select_web_project_v2
    // 固定 cv39；训练冻结唯一来源固定 cv40。当前最高不写死 39，允许后续 CV 继续上抬。
    check(cmd::kSelectWebProjectV2CommandVersion == 39 &&
              cmd::kTrainingFreezeUniqueSourceCommandVersion == 40 &&
              cmd::kCurrentCommandVersion >=
                  cmd::kTrainingFreezeUniqueSourceCommandVersion &&
              cmd::minimumCommandVersionForOp(cmd::kSelectWebProjectV2) == 39 &&
              cmd::minimumCommandVersionForOp(cmd::kSelectWebProject) ==
                  cmd::kCommandVersionBaseline,
          "按操作标版本：select_web_project_v2 固定 cv39、训练冻结 cv40，"
          "旧 select_web_project 仍为基线");
    // 2026-11-10 整改（SR1110-R01/R02/R05）：quality_workflow 的
    // 历史最低版本仍为 7，新生产写请求使用独立字面常量 9（不随最高版本漂移）。
    // cv=10：项目质量配置与激活把最高支持版本再抬一级，旧 op 不受影响。
    check(cmd::kCurrentCommandVersion >= 24,
          ("按操作标版本：最高支持版本不低于 24（当前 " +
           std::to_string(cmd::kCurrentCommandVersion) + "）")
              .c_str());
    // cv=14 主动学习旧 op、cv=15 类型化结果 op 与 cv=16 复采复核 op 各自固定，
    // 不随最高版本漂移。
    check(cmd::kActiveLearningCommandVersion == 14 &&
              cmd::minimumCommandVersionForOp(cmd::kActiveLearningV1) == 14,
          "按操作标版本：active_learning_v1 仍固定为 cv=14");
    check(cmd::kActiveLearningTypedResultCommandVersion == 15 &&
              cmd::minimumCommandVersionForOp(cmd::kActiveLearningTypedResultV1) == 15,
          "按操作标版本：active_learning_typed_result_v1 固定为 cv=15");
    check(cmd::kActiveLearningRecollectionRecheckCommandVersion == 16 &&
              cmd::minimumCommandVersionForOp(
                  cmd::kActiveLearningRecollectionRecheckV1) == 16,
          "按操作标版本：active_learning_recollection_recheck_v1 固定为 cv=16");
    check(cmd::kActiveLearningProposalCommandVersion == 41 &&
              cmd::minimumCommandVersionForOp(cmd::kActiveLearningProposalV1) == 41,
          "按操作标版本：active_learning_proposal_v1 固定为 cv=41");
    check(cmd::kActiveLearningAnnotationProposalCommandVersion == 43 &&
              cmd::minimumCommandVersionForOp(
                  cmd::kActiveLearningAnnotationProposalV1) == 43,
          "按操作标版本：active_learning_annotation_proposal_v1 固定为 cv=43");
    check(cmd::kCollectionTaskCommandVersion == 17 &&
              cmd::minimumCommandVersionForOp(cmd::kCollectionTaskV1) == 17,
          "按操作标版本：collection_task_v1 固定为 cv=17");
    check(cmd::kCollectionTaskV2CommandVersion == 18 &&
              cmd::minimumCommandVersionForOp(cmd::kCollectionTaskV2) == 18,
          "按操作标版本：collection_task_v2 固定为 cv=18");
    check(cmd::kCollectionTaskPlanCommandVersion == 19 &&
              cmd::minimumCommandVersionForOp(cmd::kCollectionTaskPlanV1) == 19,
          "按操作标版本：collection_task_plan_v1 固定为 cv=19");
    check(cmd::kCollectionTaskAttributionCommandVersion == 20 &&
              cmd::minimumCommandVersionForOp(
                  cmd::kCollectionTaskAttributionV1) == 20,
          "按操作标版本：collection_task_attribution_v1 固定为 cv=20");
    check(cmd::kCollectionTaskAttributionV2CommandVersion == 21 &&
              cmd::minimumCommandVersionForOp(
                  cmd::kCollectionTaskAttributionV2) == 21,
          "按操作标版本：collection_task_attribution_v2 固定为 cv=21");
    check(cmd::kCollectionTaskOrderReportCommandVersion == 22 &&
              cmd::minimumCommandVersionForOp(
                  cmd::kCollectionTaskOrderReportV1) == 22,
          "按操作标版本：collection_task_order_report_v1 固定为 cv=22");
    check(cmd::kCollectionTaskCompletionCommandVersion == 23 &&
              cmd::minimumCommandVersionForOp(
                  cmd::kCollectionTaskCompletionV1) == 23,
          "按操作标版本：collection_task_completion_v1 固定为 cv=23");
    check(cmd::kLineageMaintenanceCommandVersion == 24 &&
              cmd::minimumCommandVersionForOp(cmd::kLineageMaintenanceV1) == 24,
          "按操作标版本：lineage_maintenance_v1 固定为 cv=24");
    check(cmd::kFeedbackReservationCommandVersion == 25 &&
              cmd::minimumCommandVersionForOp("reserve_feedback_raw_v1") == 25,
          "按操作标版本：reserve_feedback_raw_v1 固定为 cv=25");
    check(cmd::minimumCommandVersionForOp(cmd::kLineageQueryPurge) ==
              cmd::kLineageCommandVersion,
          "按操作标版本：cv11 血缘旧 op 不随维护族抬高");
    // 含生效归属覆盖行的 refresh/close 必须高于 cv18，旧成员才能在版本门控 fail-stop，
    // 不能忽略 attribution_overlay_rechecks 直接提交。
    check(cmd::kCollectionTaskAttributionV2CommandVersion >
              cmd::kCollectionTaskV2CommandVersion,
          "归属复核命令版本必须高于 cv18 修订命令版本");
    check(cmd::minimumCommandVersionForOp("quality_workflow") == 7,
          "按操作标版本：quality_workflow 历史最低版本保持 7");
    check(cmd::kQualityWorkflowSafetyCommandVersion == 9 &&
              cmd::kQualityWorkflowWriteCommandVersion == 10,
          "按操作标版本：整改后的写请求显式编码 cv=10（安全语义阈值仍为 9）");
    // 项目质量配置命令固定登记为 cv=10，且沿用独立字面量：提交侧据此要求全体成员支持 10。
    check(cmd::kQualityProjectConfigCommandVersion == 10,
          "按操作标版本：项目质量配置命令登记值为字面常量 10");
    for (const char *szOp : {cmd::kCreateQualityProjectConfig, cmd::kSetQualityProjectActivation}) {
        check(cmd::minimumCommandVersionForOp(szOp) == 10,
              std::string("按操作标版本：项目质量配置 op 登记为 cv=10: ") + szOp);
    }
    check(cmd::minimumCommandVersionForOp(cmd::kPutUploadPartV2) == 8 &&
              cmd::minimumCommandVersionForOp(cmd::kPutUploadPart) == 1 &&
              cmd::minimumCommandVersionForOp("submit_annotation_episode_v2") == 7,
          "按操作标版本：提高最高版本不抬高旧 op 的最低版本");
    // 全部现有业务 op 登记为基线 cv=1（抽样覆盖对象/块/包/账号/标注/GC 各类）。
    for (const char *szOp : {cmd::kPutObject, cmd::kPutChunk, cmd::kDeleteObject,
                             cmd::kPurgeObject, cmd::kPutPackageMeta,
                             cmd::kCreateWebUser, cmd::kPutAnnotationDraft,
                             cmd::kAllocVersion, cmd::kTransitionConversion,
                             cmd::kDeleteChunks}) {
        check(cmd::minimumCommandVersionForOp(szOp) == cmd::kCommandVersionBaseline,
              std::string("按操作标版本：现有 op 最低所需版本为基线 cv=1: ") + szOp);
    }
    // 历史管理 / 索引 op 的最低版本是**字面常量 2**：提高二进制最高版本（2 -> 3）绝不能
    // 把它们一起抬到 3，否则混跑门控（对端只上报 2）会误挡升级前就已发布的旧命令。
    check(cmd::kAdminIndexCommandVersion == 2,
          "按操作标版本：历史管理/索引 op 的登记值是字面常量 2");
    for (const char *szOp : {"create_project", "revoke_user_sessions", "repair_chunk_refs",
                             "set_chunkref_index_enabled", "admin_put_token"}) {
        check(cmd::minimumCommandVersionForOp(szOp) == 2,
              std::string("按操作标版本：历史管理/索引 op 仍固定为 cv=2（非最高版本 3）: ") +
                  szOp);
    }
    // 本波新增 op（safe_blob_gc 与在 apply 内裁决引用的删除/回收）固定登记为 cv=3，
    // 且与 apply 分支同批提交——未知 op 会 fail-stop，登记了却没有分支等于在日志里埋雷。
    check(cmd::kBlobGcCommandVersion == 3, "按操作标版本：本波新 op 登记值为 3");
    // 启用标记的 op 同样是本波新增，登记值是**独立字面常量 3**（不引用最高版本常量）。
    check(cmd::kCancelResolutionCommandVersion == 3,
          "按操作标版本：新 op 登记值为字面常量 3");
    check(cmd::kLoginFailureV2CommandVersion == 3,
          "按操作标版本：登录失败统一 op 登记值为字面常量 3");
    for (const char *szOp : {cmd::kEnableSafeBlobGc, cmd::kDeleteObjectIfUnreferenced,
                             cmd::kPurgeObjectIfUnreferenced,
                             cmd::kEnableConversionCancelResolution,
                             cmd::kRecordWebLoginFailureV2}) {
        check(cmd::minimumCommandVersionForOp(szOp) == 3,
              std::string("按操作标版本：本波新 op 登记为 cv=3: ") + szOp);
    }
    // 元数据域的三条工作区冻结命令同样是**独立字面常量 3**，且与各自 apply
    // 分支同批登记——独立 op 名让旧二进制重放时先因 cv=3 高于其最高支持版本而 fail-stop，
    // 而不是把新判据当旧的 put_package_version / publish_version / prepare_annotation 接受。
    check(cmd::kWorkspaceFreezeCommandVersion == 3,
          "按操作标版本：元数据域冻结命令的登记值为字面常量 3");
    for (const char *szOp : {cmd::kDeletePackageVersion, cmd::kPublishVersionV2,
                             cmd::kPrepareAnnotationV2}) {
        check(cmd::minimumCommandVersionForOp(szOp) == 3,
              std::string("按操作标版本：元数据域新 op 登记为 cv=3: ") + szOp);
    }
    check(cmd::minimumCommandVersionForOp(cmd::kPublishVersionV3) == 6 &&
              sp::parseJsonStrict(cmd::encodePublishVersionV3("p", "k", 1, "d", "{}", "{}", ""),
                                  "publish v3").value("cv", 0) == 6,
          "多代 carry：新发布命令固定 cv=6，历史 publish_version_v2 仍为 3");
    check(cmd::minimumCommandVersionForOp("quality_workflow") == 7 &&
              cmd::minimumCommandVersionForOp("submit_annotation_episode_v2") == 7,
          "质检流转与原子提交使用独立 cv=7，历史命令版本不变");
    // 未登记的 op（含未来未知）按基线 1，绝不误标为高版本。
    check(cmd::minimumCommandVersionForOp("some_future_op") == cmd::kCommandVersionBaseline,
          "按操作标版本：未登记 op 按基线 cv=1");

    // 端到端：encode* 统一出口产出的旧业务命令必须带 cv=1（判别性核心）。
    ObjectRecord record;
    record.m_strObjectId = "obj-cv-perop";
    record.m_strTenant = "proj-cv-perop";
    const std::string strPutObject = cmd::encodePutObject(record);
    check(sp::parseJsonStrict(strPutObject, "put_object").value("cv", 0ULL) ==
              cmd::kCommandVersionBaseline,
          "按操作标版本：encodePutObject 带 cv=1（非最高版本 3）");
    const std::string strPurge = cmd::encodePurgeObject("obj-x");
    check(sp::parseJsonStrict(strPurge, "purge_object").value("cv", 0ULL) ==
              cmd::kCommandVersionBaseline,
          "按操作标版本：encodePurgeObject 带 cv=1（非最高版本 3）");
    // 本波新命令带 cv=3（提交侧门控据此要求全体成员支持 cv=3）。
    check(sp::parseJsonStrict(cmd::encodeEnableSafeBlobGc(true), "enable_safe_blob_gc")
                  .value("cv", 0ULL) == 3ULL,
          "按操作标版本：encodeEnableSafeBlobGc 带 cv=3");
    check(sp::parseJsonStrict(
              cmd::encodeDeleteObjectIfUnreferenced("obj-cv-perop", "pkg-cv", 1),
              "delete_object_if_unreferenced")
                  .value("cv", 0ULL) == 3ULL,
          "按操作标版本：encodeDeleteObjectIfUnreferenced 带 cv=3");
    check(sp::parseJsonStrict(
              cmd::encodePurgeObjectIfUnreferenced("obj-cv-perop", "pkg-cv", 1),
              "purge_object_if_unreferenced")
                  .value("cv", 0ULL) == 3ULL,
          "按操作标版本：encodePurgeObjectIfUnreferenced 带 cv=3");
    check(sp::parseJsonStrict(cmd::encodeEnableConversionCancelResolution(true),
                              "enable_conversion_cancel_resolution")
                  .value("cv", 0ULL) == 3ULL,
          "按操作标版本：encodeEnableConversionCancelResolution 带 cv=3");
    // cv=10：项目质量配置与激活命令的编码版本固定为 10（提交侧据此要求全体成员支持）。
    const sp::Json jsConfigCv = sp::parseJsonStrict(
        R"({"mode":"annotated_multimodal_v1"})", "config");
    check(sp::parseJsonStrict(
              cmd::encodeCreateQualityProjectConfig("proj-cv-10", jsConfigCv, "admin", "session",
                                                    "2026-05-28T00:00:00Z", 1780000000000,
                                                    "proj-cv-10", "key-cv-10", "fp"),
              "create_quality_project_config")
                  .value("cv", 0ULL) == 10ULL,
          "按操作标版本：encodeCreateQualityProjectConfig 带 cv=10");
    check(sp::parseJsonStrict(
              cmd::encodeSetQualityProjectActivation(
                  "proj-cv-10", 0, true, "0123456789abcdef0123456789abcdef",
                  "digest", "admin", "session", "2026-05-28T00:00:00Z", 1780000000000,
                  "proj-cv-10", "key-cv-11", "fp"),
              "set_quality_project_activation")
                  .value("cv", 0ULL) == 10ULL,
          "按操作标版本：encodeSetQualityProjectActivation 带 cv=10");
    // 直接对命令 JSON 注入：put_object 得 1，历史管理 op 得 2（**不是**最高版本 3），
    // 本波新 op 得 3。
    check(cmd::withCommandVersion(sp::parseJsonStrict(
              R"({"op":"put_object"})", "raw")).value("cv", 0ULL) ==
              cmd::kCommandVersionBaseline,
          "按操作标版本：withCommandVersion(put_object) 注入 cv=1");
    check(cmd::withCommandVersion(sp::parseJsonStrict(
              R"({"op":"create_project"})", "raw")).value("cv", 0ULL) ==
              2ULL,
          "按操作标版本：withCommandVersion(create_project) 注入 cv=2（提升常量后仍为 2）");
    check(cmd::withCommandVersion(sp::parseJsonStrict(
              R"({"op":"enable_safe_blob_gc","enabled":true})", "raw")).value("cv", 0ULL) == 3ULL,
          "按操作标版本：withCommandVersion(enable_safe_blob_gc) 注入 cv=3");
    check(cmd::withCommandVersion(sp::parseJsonStrict(
              R"({"op":"enable_conversion_cancel_resolution","enabled":true})", "raw"))
                  .value("cv", 0ULL) == 3ULL,
          "按操作标版本：withCommandVersion(enable_conversion_cancel_resolution) 注入 cv=3");
    // 已有 cv 一律保留（显式抬高的命令不被覆盖）。
    check(cmd::withCommandVersion(sp::parseJsonStrict(
              R"({"op":"put_object","cv":7})", "raw")).value("cv", 0ULL) == 7ULL,
          "按操作标版本：已有 cv 原样保留");
    (void)pathRoot;
}

// 用例 8（§5.8.5/§5.9.2）：状态机内最高 cv 水位键随 apply 同批推进、单调、重放幂等；
// 旧 v2 快照缺该键时按基线 cv=1（绝不把二进制支持版本当成快照已应用版本）。
// 判别性：去掉水位键写入后"提交命令后水位=2"断言失败；改成"注入当前二进制版本"而非
// "命令实际 cv"后"cv=1 命令后水位=1"断言失败。
void testCommandVersionWatermarkAdvancesMonotonicAndIdempotent(const fs::path &pathRoot) {
    using namespace sp::engine;
    fs::remove_all(pathRoot / "cv-watermark");
    sp::Config config = makeEngineConfig(pathRoot / "cv-watermark");
    config.m_strNodeId = "node-1";
    config.m_vClusterNodes = {"node-1"};
    DistributedEngine engine(config, manualMetricsComponentsForTest());
    check(engine.start(), "cv 水位：引擎启动");
    waitEngineLeader(engine, "cv 水位");
    MetaState *pMeta = metaStateForTest(engine);

    // 无命令时的下界：基线 cv=1（本二进制至少支持 cv=1）。
    check(pMeta->maxCommandVersion() == cmd::kCommandVersionBaseline,
          "cv 水位：无键/未提交时按基线 cv=1");

    // 提交若干 cv=1 旧业务命令（put_node 幂等）后水位=1。
    for (int nIndex = 0; nIndex < 3; ++nIndex) {
        const std::string strResult = applyCommandForTest(
            engine,
            R"({"op":"put_node","node_id":"node-1","endpoint":"e","state":"ACTIVE","voter":1,"cv":1})");
        check(strResult.find("apply_halted") == std::string::npos, "cv 水位：cv=1 命令成功");
    }
    check(pMeta->maxCommandVersion() == 1, "cv 水位：cv=1 命令后水位=1");

    // 注入一条 cv=2 命令（令 apply 接受）：水位推进到 2。
    // 选 purge_object（目标不存在 -> apply 不写任何业务键、结果不含 storage_failure），
    // 覆盖 finalize 的"无业务写命令补写水位"路径。
    const std::string strCv2 =
        R"({"op":"purge_object","object_id":"no-such-object","cv":2})";
    const std::string strCv2Result = applyCommandForTest(engine, strCv2);
    check(strCv2Result.find("apply_halted") == std::string::npos,
          "cv 水位：cv=2 命令被 apply 接受（不 halt，最高版本为 2）");
    check(pMeta->maxCommandVersion() == 2, "cv 水位：cv=2 命令后水位=2");

    // 重放同一条命令（同索引），水位不变（幂等）。
    applyCommandForTest(engine, strCv2, g_u64ApplyTestIndex);
    check(pMeta->maxCommandVersion() == 2, "cv 水位：重放同一命令水位不变（幂等）");

    // 再提交一条 cv=1 命令，水位不得回退（单调 max）。
    applyCommandForTest(
        engine,
        R"({"op":"put_node","node_id":"node-1","endpoint":"e","state":"ACTIVE","voter":1,"cv":1})");
    check(pMeta->maxCommandVersion() == 2, "cv 水位：后续 cv=1 命令不回退水位（单调）");

    // 未通过版本判定 / 未施加的命令不得抬高水位：
    //   高 cv（999 > 本节点最高版本 2）-> halt，非本节点施加。
    const std::string strHaltResult = applyCommandForTest(
        engine, R"({"op":"put_node","node_id":"n","endpoint":"e","state":"ACTIVE","voter":1,"cv":999})");
    check(strHaltResult.find("apply_halted") != std::string::npos, "cv 水位：cv=999 命令 halt");
    check(pMeta->maxCommandVersion() == 2, "cv 水位：halt 命令不抬高水位");

    // 再次打开同一状态机（新引擎实例、同一 RocksDB）：水位从磁盘读回仍为 2。
    engine.stop();
    {
        DistributedEngine engine2(config, manualMetricsComponentsForTest());
        check(engine2.start(), "cv 水位：重启引擎启动");
        waitEngineLeader(engine2, "cv 水位重启");
        check(metaStateForTest(engine2)->maxCommandVersion() == 2,
              "cv 水位：重启后从磁盘读回水位=2（持久化）");
        engine2.stop();
    }
}

// 用例 9（§5.8.5/§5.9.2）：水位键随 meta CF 全量快照迁移 + 旧 v2 快照缺键按基线。
void testCommandVersionWatermarkSnapshotCarry(const fs::path &pathRoot) {
    using namespace sp::engine;
    // 源状态机：直接经 begin/finalize + 业务写，产生 cv=2 水位键。
    fs::remove_all(pathRoot / "cv-wm-src");
    MetaState stateSrc(makeEngineConfig(pathRoot / "cv-wm-src"), "node-1");
    stateSrc.open();
    check(stateSrc.maxCommandVersion() == cmd::kCommandVersionBaseline,
          "cv 水位快照：新库无键按基线 cv=1");
    stateSrc.beginApplyCommand(2);
    NodeRecord node;
    node.m_strNodeId = "node-1";
    node.m_strEndpoint = "e";
    stateSrc.putNode(node);  // 与水位同一 WriteBatch 落盘
    stateSrc.finalizeApplyCommand(true);
    check(stateSrc.maxCommandVersion() == 2, "cv 水位快照：施加 cv=2 命令后水位=2");
    const std::string strSnapshotWithWatermark = stateSrc.snapshotJson();
    stateSrc.close();

    // 恢复到新节点：水位随 meta CF 全量快照携带。
    fs::remove_all(pathRoot / "cv-wm-dst");
    MetaState stateDst(makeEngineConfig(pathRoot / "cv-wm-dst"), "node-2");
    stateDst.open();
    check(stateDst.restoreSnapshotJson(strSnapshotWithWatermark),
          "cv 水位快照：恢复含水位的快照成功");
    check(stateDst.maxCommandVersion() == 2,
          "cv 水位快照：恢复后水位=2（随快照携带）");
    stateDst.close();

    // 旧 v2 快照缺该键：按基线 cv=1（绝不能把二进制当前支持版本当成快照已应用版本）。
    fs::remove_all(pathRoot / "cv-wm-old");
    MetaState stateOld(makeEngineConfig(pathRoot / "cv-wm-old"), "node-3");
    stateOld.open();
    // 构造一个"无水位键"的合法 v2 快照：新状态机尚未施加任何命令即导出。
    const std::string strOldSnapshot = stateOld.snapshotJson();
    stateOld.close();
    fs::remove_all(pathRoot / "cv-wm-old-restore");
    MetaState stateOldRestore(makeEngineConfig(pathRoot / "cv-wm-old-restore"), "node-4");
    stateOldRestore.open();
    check(stateOldRestore.restoreSnapshotJson(strOldSnapshot),
          "cv 水位快照：恢复旧 v2 快照成功");
    check(stateOldRestore.maxCommandVersion() == cmd::kCommandVersionBaseline,
          "cv 水位快照：旧快照缺键按基线 cv=1");
    check(stateOldRestore.maxCommandVersion() != cmd::kCurrentCommandVersion,
          "cv 水位快照：绝不把二进制当前支持版本当成快照已应用版本");
    stateOldRestore.close();
}

// 用例 10（§5.8.5/§5.9.2）：sp_commands_max_version 指标发布（运维回滚 checklist 判据）。
// 判别性：去掉 collectMetrics 内的 setGauge 后 render() 不含该指标，断言失败。
void testCommandsMaxVersionMetricPublished(const fs::path &pathRoot) {
    using namespace sp::engine;
    fs::remove_all(pathRoot / "cv-metric");
    sp::Config config = makeEngineConfig(pathRoot / "cv-metric");
    config.m_strNodeId = "node-1";
    config.m_vClusterNodes = {"node-1"};
    DistributedEngine engine(config, manualMetricsComponentsForTest());
    check(engine.start(), "cv 指标：引擎启动");
    waitEngineLeader(engine, "cv 指标");

    // 施加一条 cv=1 命令后发布：指标为 1。
    applyCommandForTest(
        engine,
        R"({"op":"put_node","node_id":"node-1","endpoint":"e","state":"ACTIVE","voter":1,"cv":1})");
    refreshStorageMetricsForTest(engine);
    (void)engine.collectMetrics();
    check(sp::Metrics::instance().render().find("sp_commands_max_version 1") != std::string::npos,
          "cv 指标：提交 cv=1 命令后 sp_commands_max_version=1");

    // 施加一条 cv=2 命令后发布：指标为 2（回滚前检查能拦住）。
    applyCommandForTest(engine, R"({"op":"purge_object","object_id":"nope","cv":2})");
    refreshStorageMetricsForTest(engine);
    const auto resMetrics = engine.collectMetrics();
    check(resMetrics.m_nStatus == 200, "cv 指标：collectMetrics 返回成功");
    check(resMetrics.m_jsBody.value("max_command_version", 0ULL) == 2ULL,
          "cv 指标：collectMetrics 契约字段 max_command_version=2");
    check(sp::Metrics::instance().render().find("sp_commands_max_version 2") != std::string::npos,
          "cv 指标：提交 cv=2 命令后 sp_commands_max_version=2");
    engine.stop();
}

// 使用真实 Membership RPC；只替代对端共识应答，避免周期刷新抢先掩盖提交入口缺陷。
class CommandVersionPeerBackend : public StubAppendBackend {
public:
    std::atomic<uint64_t> m_u64Version{sp::engine::cmd::kCurrentCommandVersion};
    std::atomic<uint64_t> m_u64Term{0};
    std::atomic<int> m_nMembershipCalls{0};

    std::optional<sp::engine::RequestVoteReply> onRequestVote(
        const sp::engine::RequestVoteArgs &args) override {
        m_u64Term.store(args.m_u64Term);
        return sp::engine::RequestVoteReply{args.m_u64Term, true};
    }
    std::optional<sp::engine::AppendEntriesReply> onAppendEntries(
        const sp::engine::AppendEntriesArgs &args) override {
        m_u64Term.store(args.m_u64Term);
        sp::engine::AppendEntriesReply reply;
        reply.m_u64Term = args.m_u64Term;
        reply.m_bSuccess = true;
        return reply;
    }
    uint64_t onCurrentTerm() const override { return m_u64Term.load(); }
    uint64_t onCommandVersion() const override { return m_u64Version.load(); }
    std::vector<sp::engine::NodeRecord> onMembership(std::string &) override {
        ++m_nMembershipCalls;
        return {};
    }
};

void testCommandVersionAdmissionRefresh(const fs::path &pathRoot) {
    using namespace sp::engine;
    if (!nodeRpcAvailable()) return;
    CommandVersionPeerBackend backend;
    sp::Config configPeer;
    configPeer.m_strNodeId = "node-2";
    configPeer.m_vClusterNodes = {"node-1", "node-2"};
    configPeer.m_nNodeRpcPort = pickFreeLoopbackPort();
    NodeRpcServer server(configPeer, &backend);
    std::string strError;
    const bool bPeerStarted = server.start(strError);
    check(bPeerStarted, "能力刷新：真实对端 RPC 启动：" + strError);
    if (!bPeerStarted) return;

    const fs::path pathNode = pathRoot / "cv-admission-refresh";
    fs::remove_all(pathNode);
    sp::Config config = makeEngineConfig(pathNode);
    config.m_strNodeId = "node-1";
    config.m_vClusterNodes = configPeer.m_vClusterNodes;
    config.m_nNodeRpcPort = pickFreeLoopbackPort();
    config.m_vNodeEndpoints = {{"node-2", "127.0.0.1:" + std::to_string(configPeer.m_nNodeRpcPort)}};
    DistributedEngine engine(config, manualMetricsComponentsForTest());
    const bool bStarted = engine.start();
    check(bStarted, "能力刷新：引擎启动");
    if (!bStarted) return;
    waitAdminQueueLeaderForTest(engine, "能力刷新");
    stopEngineBackgroundForTest(engine);

    for (const uint64_t u64Version : {3ULL, 5ULL}) {
        const std::string strCommand = sp::dumpJson({{"op", "purge_object"},
            {"object_id", "missing-capability-test"}, {"cv", u64Version}});
        setPeerCommandVersionForTest(engine, "node-2", 0);
        int nCalls = backend.m_nMembershipCalls.load();
        uint64_t u64Before = raftAppliedIndexForTest(engine);
        const auto optResult = commitForTest(engine, strCommand);
        check(optResult.has_value() &&
                  sp::parseJsonStrict(*optResult, "admission").value("code", "") != "cluster_version_too_old" &&
                  raftAppliedIndexForTest(engine) > u64Before,
              "能力刷新：本地 cv=" + std::to_string(u64Version) + " 缓存缺失时查实能力后提交");
        check(backend.m_nMembershipCalls.load() == nCalls + 1,
              "能力刷新：本地每次缓存拒绝最多一次能力查询");

        setPeerCommandVersionForTest(engine, "node-2", 0);
        nCalls = backend.m_nMembershipCalls.load();
        uint64_t u64Index = 0;
        std::string strResult, strLeader;
        check(engine.onPropose(strCommand, u64Index, strResult, strLeader) && u64Index > 0,
              "能力刷新：转发 cv=" + std::to_string(u64Version) + " 缓存缺失时查实能力后提交");
        check(backend.m_nMembershipCalls.load() == nCalls + 1,
              "能力刷新：转发每次缓存拒绝最多一次能力查询");
    }
    const auto optActivated = commitForTest(engine,
        R"({"op":"purge_object","object_id":"atomic-activation-marker","cv":8})");
    check(optActivated.has_value() && metaStateForTest(engine)->maxCommandVersion() == 8,
          "能力刷新：真实提交持久化 cv=8 激活水位");
    const uint64_t u64BeforeMembership = raftAppliedIndexForTest(engine);
    std::string strAdmissionError;
    check(!engine.changeMembership({"node-1", "node-2"}, {"node-3"}, strAdmissionError).has_value() &&
              strAdmissionError == "cluster_version_too_old",
          "能力刷新：激活后仍拒绝准入能力未知的新 learner");
    backend.m_u64Version.store(7);
    strAdmissionError.clear();
    check(!engine.changeMembership({"node-1", "node-2"}, {}, strAdmissionError).has_value() &&
              strAdmissionError == "cluster_version_too_old" &&
              raftAppliedIndexForTest(engine) == u64BeforeMembership,
          "能力刷新：激活后拒绝目标集合中的明确旧版本，且不追加日志");
    const std::string strCommand = R"({"op":"purge_object","object_id":"missing-capability-test","cv":3})";
    backend.m_u64Version.store(1);
    setPeerCommandVersionForTest(engine, "node-2", 0);
    const uint64_t u64Before = raftAppliedIndexForTest(engine);
    const auto optOld = commitForTest(engine, strCommand);
    check(optOld.has_value() && sp::parseJsonStrict(*optOld, "old peer").value("code", "") ==
              "cluster_version_too_old" && raftAppliedIndexForTest(engine) == u64Before,
          "能力刷新：真实旧版本仍拒绝且不写日志");
    server.stop();
    setPeerCommandVersionForTest(engine, "node-2", 0);
    const auto optOffline = commitForTest(engine, strCommand);
    check(optOffline.has_value() && sp::parseJsonStrict(*optOffline, "offline peer").value("code", "") ==
              "cluster_version_too_old" && raftAppliedIndexForTest(engine) == u64Before,
          "能力刷新：真实不可达成员不计支持票");

    AppendEntriesArgs args;
    args.m_u64Term = engine.onCurrentTerm() + 1;
    args.m_strLeaderId = "node-2";
    (void)engine.onAppendEntries(args);
    check(!raftIsLeaderForTest(engine), "能力刷新：高任期心跳触发退位");
    uint64_t u64Index = 0;
    std::string strResult, strLeader;
    check(!engine.onPropose(strCommand, u64Index, strResult, strLeader) &&
              strResult.empty() && strLeader == "node-2",
          "能力刷新：已退位节点返回领导变化，不伪报版本业务拒绝");
    engine.stop();
}


void testAtomicUploadPartVersionGate(const fs::path &pathRoot) {
    using namespace sp::engine;
    sp::Config config = makeEngineConfig(pathRoot / "atomic-part-cv");
    config.m_strNodeId = "node-1";
    config.m_vClusterNodes = {"node-1", "node-2", "node-3"};
    DistributedEngine engine(config, manualMetricsComponentsForTest());
    ChunkRecord chunk;
    chunk.m_strChunkId = chunk.m_strSha256 = sp::sha256Hex("versioned-part");
    const std::string strCommand = cmd::encodePutChunk(chunk, "", -1, "project", "upload", 0);
    check(cmd::minimumCommandVersionForOp(cmd::kPutUploadPartV2) == 8 &&
              cmd::minimumCommandVersionForOp(cmd::kPutUploadPart) == 1 &&
              cmd::minimumCommandVersionForOp(cmd::kPutChunk) == 1,
          "原子分片版本：新 op 固定 cv=8，历史 op 仍为 cv=1");
    setPeerCommandVersionForTest(engine, "node-2", 8);
    setPeerCommandVersionForTest(engine, "node-3", 7);
    const auto optRejected = commitForTest(engine, strCommand);
    check(optRejected.has_value() && sp::parseJsonStrict(*optRejected, "atomic gate").value("code", "") ==
              "cluster_version_too_old", "原子分片版本：多数派支持仍不够，旧成员必须升级");
    setPeerCommandVersionForTest(engine, "node-3", 8);
    check(!commitForTest(engine, strCommand).has_value(), "原子分片版本：全体支持后通过门控（无 Raft）");
}


void testAtomicUploadPartActivatedGate(const fs::path &pathRoot) {
    using namespace sp::engine;
    const fs::path pathCase = pathRoot / "atomic-part-activated-cv";
    fs::remove_all(pathCase);
    sp::Config config = makeEngineConfig(pathCase);
    config.m_strNodeId = "node-1";
    config.m_vClusterNodes = {"node-1"};
    {
        RaftLog log(config, "node-1");
        log.open();
        check(log.seedConfState({"node-1", "node-2", "node-3"}),
              "原子分片激活：预置三投票成员");
        log.close();
    }
    {
        DistributedEngine engine(config, manualMetricsComponentsForTest());
        check(engine.start(), "原子分片激活：启动");
        stopEngineBackgroundForTest(engine);
        setPeerCommandVersionForTest(engine, "node-2", 8);
        check(!commandVersionAcceptedByPeersForTest(engine, 8),
              "原子分片激活：首次激活不能忽略未知成员");
        setPeerCommandVersionForTest(engine, "node-3", 7);
        check(!commandVersionAcceptedByPeersForTest(engine, 8),
              "原子分片激活：首次激活不能忽略旧成员");
        setPeerCommandVersionForTest(engine, "node-3", 8);
        check(commandVersionAcceptedByPeersForTest(engine, 8),
              "原子分片激活：全体支持后允许首次写");
        (void)applyCommandForTest(engine,
            R"({"op":"purge_object","object_id":"activation-marker","cv":8})");
        check(metaStateForTest(engine)->maxCommandVersion() == 8,
              "原子分片激活：已应用水位持久化为 8");
        setPeerCommandVersionForTest(engine, "node-3", 0);
        check(commandVersionAcceptedByPeersForTest(engine, 8),
              "原子分片激活：已激活协议允许不可达成员，保留多数派上传");
        check(!commandVersionAcceptedByPeersForTest(engine, 6) &&
                  !commandVersionAcceptedByPeersForTest(engine, 7),
              "原子分片激活：不得放宽 cv=6/7 的既有全成员门控");
        check(!commandVersionAcceptedByPeersForTest(engine, 9),
              "原子分片激活：水位 8 不能放行未来协议");
        setPeerCommandVersionForTest(engine, "node-3", 7);
        check(!commandVersionAcceptedByPeersForTest(engine, 8),
              "原子分片激活：明确低版本仍须拒绝");
        setPeerCommandVersionForTest(engine, "node-3", 0);
        setCommandVersionReportForTest(engine, 7);
        check(!commandVersionAcceptedByPeersForTest(engine, 8),
              "原子分片激活：本节点低版本不可依赖水位放行");
        engine.stop();
    }
    {
        DistributedEngine engine(config, manualMetricsComponentsForTest());
        check(engine.start(), "原子分片激活：重启");
        stopEngineBackgroundForTest(engine);
        check(metaStateForTest(engine)->maxCommandVersion() == 8 &&
                  commandVersionAcceptedByPeersForTest(engine, 8),
              "原子分片激活：重启后保留激活证明，未知能力不能退回首次门控");
        engine.stop();
    }
}

// cv39：选项目存在性复核在换主后的可用性豁免。与 cv8 同一安全形状：
// 首次 cv39 仍要求全部已提交 voter+learner 明确 >=39；只有持久化水位 >=39（证明该
// 协议已在完整旧成员集上激活）才允许「未上报」成员计票。显式低版本、本节点低版本、
// 其它 cv 与新协议仍按原门控拒绝。判别性：去掉 bSelectV2Attested 分支 → 激活后
// 不可达成员断言失败；把豁免扩到任意 cv → cv38/cv40 断言失败。
void testSelectV2ActivatedGate(const fs::path &pathRoot) {
    using namespace sp::engine;
    const fs::path pathCase = pathRoot / "select-v2-activated-cv";
    fs::remove_all(pathCase);
    sp::Config config = makeEngineConfig(pathCase);
    config.m_strNodeId = "node-1";
    config.m_vClusterNodes = {"node-1"};
    {
        RaftLog log(config, "node-1");
        log.open();
        check(log.seedConfState({"node-1", "node-2", "node-3"}),
              "cv39 激活：预置三投票成员");
        log.close();
    }
    {
        DistributedEngine engine(config, manualMetricsComponentsForTest());
        check(engine.start(), "cv39 激活：启动");
        stopEngineBackgroundForTest(engine);
        check(metaStateForTest(engine)->maxCommandVersion() <
                  cmd::kSelectWebProjectV2CommandVersion,
              "cv39 激活：首次提交前水位低于 39");
        setPeerCommandVersionForTest(engine, "node-2",
                                     cmd::kSelectWebProjectV2CommandVersion);
        // 首次：未知成员不能跳过。
        setPeerCommandVersionForTest(engine, "node-3", 0);
        check(!commandVersionAcceptedByPeersForTest(
                  engine, cmd::kSelectWebProjectV2CommandVersion),
              "cv39 激活：首次提交不能忽略未知成员");
        // 首次：显式低版本成员不能跳过。
        setPeerCommandVersionForTest(engine, "node-3",
                                     cmd::kAnnotationRebindPreviewCommandVersion);
        check(!commandVersionAcceptedByPeersForTest(
                  engine, cmd::kSelectWebProjectV2CommandVersion),
              "cv39 激活：首次提交不能忽略显式旧成员");
        // 首次：全体明确支持后允许。
        setPeerCommandVersionForTest(engine, "node-3",
                                     cmd::kSelectWebProjectV2CommandVersion);
        check(commandVersionAcceptedByPeersForTest(
                  engine, cmd::kSelectWebProjectV2CommandVersion),
              "cv39 激活：首次提交在全员明确支持后通过");
        // 用真实 apply 持久化水位（生产由 select_web_project_v2 写入；这里只需 cv39 边界）。
        (void)applyCommandForTest(
            engine,
            R"({"op":"purge_object","object_id":"select-v2-activation","cv":39})");
        check(metaStateForTest(engine)->maxCommandVersion() ==
                  cmd::kSelectWebProjectV2CommandVersion,
              "cv39 激活：已应用水位持久化为 39");
        // 激活后：不可达/未上报成员可依赖水位。
        setPeerCommandVersionForTest(engine, "node-3", 0);
        check(commandVersionAcceptedByPeersForTest(
                  engine, cmd::kSelectWebProjectV2CommandVersion),
              "cv39 已激活：允许不可达成员（换主后不再因旧 Leader 失联拒绝）");
        // 激活后：显式旧版本仍拒绝。
        setPeerCommandVersionForTest(engine, "node-3",
                                     cmd::kAnnotationRebindPreviewCommandVersion);
        check(!commandVersionAcceptedByPeersForTest(
                  engine, cmd::kSelectWebProjectV2CommandVersion),
              "cv39 已激活：显式低版本成员仍拒绝");
        // 激活后：不放宽其它版本。
        setPeerCommandVersionForTest(engine, "node-3", 0);
        check(!commandVersionAcceptedByPeersForTest(
                  engine, cmd::kAnnotationRebindPreviewCommandVersion),
              "cv39 已激活：不放宽 cv38");
        check(!commandVersionAcceptedByPeersForTest(
                  engine, cmd::kTrainingFreezeUniqueSourceCommandVersion),
              "cv39 已激活：不放宽 cv40");
        // 激活后：本节点自报低版本不能依赖水位。
        setCommandVersionReportForTest(engine,
                                       cmd::kAnnotationRebindPreviewCommandVersion);
        check(!commandVersionAcceptedByPeersForTest(
                  engine, cmd::kSelectWebProjectV2CommandVersion),
              "cv39 已激活：本节点低版本不能依赖水位放行");
        setCommandVersionReportForTest(engine, 0);
        engine.stop();
    }
    {
        DistributedEngine engine(config, manualMetricsComponentsForTest());
        check(engine.start(), "cv39 激活：重启");
        stopEngineBackgroundForTest(engine);
        check(metaStateForTest(engine)->maxCommandVersion() ==
                      cmd::kSelectWebProjectV2CommandVersion &&
                  commandVersionAcceptedByPeersForTest(
                      engine, cmd::kSelectWebProjectV2CommandVersion),
              "cv39 激活：重启后水位证明保留，未知能力仍可放行");
        engine.stop();
    }
}

// 确定性验证提交等待不能把已激活的所有分片串行化；首次激活/旧协议仍需排他。
void testActivatedAtomicPartConcurrentSubmission(const fs::path &pathRoot) {
    using namespace sp::engine;
    struct Case {
        const char *m_szName;
        bool m_bActivated;
        bool m_bForwardSecond;
        uint64_t m_u64SecondVersion;
        bool m_bConcurrent;
    };
    for (const Case &testCase : {
             Case{"local-local", true, false, 8, true},
             Case{"local-forward", true, true, 8, true},
             Case{"legacy-exclusive", true, false, 7, false},
             Case{"first-activation", false, false, 8, false}}) {
        const fs::path pathCase = pathRoot / (std::string("atomic-concurrent-") + testCase.m_szName);
        fs::remove_all(pathCase);
        sp::Config config = makeEngineConfig(pathCase);
        config.m_strNodeId = "node-1";
        config.m_vClusterNodes = {"node-1"};
        DistributedEngine engine(config, manualMetricsComponentsForTest());
        check(engine.start(), std::string("原子分片并发：启动 ") + testCase.m_szName);
        waitEngineLeader(engine, "原子分片并发");
        stopEngineBackgroundForTest(engine);
        check(metaStateForTest(engine)->maxCommandVersion() < 8,
              "原子分片并发：每次运行从未激活水位开始");
        if (testCase.m_bActivated) {
            (void)commitForTest(engine, R"({"op":"purge_object","object_id":"activation","cv":8})");
            check(metaStateForTest(engine)->maxCommandVersion() == 8,
                  "原子分片并发：准备已激活水位");
        }
        ChunkRecord chunk;
        chunk.m_strChunkId = chunk.m_strSha256 = sp::sha256Hex("atomic-concurrency");
        const std::string strAtomic = cmd::encodePutChunk(chunk, "", -1, "project", "upload", 0);
        const std::string strSecond = testCase.m_u64SecondVersion == 8 ? strAtomic :
            R"({"op":"purge_object","object_id":"legacy-exclusive","cv":7})";
        std::mutex mtx;
        std::condition_variable cv;
        int nEntered = 0;
        bool bRelease = false;
        setBeforeVersionedProposeHookForTest(engine, [&] {
            std::unique_lock<std::mutex> lock(mtx);
            ++nEntered;
            cv.notify_all();
            cv.wait(lock, [&] { return bRelease; });
        });
        bool bFirstSubmitted = false, bSecondSubmitted = false;
        std::thread first([&] { bFirstSubmitted = commitForTest(engine, testCase.m_u64SecondVersion == 7 ? strSecond : strAtomic).has_value(); });
        {
            std::unique_lock<std::mutex> lock(mtx);
            check(cv.wait_for(lock, std::chrono::seconds(2), [&] { return nEntered >= 1; }),
                  "原子分片并发：首请求到达提交边界");
        }
        std::thread second([&] {
            if (testCase.m_bForwardSecond) {
                uint64_t u64Index = 0;
                std::string strResult, strLeader;
                bSecondSubmitted = engine.onPropose(strSecond, u64Index, strResult, strLeader);
            } else {
                bSecondSubmitted = commitForTest(engine, strSecond).has_value();
            }
        });
        bool bConcurrent = false;
        {
            std::unique_lock<std::mutex> lock(mtx);
            bConcurrent = cv.wait_for(lock, testCase.m_bConcurrent ? std::chrono::milliseconds(1500) :
                std::chrono::milliseconds(150), [&] { return nEntered == 2; });
            bRelease = true;
            cv.notify_all();
        }
        first.join();
        second.join();
        setBeforeVersionedProposeHookForTest(engine, {});
        check(bConcurrent == testCase.m_bConcurrent,
              std::string("原子分片并发：并发/排他边界 ") + testCase.m_szName);
        check(bFirstSubmitted && bSecondSubmitted && nEntered == 2,
              std::string("原子分片并发：请求最终完成且无遗漏 ") + testCase.m_szName);
        check(metaStateForTest(engine)->maxCommandVersion() == 8,
              "原子分片并发：激活水位不回退");
        engine.stop();
    }
}

void testAuthorizationPreservesAtomicPartCommandVersion(const fs::path &pathRoot) {
    using namespace sp::engine;
    const fs::path pathCase = pathRoot / "atomic-part-auth-cv";
    fs::remove_all(pathCase);
    sp::Config config = makeEngineConfig(pathCase);
    config.m_strNodeId = "node-1";
    config.m_vClusterNodes = {"node-1"};
    DistributedEngine engine(config, manualMetricsComponentsForTest());
    check(engine.start(), "原子分片授权版本：引擎启动");
    waitEngineLeader(engine, "原子分片授权版本");
    stopEngineBackgroundForTest(engine);
    check(metaStateForTest(engine)->putGeneric(MetaState::cfMeta(), "feature/project_permissions_v1",
                                                R"({"enabled":true})"),
          "原子分片授权版本：启用权限信封");
    setCommandVersionReportForTest(engine, 7);
    RequestAuthorization authorization;
    authorization.m_pEngine = &engine;
    authorization.m_strProject = "project";
    RequestAuthorizationScope scope(authorization);
    ChunkRecord chunk;
    chunk.m_strChunkId = chunk.m_strSha256 = sp::sha256Hex("authorized-part");
    const auto optResult = commitForTest(engine,
        cmd::encodePutChunk(chunk, "", -1, "project", "upload", 0));
    check(optResult.has_value() && sp::parseJsonStrict(*optResult, "atomic auth gate").value("code", "") ==
              "cluster_version_too_old",
          "原子分片授权版本：权限信封不得把 cv=8 降为 7 绕过提交门控");
    engine.stop();
}

// ============================================================================
// P2：共享提交预检（submissionPreflight）+ predecessor_conf_in_flight。
//
// 生产判据（src/engine/engine_adminqueue.cpp:395-416，已冻结）：仅当命令版本**恰为 13**
// 且存在 Raft 时取一次 RaftNode::lineageAppendContext()；Leader 且 pending != 0 时立即返回
// predecessor_conf_in_flight，其后才对同一版本走既有版本门控（kCurrentCommandVersion=11
// => cluster_version_too_old）。cv 为 12 或其它值不读快照，一律只走版本门控。
//
// 现场只用公开接口构造、不含任何写缝：单投票 node-1（播种 conf index 0、未激活 cv>=8）经
// changeMembership({"node-1","node-2"}, {}) 追加一条 node-2 为新增 voter 的配置条目；阈值 0
// （从未变更的边界）允许立即升票，而两投票成员的 active 配置要求两者确认，故 node-2 不可达
// 时该条目必然在途（raftnode.cpp:821-865）。pending 的唯一只读来源是 lineageAppendContext()，
// 经本文件内的 friend + 只读访问器 lineageAppendContextForTest 取得（onMembershipConf 读的是
// 已持久化 committed 配置，不能证明 pending）。
// ============================================================================

namespace sp {
namespace engine {
// 只读：与 include/engine/distributed_engine.h 中的 friend 声明配对，返回真实
// m_raft->lineageAppendContext()（一次 m_mtxRaft 快照；不 append、不改任何字段）。
RaftNode::LineageAppendContext lineageAppendContextForTest(const DistributedEngine &engine) {
    if (engine.m_raft == nullptr) return RaftNode::LineageAppendContext{};
    return engine.m_raft->lineageAppendContext();
}
}  // namespace engine
}  // namespace sp

namespace {
constexpr uint64_t kP2SyntheticCv = 13;

// 提交结果业务码（nullopt/非对象 => 空串）。判定用完整错误对象，不只比 code。
std::string p2ErrorCode(const std::optional<std::string> &optResult) {
    if (!optResult.has_value()) return std::string();
    try {
        const sp::Json js = sp::parseJsonStrict(*optResult, "p2 result");
        return js.is_object() ? js.value("code", std::string()) : std::string();
    } catch (const std::exception &) {
        return std::string();
    }
}

// 计数器当前值：从 Prometheus 文本渲染中取 "<name> <value>" 行（无标签计数器）。
// 找不到行返回 0；值非数值返回 -1（由调用方断言失败）。
int64_t p2CounterValue(const std::string &strName) {
    const std::string strRendered = sp::Metrics::instance().render();
    const std::string strNeedle = strName + " ";
    size_t nAt = std::string::npos;
    if (strRendered.rfind(strNeedle, 0) == 0) {
        nAt = 0;  // 首行
    } else {
        const size_t nFound = strRendered.find("\n" + strNeedle);
        if (nFound != std::string::npos) nAt = nFound + 1;
    }
    if (nAt == std::string::npos) return 0;
    const size_t nValueAt = nAt + strNeedle.size();
    const size_t nEnd = strRendered.find('\n', nValueAt);
    try {
        return std::stoll(strRendered.substr(nValueAt, nEnd == std::string::npos ? nEnd
                                                                                : nEnd - nValueAt));
    } catch (const std::exception &) {
        return -1;  // 渲染出非数值：由调用方断言失败
    }
}
}  // namespace

// 单用例：稳定 cv13/cv12 错误 + 真在途 cv13 的 predecessor + 拒绝前不追加。
void testPredecessorConfGatePendingAndVersionOrder(const fs::path &pathRoot) {
    using namespace sp::engine;
    if (!nodeRpcAvailable()) return;  // 多节点成员变更需要节点 RPC；如实跳过。
    check(cmd::kCurrentCommandVersion >= 16 && cmd::kLineageCommandVersion == 11,
          "P2：当前 cv 不低于 16，血缘 cv 仍为 11；休眠选择器 13 未启用");
    fs::remove_all(pathRoot / "p2-predecessor");
    sp::Config config = makeEngineConfig(pathRoot / "p2-predecessor");
    config.m_strNodeId = "node-1";
    config.m_vClusterNodes = {"node-1"};  // 只播种单投票；node-2 由 changeMembership 引入。
    config.m_nNodeRpcPort = pickFreeLoopbackPort();
    config.m_vNodeEndpoints = {
        {"node-1", "127.0.0.1:" + std::to_string(config.m_nNodeRpcPort)},
        {"node-2", "127.0.0.1:" + std::to_string(pickFreeLoopbackPort())}};  // 无进程监听=不可达。
    DistributedEngine engine(config, manualMetricsComponentsForTest());
    const bool bStarted = engine.start();
    check(bStarted, "P2：引擎启动");
    if (!bStarted) return;  // 启动失败时不得继续驱动未初始化的 Raft。
    waitAdminQueueLeaderForTest(engine, "P2 在途配置");
    check(raftIsLeaderForTest(engine), "P2：选举完成后本节点为 Leader");
    stopEngineBackgroundForTest(engine);  // 停后台，保留 Raft 与 RPC。

    // 正基线：cv1 良性命令真实走 Raft，证明 append 指标会增长（否则下面的"不增长"无意义）。
    // 提交成功时返回状态机对该命令的确定性结果（purge_object 的成功信封不含 ok=false）。
    const int64_t i64Base = p2CounterValue("sp_raft_propose_append_batches_total");
    check(i64Base >= 0, "P2：append 批次计数器可读（正基线前置）");
    const auto optBaseline = commitForTest(
        engine, sp::dumpJson({{"op", "purge_object"}, {"object_id", "p2-baseline"}, {"cv", 1ULL}}));
    check(optBaseline.has_value() && p2ErrorCode(optBaseline).empty(),
          "P2：cv1 基线命令返回成功信封（非业务失败）");
    check(p2CounterValue("sp_raft_propose_append_batches_total") > i64Base,
          "P2：cv1 基线使 sp_raft_propose_append_batches_total 增长（指标真在观测）");

    const sp::Json jsCv13 = {{"op", "purge_object"}, {"object_id", "p2-cv13"}, {"cv", kP2SyntheticCv}};
    const sp::Json jsCv12 = {{"op", "purge_object"}, {"object_id", "p2-cv12"}, {"cv", 12ULL}};
    const RaftNode::LineageAppendContext ctxStableBefore = lineageAppendContextForTest(engine);
    check(ctxStableBefore.m_u64ConfPendingIndex == 0, "P2：稳定期无在途配置（前置）");

    // 稳定期：cv13 与 cv12 都只得到版本拒绝；cv13 走过版本门控即证明"先稳定后版本"顺序，
    // 且两者都在 append 前被拒（指标不增）。
    const int64_t i64BeforeStable = p2CounterValue("sp_raft_propose_append_batches_total");
    // 这里模拟只广播到 cv11 的旧节点；P2 合成命令不应进入已支持更高版本的节点 apply。
    setCommandVersionReportForTest(engine, cmd::kLineageCommandVersion);
    const auto optStable13 = commitForTest(engine, sp::dumpJson(jsCv13));
    const auto optStable12 = commitForTest(engine, sp::dumpJson(jsCv12));
    setCommandVersionReportForTest(engine, 0);
    check(p2ErrorCode(optStable13) == "cluster_version_too_old",
          "P2 稳定期：cv13 走版本门控 => cluster_version_too_old");
    check(p2ErrorCode(optStable12) == "cluster_version_too_old",
          "P2 稳定期：cv12 一律 cluster_version_too_old（预留版本不得启用）");
    check(p2CounterValue("sp_raft_propose_append_batches_total") == i64BeforeStable,
          "P2 稳定期：两种拒绝都不追加（append 批次数不变）");
    check(optStable13.has_value() &&
              classifyAdminQueueGateRetry(*optStable13) == AdminQueueGateRetry::kVersionGate,
          "P2 稳定期：真实拒绝被分类为 kVersionGate");

    // 稳定期数值栅栏（显式 cv16）：已提交成员自报只支持到上一版最高 cv16 时，cv17..22
    // 的类型化命令必须在版本门控被拒成精确的 cluster_version_too_old，而不是进入 apply
    // 做业务校验。真实混跑 HTTP 入口会先跑业务校验（cv18/20/21/22 还依赖既有任务修订、
    // 归属记录与执行单），因此这里向提交入口投喂反序列化后的最小正文，证明拒绝来自数值
    // 栅栏、先于业务校验且发生在 append 之前。直接提交与转发入口都覆盖。
    const int64_t i64BeforeCv16Fence = p2CounterValue("sp_raft_propose_append_batches_total");
    setCommandVersionReportForTest(engine, 16);
    const std::vector<std::pair<std::string, std::string>> vCv16Fenced = {
        {cmd::kCollectionTaskV1,
         sp::dumpJson({{"op", cmd::kCollectionTaskV1},
                       {"cv", cmd::kCollectionTaskCommandVersion}})},
        {cmd::kCollectionTaskV2,
         sp::dumpJson({{"op", cmd::kCollectionTaskV2},
                       {"cv", cmd::kCollectionTaskV2CommandVersion}})},
        {cmd::kCollectionTaskPlanV1,
         sp::dumpJson({{"op", cmd::kCollectionTaskPlanV1},
                       {"cv", cmd::kCollectionTaskPlanCommandVersion}})},
        {cmd::kCollectionTaskAttributionV1,
         sp::dumpJson({{"op", cmd::kCollectionTaskAttributionV1},
                       {"cv", cmd::kCollectionTaskAttributionCommandVersion}})},
        {cmd::kCollectionTaskAttributionV2,
         sp::dumpJson({{"op", cmd::kCollectionTaskAttributionV2},
                       {"cv", cmd::kCollectionTaskAttributionV2CommandVersion}})},
        {cmd::kCollectionTaskOrderReportV1,
         sp::dumpJson({{"op", cmd::kCollectionTaskOrderReportV1},
                       {"cv", cmd::kCollectionTaskOrderReportCommandVersion}})},
        {cmd::kCollectionTaskCompletionV1,
         sp::dumpJson({{"op", cmd::kCollectionTaskCompletionV1},
                       {"cv", cmd::kCollectionTaskCompletionCommandVersion}})}};
    uint64_t u64FenceIndex = 0;
    std::string strFenceResult, strFenceLeader;
    for (const auto &[strOp, strFenceCommand] : vCv16Fenced) {
        const auto optFenced = commitForTest(engine, strFenceCommand);
        check(p2ErrorCode(optFenced) == "cluster_version_too_old",
              "P2 稳定期 cv16 栅栏：" + strOp + " 先得精确 cluster_version_too_old");
        check(optFenced.has_value() &&
                  classifyAdminQueueGateRetry(*optFenced) == AdminQueueGateRetry::kVersionGate,
              "P2 稳定期 cv16 栅栏：" + strOp + " 拒绝分类为 kVersionGate");
        check(!engine.onPropose(strFenceCommand, u64FenceIndex, strFenceResult, strFenceLeader) &&
                  u64FenceIndex == 0 &&
                  p2ErrorCode(std::optional<std::string>{strFenceResult}) ==
                      "cluster_version_too_old",
              "P2 稳定期 cv16 栅栏：转发的 " + strOp + " 同样先被版本门控拒绝");
    }
    setCommandVersionReportForTest(engine, 0);
    check(p2CounterValue("sp_raft_propose_append_batches_total") == i64BeforeCv16Fence,
          "P2 稳定期 cv16 栅栏：cv17..23 的版本拒绝都不追加（append 批次数不变）");

    // cv27：OpenAI 配置写入的稳定期版本栅栏。旧成员自报 26 时，直接提交与转发入口都必须
    // 在 append 之前得到精确的 cluster_version_too_old。
    const std::string strAiConfig = sp::dumpJson(
        {{"op", cmd::kAiConfigSetV1}, {"cv", cmd::kAiOpenAiCommandVersion}});
    const int64_t i64BeforeAiStable = p2CounterValue("sp_raft_propose_append_batches_total");
    setCommandVersionReportForTest(engine, cmd::kStateConsistencyCommandVersion);
    check(p2ErrorCode(commitForTest(engine, strAiConfig)) == "cluster_version_too_old",
          "P2 稳定期 cv27：旧成员 26 使配置写入在 append 前版本拒绝");
    uint64_t u64AiIndex = 0;
    std::string strAiResult, strAiLeader;
    check(!engine.onPropose(strAiConfig, u64AiIndex, strAiResult, strAiLeader) &&
              u64AiIndex == 0 &&
              p2ErrorCode(std::optional<std::string>{strAiResult}) ==
                  "cluster_version_too_old",
          "P2 稳定期 cv27：转发入口同样先被版本栅栏拒绝");
    setCommandVersionReportForTest(engine, 0);
    check(p2CounterValue("sp_raft_propose_append_batches_total") == i64BeforeAiStable,
          "P2 稳定期 cv27：版本拒绝不追加（append 批次数不变）");

    // 真在途配置：公开 changeMembership 追加 node-2 为新增 voter（node-2 不可达 => pending）。
    std::string strError;
    const std::optional<uint64_t> optConfIndex = engine.changeMembership({"node-1", "node-2"}, {}, strError);
    check(optConfIndex.has_value() && *optConfIndex > 0, "P2：changeMembership 返回配置索引：" + strError);
    if (!optConfIndex.has_value()) { engine.stop(); return; }
    const RaftNode::LineageAppendContext ctxPending = lineageAppendContextForTest(engine);
    check(ctxPending.m_bIsLeader && ctxPending.m_u64ConfPendingIndex == *optConfIndex,
          "P2 在途：leader 观察 pending == 返回的配置索引（未提交）");
    check(ctxPending.m_bHaveActiveConf && ctxPending.m_u64ActiveConfIndex == *optConfIndex,
          "P2 在途：active 配置索引 == 返回的配置索引（新配置已生效未提交）");
    check(ctxPending.m_confCommitted.m_u64CommittedIndex == 0 &&
              ctxPending.m_confCommitted.m_vVoters == std::vector<std::string>{"node-1"},
          "P2 在途：已提交配置仍是播种单投票 node-1");

    // 在途期：cv13 命中前置判据 => predecessor_conf_in_flight（bool 入口同口径）。
    const int64_t i64BeforeInFlight = p2CounterValue("sp_raft_propose_append_batches_total");
    const auto optPending13 = commitForTest(engine, sp::dumpJson(jsCv13));
    check(p2ErrorCode(optPending13) == "predecessor_conf_in_flight",
          "P2 在途：cv13 得 predecessor_conf_in_flight（在途判据先于版本）");
    check(optPending13.has_value() &&
              classifyAdminQueueGateRetry(*optPending13) ==
                  AdminQueueGateRetry::kPredecessorConfInFlight,
          "P2 在途：真实拒绝被分类为 kPredecessorConfInFlight");
    // 直接 onPropose（转发 backend）：总是调用；以 p2ErrorCode 包装结果串，避免空串解析抛异常。
    uint64_t u64Index = 0;
    std::string strResult, strLeader;
    const bool bProposed = engine.onPropose(sp::dumpJson(jsCv13), u64Index, strResult, strLeader);
    check(!bProposed && u64Index == 0 &&
              p2ErrorCode(std::optional<std::string>{strResult}) == "predecessor_conf_in_flight",
          "P2 在途：直接 onPropose 同一 predecessor 错误且输出索引保持 0");
    const std::string strCollection = sp::dumpJson(
        {{"op", cmd::kCollectionTaskV1}, {"cv", cmd::kCollectionTaskCommandVersion}});
    check(p2ErrorCode(commitForTest(engine, strCollection)) == "predecessor_conf_in_flight",
          "成员配置在途时，采集任务写入在进入 Raft 前被拒绝");
    check(!engine.onPropose(strCollection, u64Index, strResult, strLeader) && u64Index == 0 &&
              p2ErrorCode(std::optional<std::string>{strResult}) == "predecessor_conf_in_flight",
          "采集任务转发写入也受在途成员配置门控");
    const std::string strCollectionV2 = sp::dumpJson(
        {{"op", cmd::kCollectionTaskV2}, {"cv", cmd::kCollectionTaskV2CommandVersion}});
    check(p2ErrorCode(commitForTest(engine, strCollectionV2)) == "predecessor_conf_in_flight",
          "成员配置在途时，采集任务修订写入在进入 Raft 前被拒绝");
    check(!engine.onPropose(strCollectionV2, u64Index, strResult, strLeader) && u64Index == 0 &&
              p2ErrorCode(std::optional<std::string>{strResult}) == "predecessor_conf_in_flight",
          "采集任务修订转发写入也受在途成员配置门控");
    const std::string strCollectionPlan = sp::dumpJson(
        {{"op", cmd::kCollectionTaskPlanV1},
         {"cv", cmd::kCollectionTaskPlanCommandVersion}});
    check(p2ErrorCode(commitForTest(engine, strCollectionPlan)) ==
              "predecessor_conf_in_flight",
          "成员配置在途时，采集任务计划来源/反馈写入在进入 Raft 前被拒绝");
    check(!engine.onPropose(strCollectionPlan, u64Index, strResult, strLeader) &&
              u64Index == 0 &&
              p2ErrorCode(std::optional<std::string>{strResult}) ==
                  "predecessor_conf_in_flight",
          "采集任务计划来源/反馈转发写入也受在途成员配置门控");
    const std::string strCollectionAttribution = sp::dumpJson(
        {{"op", cmd::kCollectionTaskAttributionV1},
         {"cv", cmd::kCollectionTaskAttributionCommandVersion}});
    check(p2ErrorCode(commitForTest(engine, strCollectionAttribution)) ==
              "predecessor_conf_in_flight",
          "成员配置在途时，采集任务归属差异写入在进入 Raft 前被拒绝");
    check(!engine.onPropose(strCollectionAttribution, u64Index, strResult, strLeader) &&
              u64Index == 0 &&
              p2ErrorCode(std::optional<std::string>{strResult}) ==
                  "predecessor_conf_in_flight",
          "采集任务归属差异转发写入也受在途成员配置门控");
    const std::string strCollectionAttributionV2 = sp::dumpJson(
        {{"op", cmd::kCollectionTaskAttributionV2},
         {"cv", cmd::kCollectionTaskAttributionV2CommandVersion}});
    check(p2ErrorCode(commitForTest(engine, strCollectionAttributionV2)) ==
              "predecessor_conf_in_flight",
          "成员配置在途时，采集任务归属纠正写入在进入 Raft 前被拒绝");
    check(!engine.onPropose(strCollectionAttributionV2, u64Index, strResult, strLeader) &&
              u64Index == 0 &&
              p2ErrorCode(std::optional<std::string>{strResult}) ==
                  "predecessor_conf_in_flight",
          "采集任务归属纠正转发写入也受在途成员配置门控");
    const std::string strCollectionOrderReport = sp::dumpJson(
        {{"op", cmd::kCollectionTaskOrderReportV1},
         {"cv", cmd::kCollectionTaskOrderReportCommandVersion}});
    check(p2ErrorCode(commitForTest(engine, strCollectionOrderReport)) ==
              "predecessor_conf_in_flight",
          "成员配置在途时，采集执行单人工报告写入在进入 Raft 前被拒绝");
    check(!engine.onPropose(strCollectionOrderReport, u64Index, strResult, strLeader) &&
              u64Index == 0 &&
              p2ErrorCode(std::optional<std::string>{strResult}) ==
                  "predecessor_conf_in_flight",
          "采集执行单人工报告转发写入也受在途成员配置门控");
    const std::string strCollectionCompletion = sp::dumpJson(
        {{"op", cmd::kCollectionTaskCompletionV1},
         {"cv", cmd::kCollectionTaskCompletionCommandVersion}});
    check(p2ErrorCode(commitForTest(engine, strCollectionCompletion)) ==
              "predecessor_conf_in_flight",
          "成员配置在途时，采集完成生命周期写入在进入 Raft 前被拒绝");
    check(!engine.onPropose(strCollectionCompletion, u64Index, strResult, strLeader) &&
              u64Index == 0 &&
              p2ErrorCode(std::optional<std::string>{strResult}) ==
                  "predecessor_conf_in_flight",
          "采集完成生命周期转发写入也受在途成员配置门控");
    check(p2ErrorCode(commitForTest(engine, strAiConfig)) == "predecessor_conf_in_flight",
          "P2 在途：cv27 配置写入在版本门控前得到 predecessor_conf_in_flight");
    check(!engine.onPropose(strAiConfig, u64Index, strResult, strLeader) && u64Index == 0 &&
              p2ErrorCode(std::optional<std::string>{strResult}) ==
                  "predecessor_conf_in_flight",
          "P2 在途：cv27 转发入口同样被锁定追加守卫拒绝");
    // cv39/40 与 cv38 同样要求在途成员配置门控：提交预检与追加锁内守卫都必须命中。
    const std::string strSelectV2 = cmd::encodeSelectWebProjectV2("d-inflight", "p-inflight");
    check(p2ErrorCode(commitForTest(engine, strSelectV2)) == "predecessor_conf_in_flight",
          "P2 在途：cv39 选项目在版本门控前得到 predecessor_conf_in_flight");
    check(!engine.onPropose(strSelectV2, u64Index, strResult, strLeader) && u64Index == 0 &&
              p2ErrorCode(std::optional<std::string>{strResult}) ==
                  "predecessor_conf_in_flight",
          "P2 在途：cv39 选项目转发入口被锁定追加守卫拒绝");
    const std::string strFreeze40 = sp::dumpJson(
        {{"op", "quality_workflow"},
         {"operation", "snapshot-freeze"},
         {"cv", cmd::kTrainingFreezeUniqueSourceCommandVersion},
         {"project_id", "p-inflight"},
         {"input", sp::Json::object()}});
    check(p2ErrorCode(commitForTest(engine, strFreeze40)) == "predecessor_conf_in_flight",
          "P2 在途：cv40 训练冻结在版本门控前得到 predecessor_conf_in_flight");
    check(!engine.onPropose(strFreeze40, u64Index, strResult, strLeader) && u64Index == 0 &&
              p2ErrorCode(std::optional<std::string>{strResult}) ==
                  "predecessor_conf_in_flight",
          "P2 在途：cv40 训练冻结转发入口被锁定追加守卫拒绝");
    check(p2CounterValue("sp_raft_propose_append_batches_total") == i64BeforeInFlight,
          "P2 在途：cv21/cv22/cv27 前置拒绝同样不追加（append 批次数不变）");
    check(lineageAppendContextForTest(engine).m_u64ConfPendingIndex == *optConfIndex,
          "P2 在途：cv21/cv22 拒绝不改写在途配置索引");
    // 在途期 cv11 负控：把本地自报版本降到 10，cv11 只得到既有数值门控的版本拒绝
    // （在途判据永不适用于 cv11）：断言精确的遗留业务码，且分类器仍是 kVersionGate。
    // 随后立即恢复自报版本，不影响后续断言。
    setCommandVersionReportForTest(engine, 10);
    const auto optCv11 = commitForTest(
        engine, sp::dumpJson({{"op", "purge_object"}, {"object_id", "p2-cv11"}, {"cv", 11ULL}}));
    setCommandVersionReportForTest(engine, 0);
    check(p2ErrorCode(optCv11) == "cluster_version_too_old",
          "P2 在途负控：本地自报 10 时 cv11 只走既有数值门控（精确遗留码）");
    check(optCv11.has_value() &&
              classifyAdminQueueGateRetry(*optCv11) == AdminQueueGateRetry::kVersionGate,
          "P2 在途负控：cv11 的拒绝仍是 kVersionGate，不是 predecessor");
    // 在途期 cv12：不读快照、只走版本门控，同样不追加。
    setCommandVersionReportForTest(engine, cmd::kLineageCommandVersion);
    const auto optPending12 = commitForTest(engine, sp::dumpJson(jsCv12));
    setCommandVersionReportForTest(engine, 0);
    check(p2ErrorCode(optPending12) == "cluster_version_too_old",
          "P2 在途：cv12 仍为 cluster_version_too_old（在途判据不影响 12）");
    check(p2CounterValue("sp_raft_propose_append_batches_total") == i64BeforeInFlight,
          "P2 在途：cv13 前置拒绝、cv11/cv12 版本拒绝都不追加（append 批次数不变）");
    check(lineageAppendContextForTest(engine).m_u64ConfPendingIndex == *optConfIndex,
          "P2 在途：拒绝不改写在途配置索引");
    engine.stop();
}

// ---- P4 B1.3：首次激活的证明/水位持久化（仅测试面，不接入运行时）----
//
// 口径：由 MetaState::persistFirstActivationForTest 在**一个 WriteBatch** 内原子写入
// `lineage/activation/v1`（canonical JSON：version=1、entry_index、entry_term、payload 对象）
// 与 `state/max_command_version`（精确 uint64 13）。重放同一请求返回规范化结果且不重写；
// 冲突（不同 index/term/内容/请求）不替换；存储失败时两个键都不变；配对读取失败/畸形即 fail-closed。
// 本用例只用真实 scratch RaftLog 的保留已提交条目派生 context；该 scratch 库的
// commitIndex>=4 而 lastApplied 仍停在 0（未写 apply 检查点），据此模拟“先写证明+水位、
// 后写 apply 检查点”的进程内顺序窗口。不断言真实崩溃，也不声称生产 Raft/apply 已接入。
namespace {

constexpr char kActivationRecordKey[] = "lineage/activation/v1";

// 构造与 RaftNode::proposeMembership 同形的 raft_conf 载荷（本文件自足，不依赖别处 helper）。
std::string cvActivationConfPayload(uint64_t u64ConfIndex,
                                    const std::vector<std::string> &vVoters) {
    sp::Json jsVoters = sp::Json::array();
    for (const std::string &strNode : vVoters) {
        jsVoters.push_back(strNode);
    }
    return sp::dumpJson({{"op", "raft_conf"},
                         {"cv", 4},
                         {"conf", sp::Json{{"conf_index", u64ConfIndex},
                                           {"committed_index", 0},
                                           {"voters", jsVoters},
                                           {"learners", sp::Json::array()}}}});
}

// 在 scratch RaftLog 里建立“保留的前缀 conf@2 + 已提交条目 3 + 已提交目标 4”，
// 并以 historicalApplyContext(4) 派生一个显式已核验的 context（entry 4 / term 1 / conf@2）。
std::optional<sp::engine::RaftLog::HistoricalApplyContext> buildScratchActivationContext(
    const sp::Config &config) {
    sp::engine::RaftLog log(config, "node-1");
    log.open();
    bool bOk = log.seedConfState({"node-1"});
    bOk = bOk && log.append({{1, 1, "a"},
                             {1, 2, cvActivationConfPayload(2, {"node-1", "node-2"})},
                             {1, 3, "c"},
                             {1, 4, "d"}},
                            4);
    std::optional<sp::engine::RaftLog::HistoricalApplyContext> optCtx;
    if (bOk) {
        optCtx = log.historicalApplyContext(4);
    }
    log.close();
    return optCtx;
}

// 读取证明与水位键；任一缺失返回 false（视为“不完整/缺失”）。
bool readActivationPair(sp::engine::MetaState &state, std::string *pstrRecord,
                        uint64_t *pu64Watermark, bool *pbRecordPresent,
                        bool *pbWatermarkPresent) {
    const auto optRecord = state.getGeneric(sp::engine::MetaState::cfMeta(), kActivationRecordKey);
    const auto optWatermark = state.getGeneric(
        sp::engine::MetaState::cfMeta(), sp::engine::keyMaxCommandVersion());
    *pbRecordPresent = optRecord.has_value();
    *pbWatermarkPresent = optWatermark.has_value();
    if (optRecord.has_value()) *pstrRecord = *optRecord;
    if (pbWatermarkPresent && *pbWatermarkPresent) {
        *pu64Watermark = state.maxCommandVersion();
    }
    return optRecord.has_value();
}

}  // namespace

void testFirstActivationProofAndWatermarkPersistence(const fs::path &pathRoot) {
    using namespace sp::engine;
    using ActivationFixtureResult = MetaState::ActivationFixtureResult;
    const fs::path pathNode = pathRoot / "activation-persist";
    fs::remove_all(pathNode);
    sp::Config config = makeEngineConfig(pathNode);
    config.m_strNodeId = "node-1";

    const std::optional<RaftLog::HistoricalApplyContext> optCtx =
        buildScratchActivationContext(config);
    check(optCtx.has_value(), "激活持久化：scratch RaftLog 派生 context 成功");
    if (!optCtx.has_value()) {
        return;  // 前置缺失即停止本用例，避免后续空解引用。
    }
    const RaftLog::HistoricalApplyContext &ctx = *optCtx;
    check(ctx.m_u64EntryIndex == 4 && ctx.m_u64EntryTerm == 1 &&
              ctx.m_predecessorConf.m_u64ConfIndex == 2,
          "激活持久化：context 物理 idx=4/term=1、前置 conf@2");

    // 模拟“先写证明+水位、后写 apply 检查点”的进程内顺序窗口：scratch RaftLog 已提交到 4，
    // 但 lastApplied 仍停在 0（未写检查点）。这不是崩溃声明，只固定该可观察顺序。
    {
        RaftLog logOrdering(config, "node-1");
        logOrdering.open();
        check(logOrdering.commitIndex() >= 4 && logOrdering.lastApplied() < 4,
              "激活持久化：scratch 现场 commit>=4 而 lastApplied<4（顺序窗口）");
        logOrdering.close();
    }

    // 独立构造规范载荷（Stage A codec 未在本二进制接线，用契约 JSON 自足）。
    auto payloadJson = [](const std::string &strRequestId) {
        return sp::dumpJson({{"cv", 13},
                             {"op", "lineage_activate_write_v2"},
                             {"schema_version", 1},
                             {"domain", "lineage_write_v2"},
                             {"request_id", strRequestId},
                             {"configuration", sp::Json{{"conf_index", 2},
                                                        {"voters", sp::Json::array({"node-1", "node-2"})},
                                                        {"learners", sp::Json::array()}}}});
    };

    // 1) 全新 legacy 水位（实际 scratch <=11 基线）。此时 scratch RaftLog 已提交到 4 但
    //    lastApplied 仍为 0（上面已断言），据此模拟“先写证明+水位、后写 apply 检查点”的
    //    进程内顺序窗口（不是崩溃声明）。
    fs::remove_all(pathRoot / "activation-meta");
    MetaState state(makeEngineConfig(pathRoot / "activation-meta"), "node-1");
    state.open();
    check(state.maxCommandVersion() == cmd::kCommandVersionBaseline,
          "激活持久化：新库水位为 legacy 基线 cv=1（<=11）");

    // 2) 诱导下一批失败：两键都不得改变，批次计数也不因失败而“看起来写过”。
    {
        std::string strRecord;
        uint64_t u64Watermark = 0;
        bool bRecordPresent = false;
        bool bWatermarkPresent = false;
        readActivationPair(state, &strRecord, &u64Watermark, &bRecordPresent, &bWatermarkPresent);
        const uint64_t u64BatchBefore = state.batchWriteCountForTest();
        state.failNextBatchForTest();
        const ActivationFixtureResult eFailed =
            state.persistFirstActivationForTest(payloadJson("req-1"), ctx);
        check(eFailed == ActivationFixtureResult::kStorageFailure,
              "激活持久化：诱导批次失败 -> kStorageFailure");
        std::string strRecordAfter;
        uint64_t u64WatermarkAfter = 0;
        bool bRecordAfter = false;
        bool bWatermarkAfter = false;
        readActivationPair(state, &strRecordAfter, &u64WatermarkAfter, &bRecordAfter,
                           &bWatermarkAfter);
        check(bRecordAfter == bRecordPresent && bWatermarkAfter == bWatermarkPresent,
              "激活持久化：批次失败后证明/水位的存在性与之前一致（均不存在）");
        check(!bRecordAfter && !bWatermarkAfter,
              "激活持久化：批次失败不留下半条证明或水位");
        check(state.maxCommandVersion() == cmd::kCommandVersionBaseline,
              "激活持久化：批次失败后水位仍为基线（不变）");
        check(state.batchWriteCountForTest() == u64BatchBefore,
              "激活持久化：批次失败不增加成功批次数");
    }

    // 3) 初次成功：恰 +1 批次，两键均存在，水位精确 13，证明为规范字段。
    const uint64_t u64BatchBeforeSuccess = state.batchWriteCountForTest();
    const ActivationFixtureResult eStored =
        state.persistFirstActivationForTest(payloadJson("req-1"), ctx);
    check(eStored == ActivationFixtureResult::kStored, "激活持久化：初次写入 -> kStored");
    check(state.batchWriteCountForTest() == u64BatchBeforeSuccess + 1,
          "激活持久化：成功写入恰增加 1 个批次（证明+水位同批）");
    {
        const auto optRecord = state.getGeneric(MetaState::cfMeta(), kActivationRecordKey);
        check(optRecord.has_value(), "激活持久化：证明记录存在");
        if (optRecord.has_value()) {
            const sp::Json js = sp::parseJsonStrict(*optRecord, "activation record");
            check(js.value("version", 0ULL) == 1, "激活持久化：version=1");
            check(js.value("entry_index", 0ULL) == 4, "激活持久化：entry_index=4");
            check(js.value("entry_term", 0ULL) == 1, "激活持久化：entry_term=1");
            check(js.contains("payload") && js.at("payload").is_object(),
                  "激活持久化：payload 为对象");
            check(js.at("payload").value("request_id", std::string()) == "req-1",
                  "激活持久化：payload.request_id 回显");
        }
        check(state.maxCommandVersion() == 13, "激活持久化：水位精确为 13");
    }

    // 4) 重放同一请求（同 entry/term/内容）：kReplayed，不重写、不增批次、字节不变。
    {
        const std::string strBefore =
            *state.getGeneric(MetaState::cfMeta(), kActivationRecordKey);
        const uint64_t u64BatchBeforeReplay = state.batchWriteCountForTest();
        const ActivationFixtureResult eReplay =
            state.persistFirstActivationForTest(payloadJson("req-1"), ctx);
        check(eReplay == ActivationFixtureResult::kReplayed,
              "激活持久化：同请求重放 -> kReplayed");
        check(state.batchWriteCountForTest() == u64BatchBeforeReplay,
              "激活持久化：重放不增加批次数");
        check(*state.getGeneric(MetaState::cfMeta(), kActivationRecordKey) == strBefore,
              "激活持久化：重放不重写证明字节");
        check(state.maxCommandVersion() == 13, "激活持久化：重放后水位仍为 13");
    }

    // 5) 同一稳定请求在**更晚的索引**（显式 context 提供，nondecreasing term）重放：kReplayed，
    //    不重写。冻结的 B1.3 契约：later duplicate same conf/content at greater index 追认为原始
    //    结果，不产生新写入；断言批次/证明字节/水位全部不变。
    {
        const std::string strBeforeLater =
            *state.getGeneric(MetaState::cfMeta(), kActivationRecordKey);
        const uint64_t u64BatchBeforeLater = state.batchWriteCountForTest();
        RaftLog::HistoricalApplyContext ctxLater = ctx;
        ctxLater.m_u64EntryIndex = 5;   // 更晚的索引（> 已记录 4）
        ctxLater.m_u64EntryTerm = 1;    // nondecreasing term
        check(state.persistFirstActivationForTest(payloadJson("req-1"), ctxLater) ==
                  ActivationFixtureResult::kReplayed,
              "激活持久化：更晚索引、同配置/内容的重复请求 -> kReplayed");
        check(state.batchWriteCountForTest() == u64BatchBeforeLater,
              "激活持久化：更晚索引重放不增加批次数");
        check(*state.getGeneric(MetaState::cfMeta(), kActivationRecordKey) == strBeforeLater,
              "激活持久化：更晚索引重放不重写证明字节（仍记录原 entry_index=4）");
        check(state.maxCommandVersion() == 13, "激活持久化：更晚索引重放后水位仍为 13");
    }

    // 6) 冲突：更低索引（仍 > conf_index=2）/ 同一索引不同 term / 不同稳定 ID（精确 index/term）
    //    / 同 ID 不同配置内容（自洽更晚槽位）-> 均 kConflict。
    {
        RaftLog::HistoricalApplyContext ctxLower = ctx;
        ctxLower.m_u64EntryIndex = 3;   // 更低但 > conf_index=2 的索引
        check(state.persistFirstActivationForTest(payloadJson("req-1"), ctxLower) ==
                  ActivationFixtureResult::kConflict,
              "激活持久化：更低索引（仍 > conf_index）-> kConflict");
        RaftLog::HistoricalApplyContext ctxOtherTerm = ctx;
        ctxOtherTerm.m_u64EntryTerm = 2;   // 同索引 4、不同 term
        check(state.persistFirstActivationForTest(payloadJson("req-1"), ctxOtherTerm) ==
                  ActivationFixtureResult::kConflict,
              "激活持久化：同一索引、不同 term -> kConflict");
        // 不同稳定 ID：用**精确的已记录 index/term（4/1）**——必须冲突而不是被当成更晚重放。
        check(state.persistFirstActivationForTest(payloadJson("req-2"), ctx) ==
                  ActivationFixtureResult::kConflict,
              "激活持久化：不同稳定 ID、精确已记录 index/term -> kConflict（非重放）");
        // 同一稳定 ID、但配置/内容不同，且给出**自洽的**更晚槽位（index=5/term=1、前置配置 3）：
        // 内容不同即不是同一请求，必须冲突，不能因“更晚索引”被误判为重放。
        RaftLog::HistoricalApplyContext ctxLaterOtherContent = ctx;
        ctxLaterOtherContent.m_u64EntryIndex = 5;
        ctxLaterOtherContent.m_u64EntryTerm = 1;
        ctxLaterOtherContent.m_predecessorConf.m_u64ConfIndex = 3;
        ctxLaterOtherContent.m_predecessorConf.m_u64CommittedIndex = 3;
        ctxLaterOtherContent.m_predecessorConf.m_vVoters = {"node-1", "node-2", "node-3"};
        auto payloadJsonOtherConf = [](const std::string &strRequestId) {
            return sp::dumpJson({{"cv", 13},
                                 {"op", "lineage_activate_write_v2"},
                                 {"schema_version", 1},
                                 {"domain", "lineage_write_v2"},
                                 {"request_id", strRequestId},
                                 {"configuration", sp::Json{{"conf_index", 3},
                                                            {"voters", sp::Json::array({"node-1", "node-2", "node-3"})},
                                                            {"learners", sp::Json::array()}}}});
        };
        check(state.persistFirstActivationForTest(payloadJsonOtherConf("req-1"),
                                                  ctxLaterOtherContent) ==
                  ActivationFixtureResult::kConflict,
              "激活持久化：同 ID、不同配置/内容、自洽更晚槽位 -> kConflict");
        check(state.maxCommandVersion() == 13, "激活持久化：冲突后水位仍为 13（未替换）");
    }

    state.close();

    // 7) 重开：水位仍 13、证明仍在；再用真实 context 与同一载荷调用 persistFirstActivationForTest
    //    -> kReplayed，不增批次、证明字节不变。scratch RaftLog 重开后 lastApplied 仍落后于 commit，
    //    保持“先写证明+水位、后写 apply 检查点”的顺序窗口（非真实崩溃声明）。
    {
        RaftLog logReopen(config, "node-1");
        logReopen.open();
        check(logReopen.commitIndex() >= 4 && logReopen.lastApplied() < 4,
              "激活持久化：重开 scratch 后仍 commit>=4 而 lastApplied<4");
        const auto optCtxReopen = logReopen.historicalApplyContext(4);
        check(optCtxReopen.has_value(), "激活持久化：重开 scratch 后仍可取 context(4)");
        logReopen.close();

        MetaState reopened(makeEngineConfig(pathRoot / "activation-meta"), "node-1");
        reopened.open();
        check(reopened.maxCommandVersion() == 13, "激活持久化：重开后水位仍为 13");
        const auto optProofBefore = reopened.getGeneric(MetaState::cfMeta(), kActivationRecordKey);
        check(optProofBefore.has_value(), "激活持久化：重开后证明仍在");
        if (optProofBefore.has_value() && optCtxReopen.has_value()) {
            const uint64_t u64BatchBefore = reopened.batchWriteCountForTest();
            check(reopened.persistFirstActivationForTest(payloadJson("req-1"), *optCtxReopen) ==
                      ActivationFixtureResult::kReplayed,
                  "激活持久化：重开后同请求/真实 context -> kReplayed");
            check(reopened.batchWriteCountForTest() == u64BatchBefore,
                  "激活持久化：重开重放不增加批次数");
            check(*reopened.getGeneric(MetaState::cfMeta(), kActivationRecordKey) ==
                      *optProofBefore,
                  "激活持久化：重开重放不重写证明字节");
        }
        reopened.close();
    }

    // 8) 非法 context：类型/角色/索引不合法 -> kInvalid（不写）。
    fs::remove_all(pathRoot / "activation-invalid");
    {
        MetaState meta2(makeEngineConfig(pathRoot / "activation-invalid"), "node-1");
        meta2.open();
        RaftLog::HistoricalApplyContext ctxEmptyConf = ctx;  // 空角色集
        ctxEmptyConf.m_predecessorConf.m_vVoters.clear();
        check(meta2.persistFirstActivationForTest(payloadJson("req-1"), ctxEmptyConf) ==
                  ActivationFixtureResult::kInvalid,
              "激活持久化：空角色集 -> kInvalid");
        RaftLog::HistoricalApplyContext ctxZeroIndex = ctx;
        ctxZeroIndex.m_u64EntryIndex = 0;
        check(meta2.persistFirstActivationForTest(payloadJson("req-1"), ctxZeroIndex) ==
                  ActivationFixtureResult::kInvalid,
              "激活持久化：entry_index=0 -> kInvalid");
        check(!meta2.getGeneric(MetaState::cfMeta(), kActivationRecordKey).has_value() &&
                  meta2.maxCommandVersion() == cmd::kCommandVersionBaseline,
              "激活持久化：非法 context 不写证明、不抬水位");
        meta2.close();
    }

    // 9) 畸形/撕裂配对的 fail-closed：手写只有证明、没有水位的现场（putGeneric 直接落盘，
    //    模拟撕裂写），随后 persistFirstActivationForTest 必须按不完整现场拒绝而非覆盖。
    fs::remove_all(pathRoot / "activation-torn");
    {
        MetaState metaTorn(makeEngineConfig(pathRoot / "activation-torn"), "node-1");
        metaTorn.open();
        // 只有证明键、水位缺失：视为撕裂（写入侧应保守拒绝）。
        const std::string strOnlyProof = sp::dumpJson(
            {{"version", 1}, {"entry_index", 4}, {"entry_term", 1},
             {"payload", sp::parseJsonStrict(payloadJson("req-1"), "payload")}});
        check(metaTorn.putGeneric(MetaState::cfMeta(), kActivationRecordKey, strOnlyProof),
              "激活持久化：手写仅有证明的撕裂现场");
        check(metaTorn.maxCommandVersion() == cmd::kCommandVersionBaseline,
              "激活持久化：撕裂现场水位仍为基线（缺失）");
        const ActivationFixtureResult eTorn =
            metaTorn.persistFirstActivationForTest(payloadJson("req-1"), ctx);
        // fail-closed：任一非成功（kInvalid 或 kConflict）都可接受，但绝不能被当成 kStored/kReplayed
        // 覆盖撕裂现场；这里再断言证明键未被替换、水位仍缺失（缺失即保守）。
        check(eTorn != ActivationFixtureResult::kStored &&
                  eTorn != ActivationFixtureResult::kReplayed,
              "激活持久化：撕裂/不完整配对 -> fail-closed（非成功）");
        check(metaTorn.maxCommandVersion() == cmd::kCommandVersionBaseline,
              "激活持久化：撕裂现场被拒后水位仍缺失（未补写）");
        metaTorn.close();
    }

    // 10) 独立 scratch 正向：fixture context 的 conf_index==committed_index==0（播种口径），
    //     但物理 idx=3/term=1（均 >0），载荷 configuration.conf_index=0 与之精确匹配；前置
    //     voters 故意**未排序**（[node-2,node-1]），载荷按规范有序，验证匹配与顺序无关。
    //     store 后重开 MetaState，再以同一载荷/等价 context 重放 -> kReplayed，不增批次、不重写证明。
    //     说明：此 context 仅为测试夹具，不构成任何出处/权威（Stage A 支持 conf 0）。
    fs::remove_all(pathRoot / "activation-conf0");
    {
        RaftLog::HistoricalApplyContext ctxSeed;
        ctxSeed.m_u64EntryIndex = 3;
        ctxSeed.m_u64EntryTerm = 1;
        ctxSeed.m_predecessorConf.m_u64ConfIndex = 0;
        ctxSeed.m_predecessorConf.m_u64CommittedIndex = 0;
        ctxSeed.m_predecessorConf.m_bSeeded = true;
        ctxSeed.m_predecessorConf.m_vVoters = {"node-2", "node-1"};  // 未排序
        ctxSeed.m_predecessorConf.m_vLearners = {};

        // 载荷：conf_index=0，voters 规范有序，与 context 的成员集（集合语义）一致。
        auto payloadConf0 = [](const std::string &strRequestId) {
            return sp::dumpJson({{"cv", 13},
                                 {"op", "lineage_activate_write_v2"},
                                 {"schema_version", 1},
                                 {"domain", "lineage_write_v2"},
                                 {"request_id", strRequestId},
                                 {"configuration", sp::Json{{"conf_index", 0},
                                                            {"voters", sp::Json::array({"node-1", "node-2"})},
                                                            {"learners", sp::Json::array()}}}});
        };

        std::string strProofStored;
        {
            MetaState seedMeta(makeEngineConfig(pathRoot / "activation-conf0"), "node-1");
            seedMeta.open();
            check(seedMeta.maxCommandVersion() == cmd::kCommandVersionBaseline,
                  "激活 conf0：新库水位为基线");
            const uint64_t u64BatchBefore = seedMeta.batchWriteCountForTest();
            check(seedMeta.persistFirstActivationForTest(payloadConf0("req-conf0"), ctxSeed) ==
                      ActivationFixtureResult::kStored,
                  "激活 conf0：conf_index=0 的 fixture context 首次存储 -> kStored");
            check(seedMeta.batchWriteCountForTest() == u64BatchBefore + 1,
                  "激活 conf0：首次存储恰增加 1 个批次");
            check(seedMeta.maxCommandVersion() == 13, "激活 conf0：水位精确为 13");
            const auto optProof = seedMeta.getGeneric(MetaState::cfMeta(), kActivationRecordKey);
            check(optProof.has_value(), "激活 conf0：证明记录存在");
            if (optProof.has_value()) strProofStored = *optProof;
            seedMeta.close();
        }
        // 重开并重放：等价 context（未排序 voters）应仍匹配 -> kReplayed，不增批次、不重写证明。
        {
            MetaState reopenMeta(makeEngineConfig(pathRoot / "activation-conf0"), "node-1");
            reopenMeta.open();
            check(reopenMeta.maxCommandVersion() == 13, "激活 conf0：重开后水位仍为 13");
            const uint64_t u64BatchBeforeReplay = reopenMeta.batchWriteCountForTest();
            check(reopenMeta.persistFirstActivationForTest(payloadConf0("req-conf0"), ctxSeed) ==
                      ActivationFixtureResult::kReplayed,
                  "激活 conf0：重开后重放（未排序前置、规范载荷）-> kReplayed");
            check(reopenMeta.batchWriteCountForTest() == u64BatchBeforeReplay,
                  "激活 conf0：重放不增加批次数");
            check(*reopenMeta.getGeneric(MetaState::cfMeta(), kActivationRecordKey) ==
                      strProofStored,
                  "激活 conf0：重放不重写证明字节");
            reopenMeta.close();
        }
    }
}

// ---- P4 B2.5：真实进程 `_Exit` 落在「证明+水位13 已 durable」与「Raft lastApplied fsync」之间，
// 重启后由 Raft 重放恰一次、且 MetaState 零写入（kReplayed，批次数不变）。----
//
// 边界与声明：
// - 仅夹具：不改生产代码/cv 注册/DistributedEngine 门控；不接入真实 command accept、transport 或
//   snapshot 语义；生产分布式 apply 仍禁用。
// - 现场：一次性 scratch RaftLog 预置真实保留 raft_conf@2 与目标 N=4 的**精确 Stage A 激活字节**，
//   commitIndex=N、lastApplied=N-1（该 RaftLog 关闭后落盘）；独立 fresh MetaState（legacy 水位）。
// - 子进程先用 RaftLog **只读** 独立重建 historicalApplyContext(N) 与 entryAt(N) 后关闭，再把
//   ApplyFn 绑定到「精确索引 N 且精确字节」；命中即 persistFirstActivationForTest（期望 kStored、
//   批次数 +1、水位 13），否则抛出（阻挠检查点）。安装 `setTestLastAppliedBeforePersist`：确认
//   成对写入后 `std::_Exit(code)`，在任何 lastApplied fsync 之前终止。start() 同步重放已提交条目。
// - 父进程：核对子进程以唯一码退出（超时只 kill/reap，不算崩溃通过）；只读核对 proof+13、原始
//   proof 字节、entry N 精确、lastApplied=N-1、commit=N。然后以全新对象（独立于子进程）重启同库：
//   ApplyFn 再次绑定精确上下文，期望 kReplayed 且批次数不增、回调恰一次、appliedIndex==commit==N、
//   proof 字节不变；只读重开确认 lastApplied 现为 N；可选第二次干净重启回调数为 0。
//
// 平台：仅在 Linux 下用 /proc/self/exe + fork/waitpid 的确定性子进程模型；其它平台只报 SKIP
// （不记为通过、不伪造崩溃语义），见用例末尾。
#if defined(__linux__)
namespace {

constexpr int kActivationCrashExitCode = 87;   // 子进程：在 lastApplied fsync 前 _Exit
constexpr int kActivationNoCrashExitCode = 88; // 未命中崩溃点（父进程判失败）
constexpr uint64_t kActivationEntryIndex = 4;  // 目标 N（> 前置 conf@2）

// 与 Stage A 一致的 cv13 激活载荷；配置与前缀 conf@2 精确一致（voters {node-1,node-2}）。
std::string activationPayloadJsonForConf2(const std::string &strRequestId) {
    return sp::dumpJson({{"cv", 13},
                         {"op", "lineage_activate_write_v2"},
                         {"schema_version", 1},
                         {"domain", "lineage_write_v2"},
                         {"request_id", strRequestId},
                         {"configuration", sp::Json{{"conf_index", 2},
                                                    {"voters", sp::Json::array({"node-1", "node-2"})},
                                                    {"learners", sp::Json::array()}}}});
}

// 预置 scratch RaftLog：seed{node-1}；conf@2；目标 N 的激活字节；commit=N、lastApplied=N-1。
bool seedActivationCrashRaftLog(const sp::Config &config, const std::string &strPayload) {
    using namespace sp::engine;
    RaftLog log(config, "node-1");
    log.open();
    bool bOk = log.seedConfState({"node-1"});
    bOk = bOk && log.append({{1, 1, "cmd-1"},
                             {1, 2, cvActivationConfPayload(2, {"node-1", "node-2"})},
                             {1, 3, "cmd-3"},
                             {1, static_cast<uint64_t>(kActivationEntryIndex), strPayload}},
                            kActivationEntryIndex);
    bOk = bOk && log.setLastApplied(kActivationEntryIndex - 1);  // lastApplied=N-1
    log.close();
    return bOk;
}

// 子进程：只读重建上下文与目标字节，绑定 ApplyFn，崩溃在 lastApplied fsync 前。
int runActivationRestartCrashChild(const fs::path &pathRoot) {
    using namespace sp::engine;
    namespace cv13 = lineage_cv13;
    sp::Config config = makeEngineConfig(pathRoot);
    config.m_strNodeId = "node-1";

    // 1) 只读开日志，独立重建 context 与目标条目字节，然后关闭（无并发/可写打开）。
    std::optional<RaftLog::HistoricalApplyContext> optCtx;
    std::string strExpectedPayload;
    {
        RaftLog logRead(config, "node-1");
        logRead.openReadOnly();
        optCtx = logRead.historicalApplyContext(kActivationEntryIndex);
        const auto optEntry = logRead.entryAt(kActivationEntryIndex);
        if (optEntry.has_value()) strExpectedPayload = optEntry->m_strPayload;
        logRead.close();
    }
    if (!optCtx.has_value() || strExpectedPayload.empty()) return kActivationNoCrashExitCode;
    // Stage A 再编码身份须与目标字节一致（确认拿到的是激活字节而非别的内容）。
    const auto optDecoded = cv13::decodeActivationPayload(strExpectedPayload);
    const auto optReencoded = optDecoded.has_value() ? cv13::encodeActivationPayload(*optDecoded)
                                                     : std::nullopt;
    if (!optReencoded.has_value() || *optReencoded != strExpectedPayload) {
        return kActivationNoCrashExitCode;
    }

    MetaState meta(makeEngineConfig(pathRoot), "node-1");
    meta.open();
    std::atomic<bool> bConfirmed{false};
    // ApplyFn：只接受精确索引 N 且精确字节；命中写证明+水位（期望 kStored、批次数 +1）。
    RaftNode node(config, "node-1", nullptr,
                  [&](uint64_t u64Index, const std::string &strCommand) {
                      if (u64Index != kActivationEntryIndex ||
                          strCommand != strExpectedPayload) {
                          throw std::runtime_error("activation crash: unexpected replay entry");
                      }
                      const uint64_t u64BatchBefore = meta.batchWriteCountForTest();
                      const auto eResult =
                          meta.persistFirstActivationForTest(strExpectedPayload, *optCtx);
                      if (eResult != MetaState::ActivationFixtureResult::kStored ||
                          meta.batchWriteCountForTest() != u64BatchBefore + 1 ||
                          meta.maxCommandVersion() != 13) {
                          throw std::runtime_error("activation crash: pair write not kStored/+1/13");
                      }
                      bConfirmed.store(true);
                      return std::string("{}");
                  },
                  []() { return std::string("{}"); },
                  [](const std::string &) { return true; });
    // 只有确认成对写入（kStored/13）后，才在 lastApplied fsync 之前硬退出。
    node.setTestLastAppliedBeforePersist([&bConfirmed]() {
        if (bConfirmed.load()) std::_Exit(kActivationCrashExitCode);
    });
    node.start();  // 同步重放已提交条目；命中即上钩
    // 未在 fsync 前退出：父进程将判失败。
    return kActivationNoCrashExitCode;
}

}  // namespace

void testActivationRestartCrashExactlyOnceNoRewrite(const fs::path &pathRoot) {
    using namespace sp::engine;
    namespace cv13 = lineage_cv13;
    const fs::path pathBase = pathRoot / "activation-restart-crash";
    fs::remove_all(pathBase);
    fs::create_directories(pathBase);
    sp::Config raftConfig = makeEngineConfig(pathBase);
    raftConfig.m_strNodeId = "node-1";

    // 预置：RaftLog(commit=N, lastApplied=N-1) + 独立 fresh MetaState。二者均在使用前关闭。
    const std::string strPayload = activationPayloadJsonForConf2("req-crash-once");
    check(seedActivationCrashRaftLog(raftConfig, strPayload),
          "激活重启崩溃：预置 RaftLog（conf@2、目标 N=4 激活字节、commit=N、lastApplied=N-1）");
    {
        MetaState seedMeta(makeEngineConfig(pathBase), "node-1");
        seedMeta.open();
        check(seedMeta.maxCommandVersion() == cmd::kCommandVersionBaseline,
              "激活重启崩溃：MetaState 为 legacy 水位（<13）");
        seedMeta.close();
    }

    // 是否具备可写 scratch 日志（重启重放要求 m_fnApply 获取的 ApplyFn 可跑）。
    // 若预置失败，后续断言仍逐个失败而不崩溃。

    // 1) 子进程在 lastApplied fsync 前硬退出。
    const std::string strRoot = pathBase.string();
    const pid_t nChild = ::fork();
    if (nChild == 0) {
        ::execl("/proc/self/exe", "engine-command_version-unit",
                "--activation-restart-crash-child", strRoot.c_str(),
                static_cast<char *>(nullptr));
        std::_Exit(127);
    }
    check(nChild > 0, "激活重启崩溃：可启动独立子进程");
    if (nChild <= 0) return;
    int nStatus = 0;
    pid_t nWaited = 0;
    const auto tpDeadline = std::chrono::steady_clock::now() + std::chrono::seconds(15);
    while (nWaited == 0 && std::chrono::steady_clock::now() < tpDeadline) {
        nWaited = ::waitpid(nChild, &nStatus, WNOHANG);
        if (nWaited < 0 && errno == EINTR) nWaited = 0;
        if (nWaited == 0) std::this_thread::sleep_for(std::chrono::milliseconds(10));
    }
    bool bTimedOut = false;
    if (nWaited == 0) {
        bTimedOut = true;
        (void)::kill(nChild, SIGKILL);
        do {
            nWaited = ::waitpid(nChild, &nStatus, 0);  // 只回收自己的子进程
        } while (nWaited < 0 && errno == EINTR);
    }
    const bool bExitedClean =
        !bTimedOut && nWaited == nChild && WIFEXITED(nStatus) &&
        WEXITSTATUS(nStatus) == kActivationCrashExitCode;
    check(bExitedClean,
          "激活重启崩溃：子进程以唯一崩溃码退出（超时不记为崩溃通过）");
    if (!bExitedClean) return;

    // 2) 崩溃现场：父进程只读核对 —— proof+13、原始 proof 字节、entry N 精确、lastApplied=N-1、
    //    commit=N。
    std::string strProofAtCrash;
    std::optional<std::string> optWatermarkAtCrash;
    {
        MetaState metaCheck(makeEngineConfig(pathBase), "node-1");
        metaCheck.openReadOnly();
        check(metaCheck.maxCommandVersion() == 13,
              "激活重启崩溃：崩溃后 MetaState 水位精确为 13（证明+水位已 durable）");
        optWatermarkAtCrash = metaCheck.getGeneric(MetaState::cfMeta(), keyMaxCommandVersion());
        check(optWatermarkAtCrash.has_value(), "激活重启崩溃：水位键已落盘");
        const auto optProof = metaCheck.getGeneric(MetaState::cfMeta(), kActivationRecordKey);
        check(optProof.has_value(), "激活重启崩溃：崩溃后证明记录存在");
        if (optProof.has_value()) strProofAtCrash = *optProof;
        metaCheck.close();
    }
    {
        RaftLog logCheck(raftConfig, "node-1");
        logCheck.openReadOnly();
        const auto optEntry = logCheck.entryAt(kActivationEntryIndex);
        check(optEntry.has_value() && optEntry->m_strPayload == strPayload,
              "激活重启崩溃：目标条目精确、字节一致");
        check(logCheck.commitIndex() == kActivationEntryIndex,
              "激活重启崩溃：commitIndex 仍为 N");
        check(logCheck.lastApplied() == kActivationEntryIndex - 1,
              "激活重启崩溃：lastApplied 仍为 N-1（fsync 未发生）");
        logCheck.close();
    }

    // 3) 重启重放（父进程内全新对象，独立于子进程）：恰一次回调、kReplayed、批次数不增、
    //    appliedIndex==commit==N、proof 字节不变。lastApplied fsync 现在发生。
    {
        MetaState meta(makeEngineConfig(pathBase), "node-1");
        meta.open();
        std::atomic<int> nApplyCalls{0};
        std::atomic<int> nLastAppliedHook{0};
        // 在**创建可写 RaftNode 之前**只读重建上下文并关闭句柄（不并存可写打开）。
        std::optional<RaftLog::HistoricalApplyContext> optCtxRestart;
        {
            RaftLog logRead(raftConfig, "node-1");
            logRead.openReadOnly();
            optCtxRestart = logRead.historicalApplyContext(kActivationEntryIndex);
            logRead.close();
        }
        check(optCtxRestart.has_value(), "激活重启重放：重启前可重建历史上下文");
        if (!optCtxRestart.has_value()) {
            meta.close();
            check(false, "激活重启重放：缺少历史上下文，后续重放不成立");
            return;
        }
        RaftNode node(raftConfig, "node-1", nullptr,
                      [&](uint64_t u64Index, const std::string &strCommand) {
                          nApplyCalls.fetch_add(1);
                          if (u64Index != kActivationEntryIndex ||
                              strCommand != strPayload) {
                              throw std::runtime_error("activation restart: unexpected entry");
                          }
                          const uint64_t u64BatchBefore = meta.batchWriteCountForTest();
                          const auto eResult =
                              meta.persistFirstActivationForTest(strPayload, *optCtxRestart);
                          if (eResult != MetaState::ActivationFixtureResult::kReplayed ||
                              meta.batchWriteCountForTest() != u64BatchBefore) {
                              throw std::runtime_error("activation restart: not kReplayed/no-rewrite");
                          }
                          return std::string("{}");
                      },
                      []() { return std::string("{}"); },
                      [](const std::string &) { return true; });
        node.setTestLastAppliedBeforePersist([&nLastAppliedHook]() {
            nLastAppliedHook.fetch_add(1);  // 现在允许推进（不退出）。
        });
        node.start();
        check(nApplyCalls.load() == 1, "激活重启重放：回调恰一次");
        check(nLastAppliedHook.load() == 1, "激活重启重放：恰好进入一次 lastApplied 落盘点");
        check(node.appliedIndex() == kActivationEntryIndex &&
                  node.commitIndex() == kActivationEntryIndex,
              "激活重启重放：appliedIndex==commit==N");
        node.stop();
        meta.close();  // 显式关闭，避免与随后的只读重开并存。
    }
    // 重放后：MetaState proof 字节不变、水位 13；RaftLog lastApplied 现已为 N。
    {
        MetaState metaAfter(makeEngineConfig(pathBase), "node-1");
        metaAfter.openReadOnly();
        const auto optProof = metaAfter.getGeneric(MetaState::cfMeta(), kActivationRecordKey);
        check(optProof.has_value() && *optProof == strProofAtCrash,
              "激活重启重放：proof 原始字节不变（零写入）");
        check(metaAfter.maxCommandVersion() == 13, "激活重启重放：水位仍为 13");
        check(optWatermarkAtCrash.has_value() &&
                  metaAfter.getGeneric(MetaState::cfMeta(), keyMaxCommandVersion()) ==
                      optWatermarkAtCrash,
              "激活重启重放：水位原始字节不变");
        metaAfter.close();
    }
    {
        RaftLog logAfter(raftConfig, "node-1");
        logAfter.openReadOnly();
        check(logAfter.lastApplied() == kActivationEntryIndex,
              "激活重启重放：只读重开确认 lastApplied 已持久化为 N");
        logAfter.close();
    }

    // 4) 可选：第二次干净重启不应再回调。
    {
        MetaState meta(makeEngineConfig(pathBase), "node-1");
        meta.open();
        std::atomic<int> nApplyCalls2{0};
        RaftNode node(raftConfig, "node-1", nullptr,
                      [&](uint64_t, const std::string &) {
                          nApplyCalls2.fetch_add(1);
                          return std::string("{}");
                      },
                      []() { return std::string("{}"); },
                      [](const std::string &) { return true; });
        node.start();
        check(nApplyCalls2.load() == 0, "激活重启重放：第二次干净重启回调为 0");
        node.stop();
        meta.close();
    }
}
#else   // !defined(__linux__)
void testActivationRestartCrashExactlyOnceNoRewrite(const fs::path &pathRoot) {
    (void)pathRoot;
    // 非 Linux：无 /proc/self/exe + fork/waitpid 的确定性子进程模型，按既有约定只报 SKIP
    // （不计为通过，也不伪造崩溃语义）。
    std::cout << "SKIP: 非 Linux 平台，跳过「激活重启崩溃一次性重放」用例\n";
}
#endif  // defined(__linux__)

// ---- P4 B3.1：激活成对键（proof + 命令版本水位）的**离线合成**分类矩阵（仅形状，非历史出处）----
//
// 只测 `lineage_activation_pair::classify(RawKey, RawKey)` 的纯判定：以注入的 KeyReadState 表达
// 缺键/在读错误（不是模拟磁盘损坏），以规范字节表达 proof/水位。分类结果只表示“形状是否自洽”，
// **不**代表历史证明/权限/真实 provenance。所有字节均为进程内合成，不触碰真实磁盘根。
void testActivationPairShapeClassifyOffline() {
    namespace pair = sp::engine::lineage_activation_pair;
    using pair::KeyReadState;
    using pair::PairVerdict;
    using pair::RawKey;

    // 合成的 Stage A 形状载荷（与 B1.3 记录同形）。
    const std::string strPayload = sp::dumpJson(
        {{"cv", 13},
         {"op", "lineage_activate_write_v2"},
         {"schema_version", 1},
         {"domain", "lineage_write_v2"},
         {"request_id", "req-b31"},
         {"configuration",
          sp::Json{{"conf_index", 2},
                   {"voters", sp::Json::array({"node-1", "node-2"})},
                   {"learners", sp::Json::array()}}}});
    // 正证明用规范字节（canonicalJson：键升序、紧凑）构造；payload 为 conf@2 的 Stage A 形状。
    const std::string strProof = sp::canonicalJson(
        {{"version", 1}, {"entry_index", 4}, {"entry_term", 1},
         {"payload", sp::parseJsonStrict(strPayload, "payload")}});
    // conf0 证明：payload 配置 conf_index=0（播种口径），entry/term 仍为正。
    const std::string strPayloadConf0 = sp::canonicalJson(
        {{"cv", 13},
         {"op", "lineage_activate_write_v2"},
         {"schema_version", 1},
         {"domain", "lineage_write_v2"},
         {"request_id", "req-b31-conf0"},
         {"configuration",
          sp::Json{{"conf_index", 0},
                   {"voters", sp::Json::array({"node-1"})},
                   {"learners", sp::Json::array()}}}});
    const std::string strProofConf0 = sp::canonicalJson(
        {{"version", 1}, {"entry_index", 4}, {"entry_term", 1},
         {"payload", sp::parseJsonStrict(strPayloadConf0, "payload")}});
    auto watermarkBytes = [](uint64_t u64N) {
        return sp::dumpJson({{"max_command_version", u64N}});
    };

    struct Case {
        const char *m_szName;
        KeyReadState m_eProofState;
        std::string m_strProof;
        KeyReadState m_eWatermarkState;
        std::string m_strWatermark;
        PairVerdict m_eExpected;
    };
    const std::vector<Case> vCases = {
        {"两键都缺失", KeyReadState::kAbsent, {}, KeyReadState::kAbsent, {}, PairVerdict::kAbsent},
        {"legacy 水位(11)且无证明", KeyReadState::kAbsent, {}, KeyReadState::kPresent,
         watermarkBytes(11), PairVerdict::kLegacyWatermark},
        {"legacy 水位(1)+证明", KeyReadState::kPresent, strProof, KeyReadState::kPresent,
         watermarkBytes(1), PairVerdict::kProofWithoutActivationWatermark},
        {"证明但水位缺失", KeyReadState::kPresent, strProof, KeyReadState::kAbsent, {},
         PairVerdict::kProofWithoutActivationWatermark},
        {"保留水位(12)且无证明", KeyReadState::kAbsent, {}, KeyReadState::kPresent,
         watermarkBytes(12), PairVerdict::kReservedWatermark},
         {"保留水位(12)+证明", KeyReadState::kPresent, strProof, KeyReadState::kPresent,
          watermarkBytes(12), PairVerdict::kReservedWatermark},
        {"水位 13 且无证明", KeyReadState::kAbsent, {}, KeyReadState::kPresent,
         watermarkBytes(13), PairVerdict::kActivationWatermarkWithoutProof},
        {"水位 13 + 有效证明", KeyReadState::kPresent, strProof, KeyReadState::kPresent,
         watermarkBytes(13), PairVerdict::kActivationPairShapeValid},
        {"水位 13 + conf0 有效证明", KeyReadState::kPresent, strProofConf0, KeyReadState::kPresent,
         watermarkBytes(13), PairVerdict::kActivationPairShapeValid},
        {"证明 conf_index==entry_index", KeyReadState::kPresent,
         sp::canonicalJson({{"version", 1}, {"entry_index", 4}, {"entry_term", 1},
                            {"payload", sp::parseJsonStrict(
                                            sp::canonicalJson(
                                                {{"cv", 13},
                                                 {"op", "lineage_activate_write_v2"},
                                                 {"schema_version", 1},
                                                 {"domain", "lineage_write_v2"},
                                                 {"request_id", "req-b31-eq"},
                                                 {"configuration",
                                                  sp::Json{{"conf_index", 4},
                                                           {"voters", sp::Json::array({"node-1"})},
                                                           {"learners", sp::Json::array()}}}}),
                                            "p")}}),
         KeyReadState::kPresent, watermarkBytes(13), PairVerdict::kMalformedProof},
        {"未来水位(14)+证明", KeyReadState::kPresent, strProof, KeyReadState::kPresent,
         watermarkBytes(14), PairVerdict::kUnsupportedFutureWatermark},
        {"未来水位(14)无证明", KeyReadState::kAbsent, {}, KeyReadState::kPresent,
         watermarkBytes(14), PairVerdict::kUnsupportedFutureWatermark},
        {"读错(证明侧)", KeyReadState::kReadError, {}, KeyReadState::kPresent,
         watermarkBytes(13), PairVerdict::kReadError},
        {"读错(水位侧)", KeyReadState::kPresent, strProof, KeyReadState::kReadError, {},
         PairVerdict::kReadError},
        {"缺失状态却带字节(证明侧)", KeyReadState::kAbsent, strProof, KeyReadState::kPresent,
         watermarkBytes(13), PairVerdict::kReadError},
        {"缺失状态却带字节(水位侧)", KeyReadState::kPresent, strProof, KeyReadState::kAbsent,
         watermarkBytes(13), PairVerdict::kReadError},
        {"证明畸形(非 JSON)", KeyReadState::kPresent, "{not json", KeyReadState::kPresent,
         watermarkBytes(13), PairVerdict::kMalformedProof},
        {"证明非规范(尾随空白)", KeyReadState::kPresent, strProof + ' ', KeyReadState::kPresent,
         watermarkBytes(13), PairVerdict::kMalformedProof},
        {"证明重复键", KeyReadState::kPresent,
         "{\"version\":1,\"version\":1,\"entry_index\":4,\"entry_term\":1,\"payload\":{}}",
         KeyReadState::kPresent, watermarkBytes(13), PairVerdict::kMalformedProof},
        {"证明内嵌 NUL(有效后追加)", KeyReadState::kPresent, strProof + '\0',
         KeyReadState::kPresent, watermarkBytes(13), PairVerdict::kMalformedProof},
        {"证明超长(超预算)", KeyReadState::kPresent,
         std::string(200 * 1024, 'x'), KeyReadState::kPresent, watermarkBytes(13),
         PairVerdict::kMalformedProof},
        {"证明过深嵌套", KeyReadState::kPresent,
         "{\"version\":" + std::string(300, '[') + "1" + std::string(300, ']') + "}",
         KeyReadState::kPresent, watermarkBytes(13), PairVerdict::kMalformedProof},
        {"证明位置非法(entry_index=0)", KeyReadState::kPresent,
         sp::dumpJson({{"version", 1}, {"entry_index", 0}, {"entry_term", 1},
                       {"payload", sp::parseJsonStrict(strPayload, "p")}}),
         KeyReadState::kPresent, watermarkBytes(13), PairVerdict::kMalformedProof},
        {"水位畸形(字符串)", KeyReadState::kPresent, strProof, KeyReadState::kPresent,
         "{\"max_command_version\":\"13\"}", PairVerdict::kMalformedWatermark},
        {"水位畸形(浮点)", KeyReadState::kPresent, strProof, KeyReadState::kPresent,
         "{\"max_command_version\":13.5}", PairVerdict::kMalformedWatermark},
        {"水位畸形(零)", KeyReadState::kPresent, strProof, KeyReadState::kPresent,
         "{\"max_command_version\":0}", PairVerdict::kMalformedWatermark},
        {"水位重复键", KeyReadState::kPresent, strProof, KeyReadState::kPresent,
         "{\"max_command_version\":13,\"max_command_version\":13}",
         PairVerdict::kMalformedWatermark},
        {"水位内嵌 NUL(有效后追加)", KeyReadState::kPresent, strProof, KeyReadState::kPresent,
         watermarkBytes(13) + '\0', PairVerdict::kMalformedWatermark},
        {"水位超长(超预算)", KeyReadState::kPresent, strProof, KeyReadState::kPresent,
         std::string(200 * 1024, '9'), PairVerdict::kMalformedWatermark},
    };
    // RawKey 的字符串视图只引用 vector 内各成员的 std::string（生命周期覆盖整个循环）。
    for (const Case &entry : vCases) {
        const RawKey rawProof{entry.m_eProofState, std::string_view(entry.m_strProof)};
        const RawKey rawWatermark{entry.m_eWatermarkState, std::string_view(entry.m_strWatermark)};
        check(pair::classify(rawProof, rawWatermark) == entry.m_eExpected,
              std::string("B3.1 分类：") + entry.m_szName);
    }
}

// ---- P4 B3.1：真实 DistributedEngine 启动仍拒绝持久化水位 12 与 13（含成对 13 若可行）----
//
// 只用 scratch 根注入原始水位键（12/13）后 `engine.start()` 必须为 false：这是既有启动门控
// （distributed_engine.cpp:73-92，maxCommandVersion() > kCurrentCommandVersion 即拒）的真实
// 判别，不依赖也不放宽任何损坏策略；不假设旧二进制混跑覆盖，也不启用任何能力。
void testStartupRejectsPersistedFutureWatermarks(const fs::path &pathRoot) {
    using namespace sp::engine;
    // 12/13 均高于当前最高 11：用原始水位键（未经持久化证明配对）注入，验证启动拒绝。
    for (const uint64_t u64Watermark : {uint64_t{12}, uint64_t{13}}) {
        const fs::path pathNode =
            pathRoot / ("startup-refuse-wm-" + std::to_string(u64Watermark));
        fs::remove_all(pathNode);
        sp::Config config = makeEngineConfig(pathNode);
        config.m_strNodeId = "node-1";
        config.m_vClusterNodes = {"node-1"};
        const std::string strValue = sp::dumpJson({{"max_command_version", u64Watermark}});
        {
            MetaState seed(makeEngineConfig(pathNode), "node-1");
            seed.open();
            // putGeneric 只写盘、不刷新内存镜像：这里断言的是**原始键字节**，不是镜像读数。
            check(seed.putGeneric(MetaState::cfMeta(), keyMaxCommandVersion(), strValue),
                  "B3.1 启动拒绝：写入原始水位键 " + std::to_string(u64Watermark));
            const auto optRaw =
                seed.getGeneric(MetaState::cfMeta(), keyMaxCommandVersion());
            check(optRaw.has_value() && *optRaw == strValue,
                  "B3.1 启动拒绝：原始水位键字节精确（" + std::to_string(u64Watermark) + "）");
            seed.close();
        }
        {
            // 独立只读重开：确认**持久化上下文**中水位读数为注入值（先于引擎启动）。
            MetaState reopened(makeEngineConfig(pathNode), "node-1");
            reopened.openReadOnly();
            check(reopened.maxCommandVersion() == u64Watermark,
                  "B3.1 启动拒绝：只读重开确认持久化水位 = " + std::to_string(u64Watermark));
            reopened.close();
        }
        DistributedEngine engine(config, manualMetricsComponentsForTest());
        check(!engine.start(),
              "B3.1 启动拒绝：持久化水位 " + std::to_string(u64Watermark) +
                  " > 当前最高 11 -> engine.start() 返回 false");
        engine.stop();
        // 拒绝后再次只读确认水位未被启动过程改写（排除“其它启动失败”把结论冲淡）。
        {
            MetaState after(makeEngineConfig(pathNode), "node-1");
            after.openReadOnly();
            check(after.maxCommandVersion() == u64Watermark,
                  "B3.1 启动拒绝：拒绝后水位仍为 " + std::to_string(u64Watermark));
            after.close();
        }
        fs::remove_all(pathNode);
    }

    // 真实 B1.3 成对 13：先把真实证明+水位 13 成对写入 scratch，再断言启动仍拒绝。
    {
        const fs::path pathPaired = pathRoot / "startup-refuse-wm-paired13";
        fs::remove_all(pathPaired);
        sp::Config config = makeEngineConfig(pathPaired);
        config.m_strNodeId = "node-1";
        config.m_vClusterNodes = {"node-1"};
        // 预置 RaftLog（conf@2 + 目标 4），派生真实上下文；随后关闭。
        const std::optional<RaftLog::HistoricalApplyContext> optCtx =
            buildScratchActivationContext(makeEngineConfig(pathPaired));
        check(optCtx.has_value(), "B3.1 启动拒绝(成对13)：可派生历史上下文");
        // 与 Stage A 一致的 cv13 载荷；配置与前缀 conf@2 精确一致（voters {node-1,node-2}）。
        const std::string strPairedPayload =
            sp::dumpJson({{"cv", 13},
                          {"op", "lineage_activate_write_v2"},
                          {"schema_version", 1},
                          {"domain", "lineage_write_v2"},
                          {"request_id", "req-b31-13"},
                          {"configuration",
                           sp::Json{{"conf_index", 2},
                                    {"voters", sp::Json::array({"node-1", "node-2"})},
                                    {"learners", sp::Json::array()}}}});
        bool bPairedStored = false;
        if (optCtx.has_value()) {
            namespace pair = lineage_activation_pair;
            MetaState seed(makeEngineConfig(pathPaired), "node-1");
            seed.open();
            bPairedStored =
                seed.persistFirstActivationForTest(strPairedPayload, *optCtx) ==
                MetaState::ActivationFixtureResult::kStored;
            check(bPairedStored, "B3.1 启动拒绝(成对13)：真实证明+水位 13 成对写入 kStored");
            check(seed.maxCommandVersion() == 13, "B3.1 启动拒绝(成对13)：水位为 13");
            // 可选：对真实落盘的两键做一次形状分类，要求 kActivationPairShapeValid（形状有效，
            // 但仍不构成历史 provenance）。
            const auto optProof = seed.getGeneric(MetaState::cfMeta(), kActivationRecordKey);
            const auto optWatermark =
                seed.getGeneric(MetaState::cfMeta(), keyMaxCommandVersion());
            if (optProof.has_value() && optWatermark.has_value()) {
                const pair::RawKey rawProof{pair::KeyReadState::kPresent,
                                            std::string_view(*optProof)};
                const pair::RawKey rawWatermark{pair::KeyReadState::kPresent,
                                                std::string_view(*optWatermark)};
                check(pair::classify(rawProof, rawWatermark) ==
                          pair::PairVerdict::kActivationPairShapeValid,
                      "B3.1 启动拒绝(成对13)：真实落盘两键分类为形状有效");
            } else {
                check(false, "B3.1 启动拒绝(成对13)：成对写入后两键可读");
            }
            seed.close();
        }
        if (bPairedStored) {
            DistributedEngine engine(config, manualMetricsComponentsForTest());
            check(!engine.start(),
                  "B3.1 启动拒绝(成对13)：真实成对 13 仍使 engine.start() 返回 false");
            engine.stop();
        }
        fs::remove_all(pathPaired);
    }
}

// ---- P4 B3.2：format2/format3 快照对 proof/水位**原始字节**的携带与整体替换（非 provenance）----
//
// 仅断言字节搬运/替换：源库用真实 B1.3 `persistFirstActivationForTest` 成对写入 proof+13（形状
// 有效，可与 B3.1 分类一致），再导出真实 format2 `snapshotJson` 与 format3 `exportSnapshotFile`；
// 恢复到独立目标后两键原始字节逐字节一致、水位 13、形状有效；来自**无证明**源（缺键或 legacy
// 水位）的快照恢复到曾持证明的目标后，旧证明被整体清除、无陈旧 13 键/镜像。不声明 provenance、
// 不启动 DistributedEngine、不涉及 wire/安装语义或原子性/掉电保证。
namespace {

const std::string kB32PairedPayloadConf2 =
    sp::dumpJson({{"cv", 13},
                  {"op", "lineage_activate_write_v2"},
                  {"schema_version", 1},
                  {"domain", "lineage_write_v2"},
                  {"request_id", "req-b32"},
                  {"configuration",
                   sp::Json{{"conf_index", 2},
                            {"voters", sp::Json::array({"node-1", "node-2"})},
                            {"learners", sp::Json::array()}}}});

// 读取 proof/水位原始键，返回 (proofOpt, watermarkOpt)。
std::pair<std::optional<std::string>, std::optional<std::string>> b32ReadPair(
    sp::engine::MetaState &state) {
    return {state.getGeneric(sp::engine::MetaState::cfMeta(), kActivationRecordKey),
            state.getGeneric(sp::engine::MetaState::cfMeta(),
                             sp::engine::keyMaxCommandVersion())};
}

struct B32SnapshotSource {
    std::string m_strFormat2;
    sp::engine::SnapshotFileDescriptor m_descFormat3;
    bool m_bFormat2 = false;
    bool m_bFormat3 = false;
};

}  // namespace

void testSnapshotProofWatermarkCarriageAndReplacement(const fs::path &pathRoot) {
    using namespace sp::engine;
    // 先导出的辅助：由已打开、已含目标键的 MetaState 导出两种格式。
    const auto fnExportBoth = [](MetaState &src,
                                 B32SnapshotSource *pOut) {
        pOut->m_strFormat2 = src.snapshotJson();
        sp::Json jsFmt;
        try {
            jsFmt = sp::parseJsonStrict(pOut->m_strFormat2, "format2");
        } catch (const std::exception &) {
            return;
        }
        pOut->m_bFormat2 = jsFmt.is_object() && jsFmt.value("format", 0) == 2;
        pOut->m_bFormat3 = src.exportSnapshotFile(4, 1, &pOut->m_descFormat3) &&
                           !pOut->m_descFormat3.m_strPath.empty() &&
                           pOut->m_descFormat3.m_u64Bytes > 0;
    };

    // 1) 源：真实成对 proof+13；用 B3.1 分类确认为形状有效；导出两格式。
    const fs::path pathSrc = pathRoot / "b32-src";
    fs::remove_all(pathSrc);
    const std::optional<RaftLog::HistoricalApplyContext> optCtx =
        buildScratchActivationContext(makeEngineConfig(pathSrc));
    check(optCtx.has_value(), "B3.2 源：可派生 conf@2/N=4 历史上下文");
    if (!optCtx.has_value()) return;
    B32SnapshotSource srcSnap;
    std::string strProofRawSrc;
    std::string strWatermarkRawSrc;
    {
        MetaState src(makeEngineConfig(pathSrc), "src");
        src.open();
        check(src.persistFirstActivationForTest(kB32PairedPayloadConf2, *optCtx) ==
                  MetaState::ActivationFixtureResult::kStored,
              "B3.2 源：真实 proof+13 成对写入 kStored");
        check(src.maxCommandVersion() == 13, "B3.2 源：缓存水位 13");
        // 无关哨兵键：用于验证恢复是整体替换。
        check(src.putGeneric(MetaState::cfMeta(), "b32/sentinel", "src-sentinel"),
              "B3.2 源：写哨兵键");
        const auto [optProof, optWatermark] = b32ReadPair(src);
        check(optProof.has_value() && optWatermark.has_value(),
              "B3.2 源：两键可读");
        if (optProof.has_value() && optWatermark.has_value()) {
            strProofRawSrc = *optProof;
            strWatermarkRawSrc = *optWatermark;
            namespace pair = lineage_activation_pair;
            const pair::RawKey rawProof{pair::KeyReadState::kPresent,
                                        std::string_view(*optProof)};
            const pair::RawKey rawWatermark{pair::KeyReadState::kPresent,
                                            std::string_view(*optWatermark)};
            check(pair::classify(rawProof, rawWatermark) ==
                      pair::PairVerdict::kActivationPairShapeValid,
                  "B3.2 源：两键分类为形状有效（B3.1）");
        }
        fnExportBoth(src, &srcSnap);
        src.close();
    }
    check(srcSnap.m_bFormat2, "B3.2 源：format2 snapshotJson 标记 format=2");
    check(srcSnap.m_bFormat3, "B3.2 源：format3 导出文件（index>=4、term>0）成功且描述符有效");
    check(!strProofRawSrc.empty() && !strWatermarkRawSrc.empty(),
          "B3.2 源：已捕获两键原始字节");
    if (!srcSnap.m_bFormat2 || !srcSnap.m_bFormat3 || strProofRawSrc.empty() ||
        strWatermarkRawSrc.empty()) return;

    // 在刚恢复的句柄上核对水位镜像，再关闭并只读重开确认持久字节。
    const auto fnAssertCarried = [&](MetaState &dst, const fs::path &pathTarget,
                                     const char *szLabel) {
        const auto [optProof, optWatermark] = b32ReadPair(dst);
        check(optProof.has_value() && *optProof == strProofRawSrc,
              std::string("B3.2 ") + szLabel + "：proof 原始字节与源一致");
        check(optWatermark.has_value() && *optWatermark == strWatermarkRawSrc,
              std::string("B3.2 ") + szLabel + "：水位原始字节与源一致");
        check(dst.maxCommandVersion() == 13, std::string("B3.2 ") + szLabel + "：缓存水位 13");
        if (optProof.has_value() && optWatermark.has_value()) {
            namespace pair = lineage_activation_pair;
            const pair::RawKey rawProof{pair::KeyReadState::kPresent,
                                        std::string_view(*optProof)};
            const pair::RawKey rawWatermark{pair::KeyReadState::kPresent,
                                            std::string_view(*optWatermark)};
            check(pair::classify(rawProof, rawWatermark) ==
                      pair::PairVerdict::kActivationPairShapeValid,
                  std::string("B3.2 ") + szLabel + "：恢复后形状有效");
        }
        dst.close();
        // 经济允许：只读重开再确认字节不变。
        MetaState again(makeEngineConfig(pathTarget), "dst");
        again.openReadOnly();
        const auto [optProofRe, optWatermarkRe] = b32ReadPair(again);
        check(optProofRe.has_value() && *optProofRe == strProofRawSrc &&
                  optWatermarkRe.has_value() && *optWatermarkRe == strWatermarkRawSrc,
              std::string("B3.2 ") + szLabel + "：只读重开后两键字节仍一致");
        again.close();
    };

    // 2) 同源携带：format2 恢复。
    {
        const fs::path pathDst = pathRoot / "b32-dst-format2";
        fs::remove_all(pathDst);
        MetaState dst(makeEngineConfig(pathDst), "dst");
        dst.open();
        check(dst.restoreSnapshotJson(srcSnap.m_strFormat2), "B3.2 format2：恢复成功");
        // 哨兵键随源快照搬入。
        const auto optSentinel = dst.getGeneric(MetaState::cfMeta(), "b32/sentinel");
        check(optSentinel.has_value() && *optSentinel == "src-sentinel",
              "B3.2 format2：哨兵键随快照搬入（整体替换语义）");
        fnAssertCarried(dst, pathDst, "format2 携带");
    }

    // 3) 同源携带：format3 文件恢复（边界匹配 4/1）。
    {
        const fs::path pathDst = pathRoot / "b32-dst-format3";
        fs::remove_all(pathDst);
        MetaState dst(makeEngineConfig(pathDst), "dst");
        dst.open();
        check(dst.restoreSnapshotFile(srcSnap.m_descFormat3, 4, 1), "B3.2 format3：恢复成功");
        fnAssertCarried(dst, pathDst, "format3 携带");
    }

    // 4) 无证明源（legacy 水位 5）恢复到曾持 proof+13 的目标：旧证明整体清除。
    {
        const fs::path pathNoProof = pathRoot / "b32-src-noproof";
        fs::remove_all(pathNoProof);
        std::string strLegacyBytes;
        std::string strNoProofFormat2;
        {
            MetaState noProof(makeEngineConfig(pathNoProof), "src");
            noProof.open();
            const std::string strLegacy =
                sp::dumpJson({{"max_command_version", 5}});
            check(noProof.putGeneric(MetaState::cfMeta(), keyMaxCommandVersion(),
                                     strLegacy),
                  "B3.2 无证明源(format2)：显式种入 legacy 水位 5");
            strLegacyBytes = strLegacy;
            // 哨兵（与含证明源不同的值，便于区分来源）。
            check(noProof.putGeneric(MetaState::cfMeta(), "b32/sentinel", "noproof-sentinel"),
                  "B3.2 无证明源(format2)：写哨兵键");
            strNoProofFormat2 = noProof.snapshotJson();
            bool bFmt2 = false;
            try {
                bFmt2 = sp::parseJsonStrict(strNoProofFormat2, "f2").value("format", 0) == 2;
            } catch (const std::exception &) {
                bFmt2 = false;
            }
            check(bFmt2, "B3.2 无证明源(format2)：format2 标记正确");
            noProof.close();
        }
        // 目标先有 proof+13（同源快照恢复），随后被无证明快照覆盖。
        const fs::path pathDst = pathRoot / "b32-dst-cleared-format2";
        fs::remove_all(pathDst);
        MetaState dst(makeEngineConfig(pathDst), "dst");
        dst.open();
        check(dst.restoreSnapshotJson(srcSnap.m_strFormat2), "B3.2 清除(format2)：目标先载入 proof+13");
        check(dst.getGeneric(MetaState::cfMeta(), kActivationRecordKey).has_value(),
              "B3.2 清除(format2)：目标确有旧证明");
        check(dst.restoreSnapshotJson(strNoProofFormat2), "B3.2 清除(format2)：无证明快照恢复成功");
        const auto [optProofAfter, optWatermarkAfter] = b32ReadPair(dst);
        check(!optProofAfter.has_value(), "B3.2 清除(format2)：旧 proof 键被整体清除");
        check(optWatermarkAfter.has_value() && *optWatermarkAfter == strLegacyBytes,
              "B3.2 清除(format2)：水位字节替换为 legacy 源（5）");
        check(dst.maxCommandVersion() == 5, "B3.2 清除(format2)：缓存水位镜像=5（无陈旧 13）");
        const auto optSentinel = dst.getGeneric(MetaState::cfMeta(), "b32/sentinel");
        check(optSentinel.has_value() && *optSentinel == "noproof-sentinel",
              "B3.2 清除(format2)：哨兵来自无证明源（整体替换）");
        dst.close();
        MetaState again(makeEngineConfig(pathDst), "dst");
        again.openReadOnly();
        const auto [optProofRe, optWatermarkRe] = b32ReadPair(again);
        check(!optProofRe.has_value() && again.maxCommandVersion() == 5 &&
                  optWatermarkRe.has_value() && *optWatermarkRe == strLegacyBytes,
              "B3.2 清除(format2)：只读重开仍无 proof、水位=5");
        again.close();
    }

    // 5) 无证明源（缺水位键）format3，边界更晚（6/2）恢复到有 proof 的目标：旧证明清除。
    {
        const fs::path pathNoProof = pathRoot / "b32-src-noproof-v3";
        fs::remove_all(pathNoProof);
        SnapshotFileDescriptor descNoProof;
        bool bExportOk = false;
        {
            MetaState noProof(makeEngineConfig(pathNoProof), "src");
            noProof.open();
            // 不种水位键（缺失）与无 proof；加一条普通无关键。
            check(noProof.putGeneric(MetaState::cfMeta(), "b32/plain", "plain-value"),
                  "B3.2 无证明源(format3)：写无关键");
            bExportOk = noProof.exportSnapshotFile(6, 2, &descNoProof) &&
                        !descNoProof.m_strPath.empty() && descNoProof.m_u64Bytes > 0;
            noProof.close();
        }
        check(bExportOk, "B3.2 无证明源(format3)：导出边界 6/2 文件成功");
        const fs::path pathDst = pathRoot / "b32-dst-cleared-format3";
        fs::remove_all(pathDst);
        MetaState dst(makeEngineConfig(pathDst), "dst");
        dst.open();
        check(dst.restoreSnapshotFile(srcSnap.m_descFormat3, 4, 1),
              "B3.2 清除(format3)：目标先载入 proof+13");
        check(dst.getGeneric(MetaState::cfMeta(), kActivationRecordKey).has_value() &&
                  dst.maxCommandVersion() == 13,
              "B3.2 清除(format3)：替换前确有旧证明和水位 13");
        check(dst.restoreSnapshotFile(descNoProof, 6, 2), "B3.2 清除(format3)：无证明 6/2 快照恢复成功");
        const auto [optProofAfter, optWatermarkAfter] = b32ReadPair(dst);
        check(!optProofAfter.has_value(), "B3.2 清除(format3)：旧 proof 键被整体清除");
        check(!optWatermarkAfter.has_value(), "B3.2 清除(format3)：水位键缺失（不复用旧 13）");
        check(dst.maxCommandVersion() == cmd::kCommandVersionBaseline,
              "B3.2 清除(format3)：缓存水位镜像回落基线（无陈旧 13）");
        check(dst.getGeneric(MetaState::cfMeta(), "b32/plain").has_value(),
              "B3.2 清除(format3)：无证明源无关键随快照搬入");
        dst.close();
        MetaState again(makeEngineConfig(pathDst), "dst");
        again.openReadOnly();
        const auto [optProofRe, optWatermarkRe] = b32ReadPair(again);
        check(!optProofRe.has_value() && !optWatermarkRe.has_value() &&
                  again.maxCommandVersion() == cmd::kCommandVersionBaseline,
              "B3.2 清除(format3)：只读重开仍无 proof、水位为基线");
        again.close();
    }
}

// ---- P4 B3.3：激活成对键 ↔ 保留条目/历史上下文 的绑定判定（纯离线 `verify`，非 provenance）----
//
// 冻结 API（source lane）：`engine/lineage_activation_binding.h` 的
// `lineage_activation_binding::verify(RawKey proof, RawKey watermark, const LogEntry*, const
// HistoricalApplyContext*)` 返回 `BindingVerdict`。本夹具只验证“形状有效的成对键 + 精确保留
// 条目 + 已核验历史上下文”三者是否自洽；不声明 provenance/鉴权/原子跨库读取/运行时准入。
//
// 现场一律 sealed：先以可写 RaftLog 预置并 close，再只读打开派生 context/entry 后 close，最后
// 用独立 MetaState 成对写入并捕获原始字节后 close；判定阶段不再持有任何打开库。
namespace {

// Stage A 形状载荷（conf 可参数化；request_id 区分内容）。
std::string b33Payload(uint64_t u64ConfIndex, const std::string &strRequestId,
                       const std::vector<std::string> &vVoters) {
    sp::Json jsVoters = sp::Json::array();
    for (const std::string &strNode : vVoters) {
        jsVoters.push_back(strNode);
    }
    return sp::canonicalJson({{"cv", 13},
                              {"op", "lineage_activate_write_v2"},
                              {"schema_version", 1},
                              {"domain", "lineage_write_v2"},
                              {"request_id", strRequestId},
                              {"configuration",
                               sp::Json{{"conf_index", u64ConfIndex},
                                        {"voters", jsVoters},
                                        {"learners", sp::Json::array()}}}});
}

// 规范 proof 记录（version=1、entry_index、entry_term、payload 对象）。
std::string b33Proof(uint64_t u64EntryIndex, uint64_t u64EntryTerm,
                     const std::string &strPayload) {
    return sp::canonicalJson({{"version", 1},
                              {"entry_index", u64EntryIndex},
                              {"entry_term", u64EntryTerm},
                              {"payload", sp::parseJsonStrict(strPayload, "payload")}});
}

}  // namespace

void testActivationBindingVerifyMatrix(const fs::path &pathRoot) {
    using namespace sp::engine;
    namespace binding = lineage_activation_binding;
    namespace pair = lineage_activation_pair;
    using binding::BindingVerdict;

    const fs::path pathNode = pathRoot / "b33-binding";
    fs::remove_all(pathNode);
    sp::Config raftConfig = makeEngineConfig(pathNode);

    // 预置：seed{node-1}；conf@2；普通 3；目标 4（规范激活字节，conf@2）；**目标之后**的真实
    // 冲突 conf@5；commit=5。随后 close（sealed）。
    const std::string strTargetPayload = b33Payload(2, "req-b33", {"node-1", "node-2"});
    {
        RaftLog log(raftConfig, "node-1");
        log.open();
        bool bOk = log.seedConfState({"node-1"});
        bOk = bOk && log.append({{1, 1, "cmd-1"},
                                 {1, 2, cvActivationConfPayload(2, {"node-1", "node-2"})},
                                 {1, 3, "cmd-3"},
                                 {1, 4, strTargetPayload},
                                 {1, 5, cvActivationConfPayload(5, {"node-1"})}},
                                5);
        check(bOk, "B3.3 预置：conf@2 + 目标 4 + 之后冲突 conf@5、commit=5");
        log.close();
    }
    // 只读派生 context/entry，随后 close；捕获为值。
    std::optional<RaftLog::HistoricalApplyContext> optCtx;
    LogEntry entryTarget;
    bool bEntryOk = false;
    {
        RaftLog log(raftConfig, "node-1");
        log.openReadOnly();
        optCtx = log.historicalApplyContext(4);
        const auto optEntry = log.entryAt(4);
        if (optEntry.has_value()) {
            entryTarget = *optEntry;
            bEntryOk = true;
        }
        log.close();
    }
    check(optCtx.has_value() && optCtx->m_u64EntryIndex == 4 && optCtx->m_u64EntryTerm == 1 &&
              optCtx->m_predecessorConf.m_u64ConfIndex == 2,
          "B3.3 预置：historicalApplyContext(4)=term1/conf@2");
    check(bEntryOk && entryTarget.m_u64Index == 4 && entryTarget.m_u64Term == 1 &&
              entryTarget.m_strPayload == strTargetPayload,
          "B3.3 预置：entryAt(4) 精确、字节一致");
    if (!optCtx.has_value() || !bEntryOk) return;

    // 独立 MetaState：由真实 context 成对写入 proof+13；捕获原始字节后 close。
    std::string strProof;
    std::string strWatermark;
    {
        MetaState meta(makeEngineConfig(pathNode), "node-1");
        meta.open();
        check(meta.persistFirstActivationForTest(strTargetPayload, *optCtx) ==
                  MetaState::ActivationFixtureResult::kStored,
              "B3.3 预置：由真实 context 成对写入 proof+13");
        const auto optProof = meta.getGeneric(MetaState::cfMeta(), kActivationRecordKey);
        const auto optWm = meta.getGeneric(MetaState::cfMeta(), keyMaxCommandVersion());
        check(optProof.has_value() && optWm.has_value(), "B3.3 预置：两键可读");
        if (optProof.has_value()) strProof = *optProof;
        if (optWm.has_value()) strWatermark = *optWm;
        meta.close();
    }

    // 合法成对键 + 精确保留条目/上下文：kMatchesRetainedEntry；且判定不改变原始字节/元数据。
    const std::string strProofBefore = strProof;
    const std::string strWatermarkBefore = strWatermark;
    const LogEntry entryBefore = entryTarget;
    {
        const pair::RawKey rawProof{pair::KeyReadState::kPresent, std::string_view(strProof)};
        const pair::RawKey rawWm{pair::KeyReadState::kPresent, std::string_view(strWatermark)};
        check(binding::verify(rawProof, rawWm, &entryTarget, &*optCtx) ==
                  BindingVerdict::kMatchesRetainedEntry,
              "B3.3 合法：proof/水位/条目/上下文自洽 -> kMatchesRetainedEntry");
    }
    check(strProof == strProofBefore && strWatermark == strWatermarkBefore &&
              entryTarget.m_u64Index == entryBefore.m_u64Index &&
              entryTarget.m_u64Term == entryBefore.m_u64Term &&
              entryTarget.m_strPayload == entryBefore.m_strPayload,
          "B3.3 合法：verify 不改变 proof/水位原始字节或条目元数据");

    const pair::RawKey rawProofGood{pair::KeyReadState::kPresent, std::string_view(strProof)};
    const pair::RawKey rawWmGood{pair::KeyReadState::kPresent, std::string_view(strWatermark)};

    // term 变体（仅 proof.entry_term 改 2）-> kTermMismatch。
    {
        const std::string strP = b33Proof(4, 2, strTargetPayload);
        const pair::RawKey p{pair::KeyReadState::kPresent, std::string_view(strP)};
        check(binding::verify(p, rawWmGood, &entryTarget, &*optCtx) ==
                  BindingVerdict::kTermMismatch,
              "B3.3 term：仅 entry_term 改为 2 -> kTermMismatch");
    }
    // index 变体（仅 proof.entry_index 改 5）-> kIndexMismatch。
    {
        const std::string strP = b33Proof(5, 1, strTargetPayload);
        const pair::RawKey p{pair::KeyReadState::kPresent, std::string_view(strP)};
        check(binding::verify(p, rawWmGood, &entryTarget, &*optCtx) ==
                  BindingVerdict::kIndexMismatch,
              "B3.3 index：仅 entry_index 改为 5 -> kIndexMismatch");
    }
    // 同物理坐标但不同规范请求载荷（request_id 不同）-> kPayloadMismatch。
    {
        const std::string strOther = b33Payload(2, "req-b33-other", {"node-1", "node-2"});
        const std::string strP = b33Proof(4, 1, strOther);
        const pair::RawKey p{pair::KeyReadState::kPresent, std::string_view(strP)};
        check(binding::verify(p, rawWmGood, &entryTarget, &*optCtx) ==
                  BindingVerdict::kPayloadMismatch,
              "B3.3 payload：同坐标不同规范请求载荷 -> kPayloadMismatch");
    }
    // 非规范等价的保留载荷（语义相同但尾随空白）-> 精确字节比较 -> kPayloadMismatch。
    {
        LogEntry entryNoncanonical = entryTarget;
        entryNoncanonical.m_strPayload = strTargetPayload + " ";
        check(binding::verify(rawProofGood, rawWmGood, &entryNoncanonical, &*optCtx) ==
                  BindingVerdict::kPayloadMismatch,
              "B3.3 非规范等价：保留载荷尾随空白 -> kPayloadMismatch（字节精确）");
    }
    // 畸形 proof（非 JSON）-> kPairNotShapeValid。
    {
        const std::string strBad = "{not json";
        const pair::RawKey p{pair::KeyReadState::kPresent, std::string_view(strBad)};
        check(binding::verify(p, rawWmGood, &entryTarget, &*optCtx) ==
                  BindingVerdict::kPairNotShapeValid,
              "B3.3 形状：畸形 proof -> kPairNotShapeValid");
    }
    // 读错误（proof 侧）-> kEvidenceUnavailable。
    {
        const pair::RawKey p{pair::KeyReadState::kReadError, std::string_view{}};
        check(binding::verify(p, rawWmGood, &entryTarget, &*optCtx) ==
                  BindingVerdict::kEvidenceUnavailable,
              "B3.3 读错：proof 侧读取失败 -> kEvidenceUnavailable");
    }
    // 非 13 水位（保留 12）+ 合法 proof -> 成对形状无效 -> kPairNotShapeValid。
    {
        const std::string strWm12 = sp::dumpJson({{"max_command_version", 12}});
        const pair::RawKey w{pair::KeyReadState::kPresent, std::string_view(strWm12)};
        check(binding::verify(rawProofGood, w, &entryTarget, &*optCtx) ==
                  BindingVerdict::kPairNotShapeValid,
              "B3.3 not13：保留水位 12 -> kPairNotShapeValid");
    }
    // 缺条目 / 缺上下文 -> kEvidenceUnavailable。
    check(binding::verify(rawProofGood, rawWmGood, nullptr, &*optCtx) ==
              BindingVerdict::kEvidenceUnavailable,
          "B3.3 缺证据：pEntry=null -> kEvidenceUnavailable");
    check(binding::verify(rawProofGood, rawWmGood, &entryTarget, nullptr) ==
              BindingVerdict::kEvidenceUnavailable,
          "B3.3 缺证据：pContext=null -> kEvidenceUnavailable");

    // 前置配置不匹配：篡改 context 副本的 predecessor 为 conf@3（fixture-only），proof 仍 conf@2
    // -> kPredecessorMismatch。
    {
        RaftLog::HistoricalApplyContext ctxOther = *optCtx;
        ctxOther.m_predecessorConf.m_u64ConfIndex = 3;
        ctxOther.m_predecessorConf.m_u64CommittedIndex = 3;
        check(binding::verify(rawProofGood, rawWmGood, &entryTarget, &ctxOther) ==
                  BindingVerdict::kPredecessorMismatch,
              "B3.3 前置：context 副本改 conf@3、proof conf@2 -> kPredecessorMismatch");
        ctxOther = *optCtx;
        ctxOther.m_predecessorConf.m_vVoters = {"node-1"};
        ctxOther.m_predecessorConf.m_vLearners = {"node-2"};
        check(binding::verify(rawProofGood, rawWmGood, &entryTarget, &ctxOther) ==
                  BindingVerdict::kPredecessorMismatch,
              "B3.3 前置：成员相同但 voter/learner 角色不同 -> kPredecessorMismatch");
    }
    // 播种 conf0（自洽）被拒：proof 与 context 的自洽 conf_index=committed=0（provisional 播种）
    // -> 前置证据不匹配（fixture-only 构造；保持条目字节和其余坐标一致）。
    {
        const std::string strPayload0 = b33Payload(0, "req-b33-conf0", {"node-1"});
        const std::string strProof0 = b33Proof(4, 1, strPayload0);
        RaftLog::HistoricalApplyContext ctx0 = *optCtx;
        ctx0.m_predecessorConf.m_u64ConfIndex = 0;
        ctx0.m_predecessorConf.m_u64CommittedIndex = 0;
        ctx0.m_predecessorConf.m_vVoters = {"node-1"};
        ctx0.m_predecessorConf.m_vLearners.clear();
        const LogEntry entry0{entryTarget.m_u64Term, entryTarget.m_u64Index, strPayload0};
        const pair::RawKey p{pair::KeyReadState::kPresent, std::string_view(strProof0)};
        check(binding::verify(p, rawWmGood, &entry0, &ctx0) ==
                  BindingVerdict::kPredecessorMismatch,
              "B3.3 conf0：自洽播种子配置仍不得匹配（provisional 拒绝）");
    }

    // 实际压缩目标 -> context 不可用（sealed 只读观察），以 null 上下文 -> kEvidenceUnavailable。
    // 用独立 scratch：预置同样的前缀与目标，压缩到索引 4 后 seal，再只读确认不可用。
    {
        const fs::path pathCompact = pathRoot / "b33-compacted";
        fs::remove_all(pathCompact);
        sp::Config compactConfig = makeEngineConfig(pathCompact);
        {
            RaftLog log(compactConfig, "node-1");
            log.open();
            bool bOk = log.seedConfState({"node-1"});
            bOk = bOk && log.append({{1, 1, "cmd-1"},
                                     {1, 2, cvActivationConfPayload(2, {"node-1", "node-2"})},
                                     {1, 3, "cmd-3"},
                                     {1, 4, strTargetPayload}},
                                    4);
            bOk = bOk && log.saveSnapshot("{}", 4, 1);  // 压缩到 4：目标条目与前缀被丢弃
            check(bOk, "B3.3 压缩：预置并压缩到索引 4");
            log.close();
        }
        std::optional<RaftLog::HistoricalApplyContext> optCtxCompacted;
        bool bEntryCompacted = false;
        {
            RaftLog log(compactConfig, "node-1");
            log.openReadOnly();
            optCtxCompacted = log.historicalApplyContext(4);
            bEntryCompacted = log.entryAt(4).has_value();
            log.close();
        }
        check(!optCtxCompacted.has_value() && !bEntryCompacted,
              "B3.3 压缩：目标已压缩 -> context/entry 不可用");
        check(binding::verify(rawProofGood, rawWmGood, nullptr, nullptr) ==
                  BindingVerdict::kEvidenceUnavailable,
              "B3.3 压缩：证据不可用时 -> kEvidenceUnavailable");
    }
}

// ---- P4 B3.4b：MetaState::readActivationPairEvidence 只读成对读取（状态/字节/上限）----
//
// 只测读取缝的状态折算与精确字节：未打开/已关闭 -> 两键 kReadError；两键缺失 -> kAbsent；
// 存在（含空串）-> kPresent + 精确字节；超上限 -> kTooLarge（不截断）。仅测试面，无运行期消费者，
// 不声明跨库保证/权威，也不做假造的磁盘读故障（failNextBatch 是写失败，不是读失败）。
void testReadActivationPairEvidenceStates(const fs::path &pathRoot) {
    using namespace sp::engine;
    using ReadState = MetaState::ActivationKeyReadState;

    // 1) 未打开：两键均 kReadError。
    {
        const fs::path pathUnopened = pathRoot / "b34b-unopened";
        fs::remove_all(pathUnopened);
        MetaState unopened(makeEngineConfig(pathUnopened), "node-1");
        const MetaState::ActivationPairRead read = unopened.readActivationPairEvidence();
        check(read.m_proof.m_eState == ReadState::kReadError &&
                  read.m_watermark.m_eState == ReadState::kReadError,
              "B3.4b 未打开：两键均 kReadError");
    }
    // 2) 已打开后关闭：两键均 kReadError（生命周期稳定；调用方排除并发 open/close）。
    {
        const fs::path pathClosed = pathRoot / "b34b-closed";
        fs::remove_all(pathClosed);
        MetaState closed(makeEngineConfig(pathClosed), "node-1");
        closed.open();
        closed.close();
        const MetaState::ActivationPairRead read = closed.readActivationPairEvidence();
        check(read.m_proof.m_eState == ReadState::kReadError &&
                  read.m_watermark.m_eState == ReadState::kReadError,
              "B3.4b 已关闭：两键均 kReadError");
    }
    // 3) 两键缺失（新库无键）：均 kAbsent。
    {
        const fs::path pathAbsent = pathRoot / "b34b-absent";
        fs::remove_all(pathAbsent);
        MetaState absent(makeEngineConfig(pathAbsent), "node-1");
        absent.open();
        const MetaState::ActivationPairRead read = absent.readActivationPairEvidence();
        // 新库可能仍有 legacy 水位键？不应有：此处断言 proof 缺失；水位若存在必须是基线之外不假设。
        check(read.m_proof.m_eState == ReadState::kAbsent, "B3.4b 缺失：proof 键 kAbsent");
        check(read.m_watermark.m_eState == ReadState::kAbsent,
              "B3.4b 缺失：水位键 kAbsent（新库未写）");
        absent.close();
    }
    // 4) 存在但空串：kPresent + 空字节（不折叠成缺失）。
    {
        const fs::path pathEmpty = pathRoot / "b34b-empty";
        fs::remove_all(pathEmpty);
        MetaState empty(makeEngineConfig(pathEmpty), "node-1");
        empty.open();
        check(empty.putGeneric(MetaState::cfMeta(), kActivationRecordKey, ""),
              "B3.4b 空串：写入空 proof");
        check(empty.putGeneric(MetaState::cfMeta(), keyMaxCommandVersion(), ""),
              "B3.4b 空串：写入空水位");
        const MetaState::ActivationPairRead read = empty.readActivationPairEvidence();
        check(read.m_proof.m_eState == ReadState::kPresent && read.m_proof.m_strBytes.empty(),
              "B3.4b 空串：proof 为 kPresent 且空字节");
        check(read.m_watermark.m_eState == ReadState::kPresent &&
                  read.m_watermark.m_strBytes.empty(),
              "B3.4b 空串：水位为 kPresent 且空字节");
        empty.close();
    }
    // 5) 超上限：proof 128KiB+1、水位 257 字节 -> kTooLarge（不截断、不返回字节）。
    {
        const fs::path pathBig = pathRoot / "b34b-oversize";
        fs::remove_all(pathBig);
        MetaState big(makeEngineConfig(pathBig), "node-1");
        big.open();
        check(big.putGeneric(MetaState::cfMeta(), kActivationRecordKey,
                             std::string(128 * 1024 + 1, 'x')),
              "B3.4b 超限：写入 >128KiB 的 proof");
        check(big.putGeneric(MetaState::cfMeta(), keyMaxCommandVersion(),
                             std::string(257, '9')),
              "B3.4b 超限：写入 257 字节的水位");
        const MetaState::ActivationPairRead read = big.readActivationPairEvidence();
        check(read.m_proof.m_eState == ReadState::kTooLarge && read.m_proof.m_strBytes.empty(),
              "B3.4b 超限：proof kTooLarge 且不返回字节");
        check(read.m_watermark.m_eState == ReadState::kTooLarge &&
                  read.m_watermark.m_strBytes.empty(),
              "B3.4b 超限：水位 kTooLarge 且不返回字节");
        big.close();
    }
    // 6) 真实成对 present：B1.3 夹具写入 proof+13，读取两键精确字节与存量一致，分类形状有效；
    //    只读重开仍一致（冷读）。
    {
        const fs::path pathPaired = pathRoot / "b34b-paired";
        fs::remove_all(pathPaired);
        const std::optional<RaftLog::HistoricalApplyContext> optCtx =
            buildScratchActivationContext(makeEngineConfig(pathPaired));
        check(optCtx.has_value(), "B3.4b 成对：可派生历史上下文");
        std::string strProofStored;
        std::string strWatermarkStored;
        if (optCtx.has_value()) {
            MetaState meta(makeEngineConfig(pathPaired), "node-1");
            meta.open();
            check(meta.persistFirstActivationForTest(
                      sp::canonicalJson(
                          {{"cv", 13},
                           {"op", "lineage_activate_write_v2"},
                           {"schema_version", 1},
                           {"domain", "lineage_write_v2"},
                           {"request_id", "req-b34b"},
                           {"configuration",
                            sp::Json{{"conf_index", 2},
                                     {"voters", sp::Json::array({"node-1", "node-2"})},
                                     {"learners", sp::Json::array()}}}}),
                      *optCtx) == MetaState::ActivationFixtureResult::kStored,
                  "B3.4b 成对：真实 proof+13 写入 kStored");
            const auto optProof = meta.getGeneric(MetaState::cfMeta(), kActivationRecordKey);
            const auto optWm = meta.getGeneric(MetaState::cfMeta(), keyMaxCommandVersion());
            if (optProof.has_value()) strProofStored = *optProof;
            if (optWm.has_value()) strWatermarkStored = *optWm;
            const MetaState::ActivationPairRead read = meta.readActivationPairEvidence();
            check(read.m_proof.m_eState == ReadState::kPresent &&
                      read.m_proof.m_strBytes == strProofStored,
                  "B3.4b 成对：proof kPresent 且字节与存量精确一致");
            check(read.m_watermark.m_eState == ReadState::kPresent &&
                      read.m_watermark.m_strBytes == strWatermarkStored,
                  "B3.4b 成对：水位 kPresent 且字节与存量精确一致");
            check(!read.m_watermark.m_strBytes.empty() &&
                      sp::parseJsonStrict(read.m_watermark.m_strBytes, "wm")
                              .value("max_command_version", 0ULL) == 13,
                  "B3.4b 成对：水位精确为 13");
            meta.close();
        }
        // 只读重开（冷读）仍成对一致。
        if (!strProofStored.empty() && !strWatermarkStored.empty()) {
            MetaState ro(makeEngineConfig(pathPaired), "node-1");
            ro.openReadOnly();
            const MetaState::ActivationPairRead readRo = ro.readActivationPairEvidence();
            check(readRo.m_proof.m_eState == ReadState::kPresent &&
                      readRo.m_proof.m_strBytes == strProofStored &&
                      readRo.m_watermark.m_eState == ReadState::kPresent &&
                      readRo.m_watermark.m_strBytes == strWatermarkStored,
                  "B3.4b 成对：只读重开冷读两键字节一致");
            ro.close();
        }
    }
}

// ---- P4 B3.5：跨库（MetaState 成对键 + 已封存 RaftLog）绑定的观测折算（仅测试辅助）----
//
// 仅测试：在**独占、测试自有**的一次性根上，全部写入方先关闭；读取时只用只读句柄。既不是
// 通用写者排除，也不使用 InstanceLock / CLI / 运行期 API。每份观测**各调用一次** B3.4 读取缝与
// B3.3 `verify`。不声明启动准入、不接受 checkpoint-behind、不模拟掉电/在途、不做跨库原子性断言。
namespace {

// 观测结论：与 Raft `lastApplied` 检查点的关系单列（不折叠进匹配/不可用）。
enum class B35Outcome {
    kMatchesCheckpointReached,  // 绑定匹配且 lastApplied >= 目标条目索引（更高检查点同样算到达）
    kMatchesCheckpointBehind,   // 绑定匹配但 lastApplied < 目标条目索引（B2.5 类似窗口，未接受）
    kNoMatch,                   // 形状/内容不匹配，或成对键缺失/超限
    kUnavailable,               // 读错误、条目/上下文不可用（含安装标记/压缩/缺口）
};

struct B35ObserverView {
    B35Outcome m_eOutcome = B35Outcome::kUnavailable;
    uint64_t m_u64LastApplied = 0;
    uint64_t m_u64Commit = 0;
    uint64_t m_u64LastIndex = 0;
    uint64_t m_u64SnapshotIndex = 0;
};

// 在给定根上做一次观测：MetaState 只读一次成对读取 + RaftLog 只读一次历史证据；两侧各一次。
// MetaState 与 RaftLog 分别位于 <root>/meta 与 <root>/raft，均为测试自有一次性目录且已封存。
B35ObserverView b35Observe(const fs::path &pathRoot, uint64_t u64EntryIndex) {
    using namespace sp::engine;
    namespace pair = lineage_activation_pair;
    namespace binding = lineage_activation_binding;
    B35ObserverView view;

    // 1) 成对键：先读一次；任一读取错误 -> 不可用；任一超限 -> 无匹配；任一缺失 -> 无匹配。
    MetaState::ActivationPairRead readPair;
    try {
        MetaState meta(makeEngineConfig(pathRoot), "node-1");
        meta.openReadOnly();
        readPair = meta.readActivationPairEvidence();
        meta.close();
    } catch (const std::exception &) {
        view.m_eOutcome = B35Outcome::kUnavailable;  // 元数据库缺失/损坏：不可用
        return view;
    }
    const auto fnBadState = [](const MetaState::ActivationRawKey &key) {
        return key.m_eState == MetaState::ActivationKeyReadState::kReadError;
    };
    const auto fnTooLarge = [](const MetaState::ActivationRawKey &key) {
        return key.m_eState == MetaState::ActivationKeyReadState::kTooLarge;
    };
    const auto fnAbsent = [](const MetaState::ActivationRawKey &key) {
        return key.m_eState == MetaState::ActivationKeyReadState::kAbsent;
    };
    if (fnBadState(readPair.m_proof) || fnBadState(readPair.m_watermark)) {
        view.m_eOutcome = B35Outcome::kUnavailable;
        return view;
    }
    if (fnTooLarge(readPair.m_proof) || fnTooLarge(readPair.m_watermark) ||
        fnAbsent(readPair.m_proof) || fnAbsent(readPair.m_watermark)) {
        view.m_eOutcome = B35Outcome::kNoMatch;  // 缺失/超限：无匹配（不回退镜像）
        return view;
    }

    // 2) Raft 证据：一次 historicalApplyEvidence + 同一只读句柄上的 lastApplied/边界读取。
    std::optional<RaftLog::HistoricalApplyEvidence> optEvidence;
    try {
        RaftLog log(makeEngineConfig(pathRoot), "node-1");
        log.openReadOnly();
        optEvidence = log.historicalApplyEvidence(u64EntryIndex);
        view.m_u64LastApplied = log.lastApplied();
        view.m_u64Commit = log.commitIndex();
        view.m_u64LastIndex = log.lastIndex();
        view.m_u64SnapshotIndex = log.snapshotIndex();
        log.close();
    } catch (const std::exception &) {
        view.m_eOutcome = B35Outcome::kUnavailable;  // Raft 库缺失/损坏：不可用
        return view;
    }
    if (!optEvidence.has_value()) {
        view.m_eOutcome = B35Outcome::kUnavailable;  // 含安装标记/压缩/缺口：证据不可用
        return view;
    }

    // 3) 一次 verify（proof/水位 -> 条目/上下文）。
    const pair::RawKey rawProof{pair::KeyReadState::kPresent,
                                std::string_view(readPair.m_proof.m_strBytes)};
    const pair::RawKey rawWm{pair::KeyReadState::kPresent,
                             std::string_view(readPair.m_watermark.m_strBytes)};
    const binding::BindingVerdict verdict = binding::verify(
        rawProof, rawWm, &optEvidence->m_entry, &optEvidence->m_context);
    if (verdict != binding::BindingVerdict::kMatchesRetainedEntry) {
        view.m_eOutcome = B35Outcome::kNoMatch;
        return view;
    }
    // 检查点关系：lastApplied >= 目标即“已到达”（更高检查点不是不匹配）；严格小于才是“落后”。
    if (view.m_u64LastApplied >= u64EntryIndex) {
        view.m_eOutcome = B35Outcome::kMatchesCheckpointReached;
    } else {
        view.m_eOutcome = B35Outcome::kMatchesCheckpointBehind;
    }
    return view;
}

}  // namespace

void testCrossStoreBindingObservation(const fs::path &pathRoot) {
    using namespace sp::engine;

    // 一次性根：conf@4（index 4）+ 规范激活目标（index 5，conf@4）；commit=5、lastApplied=4。
    const fs::path pathNode = pathRoot / "b35-cross-store";
    fs::remove_all(pathNode);
    // 载荷配置必须与前置 conf@4 的成员集逐项一致（voters {node-1,node-2}）。
    const std::string strTargetPayload = b33Payload(4, "req-b35", {"node-1", "node-2"});
    {
        RaftLog log(makeEngineConfig(pathNode), "node-1");
        log.open();
        bool bOk = log.seedConfState({"node-1"});
        bOk = bOk && log.append({{1, 1, "cmd-1"},
                                 {1, 2, "cmd-2"},
                                 {1, 3, "cmd-3"},
                                 {1, 4, cvActivationConfPayload(4, {"node-1", "node-2"})},
                                 {1, 5, strTargetPayload}},
                                5);
        bOk = bOk && log.setLastApplied(4);  // 检查点落后于目标 N=5
        check(bOk, "B3.5 预置：conf@4 + 目标 5、commit=5、lastApplied=4");
        log.close();
    }
    // 真实上下文派生 + B1.3 成对 proof+13（独立 MetaState，随后关闭）。
    std::string strProof;
    std::string strWatermark;
    std::string strFormat2;
    {
        std::optional<RaftLog::HistoricalApplyEvidence> optEvidence;
        {
            RaftLog log(makeEngineConfig(pathNode), "node-1");
            log.openReadOnly();
            optEvidence = log.historicalApplyEvidence(5);
            log.close();
        }
        check(optEvidence.has_value() && optEvidence->m_entry.m_u64Index == 5 &&
                  optEvidence->m_context.m_u64EntryIndex == 5 &&
                  optEvidence->m_context.m_predecessorConf.m_u64ConfIndex == 4,
              "B3.5 预置：historicalApplyEvidence(5) 条目 5、前置 conf@4");
        if (optEvidence.has_value()) {
            MetaState meta(makeEngineConfig(pathNode), "node-1");
            meta.open();
            const auto eStored = meta.persistFirstActivationForTest(strTargetPayload,
                                                                    optEvidence->m_context);
            check(eStored == MetaState::ActivationFixtureResult::kStored,
                  "B3.5 预置：真实 proof+13 写入 kStored");
            const auto optProof = meta.getGeneric(MetaState::cfMeta(), kActivationRecordKey);
            const auto optWm = meta.getGeneric(MetaState::cfMeta(), keyMaxCommandVersion());
            if (optProof.has_value()) strProof = *optProof;
            if (optWm.has_value()) strWatermark = *optWm;
            // 供后续替换用例的真实 format2 donor（含同一 proof+13）。
            strFormat2 = meta.snapshotJson();
            meta.close();
        }
    }
    check(!strProof.empty() && !strWatermark.empty(), "B3.5 预置：捕获原始成对字节");

    // 1) checkpoint 落后：匹配但 lastApplied<目标 -> kMatchesCheckpointBehind。
    const B35ObserverView behind = b35Observe(pathNode, 5);
    check(behind.m_eOutcome == B35Outcome::kMatchesCheckpointBehind &&
              behind.m_u64LastApplied == 4 && behind.m_u64Commit == 5 &&
              behind.m_u64SnapshotIndex == 0,
          "B3.5 观测：绑定匹配但检查点落后（lastApplied=4<5）-> CheckpointBehind");
    // 读取不改变边界/尾/字节：独立只读再确认状态，并在**单独关闭/重开**的句柄上比对原始字节。
    {
        const B35ObserverView again = b35Observe(pathNode, 5);
        check(again.m_eOutcome == B35Outcome::kMatchesCheckpointBehind &&
                  again.m_u64LastApplied == behind.m_u64LastApplied &&
                  again.m_u64Commit == behind.m_u64Commit &&
                  again.m_u64LastIndex == behind.m_u64LastIndex &&
                  again.m_u64SnapshotIndex == behind.m_u64SnapshotIndex,
              "B3.5 观测：两次只读观测的检查点/边界/尾一致");
        // 检查点前：另开只读句柄比对 proof/水位原始字节仍等于捕获值（不是仅重比状态）。
        MetaState ro(makeEngineConfig(pathNode), "node-1");
        ro.openReadOnly();
        const MetaState::ActivationPairRead readBefore = ro.readActivationPairEvidence();
        ro.close();
        check(readBefore.m_proof.m_eState == MetaState::ActivationKeyReadState::kPresent &&
                  readBefore.m_proof.m_strBytes == strProof &&
                  readBefore.m_watermark.m_eState == MetaState::ActivationKeyReadState::kPresent &&
                  readBefore.m_watermark.m_strBytes == strWatermark,
              "B3.5 观测：检查点前原始成对字节仍等于捕获值");
    }

    // 2) 推进检查点到目标（写入方关闭后），sealed 只读 -> kMatchesCheckpointReached。
    {
        RaftLog log(makeEngineConfig(pathNode), "node-1");
        log.open();
        check(log.setLastApplied(5), "B3.5 推进：setLastApplied(5)");
        log.close();
    }
    const B35ObserverView reached = b35Observe(pathNode, 5);
    check(reached.m_eOutcome == B35Outcome::kMatchesCheckpointReached &&
              reached.m_u64LastApplied == 5,
          "B3.5 观测：检查点到达目标 -> kMatchesCheckpointReached");
    {
        RaftLog log(makeEngineConfig(pathNode), "node-1");
        log.open();
        check(log.append({{1, 6, "cmd-6"}}, 6) && log.setLastApplied(6),
              "B3.5 预置：后续普通条目 6 已提交且检查点为 6");
        log.close();
    }
    const B35ObserverView pastTarget = b35Observe(pathNode, 5);
    check(pastTarget.m_eOutcome == B35Outcome::kMatchesCheckpointReached &&
              pastTarget.m_u64LastApplied == 6 && pastTarget.m_u64Commit == 6,
          "B3.5 观测：检查点超过目标仍匹配 -> kMatchesCheckpointReached");
    // 检查点后：另开只读句柄比对原始字节仍等于捕获值。
    {
        MetaState roAfter(makeEngineConfig(pathNode), "node-1");
        roAfter.openReadOnly();
        const MetaState::ActivationPairRead readAfter = roAfter.readActivationPairEvidence();
        roAfter.close();
        check(readAfter.m_proof.m_eState == MetaState::ActivationKeyReadState::kPresent &&
                  readAfter.m_proof.m_strBytes == strProof &&
                  readAfter.m_watermark.m_eState == MetaState::ActivationKeyReadState::kPresent &&
                  readAfter.m_watermark.m_strBytes == strWatermark,
              "B3.5 观测：检查点后原始成对字节仍等于捕获值");
    }

    // 3) 缺失成对键：另一 一次性根（无 meta 键、无 raft 日志）-> kNoMatch（不回退镜像）。
    {
        const fs::path pathAbsent = pathRoot / "b35-absent";
        fs::remove_all(pathAbsent);
        MetaState meta(makeEngineConfig(pathAbsent), "node-1");
        meta.open();
        meta.close();
        const B35ObserverView absent = b35Observe(pathAbsent, 5);
        check(absent.m_eOutcome == B35Outcome::kNoMatch,
              "B3.5 观测：两键缺失 -> kNoMatch");
    }

    // 4) 故意装配的 scratch 磁盘形状（**非**生产快照 provenance/顺序声明）：先写安装标记（正文
    //    即同一 strFormat2，边界更早 N=3/term1），再用同一 strFormat2 恢复 MetaState；donor 含
    //    目标5 的证明（5 > 3），以隔离“仅标记”这一阻断因素。完成后是正向对照。
    {
        const fs::path pathInstall = pathRoot / "b35-install-shape";
        fs::remove_all(pathInstall);
        check(!strProof.empty(), "B3.5 安装形状：前置成对 proof 已存在");
        if (strProof.empty()) return;
        // 预置 raft：conf@4/目标5，commit=5、lastApplied=4。
        {
            RaftLog log(makeEngineConfig(pathInstall), "node-1");
            log.open();
            bool bOk = log.seedConfState({"node-1"});
            bOk = bOk && log.append({{1, 1, "cmd-1"},
                                     {1, 2, "cmd-2"},
                                     {1, 3, "cmd-3"},
                                     {1, 4, cvActivationConfPayload(4, {"node-1", "node-2"})},
                                     {1, 5, strTargetPayload}},
                                    5);
            bOk = bOk && log.setLastApplied(4);
            check(bOk, "B3.5 安装形状：预置 conf@4/目标5、commit=5、lastApplied=4");
            // 先持久化未完成安装标记（正文 = 同一 strFormat2，边界 N=3/term1）。
            check(log.saveSnapshotForInstall(strFormat2, 3, 1),
                  "B3.5 安装形状：先 saveSnapshotForInstall(strFormat2, N=3,term1) 写入标记");
            log.close();
        }
        // 再恢复 MetaState：同一 strFormat2（先放陈旧哨兵，验证整体替换）。
        {
            MetaState meta(makeEngineConfig(pathInstall), "node-1");
            meta.open();
            check(meta.putGeneric(MetaState::cfMeta(), "b35/sentinel", "stale-before-restore"),
                  "B3.5 安装形状：恢复前写陈旧哨兵");
            check(meta.restoreSnapshotJson(strFormat2),
                  "B3.5 安装形状：恢复含目标5 proof+13 的 format2 donor");
            check(!meta.getGeneric(MetaState::cfMeta(), "b35/sentinel").has_value(),
                  "B3.5 安装形状：恢复后陈旧哨兵被整体替换（不存在）");
            meta.close();
        }
        // 从独立只读句柄确认：标记存在且正文身份匹配、保留 conf@4 与目标5 仍在且已提交、meta
        // 成对原始字节仍等于源；哨兵仍不存在。
        {
            RaftLog log(makeEngineConfig(pathInstall), "node-1");
            log.openReadOnly();
            const auto optMarker = log.pendingSnapshotInstall();
            check(optMarker.has_value() && optMarker->m_u64Index == 3 && optMarker->m_u64Term == 1,
                  "B3.5 安装形状：只读确认未完成安装标记 N=3/term1");
            if (optMarker.has_value()) {
                check(log.snapshotMatchesMarker(*optMarker),
                      "B3.5 安装形状：标记正文身份与 strFormat2 一致（snapshotMatchesMarker）");
            }
            const auto optConf4 = log.entryAt(4);
            check(optConf4.has_value(), "B3.5 安装形状：保留的前置 conf@4 仍存在");
            const auto optEntry = log.entryAt(5);
            check(optEntry.has_value() && optEntry->m_strPayload == strTargetPayload,
                  "B3.5 安装形状：只读确认目标条目 5 仍保留、字节精确");
            check(log.commitIndex() >= 5, "B3.5 安装形状：目标仍已提交");
            log.close();
        }
        {
            MetaState meta(makeEngineConfig(pathInstall), "node-1");
            meta.openReadOnly();
            const MetaState::ActivationPairRead read = meta.readActivationPairEvidence();
            check(read.m_proof.m_eState == MetaState::ActivationKeyReadState::kPresent &&
                      read.m_proof.m_strBytes == strProof &&
                      read.m_watermark.m_eState == MetaState::ActivationKeyReadState::kPresent &&
                      read.m_watermark.m_strBytes == strWatermark,
                  "B3.5 安装形状：只读确认 meta 成对原始字节仍等于源");
            check(!meta.getGeneric(MetaState::cfMeta(), "b35/sentinel").has_value(),
                  "B3.5 安装形状：只读确认陈旧哨兵已被整体替换（不存在）");
            meta.close();
        }
        // 观测：成对+目标都在，但未完成安装标记 -> historicalApplyEvidence 拒绝 -> 不可用。
        const B35ObserverView blocked = b35Observe(pathInstall, 5);
        check(blocked.m_eOutcome == B35Outcome::kUnavailable,
              "B3.5 安装形状：未完成安装标记阻断观测 -> kUnavailable");

        // 正向对照：完成安装（边界 3）后标记清除、lastApplied 推进到 3，目标5 仍在（完成不压缩
        // >3 的条目）-> 同一目标匹配但检查点落后（Behind），隔离标记 vs 后缀/坏证据。
        {
            RaftLog log(makeEngineConfig(pathInstall), "node-1");
            log.open();
            check(log.completeSnapshotInstall(3),
                  "B3.5 安装形状：completeSnapshotInstall(3) 完成安装");
            log.close();
        }
        {
            RaftLog log(makeEngineConfig(pathInstall), "node-1");
            log.openReadOnly();
            check(!log.pendingSnapshotInstall().has_value(),
                  "B3.5 安装形状：完成后安装标记已清除");
            check(log.lastApplied() == 3 && log.entryAt(5).has_value(),
                  "B3.5 安装形状：完成后 lastApplied=3、目标5 仍在（未压缩）");
            log.close();
        }
        const B35ObserverView afterInstall = b35Observe(pathInstall, 5);
        check(afterInstall.m_eOutcome == B35Outcome::kMatchesCheckpointBehind &&
                  afterInstall.m_u64LastApplied == 3,
              "B3.5 安装形状：完成标记后同一目标 -> kMatchesCheckpointBehind（正向对照）");
    }
}

// ---- P4 B3.6：**测试专用**运行期节点上的证据观测（非阻塞试探两把锁 + 发布检查点）----
//
// 仅在测试 TU 内实现，`RaftNode` 以友元声明授权其访问少量私有锁/发布状态；无生产公开访问器。
// 本类**借用**由测试 owner 创建并保证存活的 `RaftNode`/`MetaState` 生命周期（不拥有它们）。
// 观测器在**外层生命周期门**（互斥 + 状态）后依次 `try_to_lock` `m_mtxApply` 与 `m_mtxRaft`：
// 任一被占即立刻 Busy（不等待、不重试；per-store 读取仍可阻塞在存储上，不给墙钟保证）。只有同时
// 持有三者后才做一次 B3.4 成对读取、一次 `historicalApplyEvidence`，并**直接读** `m_u64LastApplied`
// （不调用会再取 `m_mtxRaft` 的 `appliedIndex()`，避免自死锁），随后释放并做一次 B3.3 `verify`。
// owner 必须在 `node.start()` 成功之后才 Open 门、在 `node.stop()`/`MetaState::close()` 之前先 Close
// 门；本类不声明并发非受控 stop 的安全性，也不是通用在线隔离/原子性保证或启动准入。
namespace sp {
namespace engine {
namespace lineage_evidence_fixture {

enum class B36Outcome { kPositive, kNoMatch, kBusy, kUnavailable };

struct B36Result {
    B36Outcome m_eOutcome = B36Outcome::kUnavailable;
    uint64_t m_u64Applied = 0;
};

class RunningEvidenceHarness {
public:
    RunningEvidenceHarness(RaftNode &node, MetaState &meta) : m_pNode(&node), m_pMeta(&meta) {}

    // 外层生命周期门：owner 在关闭节点前先 Close()，之后观测器不再触碰任何 store。
    void Open() {
        std::lock_guard<std::mutex> lkGuard(m_mtxLifecycle);
        m_bOpen = true;
    }
    void Close() {
        std::lock_guard<std::mutex> lkGuard(m_mtxLifecycle);
        m_bOpen = false;
    }

    B36Result Observe(uint64_t u64EntryIndex) {
        B36Result result;
        // 1) 外层生命周期门（非阻塞）：关闭或不持有即不可用/忙，且**不触碰 store**。
        std::unique_lock<std::mutex> lkLife(m_mtxLifecycle, std::try_to_lock);
        if (!lkLife.owns_lock()) {
            result.m_eOutcome = B36Outcome::kBusy;
            return result;
        }
        if (!m_bOpen) {
            result.m_eOutcome = B36Outcome::kUnavailable;  // 已关闭：拒绝且不读 store
            return result;
        }
        // 2) 非阻塞试探 apply 锁，再试探 raft 锁；任一忙立即返回（释放已获取的）。
        std::unique_lock<std::mutex> lkApply(m_pNode->m_mtxApply, std::try_to_lock);
        if (!lkApply.owns_lock()) {
            result.m_eOutcome = B36Outcome::kBusy;
            return result;
        }
        std::unique_lock<std::mutex> lkRaft(m_pNode->m_mtxRaft, std::try_to_lock);
        if (!lkRaft.owns_lock()) {
            result.m_eOutcome = B36Outcome::kBusy;
            return result;
        }
        // 3) 发布/故障状态：任何 uncertain 都不可用（fail closed）。日志句柄缺失、安装索引非 0
        //    （安装在途的模糊态）、在飞 apply 计数非 0 同样拒绝。
        if (m_pNode->m_pRaftLog == nullptr ||
            m_pNode->m_bApplyHalted.load() || m_pNode->m_u64ApplyFailedIndex != 0 ||
            m_pNode->m_bApplyPublishPending.load() || m_pNode->m_bSnapshotInstallPending ||
            m_pNode->m_u64SnapshotInstallIndex != 0 ||
            m_pNode->m_nApplyInFlight.load(std::memory_order_acquire) != 0) {
            result.m_eOutcome = B36Outcome::kUnavailable;
            return result;
        }
        // 4) 一次 B3.4 成对读取 + 一次证据/采样（持两把锁时）。**不得**调用会再取 m_mtxRaft 的
        //    `appliedIndex()`：直接读已受同一把锁保护的 `m_u64LastApplied`，避免自死锁。
        MetaState::ActivationPairRead readPair = m_pMeta->readActivationPairEvidence();
        std::optional<RaftLog::HistoricalApplyEvidence> optEvidence =
            m_pNode->m_pRaftLog->historicalApplyEvidence(u64EntryIndex);
        result.m_u64Applied = m_pNode->m_u64LastApplied;
        // 捕获后立即释放（避免在锁下做任意回调）。
        lkRaft.unlock();
        lkApply.unlock();
        lkLife.unlock();

        // 5) 映射状态（对已持有的值，锁外一次 verify）。先判不可用证据，再判成对键缺失：
        //    Raft 证据缺失（安装标记/压缩/缺口/坏库）永远是 Unavailable，而不是“无匹配”。
        using KeyState = MetaState::ActivationKeyReadState;
        if (!optEvidence.has_value()) {
            result.m_eOutcome = B36Outcome::kUnavailable;
            return result;
        }
        if (readPair.m_proof.m_eState == KeyState::kReadError ||
            readPair.m_watermark.m_eState == KeyState::kReadError) {
            result.m_eOutcome = B36Outcome::kUnavailable;
            return result;
        }
        if (readPair.m_proof.m_eState != KeyState::kPresent ||
            readPair.m_watermark.m_eState != KeyState::kPresent) {
            result.m_eOutcome = B36Outcome::kNoMatch;  // 缺失/超限
            return result;
        }
        namespace binding = lineage_activation_binding;
        namespace pair = lineage_activation_pair;
        const pair::RawKey rawProof{pair::KeyReadState::kPresent,
                                    std::string_view(readPair.m_proof.m_strBytes)};
        const pair::RawKey rawWm{pair::KeyReadState::kPresent,
                                 std::string_view(readPair.m_watermark.m_strBytes)};
        const binding::BindingVerdict verdict = binding::verify(
            rawProof, rawWm, &optEvidence->m_entry, &optEvidence->m_context);
        result.m_eOutcome = verdict == binding::BindingVerdict::kMatchesRetainedEntry
                                ? B36Outcome::kPositive
                                : B36Outcome::kNoMatch;
        return result;
    }

private:
    RaftNode *m_pNode = nullptr;
    MetaState *m_pMeta = nullptr;
    std::mutex m_mtxLifecycle;
    bool m_bOpen = false;
};

}  // namespace lineage_evidence_fixture
}  // namespace engine
}  // namespace sp

void testRunningEvidenceHarnessLocksAndCheckpoint(const fs::path &pathRoot) {
    using namespace sp::engine;
    namespace ev = lineage_evidence_fixture;

    const fs::path pathNode = pathRoot / "b36-harness";
    fs::remove_all(pathNode);
    sp::Config config = makeEngineConfig(pathNode);
    config.m_strNodeId = "node-1";
    // 双投票：node-2 作为真实投票者发送 AppendEntries（无需选举/tick）。
    config.m_vClusterNodes = {"node-1", "node-2"};

    // 预置 Raft：durable 双投票 conf（index0）+ 保留 raft_conf@2 + 目标4 激活字节；
    // commit=4、lastApplied=4（已应用）。
    const std::string strTargetPayload = b33Payload(2, "req-b36", {"node-1", "node-2"});
    {
        RaftLog log(config, "node-1");
        log.open();
        bool bOk = log.seedConfState({"node-1", "node-2"});
        bOk = bOk && log.append({{1, 1, "cmd-1"},
                                 {1, 2, cvActivationConfPayload(2, {"node-1", "node-2"})},
                                 {1, 3, "cmd-3"},
                                 {1, 4, strTargetPayload}},
                                4);
        bOk = bOk && log.setLastApplied(4);
        check(bOk, "B3.6 预置：双投票 conf + 保留 conf@2/目标4、commit=4、lastApplied=4");
        log.close();
    }
    // 真实 B1.3 成对 proof+13 写入独立 MetaState（供 ApplyFn 与新条目共用）。
    std::unique_ptr<MetaState> upMeta(new MetaState(makeEngineConfig(pathNode), "node-1"));
    upMeta->open();
    {
        RaftLog log(config, "node-1");
        log.openReadOnly();
        const auto optEvidence = log.historicalApplyEvidence(4);
        log.close();
        check(optEvidence.has_value(), "B3.6 预置：可派生目标4 历史证据");
        if (optEvidence.has_value()) {
            check(upMeta->persistFirstActivationForTest(strTargetPayload,
                                                        optEvidence->m_context) ==
                      MetaState::ActivationFixtureResult::kStored,
                  "B3.6 预置：真实 proof+13 写入 kStored");
        }
    }

    // 安装回调 hold 状态（RestoreFn 在 m_mtxRaft 内、quiesce 之后调用；不递归取 Raft 方法）。
    std::promise<void> installEntered;
    std::promise<void> installRelease;
    std::shared_future<void> futInstallEntered = installEntered.get_future().share();
    std::shared_future<void> futInstallRelease = installRelease.get_future().share();
    std::atomic<bool> bInstallSignaled{false};
    std::atomic<bool> bRestoredState{false};

    // ApplyFn 返回 "{}"（不重写证明）；RestoreFn 真实恢复 MetaState 后按 promise
    // 保持（m_mtxRaft 内），最终**故意返回 false** 以保留 pending（安装未完成）。
    RaftNode node(config, "node-1", nullptr,
                  [](uint64_t, const std::string &) { return std::string("{}"); },
                  []() { return std::string("{}"); },
                  [&](const std::string &strSnapshot) -> bool {
                      bRestoredState.store(upMeta->restoreSnapshotJson(strSnapshot));
                      if (!bInstallSignaled.exchange(true)) {
                          installEntered.set_value();
                      }
                      futInstallRelease.wait();  // 保持：m_mtxRaft 已持有，observer 应 Busy
                      return false;  // 故意失败以保留 pending（不 ACK）
                  });
    ev::RunningEvidenceHarness harness(node, *upMeta);
    node.start();
    harness.Open();  // 仅在 node.start() 成功后 Open

    // 正向观测（容忍后台 worker 短暂持锁所致的 kBusy：有界重试，不作固定睡眠判别；
    // 一旦得到非 Busy 结论即停止）。
    const auto fnObserveRetry = [&harness](uint64_t u64Index) {
        ev::B36Result r = harness.Observe(u64Index);
        const auto tpDeadline = std::chrono::steady_clock::now() + std::chrono::seconds(10);
        while (r.m_eOutcome == ev::B36Outcome::kBusy &&
               std::chrono::steady_clock::now() < tpDeadline) {
            std::this_thread::yield();
            r = harness.Observe(u64Index);
        }
        return r;
    };

    // 基础正向：预置条目4 成对匹配 -> kPositive，applied>=4。
    {
        const ev::B36Result r = fnObserveRetry(4);
        check(r.m_eOutcome == ev::B36Outcome::kPositive && r.m_u64Applied >= 4,
              "B3.6 正向：预置对条目4 匹配 -> kPositive");
    }

    // 用真实投票者 node-2 的 AppendEntries 触发 apply（term1、prev=4/term1、追加 term1 条目5、
    // leaderCommit=5）；无 ticker、无选举、无 force：提交/apply 由 follower 处理确定性推进。
    std::promise<void> enteredA;
    std::promise<void> releaseA;
    std::shared_future<void> futEnteredA = enteredA.get_future().share();
    std::shared_future<void> futReleaseA = releaseA.get_future().share();
    std::promise<void> enteredB;
    std::promise<void> releaseB;
    std::shared_future<void> futEnteredB = enteredB.get_future().share();
    std::shared_future<void> futReleaseB = releaseB.get_future().share();
    std::atomic<bool> bASet{false};
    std::atomic<bool> bBSet{false};
    {
        // A：before lastApplied fsync（一次性钩子）。
        node.setTestLastAppliedBeforePersist([&enteredA, &futReleaseA, &bASet]() {
            if (!bASet.exchange(true)) enteredA.set_value();
            futReleaseA.wait();
        });
        // B：after checkpoint, before publish（可能多次触发；仅首次 set_value）。
        node.setTestApplyBeforePublish([&enteredB, &futReleaseB, &bBSet]() {
            if (!bBSet.exchange(true)) {
                enteredB.set_value();
                futReleaseB.wait();
            }
        });
        AppendEntriesArgs args;
        args.m_u64Term = 1;
        args.m_strLeaderId = "node-2";
        args.m_u64PrevLogIndex = 4;
        args.m_u64PrevLogTerm = 1;
        args.m_vEntries = {{1, 5, sp::dumpJson({{"op", "put_node"}, {"node_id", "node-1"},
                                               {"endpoint", "b36-next"}, {"state", "ACTIVE"},
                                               {"voter", 1}, {"cv", 1}})}};
        args.m_u64LeaderCommit = 5;
        const auto optReply = node.handleAppendEntries(args);
        check(optReply.has_value() && optReply->m_bSuccess,
              "B3.6 触发：node-2 AppendEntries 成功追加/提交条目5");
        // 等 A 进入（apply 持 m_mtxApply；m_bApplyPublishPending 尚未置位）。
        check(futEnteredA.wait_for(std::chrono::seconds(10)) == std::future_status::ready,
              "B3.6 前置检查点：已进入 lastApplied 前钩子");
        {
            const ev::B36Result r = harness.Observe(4);
            check(r.m_eOutcome == ev::B36Outcome::kBusy,
                  "B3.6 前置检查点：观测器 Busy（apply 持有 m_mtxApply）且未读 store");
        }
        releaseA.set_value();
        // 等 B 进入（已写 lastApplied、发布前；仍持 m_mtxApply）。
        check(futEnteredB.wait_for(std::chrono::seconds(10)) == std::future_status::ready,
              "B3.6 发布前：已进入发布前钩子");
        {
            const ev::B36Result r = harness.Observe(4);
            check(r.m_eOutcome == ev::B36Outcome::kBusy,
                  "B3.6 发布前：观测器 Busy（发布前仍持 m_mtxApply）");
        }
        releaseB.set_value();
        node.setTestApplyBeforePublish(nullptr);
        node.setTestLastAppliedBeforePersist(nullptr);
    }
    // 等待真实发布：applied（harness 采样 m_u64LastApplied）到达新条目5。
    {
        bool bPublished = false;
        const auto tpDeadline = std::chrono::steady_clock::now() + std::chrono::seconds(10);
        while (std::chrono::steady_clock::now() < tpDeadline) {
            if (fnObserveRetry(4).m_u64Applied >= 5) { bPublished = true; break; }
            std::this_thread::yield();
        }
        check(bPublished, "B3.6 发布：新条目提交/发布后 applied>=5");
        check(fnObserveRetry(4).m_eOutcome == ev::B36Outcome::kPositive,
              "B3.6 发布后：条目4 仍匹配 -> kPositive");
    }

    // 安装：以真实 node-2、更晚边界 6/term1 发起 handleInstallSnapshot（异步，持 m_mtxRaft）；
    // RestoreFn 在 m_mtxRaft 内实际 restoreSnapshotJson 后按 promise 保持，最终返回 false 保留
    // pending。观测器在保持期必须 Busy；释放后因 pending -> Unavailable。
    {
        // 构造合法快照正文：scratch MetaState 格式2 + 根 `membership_conf`（conf@4 ≤ 6）。
        std::string strInstallBody;
        {
            MetaState scratch(makeEngineConfig(pathRoot / "b36-install-body"), "node-1");
            fs::remove_all(pathRoot / "b36-install-body");
            scratch.open();
            strInstallBody = scratch.snapshotJson();
            scratch.close();
            sp::Json jsBody = sp::parseJsonStrict(strInstallBody, "install body");
            RaftConfState confInstall;
            confInstall.m_u64ConfIndex = 4;
            confInstall.m_u64CommittedIndex = 4;
            confInstall.m_bSeeded = true;
            confInstall.m_vVoters = {"node-1", "node-2"};
            jsBody["membership_conf"] = sp::parseJsonStrict(encodeConfStateJson(confInstall), "conf");
            strInstallBody = sp::dumpJson(jsBody);
        }
        std::optional<bool> optInstallResult;
        std::thread thInstall;
        {
            std::promise<void> startSignal;
            std::shared_future<void> futStart = startSignal.get_future().share();
            thInstall = std::thread([&node, &optInstallResult, &strInstallBody, &startSignal]() {
                startSignal.set_value();
                optInstallResult = node.handleInstallSnapshot(1, "node-2", 6, 1, strInstallBody);
            });
            futStart.wait();
            // 等 RestoreFn 进入（持 m_mtxRaft）。
            check(futInstallEntered.wait_for(std::chrono::seconds(10)) == std::future_status::ready,
                  "B3.6 安装：RestoreFn 已进入（持 m_mtxRaft）");
            {
                const ev::B36Result r = harness.Observe(4);
                check(r.m_eOutcome == ev::B36Outcome::kBusy,
                      "B3.6 安装：RestoreFn 保持期观测器 Busy");
            }
            installRelease.set_value();  // 释放；RestoreFn 返回 false
        }
        if (thInstall.joinable()) thInstall.join();
        check(bRestoredState.load(), "B3.6 安装：MetaState 确已恢复，随后故意中止安装");
        check(optInstallResult.has_value() && !*optInstallResult,
              "B3.6 安装：handleInstallSnapshot 因 RestoreFn 返回 false 而不 ACK");
        {
            const ev::B36Result r = fnObserveRetry(4);
            check(r.m_eOutcome == ev::B36Outcome::kUnavailable,
                  "B3.6 安装：失败保留 pending -> 观测器 Unavailable");
        }
    }

    // 生命周期：显式关闭后再观测 -> Unavailable 且不触碰 store；随后 owner 停止节点/关闭 MetaState。
    {
        harness.Close();
        const ev::B36Result rClosed = harness.Observe(4);
        check(rClosed.m_eOutcome == ev::B36Outcome::kUnavailable,
              "B3.6 生命周期：关闭后观测器 Unavailable（不读 store）");
    }

    node.stop();
    upMeta->close();
    // 两个真实 close 之后：门已关闭，观测器仍拒绝且不触碰已关闭 store（非并发非受控 stop）。
    check(harness.Observe(4).m_eOutcome == ev::B36Outcome::kUnavailable,
          "B3.6 生命周期：node/MetaState 关闭后仍拒绝（不读已关闭 store）");
    // 停止写入方后才能独立只读打开；不能把并发 OpenForReadOnly 当成稳定视图。
    RaftLog logCheck(config, "node-1");
    logCheck.openReadOnly();
    const auto optMarker = logCheck.pendingSnapshotInstall();
    check(optMarker.has_value() && optMarker->m_u64Index == 6,
          "B3.6 安装：停止后只读重开，失败安装的标记仍存在");
    logCheck.close();
}

// ---- P4 完成阶段 1c：真实 Raft 启动重放驱动已提交 cv13 激活（仅测试装配）----
//
// 口径：
// - 只在测试 TU 内定义 `lineage_evidence_fixture::CommittedActivationApplyHarness`（源码侧仅为
//   它授予友元）。夹具持有真实 `DistributedEngine`（普通构造，**不调用** engine.start()），把
//   已打开的 MetaState 与 RaftNode 装到引擎的私有 m_meta/m_raft 上：legacy 走既有
//   `applyCommandChecked`，提交后回调在 `m_raft->start()` **之前**装配为引擎私有的
//   `applyCommittedActivationChecked`。正例不直接调用私有 helper，而由真实 start() 重放
//   预置的已提交日志产生。
// - 现场沿用 B2.5 的一次性结构：真实保留 raft_conf@2、目标 N=4 的规范 cv13 激活字节、
//   commit=4、lastApplied=3；MetaState 为 legacy 基线且无证明。只声明隔离夹具结果，不接入
//   真实 command accept、RPC、生产启动或快照 provenance；生产 cv13 仍禁用且默认启动水位门控
//   不变（cv13 启动拒绝由既有 B3.1 用例覆盖）。
// - 失败矩阵：载荷畸形（证据存在但 Stage A 解码失败）、历史缺失（前缀缺口使证据不可用）、
//   历史畸形（保留配置不可证）、历史不符（前置配置角色与载荷不一致）都必须停用且不写
//   proof/水位、不推进 lastApplied 检查点；注入成对批次失败则可重试且不永久停用。
// - Linux 下 fork+exec 子进程在真实引擎已写入两键之后、lastApplied fsync 之前 `_Exit`；
//   父进程核验崩溃现场（proof+13、commit=4、lastApplied=3）后，以全新的同一真实流水线重放：
//   回调恰一次、kReplayed 不重写两键、字节相等、lastApplied 持久化为 4；第二次干净重启
//   回调为 0。其它平台只报 SKIP，不伪造崩溃语义。
#if defined(__linux__)
namespace {

constexpr int kCommittedActivationCrashExitCode = 91;
constexpr int kCommittedActivationNoCrashExitCode = 92;

// 预置：seed{node-1}；conf@2；目标 N 的规范激活字节；commit=N、lastApplied=N-1。
// bGapAtThree 时故意留出索引 3 的缺口（目标 4 仍保留、已提交），使历史证据不可用。
bool seedCommittedActivationLogForTest(const sp::Config &config,
                                       const std::string &strTargetPayload,
                                       const std::string &strConfPayload,
                                       bool bGapAtThree) {
    using namespace sp::engine;
    RaftLog log(config, "node-1");
    log.open();
    std::vector<LogEntry> vEntries = {{1, 1, "cmd-1"}, {1, 2, strConfPayload}};
    if (!bGapAtThree) vEntries.push_back({1, 3, "cmd-3"});
    vEntries.push_back({1, static_cast<uint64_t>(kActivationEntryIndex), strTargetPayload});
    bool bOk = log.seedConfState({"node-1"});
    bOk = bOk && log.append(vEntries, kActivationEntryIndex);
    bOk = bOk && log.setLastApplied(kActivationEntryIndex - 1);
    log.close();
    return bOk;
}

struct Cv13PairSnapshotForTest {
    bool m_bProof = false;
    bool m_bWatermarkKey = false;
    std::string m_strProof;
    std::string m_strWatermark;
    uint64_t m_u64Watermark = 0;
    uint64_t m_u64EntryIndex = 0;
    uint64_t m_u64EntryTerm = 0;
};

Cv13PairSnapshotForTest readCv13PairForTest(sp::engine::MetaState &meta) {
    using namespace sp::engine;
    Cv13PairSnapshotForTest out;
    const auto optProof = meta.getGeneric(MetaState::cfMeta(), kActivationRecordKey);
    const auto optWatermark =
        meta.getGeneric(MetaState::cfMeta(), keyMaxCommandVersion());
    out.m_bProof = optProof.has_value();
    out.m_bWatermarkKey = optWatermark.has_value();
    if (optProof.has_value()) {
        out.m_strProof = *optProof;
        try {
            const sp::Json jsProof = sp::parseJsonStrict(*optProof, "activation proof");
            out.m_u64EntryIndex = jsProof.value("entry_index", 0ULL);
            out.m_u64EntryTerm = jsProof.value("entry_term", 0ULL);
        } catch (const std::exception &) {
            out.m_u64EntryIndex = 0;
            out.m_u64EntryTerm = 0;
        }
    }
    if (optWatermark.has_value()) out.m_strWatermark = *optWatermark;
    out.m_u64Watermark = meta.maxCommandVersion();
    return out;
}

}  // namespace

namespace sp {
namespace engine {
namespace lineage_evidence_fixture {

// 测试 only：真实 DistributedEngine + 已打开 MetaState/RaftNode 的装配夹具。
// 只在 start() 前装配提交后激活回调；不提供公开 setter，也不改变生产构造/启动路径。
class CommittedActivationApplyHarness {
public:
    explicit CommittedActivationApplyHarness(const sp::Config &config)
        : m_config(config),
          m_upEngine(std::make_unique<DistributedEngine>(
              config, manualMetricsComponentsForTest())) {}

    // 阶段 2A：仅测试使用的 construction-time retained-only 真实引擎。调用方随后必须走
    // 普通 `start()`（不是旧 Attach 隔离旁路）；私有构造/枚举只在本友元内可见。
    static std::unique_ptr<DistributedEngine> MakeRetainedOnlyFixture(const sp::Config &config) {
        return std::unique_ptr<DistributedEngine>(new DistributedEngine(
            config, manualMetricsComponentsForTest(),
            DistributedEngine::ActivationStartupMode::kRetainedOnlyFixture));
    }

    // 阶段 2B1d：本地快照恢复私有点。实际 start() 仍走引擎启动/真实 RestoreFn。
    static std::unique_ptr<DistributedEngine> MakeLocalSnapshotFixture(const sp::Config &config) {
        return std::unique_ptr<DistributedEngine>(new DistributedEngine(
            config, manualMetricsComponentsForTest(),
            DistributedEngine::ActivationStartupMode::kLocalSnapshotFixture));
    }

    ~CommittedActivationApplyHarness() { Shutdown(); }

    // 打开 fixture 自有的 MetaState，并构造 RaftNode 装入引擎私有 m_meta/m_raft。
    // RaftNode 的 legacy 回调走引擎既有 checked 包装；提交后回调在 Start() 前装配。
    void Attach(RaftTransport *pTransport = nullptr,
                bool bBindActivationProbeMeta = false) {
        m_upEngine->m_meta = std::make_unique<MetaState>(m_config, m_config.m_strNodeId);
        m_upEngine->m_meta->open();
        m_pMeta = m_upEngine->m_meta.get();
        auto upNode = std::make_unique<RaftNode>(
            m_config, m_config.m_strNodeId, pTransport,
            [this](uint64_t u64Index, const std::string &strCommand) {
                return ApplyLegacyChecked(u64Index, strCommand);
            },
            [this]() { return m_pMeta->snapshotJson(); },
            [this](const std::string &strSnapshot) {
                return m_pMeta->restoreSnapshotJson(strSnapshot);
            });
        upNode->m_fnCommittedActivationApply =
            [this](uint64_t u64Index, const std::string &strCommand,
                   const RaftLog::HistoricalApplyEvidence *pEvidence) {
                m_nCommittedCalls.fetch_add(1, std::memory_order_acq_rel);
                return ApplyCommittedActivationChecked(u64Index, strCommand, pEvidence);
            };
#ifdef SP_HAVE_NODE_RPC
        // 3A1：私有激活探测模式必须与 apply/restore 使用同一 fixture Meta，且只在 start 前绑定。
        if (bBindActivationProbeMeta) upNode->m_pActivationProbeMetaForTest = m_pMeta;
#else
        (void)bBindActivationProbeMeta;
#endif
        m_pNode = upNode.get();
        m_upEngine->m_raft = std::move(upNode);
    }

    // 只在这之后由真实 Raft 启动重放调用 applyCommitted。
    void Start() { m_pNode->start(); }

    void Shutdown() {
        if (m_upEngine == nullptr) return;
        if (m_upEngine->m_raft != nullptr) {
            m_upEngine->m_raft->stop();
            m_upEngine->m_raft.reset();
        }
        if (m_upEngine->m_meta != nullptr) {
            m_upEngine->m_meta->close();
            m_upEngine->m_meta.reset();
        }
        m_pNode = nullptr;
        m_pMeta = nullptr;
    }

    DistributedEngine &Engine() { return *m_upEngine; }
    MetaState &Meta() { return *m_pMeta; }
    RaftNode &Node() { return *m_pNode; }
    int CommittedCalls() const { return m_nCommittedCalls.load(std::memory_order_acquire); }

#ifdef SP_HAVE_NODE_RPC
    // 3A1：只转交既有私有测试入口；许可必须由真实签发器 mint，夹具不合成/不补 ACK。
    std::optional<std::pair<uint64_t, std::string>> ProposeActivationWithLineageProbeForTest(
        std::unique_ptr<LineageProbeAppendPermitForTest> upPermit) {
        return m_pNode->proposeActivationWithLineageProbeForTest(std::move(upPermit));
    }
#endif

    // 3A1：在 Raft 锁内读 live log 尾；不并发打开只读库，也不与 stop/close 重叠。
    uint64_t LiveLogLastIndexForTest() {
        if (m_upEngine->m_raft == nullptr) return 0;
        std::lock_guard<std::mutex> lkGuard(m_upEngine->m_raft->m_mtxRaft);
        return m_upEngine->m_raft->m_pRaftLog == nullptr
                   ? 0
                   : m_upEngine->m_raft->m_pRaftLog->lastIndex();
    }

private:
    std::string ApplyLegacyChecked(uint64_t u64Index, const std::string &strCommand) {
        return m_upEngine->applyCommandChecked(u64Index, strCommand);
    }
    std::string ApplyCommittedActivationChecked(
        uint64_t u64Index, const std::string &strCommand,
        const RaftLog::HistoricalApplyEvidence *pEvidence) {
        return m_upEngine->applyCommittedActivationChecked(u64Index, strCommand, pEvidence);
    }

    sp::Config m_config;
    std::unique_ptr<DistributedEngine> m_upEngine;
    MetaState *m_pMeta = nullptr;
    RaftNode *m_pNode = nullptr;
    std::atomic<int> m_nCommittedCalls{0};
};

// 2B2b：只在 start() 前把 fixture 自有的 MetaState 交给入站安装 fence；不提供生产 setter。
class InboundActivationFenceHarness {
public:
    static void Attach(RaftNode &node, MetaState &meta) {
        node.m_pActivationInstallFenceMetaForTest = &meta;
    }
    static void Detach(RaftNode &node) {
        node.m_pActivationInstallFenceMetaForTest = nullptr;
    }
};

// 2C1：仅在测试中打开自动快照的 inline 激活见证路径。
class AutomaticActivationSnapshotHarness {
public:
    static void Enable(RaftNode &node) {
        node.m_bActivationInlineSnapshotWitnessForTest = true;
    }
    static void Disable(RaftNode &node) {
        node.m_bActivationInlineSnapshotWitnessForTest = false;
    }
    static void EnableFile(RaftNode &node, MetaState &meta,
                           std::atomic<int> *pSuccessfulExports = nullptr) {
        // 文件模式与 inline 选择器互斥：只设置文件 finish 回调，不置 inline flag。
        node.m_fnFinishActivationFileSnapshotForTest =
            [&meta, pSuccessfulExports](const std::shared_ptr<SnapshotExportHandle> &handle,
                                        SnapshotFileDescriptor *pDesc) {
                const bool bOk =
                    meta.finishUniqueActivationSnapshotExportForTest(handle, pDesc);
                if (bOk && pSuccessfulExports != nullptr) {
                    pSuccessfulExports->fetch_add(1, std::memory_order_acq_rel);
                }
                return bOk;
            };
        node.setSnapshotFileRegistry(&meta.snapshotFileRegistry());
    }
    static std::optional<RaftLog::SnapshotFileRecord> SnapshotFileForTest(RaftNode &node) {
        if (node.m_pRaftLog == nullptr) return std::nullopt;
        return node.m_pRaftLog->loadSnapshotFile();
    }
    static bool LocksFreeForTest(RaftNode &node) {
        std::unique_lock<std::mutex> lkApply(node.m_mtxApply, std::try_to_lock);
        if (!lkApply.owns_lock()) return false;
        std::unique_lock<std::mutex> lkRaft(node.m_mtxRaft, std::try_to_lock);
        return lkRaft.owns_lock();
    }
};

// 2C2a：把现有激活文件快照发布拆成 prepare/publish 两阶段的窄测试友元。
class PreparedActivationFileSnapshotHarness {
public:
    static auto Prepare(RaftLog &log, SnapshotFileDescriptor desc,
                        std::optional<std::string_view> optRequiredCarryPath = std::nullopt) {
        return log.prepareActivationFileSnapshotPublication(std::move(desc),
                                                            optRequiredCarryPath);
    }
    template <typename Token>
    static bool Publish(RaftLog &log, Token token) {
        return log.publishPreparedActivationFileSnapshot(std::move(token));
    }
};

}  // namespace lineage_evidence_fixture
}  // namespace engine
}  // namespace sp

namespace {

using sp::engine::lineage_evidence_fixture::CommittedActivationApplyHarness;

// 失败现场：目标/前置配置/缺口/期望的提交后回调次数。
struct Cv13FailureCase {
    const char *m_szLabel;
    std::string m_strTarget;
    std::string m_strConf;
    bool m_bGapAtThree = false;
    int m_nExpectedCommittedCalls = 0;
};

void runCv13FailureCase(const fs::path &pathRoot, const Cv13FailureCase &testCase) {
    using namespace sp::engine;
    const fs::path pathNode = pathRoot / "p4-1c-failure";
    fs::remove_all(pathNode);
    fs::create_directories(pathNode);
    sp::Config config = makeEngineConfig(pathNode);
    config.m_strNodeId = "node-1";
    const std::string strLabel(testCase.m_szLabel);

    check(seedCommittedActivationLogForTest(config, testCase.m_strTarget, testCase.m_strConf,
                                            testCase.m_bGapAtThree),
          "1c 失败(" + strLabel + ")：预置 conf@2/目标4、commit=4、lastApplied=3");
    {
        MetaState metaBaseline(config, "node-1");
        metaBaseline.open();
        check(metaBaseline.maxCommandVersion() == cmd::kCommandVersionBaseline &&
                  !metaBaseline.getGeneric(MetaState::cfMeta(), kActivationRecordKey)
                       .has_value(),
              "1c 失败(" + strLabel + ")：基线无证明且水位为 legacy");
        metaBaseline.close();
    }
    {
        CommittedActivationApplyHarness harness(config);
        harness.Attach();
        const uint64_t u64BatchBefore = harness.Meta().batchWriteCountForTest();
        harness.Start();
        check(harness.Engine().applyHalted() && harness.Node().applyHalted(),
              "1c 失败(" + strLabel + ")：apply 停用（引擎与 Raft 两侧）");
        check(harness.Node().appliedIndex() == kActivationEntryIndex - 1 &&
                  harness.Node().commitIndex() == kActivationEntryIndex,
              "1c 失败(" + strLabel + ")：lastApplied 仍为 3、commit 仍为 4（无检查点）");
        const Cv13PairSnapshotForTest pair = readCv13PairForTest(harness.Meta());
        check(!pair.m_bProof && !pair.m_bWatermarkKey,
              "1c 失败(" + strLabel + ")：不成对写入 proof/水位");
        check(pair.m_u64Watermark == cmd::kCommandVersionBaseline,
              "1c 失败(" + strLabel + ")：水位保持基线（不出现 13）");
        check(harness.Meta().batchWriteCountForTest() == u64BatchBefore,
              "1c 失败(" + strLabel + ")：不增加 MetaState 成功批次数");
        check(harness.CommittedCalls() == testCase.m_nExpectedCommittedCalls,
              "1c 失败(" + strLabel + ")：提交后回调次数符合候选判定（" +
                  std::to_string(testCase.m_nExpectedCommittedCalls) + "）");
        harness.Shutdown();
    }
}

// 正向：真实 start() 重放预置已提交日志，引擎自己写 proof+13 并推进检查点。
void testCommittedActivationApplyPositive(const fs::path &pathRoot) {
    using namespace sp::engine;
    namespace cv13 = lineage_cv13;
    const fs::path pathNode = pathRoot / "p4-1c-positive";
    fs::remove_all(pathNode);
    fs::create_directories(pathNode);
    sp::Config config = makeEngineConfig(pathNode);
    config.m_strNodeId = "node-1";

    const auto optPayload = cv13::encodeActivationPayload(
        {"req-1c-positive", 2, {"node-1", "node-2"}, {}});
    check(optPayload.has_value(), "1c 正向：规范激活载荷编码成功");
    if (!optPayload.has_value()) return;
    const std::string strPayload = *optPayload;
    check(seedCommittedActivationLogForTest(
              config, strPayload, cvActivationConfPayload(2, {"node-1", "node-2"}), false),
          "1c 正向：预置 conf@2/规范目标4、commit=4、lastApplied=3");
    {
        MetaState metaBaseline(config, "node-1");
        metaBaseline.open();
        const Cv13PairSnapshotForTest pair = readCv13PairForTest(metaBaseline);
        check(!pair.m_bProof && pair.m_u64Watermark == cmd::kCommandVersionBaseline,
              "1c 正向：基线无证明、水位 legacy");
        metaBaseline.close();
    }
    {
        RaftLog logCheck(config, "node-1");
        logCheck.openReadOnly();
        const auto optEvidence = logCheck.historicalApplyEvidence(kActivationEntryIndex);
        check(optEvidence.has_value() &&
                  optEvidence->m_entry.m_u64Index == kActivationEntryIndex &&
                  optEvidence->m_entry.m_u64Term == 1 &&
                  optEvidence->m_entry.m_strPayload == strPayload,
              "1c 正向：目标条目精确（idx=4/term=1/规范字节）");
        check(optEvidence.has_value() &&
                  optEvidence->m_context.m_predecessorConf.m_u64ConfIndex == 2 &&
                  optEvidence->m_context.m_predecessorConf.m_u64ConfIndex ==
                      optEvidence->m_context.m_predecessorConf.m_u64CommittedIndex,
              "1c 正向：历史前置配置为已提交 conf@2");
        check(logCheck.commitIndex() == kActivationEntryIndex &&
                  logCheck.lastApplied() == kActivationEntryIndex - 1,
              "1c 正向：预置 commit=4、lastApplied=3");
        logCheck.close();
    }
    {
        CommittedActivationApplyHarness harness(config);
        harness.Attach();
        const uint64_t u64BatchBefore = harness.Meta().batchWriteCountForTest();
        harness.Start();
        check(harness.CommittedCalls() == 1,
              "1c 正向：真实启动重放恰好调用一次提交后激活回调");
        check(!harness.Engine().applyHalted() && !harness.Node().applyHalted(),
              "1c 正向：顺利完成、未停用");
        check(harness.Node().appliedIndex() == kActivationEntryIndex &&
                  harness.Node().commitIndex() == kActivationEntryIndex,
              "1c 正向：appliedIndex==commit==4（检查点已推进）");
        const Cv13PairSnapshotForTest pair = readCv13PairForTest(harness.Meta());
        check(pair.m_bProof && pair.m_bWatermarkKey,
              "1c 正向：真实引擎写入 proof 与水位两键");
        check(pair.m_u64EntryIndex == kActivationEntryIndex && pair.m_u64EntryTerm == 1,
              "1c 正向：证明绑定 idx=4/term=1");
        check(pair.m_u64Watermark == 13, "1c 正向：水位精确为 13");
        check(harness.Meta().batchWriteCountForTest() == u64BatchBefore + 1,
              "1c 正向：成对写入恰增加 1 个成功批次");
        harness.Shutdown();
    }
    {
        MetaState metaAfter(config, "node-1");
        metaAfter.openReadOnly();
        const Cv13PairSnapshotForTest pair = readCv13PairForTest(metaAfter);
        check(pair.m_bProof && pair.m_u64Watermark == 13,
              "1c 正向：只读重开仍为 proof+13");
        metaAfter.close();
    }
    {
        RaftLog logAfter(config, "node-1");
        logAfter.openReadOnly();
        check(logAfter.lastApplied() == kActivationEntryIndex,
              "1c 正向：只读重开确认 lastApplied 已持久化为 4");
        logAfter.close();
    }
}

// 失败矩阵 + 可重试的成对批次失败。
void testCommittedActivationApplyFailureModes(const fs::path &pathRoot) {
    using namespace sp::engine;
    namespace cv13 = lineage_cv13;

    const auto optPayload = cv13::encodeActivationPayload(
        {"req-1c-failure", 2, {"node-1", "node-2"}, {}});
    check(optPayload.has_value(), "1c 失败：规范激活载荷编码成功");
    if (!optPayload.has_value()) return;
    const std::string strPayload = *optPayload;
    const std::string strValidConf = cvActivationConfPayload(2, {"node-1", "node-2"});
    const std::string strMalformedPayload = sp::dumpJson(
        {{"cv", 13},
         {"op", "lineage_activate_write_v2"},
         {"schema_version", 1},
         {"domain", "lineage_write_v2"},
         {"request_id", "bad request"},
         {"configuration",
          sp::Json{{"conf_index", 2},
                   {"voters", sp::Json::array({"node-1", "node-2"})},
                   {"learners", sp::Json::array()}}}});
    const std::string strMalformedConf =
        R"({"op":"raft_conf","cv":4,"conf":{"conf_index":2}})";
    const std::string strWrongConf = cvActivationConfPayload(2, {"node-1", "node-3"});

    const std::vector<Cv13FailureCase> vCases = {
        {"载荷畸形", strMalformedPayload, strValidConf, false, 1},
        {"历史缺失", strPayload, strValidConf, true, 1},
        {"历史畸形", strPayload, strMalformedConf, false, 1},
        {"历史不符", strPayload, strWrongConf, false, 1},
    };
    for (std::size_t nIndex = 0; nIndex < vCases.size(); ++nIndex) {
        const fs::path pathCase = pathRoot / ("p4-1c-failure-" + std::to_string(nIndex));
        runCv13FailureCase(pathCase, vCases[nIndex]);
    }

    // B3.3 规则：即使播种 conf0 自洽且载荷/日志/上下文逐项一致，conf_index=0 仍不是可证的
    // 历史前置配置。最终引擎应在专用 apply 内显式拒绝（不得只依赖 B1.3 写入方的形状判断）。
    {
        const fs::path pathConf0 = pathRoot / "p4-1c-conf0";
        fs::remove_all(pathConf0);
        fs::create_directories(pathConf0);
        sp::Config configConf0 = makeEngineConfig(pathConf0);
        configConf0.m_strNodeId = "node-1";
        const auto optConf0Payload = cv13::encodeActivationPayload(
            {"req-1c-conf0", 0, {"node-1", "node-2"}, {}});
        check(optConf0Payload.has_value(), "1c conf0：规范载荷（conf_index=0）编码成功");
        if (optConf0Payload.has_value()) {
            {
                RaftLog log(configConf0, "node-1");
                log.open();
                bool bOk = log.seedConfState({"node-1", "node-2"});
                bOk = bOk && log.append({{1, 1, "cmd-1"},
                                         {1, 2, "cmd-2"},
                                         {1, 3, "cmd-3"},
                                         {1, static_cast<uint64_t>(kActivationEntryIndex),
                                          *optConf0Payload}},
                                        kActivationEntryIndex);
                bOk = bOk && log.setLastApplied(kActivationEntryIndex - 1);
                log.close();
                check(bOk,
                      "1c conf0：预置自洽播种 conf0 + 目标4、commit=4、lastApplied=3");
            }
            {
                RaftLog log(configConf0, "node-1");
                log.openReadOnly();
                const auto optEvidence =
                    log.historicalApplyEvidence(kActivationEntryIndex);
                check(optEvidence.has_value() &&
                          optEvidence->m_context.m_predecessorConf.m_bSeeded &&
                          optEvidence->m_context.m_predecessorConf.m_u64ConfIndex == 0 &&
                          optEvidence->m_context.m_predecessorConf.m_u64CommittedIndex == 0,
                      "1c conf0：历史证据自洽地给出播种 conf0（B3.3 口径仍须拒绝）");
                log.close();
            }
            {
                CommittedActivationApplyHarness harness(configConf0);
                harness.Attach();
                const uint64_t u64BatchBefore = harness.Meta().batchWriteCountForTest();
                harness.Start();
                check(harness.Engine().applyHalted() && harness.Node().applyHalted(),
                      "1c conf0：conf_index=0 前置不得接受证明 -> apply 停用");
                check(harness.Node().appliedIndex() == kActivationEntryIndex - 1 &&
                          harness.Node().commitIndex() == kActivationEntryIndex,
                      "1c conf0：不推进 lastApplied 检查点（仍为 3）");
                const Cv13PairSnapshotForTest pair = readCv13PairForTest(harness.Meta());
                check(!pair.m_bProof && !pair.m_bWatermarkKey,
                      "1c conf0：不写 proof/水位");
                check(pair.m_u64Watermark == cmd::kCommandVersionBaseline,
                      "1c conf0：水位保持 legacy 基线");
                check(harness.Meta().batchWriteCountForTest() == u64BatchBefore,
                      "1c conf0：不增加成功批次数");
                check(harness.CommittedCalls() == 1,
                      "1c conf0：证据自洽故进入一次提交后回调，但必须被拒绝");
                harness.Shutdown();
            }
        }
    }

    // 注入下一批失败：可重试异常、不停用，随后真实 applyCommitted 重试成功。
    const fs::path pathRetry = pathRoot / "p4-1c-retry";
    fs::remove_all(pathRetry);
    fs::create_directories(pathRetry);
    sp::Config config = makeEngineConfig(pathRetry);
    config.m_strNodeId = "node-1";
    check(seedCommittedActivationLogForTest(config, strPayload, strValidConf, false),
          "1c 重试：预置 conf@2/规范目标4、commit=4、lastApplied=3");
    {
        CommittedActivationApplyHarness harness(config);
        harness.Attach();
        harness.Meta().failNextBatchForTest();
        const uint64_t u64BatchBefore = harness.Meta().batchWriteCountForTest();
        harness.Start();
        check(harness.CommittedCalls() == 1,
              "1c 重试：首次真实重放命中一次提交后回调");
        check(!harness.Engine().applyHalted() && !harness.Node().applyHalted(),
              "1c 重试：成对落盘失败不永久停用");
        check(harness.Node().appliedIndex() == kActivationEntryIndex - 1,
              "1c 重试：失败后 lastApplied 仍为 3（无检查点）");
        const Cv13PairSnapshotForTest pairFailed = readCv13PairForTest(harness.Meta());
        check(!pairFailed.m_bProof && !pairFailed.m_bWatermarkKey,
              "1c 重试：失败不留下半条 proof/水位");
        check(harness.Meta().batchWriteCountForTest() == u64BatchBefore,
              "1c 重试：失败不增加成功批次数");
        check(harness.Node().applyCommittedForTest(),
              "1c 重试：真实 applyCommitted 重试成功");
        check(harness.Node().appliedIndex() == kActivationEntryIndex,
              "1c 重试：重试后 lastApplied 推进到 4");
        const Cv13PairSnapshotForTest pairRetried = readCv13PairForTest(harness.Meta());
        check(pairRetried.m_bProof && pairRetried.m_u64Watermark == 13,
              "1c 重试：重试后 proof+13 成对写入");
        check(harness.Meta().batchWriteCountForTest() == u64BatchBefore + 1,
              "1c 重试：重试恰增加 1 个成功批次");
        check(harness.CommittedCalls() == 2,
              "1c 重试：首次失败与成功重试各调用一次提交后回调");
        harness.Shutdown();
    }
}

// 子进程：真实引擎在写完成对键之后、lastApplied fsync 之前硬退出。
int runCommittedActivationCrashChild(const fs::path &pathRoot) {
    using namespace sp::engine;
    sp::Config config = makeEngineConfig(pathRoot);
    config.m_strNodeId = "node-1";
    CommittedActivationApplyHarness harness(config);
    harness.Attach();
    harness.Node().setTestLastAppliedBeforePersist([&harness]() {
        const Cv13PairSnapshotForTest pair = readCv13PairForTest(harness.Meta());
        if (!pair.m_bProof || pair.m_u64Watermark != 13 ||
            pair.m_u64EntryIndex != kActivationEntryIndex || pair.m_u64EntryTerm != 1) {
            return;  // 两键未同时 durable：不在错误窗口退出。
        }
        std::_Exit(kCommittedActivationCrashExitCode);
    });
    harness.Start();  // 同步重放已提交条目；命中即上钩。
    return kCommittedActivationNoCrashExitCode;
}

// 崩溃 + 同一真实流水线的隔离重放。
void testCommittedActivationApplyCrashAndReplay(const fs::path &pathRoot) {
    using namespace sp::engine;
    namespace cv13 = lineage_cv13;
    const fs::path pathBase = pathRoot / "p4-1c-crash";
    fs::remove_all(pathBase);
    fs::create_directories(pathBase);
    sp::Config config = makeEngineConfig(pathBase);
    config.m_strNodeId = "node-1";

    const auto optPayload = cv13::encodeActivationPayload(
        {"req-1c-crash", 2, {"node-1", "node-2"}, {}});
    check(optPayload.has_value(), "1c 崩溃：规范激活载荷编码成功");
    if (!optPayload.has_value()) return;
    const std::string strPayload = *optPayload;
    check(seedCommittedActivationLogForTest(
              config, strPayload, cvActivationConfPayload(2, {"node-1", "node-2"}), false),
          "1c 崩溃：预置 conf@2/规范目标4、commit=4、lastApplied=3");
    {
        MetaState metaBaseline(config, "node-1");
        metaBaseline.open();
        const Cv13PairSnapshotForTest pair = readCv13PairForTest(metaBaseline);
        check(!pair.m_bProof && pair.m_u64Watermark == cmd::kCommandVersionBaseline,
              "1c 崩溃：基线无证明、水位 legacy");
        metaBaseline.close();
    }

    // 1) 子进程真实写两键后、检查点前退出。
    const std::string strRoot = pathBase.string();
    const pid_t nChild = ::fork();
    if (nChild == 0) {
        ::execl("/proc/self/exe", "engine-command_version-unit",
                "--committed-activation-crash-child", strRoot.c_str(),
                static_cast<char *>(nullptr));
        std::_Exit(127);
    }
    check(nChild > 0, "1c 崩溃：可启动独立子进程");
    if (nChild <= 0) return;
    int nStatus = 0;
    pid_t nWaited = 0;
    const auto tpDeadline = std::chrono::steady_clock::now() + std::chrono::seconds(20);
    while (nWaited == 0 && std::chrono::steady_clock::now() < tpDeadline) {
        nWaited = ::waitpid(nChild, &nStatus, WNOHANG);
        if (nWaited < 0 && errno == EINTR) nWaited = 0;
        if (nWaited == 0) std::this_thread::sleep_for(std::chrono::milliseconds(10));
    }
    bool bTimedOut = false;
    if (nWaited == 0) {
        bTimedOut = true;
        (void)::kill(nChild, SIGKILL);
        do {
            nWaited = ::waitpid(nChild, &nStatus, 0);
        } while (nWaited < 0 && errno == EINTR);
    }
    const bool bExitedClean =
        !bTimedOut && nWaited == nChild && WIFEXITED(nStatus) &&
        WEXITSTATUS(nStatus) == kCommittedActivationCrashExitCode;
    check(bExitedClean, "1c 崩溃：子进程以唯一崩溃码退出（超时不记为通过）");
    if (!bExitedClean) return;

    // 2) 崩溃现场：proof+13 已 durable；commit=4、lastApplied 仍为 3。
    Cv13PairSnapshotForTest pairAtCrash;
    {
        MetaState metaCheck(config, "node-1");
        metaCheck.openReadOnly();
        pairAtCrash = readCv13PairForTest(metaCheck);
        check(pairAtCrash.m_bProof && pairAtCrash.m_bWatermarkKey,
              "1c 崩溃：两键均已 durable");
        check(pairAtCrash.m_u64Watermark == 13 &&
                  pairAtCrash.m_u64EntryIndex == kActivationEntryIndex &&
                  pairAtCrash.m_u64EntryTerm == 1,
              "1c 崩溃：proof+水位 13、绑定 idx=4/term=1");
        metaCheck.close();
    }
    {
        RaftLog logCheck(config, "node-1");
        logCheck.openReadOnly();
        const auto optEntry = logCheck.entryAt(kActivationEntryIndex);
        check(optEntry.has_value() && optEntry->m_strPayload == strPayload,
              "1c 崩溃：目标条目精确、字节一致");
        check(logCheck.commitIndex() == kActivationEntryIndex,
              "1c 崩溃：commitIndex 仍为 4");
        check(logCheck.lastApplied() == kActivationEntryIndex - 1,
              "1c 崩溃：lastApplied 仍为 3（检查点未发生）");
        logCheck.close();
    }

    // 3) 全新的同一真实流水线重放：回调恰一次、kReplayed 零重写、检查点推进到 4。
    {
        CommittedActivationApplyHarness harness(config);
        harness.Attach();
        const uint64_t u64BatchBefore = harness.Meta().batchWriteCountForTest();
        harness.Start();
        check(harness.CommittedCalls() == 1,
              "1c 重放：真实启动重放恰好调用一次提交后回调");
        check(!harness.Engine().applyHalted() && !harness.Node().applyHalted(),
              "1c 重放：kReplayed 顺利完成、未停用");
        check(harness.Node().appliedIndex() == kActivationEntryIndex &&
                  harness.Node().commitIndex() == kActivationEntryIndex,
              "1c 重放：appliedIndex==commit==4");
        const Cv13PairSnapshotForTest pairReplay = readCv13PairForTest(harness.Meta());
        check(pairReplay.m_bProof && pairReplay.m_strProof == pairAtCrash.m_strProof,
              "1c 重放：proof 原始字节不变（零重写）");
        check(pairReplay.m_strWatermark == pairAtCrash.m_strWatermark,
              "1c 重放：水位原始字节不变");
        check(harness.Meta().batchWriteCountForTest() == u64BatchBefore,
              "1c 重放：kReplayed 不增加成功批次数");
        harness.Shutdown();
    }
    {
        MetaState metaAfter(config, "node-1");
        metaAfter.openReadOnly();
        const Cv13PairSnapshotForTest pairAfter = readCv13PairForTest(metaAfter);
        check(pairAfter.m_strProof == pairAtCrash.m_strProof &&
                  pairAfter.m_strWatermark == pairAtCrash.m_strWatermark,
              "1c 重放：只读重开两键字节仍与崩溃现场一致");
        metaAfter.close();
    }
    {
        RaftLog logAfter(config, "node-1");
        logAfter.openReadOnly();
        check(logAfter.lastApplied() == kActivationEntryIndex,
              "1c 重放：只读重开确认 lastApplied 已持久化为 4");
        logAfter.close();
    }

    // 4) 第二次干净重启不应再回调。
    {
        CommittedActivationApplyHarness harness(config);
        harness.Attach();
        const uint64_t u64BatchBefore = harness.Meta().batchWriteCountForTest();
        harness.Start();
        check(harness.CommittedCalls() == 0,
              "1c 重放：第二次干净重启回调为 0");
        check(harness.Meta().batchWriteCountForTest() == u64BatchBefore,
              "1c 重放：第二次干净重启不增加成功批次数");
        harness.Shutdown();
    }
}

void testCommittedActivationApplyRealStartupAndCrash(const fs::path &pathRoot) {
    testCommittedActivationApplyPositive(pathRoot);
    testCommittedActivationApplyFailureModes(pathRoot);
    testCommittedActivationApplyCrashAndReplay(pathRoot);
}

}  // namespace
#else   // !defined(__linux__)
void testCommittedActivationApplyRealStartupAndCrash(const fs::path &pathRoot) {
    (void)pathRoot;
    std::cout << "SKIP: 非 Linux 平台，跳过「真实引擎 cv13 启动重放/硬退出」用例\n";
}
#endif  // defined(__linux__)

// ---- P4 完成阶段 2A：私有 retained-only 真实启动（仅测试构造开关）----
//
// 口径：
// - 只通过 friend 夹具的静态成员以私有 construction-time 模式构造真实
//   `DistributedEngine`，并调用**实际** `start()`（不是阶段 1c 的 Attach 隔离旁路）。
// - 现场为单节点、配置恰好 self：持久化播种配置与保留 conf@2 都是单例 {node-1}；目标
//   N=4 的规范 cv13 字节位于已提交日志尖端，commit=N、lastApplied=N 或 N-1；无快照/安装
//   标记。proof+13 由 B1.3 写入方从真实 `historicalApplyEvidence(N)` 派生并写入 scratch；
//   所有写句柄在 start 前关闭。
// - 正向：默认普通启动仍拒绝同一对；retained-only 真启动接受，重放后检查点到达 N、proof/
//   水位原始字节不变（kReplayed 零重写）。到达（N）与落后（N-1）各一例。
// - 负向：proof-only、仅水位 13、proof 损坏/超限、保留水位 12、外来 13 proof、压缩后目标仍
//   保留、人工安装标记；均须拒绝，且只读复核 pair/marker/检查点未变。压缩/标记前先种入匹配
//   目标与有效 pair。不声明真实 IO 故障或远端 provenance。
#if defined(__linux__)
namespace {

constexpr uint64_t kRetainedActivationTarget = 4;

sp::Config makeRetainedStartupConfig(const fs::path &pathRoot) {
    sp::Config config = makeEngineConfig(pathRoot);
    config.m_strNodeId = "node-1";
    config.m_vClusterNodes = {"node-1"};  // 恰好自身：无 RPC、单节点
    return config;
}

std::string retainedActivationPayload(const std::string &strRequestId) {
    const auto optPayload = sp::engine::lineage_cv13::encodeActivationPayload(
        {strRequestId, 2, {"node-1"}, {}});
    return optPayload.value_or(std::string());
}

// 只预置日志：播种配置单例、保留 conf@2 单例、规范目标位于索引 4 尖端、commit=4。
bool seedRetainedLogOnly(const sp::Config &config, const std::string &strPayload,
                         uint64_t u64LastApplied) {
    using namespace sp::engine;
    RaftLog log(config, "node-1");
    log.open();
    bool bOk = log.seedConfState({"node-1"});
    bOk = bOk && log.append({{1, 1, "cmd-1"},
                             {1, 2, cvActivationConfPayload(2, {"node-1"})},
                             {1, 3, "cmd-3"},
                             {1, static_cast<uint64_t>(kRetainedActivationTarget), strPayload}},
                            kRetainedActivationTarget);
    bOk = bOk && log.setLastApplied(u64LastApplied);
    log.close();
    return bOk;
}

// 从真实 retained 证据派生 context，并用 B1.3 原语写入 proof+13（scratch）。
bool writeRetainedPairFromEvidence(const sp::Config &config, const std::string &strPayload,
                                   Cv13PairSnapshotForTest *pOut) {
    using namespace sp::engine;
    std::optional<RaftLog::HistoricalApplyEvidence> optEvidence;
    {
        RaftLog logRead(config, "node-1");
        logRead.openReadOnly();
        optEvidence = logRead.historicalApplyEvidence(kRetainedActivationTarget);
        logRead.close();
    }
    if (!optEvidence.has_value()) return false;
    MetaState meta(config, "node-1");
    meta.open();
    const MetaState::ActivationFixtureResult eResult =
        meta.persistFirstActivationForTest(strPayload, optEvidence->m_context);
    if (pOut != nullptr) *pOut = readCv13PairForTest(meta);
    meta.close();
    return eResult == MetaState::ActivationFixtureResult::kStored;
}

// 直接写原始键（负向形状注入）；不经过 B1.3 写入方。
bool putRawRetainedKeys(const sp::Config &config,
                        const std::optional<std::string> &optProof,
                        const std::optional<std::string> &optWatermark) {
    using namespace sp::engine;
    MetaState meta(config, "node-1");
    meta.open();
    bool bOk = true;
    if (optProof.has_value()) {
        bOk = bOk && meta.putGeneric(MetaState::cfMeta(), kActivationRecordKey, *optProof);
    }
    if (optWatermark.has_value()) {
        bOk = bOk &&
              meta.putGeneric(MetaState::cfMeta(), keyMaxCommandVersion(), *optWatermark);
    }
    meta.close();
    return bOk;
}

std::string retainedMetaSnapshotBody(const sp::Config &config) {
    using namespace sp::engine;
    MetaState meta(config, "node-1");
    meta.open();
    const std::string strBody = meta.snapshotJson();
    meta.close();
    return strBody;
}

bool compactRetainedLog(const sp::Config &config) {
    using namespace sp::engine;
    const std::string strBody = retainedMetaSnapshotBody(config);
    RaftLog log(config, "node-1");
    log.open();
    // 普通压缩走 B1.2 显式锚点路径：目标 4 仍保留且历史上下文仍可证，使“存在快照即拒绝”
    // 成为与“上下文不可用”不同的判别条件。
    const bool bOk = log.saveSnapshotWithHistoricalAnchor(strBody, 3, 1);
    log.close();
    return bOk;
}

// 人工安装标记：边界 0 的标记不会压缩日志（目标 4 仍保留、snapshotIndex 仍为 0），从而
// 单独检验“安装标记存在即拒绝”，而不是先被 snapshotIndex 分支拦下。
bool markRetainedPendingInstall(const sp::Config &config) {
    using namespace sp::engine;
    const std::string strBody = retainedMetaSnapshotBody(config);
    RaftLog log(config, "node-1");
    log.open();
    const bool bOk = log.saveSnapshotForInstall(strBody, 0, 0);
    log.close();
    return bOk;
}

bool retainedTargetStillAtTip(const sp::Config &config, const std::string &strPayload) {
    using namespace sp::engine;
    RaftLog log(config, "node-1");
    log.openReadOnly();
    const auto optEntry = log.entryAt(kRetainedActivationTarget);
    const bool bOk = optEntry.has_value() && optEntry->m_strPayload == strPayload &&
                     log.lastIndex() == kRetainedActivationTarget;
    log.close();
    return bOk;
}

// 压缩后仍可证历史（B1.2 显式锚点），用于把“存在快照即拒绝”与“上下文不可用”区分开。
bool retainedHistoricalEvidenceAvailable(const sp::Config &config,
                                         const std::string &strPayload) {
    using namespace sp::engine;
    RaftLog log(config, "node-1");
    log.openReadOnly();
    const auto optEvidence = log.historicalApplyEvidence(kRetainedActivationTarget);
    const bool bOk = optEvidence.has_value() &&
                     optEvidence->m_entry.m_strPayload == strPayload &&
                     optEvidence->m_context.m_predecessorConf.m_u64ConfIndex == 2;
    log.close();
    return bOk;
}

struct RetainedFingerprint {
    Cv13PairSnapshotForTest m_pair;
    uint64_t m_u64SnapshotIndex = 0;
    uint64_t m_u64SnapshotTerm = 0;
    uint64_t m_u64CommitIndex = 0;
    uint64_t m_u64LastApplied = 0;
    bool m_bMarker = false;
    uint64_t m_u64MarkerIndex = 0;
    uint64_t m_u64MarkerTerm = 0;
    std::string m_strMarkerSha;
};

RetainedFingerprint fingerprintRetainedStore(const sp::Config &config) {
    using namespace sp::engine;
    RetainedFingerprint out;
    {
        MetaState meta(config, "node-1");
        meta.openReadOnly();
        out.m_pair = readCv13PairForTest(meta);
        meta.close();
    }
    {
        RaftLog log(config, "node-1");
        log.openReadOnly();
        out.m_u64SnapshotIndex = log.snapshotIndex();
        out.m_u64SnapshotTerm = log.snapshotTerm();
        out.m_u64CommitIndex = log.commitIndex();
        out.m_u64LastApplied = log.lastApplied();
        const auto optMarker = log.pendingSnapshotInstall();
        out.m_bMarker = optMarker.has_value();
        if (optMarker.has_value()) {
            out.m_u64MarkerIndex = optMarker->m_u64Index;
            out.m_u64MarkerTerm = optMarker->m_u64Term;
            out.m_strMarkerSha = optMarker->m_strSha256;
        }
        log.close();
    }
    return out;
}

bool sameRetainedFingerprint(const RetainedFingerprint &left,
                             const RetainedFingerprint &right) {
    return left.m_pair.m_bProof == right.m_pair.m_bProof &&
           left.m_pair.m_bWatermarkKey == right.m_pair.m_bWatermarkKey &&
           left.m_pair.m_strProof == right.m_pair.m_strProof &&
           left.m_pair.m_strWatermark == right.m_pair.m_strWatermark &&
           left.m_pair.m_u64Watermark == right.m_pair.m_u64Watermark &&
           left.m_pair.m_u64EntryIndex == right.m_pair.m_u64EntryIndex &&
           left.m_pair.m_u64EntryTerm == right.m_pair.m_u64EntryTerm &&
           left.m_u64SnapshotIndex == right.m_u64SnapshotIndex &&
           left.m_u64SnapshotTerm == right.m_u64SnapshotTerm &&
           left.m_u64CommitIndex == right.m_u64CommitIndex &&
           left.m_u64LastApplied == right.m_u64LastApplied &&
           left.m_bMarker == right.m_bMarker &&
           left.m_u64MarkerIndex == right.m_u64MarkerIndex &&
           left.m_u64MarkerTerm == right.m_u64MarkerTerm &&
           left.m_strMarkerSha == right.m_strMarkerSha;
}

// 拒绝用例：预置成功 -> 记录指纹 -> retained-only 真启动必须失败 -> 只读复核指纹不变。
void checkRetainedStartRejected(
    const fs::path &pathNode, const std::string &strLabel,
    const std::function<bool(const sp::Config &)> &fnPrepare) {
    fs::remove_all(pathNode);
    fs::create_directories(pathNode);
    const sp::Config config = makeRetainedStartupConfig(pathNode);
    check(fnPrepare(config), "2A 拒绝(" + strLabel + ")：预置现场");
    const RetainedFingerprint before = fingerprintRetainedStore(config);
    bool bStarted = false;
    try {
        auto upEngine =
            sp::engine::lineage_evidence_fixture::CommittedActivationApplyHarness::
                MakeRetainedOnlyFixture(config);
        if (upEngine != nullptr) {
            bStarted = upEngine->start();
            if (bStarted) sp::engine::stopEngineBackgroundForTest(*upEngine);
            upEngine->stop();
        }
    } catch (const std::exception &) {
        bStarted = false;
    }
    check(!bStarted, "2A 拒绝(" + strLabel + ")：retained-only 启动必须失败");
    const RetainedFingerprint after = fingerprintRetainedStore(config);
    check(sameRetainedFingerprint(before, after),
          "2A 拒绝(" + strLabel + ")：pair/marker/检查点/提交边界均未变");
}

// 单例 retained 正向现场的自检：尖端目标、无快照/标记、单例 conf@2、检查点位置。
void checkRetainedPositiveSeed(const sp::Config &config, const std::string &strPayload,
                               uint64_t u64ExpectedLastApplied) {
    using namespace sp::engine;
    const RetainedFingerprint fingerprint = fingerprintRetainedStore(config);
    check(fingerprint.m_pair.m_bProof && fingerprint.m_pair.m_bWatermarkKey,
          "2A 正向：真实 proof 与水位键都在");
    check(fingerprint.m_pair.m_u64Watermark == 13,
          "2A 正向：水位精确为 13");
    check(fingerprint.m_pair.m_u64EntryIndex == kRetainedActivationTarget &&
              fingerprint.m_pair.m_u64EntryTerm == 1,
          "2A 正向：proof 绑定 idx=4/term=1");
    check(fingerprint.m_u64SnapshotIndex == 0 && !fingerprint.m_bMarker,
          "2A 正向：无快照、无安装标记");
    check(fingerprint.m_u64CommitIndex == kRetainedActivationTarget &&
              fingerprint.m_u64LastApplied == u64ExpectedLastApplied,
          "2A 正向：commit=4、lastApplied 为 4 或 3");
    RaftLog log(config, "node-1");
    log.openReadOnly();
    const auto optEntry = log.entryAt(kRetainedActivationTarget);
    check(optEntry.has_value() && optEntry->m_strPayload == strPayload &&
              log.lastIndex() == kRetainedActivationTarget,
          "2A 正向：规范目标精确位于已提交日志尖端");
    const auto confState = log.confState();
    check(confState.m_bSeeded && confState.m_u64ConfIndex == 0 &&
              confState.m_u64CommittedIndex == 0 &&
              confState.m_vVoters == std::vector<std::string>{"node-1"},
          "2A 正向：持久化播种配置为单例 node-1");
    const auto optEvidence = log.historicalApplyEvidence(kRetainedActivationTarget);
    check(optEvidence.has_value() &&
              optEvidence->m_entry.m_strPayload == strPayload &&
              optEvidence->m_context.m_predecessorConf.m_u64ConfIndex == 2 &&
              optEvidence->m_context.m_predecessorConf.m_u64CommittedIndex == 2 &&
              optEvidence->m_context.m_predecessorConf.m_vVoters ==
                  std::vector<std::string>{"node-1"},
          "2A 正向：历史前置配置为已提交单例 conf@2");
    log.close();
}

// 正向：到达（lastApplied=N）与落后（N-1）都必须由实际 start() 接受；默认启动仍拒绝。
void testRetainedOnlyStartupPositive(const fs::path &pathRoot) {
    using namespace sp::engine;
    using sp::engine::lineage_evidence_fixture::CommittedActivationApplyHarness;

    const std::string strPayload = retainedActivationPayload("req-retained-positive");
    check(!strPayload.empty(), "2A 正向：规范单例激活载荷编码成功");
    if (strPayload.empty()) return;

    for (const bool bBehind : {false, true}) {
        const fs::path pathNode =
            pathRoot / (bBehind ? "p4-2a-behind" : "p4-2a-reached");
        fs::remove_all(pathNode);
        fs::create_directories(pathNode);
        const sp::Config config = makeRetainedStartupConfig(pathNode);
        const uint64_t u64ExpectedLastApplied =
            bBehind ? kRetainedActivationTarget - 1 : kRetainedActivationTarget;
        const std::string strCase = bBehind ? "落后(3)" : "到达(4)";
        check(seedRetainedLogOnly(config, strPayload, u64ExpectedLastApplied),
              "2A 正向(" + strCase + ")：预置单例 conf@2/尖端目标4、commit=4、lastApplied=" +
                  std::to_string(u64ExpectedLastApplied));
        Cv13PairSnapshotForTest seededPair;
        check(writeRetainedPairFromEvidence(config, strPayload, &seededPair),
              "2A 正向(" + strCase + ")：由真实历史证据写入 B1.3 proof+13");
        check(seededPair.m_bProof && seededPair.m_u64Watermark == 13,
              "2A 正向(" + strCase + ")：scratch pair 为 proof+13");
        checkRetainedPositiveSeed(config, strPayload, u64ExpectedLastApplied);
        const RetainedFingerprint before = fingerprintRetainedStore(config);

        // 默认普通启动仍拒绝同一有效对；拒绝不得改写现场。
        bool bNormalStarted = false;
        try {
            auto upNormal = std::make_unique<DistributedEngine>(
                config, manualMetricsComponentsForTest());
            bNormalStarted = upNormal->start();
            upNormal->stop();
        } catch (const std::exception &) {
            bNormalStarted = false;
        }
        check(!bNormalStarted,
              "2A 正向(" + strCase + ")：默认普通启动仍拒绝同一有效 proof+13");
        check(sameRetainedFingerprint(before, fingerprintRetainedStore(config)),
              "2A 正向(" + strCase + ")：默认拒绝不改写 pair/检查点");

        // 私有 construction-time retained-only：走实际 start()。
        bool bStarted = false;
        uint64_t u64Applied = 0;
        Cv13PairSnapshotForTest pairAfterStart;
        {
            auto upEngine = CommittedActivationApplyHarness::MakeRetainedOnlyFixture(config);
            check(upEngine != nullptr, "2A 正向(" + strCase + ")：可构造真实 retained-only 引擎");
            if (upEngine != nullptr) {
                try {
                    bStarted = upEngine->start();
                } catch (const std::exception &) {
                    bStarted = false;
                }
                if (bStarted) {
                    stopEngineBackgroundForTest(*upEngine);
                    u64Applied = raftAppliedIndexForTest(*upEngine);
                    MetaState *pMeta = metaStateForTest(*upEngine);
                    check(pMeta != nullptr,
                          "2A 正向(" + strCase + ")：启动后 MetaState 已打开");
                    if (pMeta != nullptr) {
                        pairAfterStart = readCv13PairForTest(*pMeta);
                        check(pMeta->batchWriteCountForTest() == 0,
                              "2A 正向(" + strCase + ")：恢复未重写 MetaState 成对键");
                    }
                    std::string strReadyDetail;
                    check(!upEngine->ready(strReadyDetail),
                          "2A 正向(" + strCase + ")：隔离恢复成功不表示对外就绪");
                }
                upEngine->stop();
            }
        }
        check(bStarted, "2A 正向(" + strCase + ")：retained-only 实际 start() 成功");
        if (bStarted) {
            check(u64Applied >= kRetainedActivationTarget,
                  "2A 正向(" + strCase + ")：检查点到达目标 N=4");
            check(pairAfterStart.m_bProof &&
                      pairAfterStart.m_strProof == before.m_pair.m_strProof,
                  "2A 正向(" + strCase + ")：proof 原始字节不变（重放零重写）");
            check(pairAfterStart.m_strWatermark == before.m_pair.m_strWatermark,
                  "2A 正向(" + strCase + ")：水位原始字节不变");
        }
        const RetainedFingerprint after = fingerprintRetainedStore(config);
        check(after.m_pair.m_strProof == before.m_pair.m_strProof &&
                  after.m_pair.m_strWatermark == before.m_pair.m_strWatermark,
              "2A 正向(" + strCase + ")：只读复核 pair 字节仍与预置一致");
        check(after.m_u64LastApplied >= kRetainedActivationTarget,
              "2A 正向(" + strCase + ")：持久化检查点到达 N=4");
        check(after.m_u64CommitIndex >= kRetainedActivationTarget,
              "2A 正向(" + strCase + ")：提交边界不倒退");
    }
}

// 负向：任一不受支持的现场都必须在实际 start() 前拒绝，且只读复核现场不变。
void testRetainedOnlyStartupRejections(const fs::path &pathRoot) {
    using namespace sp::engine;
    const std::string strPayload = retainedActivationPayload("req-retained-positive");
    const std::string strForeignPayload = retainedActivationPayload("req-retained-foreign");
    check(!strPayload.empty() && !strForeignPayload.empty(),
          "2A 拒绝：规范单例激活载荷编码成功");
    if (strPayload.empty() || strForeignPayload.empty()) return;

    // 两个 scratch 源：同目标的有效 pair，以及同索引不同载荷的“外来”有效 pair。
    Cv13PairSnapshotForTest sourcePair;
    {
        const fs::path pathSource = pathRoot / "p4-2a-source";
        fs::remove_all(pathSource);
        fs::create_directories(pathSource);
        const sp::Config config = makeRetainedStartupConfig(pathSource);
        check(seedRetainedLogOnly(config, strPayload, 3),
              "2A 拒绝源：预置同目标日志");
        check(writeRetainedPairFromEvidence(config, strPayload, &sourcePair),
              "2A 拒绝源：写入同目标有效 pair");
    }
    Cv13PairSnapshotForTest foreignPair;
    {
        const fs::path pathForeign = pathRoot / "p4-2a-foreign-source";
        fs::remove_all(pathForeign);
        fs::create_directories(pathForeign);
        const sp::Config config = makeRetainedStartupConfig(pathForeign);
        check(seedRetainedLogOnly(config, strForeignPayload, 3),
              "2A 拒绝源：预置外来载荷日志");
        check(writeRetainedPairFromEvidence(config, strForeignPayload, &foreignPair),
              "2A 拒绝源：写入外来有效 pair");
    }
    const std::string strWm13 =
        sourcePair.m_bWatermarkKey ? sourcePair.m_strWatermark
                                   : std::string("{\"max_command_version\":13}");
    const std::string strWm12 = sp::dumpJson({{"max_command_version", 12}});

    checkRetainedStartRejected(
        pathRoot / "p4-2a-proof-only", "proof-only",
        [&](const sp::Config &config) {
            return seedRetainedLogOnly(config, strPayload, 3) &&
                   putRawRetainedKeys(config, sourcePair.m_strProof, std::nullopt);
        });
    checkRetainedStartRejected(
        pathRoot / "p4-2a-watermark-only", "watermark-13-only",
        [&](const sp::Config &config) {
            return seedRetainedLogOnly(config, strPayload, 3) &&
                   putRawRetainedKeys(config, std::nullopt, strWm13);
        });
    checkRetainedStartRejected(
        pathRoot / "p4-2a-corrupt-proof", "corrupt-proof",
        [&](const sp::Config &config) {
            return seedRetainedLogOnly(config, strPayload, 3) &&
                   putRawRetainedKeys(config, std::string("{not-json"), strWm13);
        });
    checkRetainedStartRejected(
        pathRoot / "p4-2a-oversize-proof", "oversize-proof",
        [&](const sp::Config &config) {
            return seedRetainedLogOnly(config, strPayload, 3) &&
                   putRawRetainedKeys(config, std::string(200 * 1024, 'x'), strWm13);
        });
    checkRetainedStartRejected(
        pathRoot / "p4-2a-reserved-12", "reserved-12",
        [&](const sp::Config &config) {
            return seedRetainedLogOnly(config, strPayload, 3) &&
                   putRawRetainedKeys(config, sourcePair.m_strProof, strWm12);
        });
    checkRetainedStartRejected(
        pathRoot / "p4-2a-corrupt-watermark", "proof-with-corrupt-watermark",
        [&](const sp::Config &config) {
            return seedRetainedLogOnly(config, strPayload, 3) &&
                   putRawRetainedKeys(config, sourcePair.m_strProof, std::string("{not-json"));
        });
    checkRetainedStartRejected(
        pathRoot / "p4-2a-foreign-proof", "foreign-13-proof",
        [&](const sp::Config &config) {
            return seedRetainedLogOnly(config, strPayload, 3) &&
                   putRawRetainedKeys(config, foreignPair.m_strProof, strWm13);
        });
    // 压缩：目标 4 仍保留；走 B1.2 显式锚点使历史仍可证，拒绝只能来自“存在快照”。
    checkRetainedStartRejected(
        pathRoot / "p4-2a-compacted", "compacted-target-retained",
        [&](const sp::Config &config) {
            return seedRetainedLogOnly(config, strPayload, 3) &&
                   writeRetainedPairFromEvidence(config, strPayload, nullptr) &&
                   compactRetainedLog(config) &&
                   retainedTargetStillAtTip(config, strPayload) &&
                   retainedHistoricalEvidenceAvailable(config, strPayload);
        });
    // 人工安装标记：边界 0 不压缩，目标 4 仍保留，单独检验标记存在即拒绝。
    checkRetainedStartRejected(
        pathRoot / "p4-2a-zero-boundary-body", "zero-boundary-inline-body",
        [&](const sp::Config &config) {
            if (!seedRetainedLogOnly(config, strPayload, 3) ||
                !writeRetainedPairFromEvidence(config, strPayload, nullptr)) return false;
            RaftLog log(config, "node-1");
            log.open();
            const bool bSaved = log.saveSnapshot("{}", 0, 0);
            log.close();
            return bSaved && retainedTargetStillAtTip(config, strPayload) &&
                   retainedHistoricalEvidenceAvailable(config, strPayload);
        });
    checkRetainedStartRejected(
        pathRoot / "p4-2a-install-marker", "pending-install-target-retained",
        [&](const sp::Config &config) {
            return seedRetainedLogOnly(config, strPayload, 3) &&
                   writeRetainedPairFromEvidence(config, strPayload, nullptr) &&
                   markRetainedPendingInstall(config) &&
                   retainedTargetStillAtTip(config, strPayload);
        });
}

void testRetainedOnlyStartupOptIn(const fs::path &pathRoot) {
    testRetainedOnlyStartupPositive(pathRoot);
    testRetainedOnlyStartupRejections(pathRoot);
}

}  // namespace
#else   // !defined(__linux__)
void testRetainedOnlyStartupOptIn(const fs::path &pathRoot) {
    (void)pathRoot;
    std::cout << "SKIP: 非 Linux 平台，跳过「私有 retained-only 真实启动」用例\n";
}
#endif  // defined(__linux__)

// ---- P4 阶段 2B1a：本地激活快照见证（仅 RaftLog 测试面，无启动/远端 provenance）----
//
// 口径：
// - 只在 disposable RaftLog/MetaState 上验证冻结 API：
//   `RaftLog::saveSnapshotWithActivationWitness` / `verifyLocalActivationSnapshotWitness`
//   与 header-only `lineage_activation_snapshot::inspectInlinePair`。
// - 主现场：committed canonical 激活@4/term1、前置 conf@2 的 node set A；随后 committed
//   conf@5 的真实 set B；边界 6（≥5）且 lastApplied==boundary。pair 由 B1.3 写入方从真实
//   `historicalApplyEvidence(4)` 派生；snapshotJson 取自设置了 commit/term 的真实 MetaState。
//   所有写句柄关闭后保存见证。
// - 正向：见证保存成功、entry4 被压缩；只读重开后 exact pair 的本地见证仍验证通过，即使
//   边界处成员集已变为 B。篡改 proof/水位输入必须失败且不写。
// - 负向：伪造但形状有效的 inline pair（来自另一 scratch 源）与 checkpoint 落后必须在写前
//   拒绝，且日志尾/边界/保留历史不变；普通 inline 或同边界安装写入必须清除见证（安装完成
//   标记后同样失败），相同字节/坐标使“仅见证被删”成为唯一解释。
// - 不声明真实 IO 故障、远端 provenance、跨节点携带或启动集成；Format3 见证删除留待后续。
#if defined(__linux__)
namespace {

constexpr uint64_t kB2BTargetIndex = 4;
constexpr uint64_t kB2BBoundary = 6;
constexpr uint64_t kB2BBoundaryTerm = 2;

std::vector<std::string> b2bNodeSetA() { return {"node-1", "node-2"}; }
std::vector<std::string> b2bNodeSetB() { return {"node-1", "node-3"}; }

sp::Config makeB2BConfig(const fs::path &pathRoot) {
    sp::Config config = makeEngineConfig(pathRoot);
    config.m_strNodeId = "node-1";
    config.m_vClusterNodes = b2bNodeSetA();
    return config;
}

std::string b2bActivationPayload(const std::string &strRequestId) {
    const auto optPayload = sp::engine::lineage_cv13::encodeActivationPayload(
        {strRequestId, 2, b2bNodeSetA(), {}});
    return optPayload.value_or(std::string());
}

// 播种：conf@2 A、激活@4、committed conf@5 B、边界条目 6/term2、commit=6。
bool seedB2BLog(const sp::Config &config, const std::string &strPayload,
                uint64_t u64LastApplied) {
    using namespace sp::engine;
    RaftLog log(config, "node-1");
    log.open();
    bool bOk = log.seedConfState(b2bNodeSetA());
    bOk = bOk && log.append({{1, 1, "cmd-1"},
                             {1, 2, cvActivationConfPayload(2, b2bNodeSetA())},
                             {1, 3, "cmd-3"},
                             {1, kB2BTargetIndex, strPayload},
                             {1, 5, cvActivationConfPayload(5, b2bNodeSetB())},
                             {kB2BBoundaryTerm, kB2BBoundary, "cmd-6"}},
                            kB2BBoundary);
    RaftConfState confB;
    confB.m_bSeeded = true;
    confB.m_u64ConfIndex = 5;
    confB.m_u64CommittedIndex = 5;
    confB.m_vVoters = b2bNodeSetB();
    bOk = bOk && log.saveConfState(confB);
    bOk = bOk && log.setLastApplied(u64LastApplied);
    log.close();
    return bOk;
}

struct B2BPrepared {
    std::string m_strPayload;
    std::string m_strBody;
    Cv13PairSnapshotForTest m_pair;
};

// B1.3 pair + 真实 MetaState snapshotJson（commit/term 已设置到边界），随后关闭 MetaState。
bool buildB2BBody(const sp::Config &config, const std::string &strPayload,
                  std::string *pstrBody, Cv13PairSnapshotForTest *pPair) {
    using namespace sp::engine;
    if (!writeRetainedPairFromEvidence(config, strPayload, pPair)) return false;
    MetaState meta(config, "node-1");
    meta.open();
    meta.setCommitIndex(kB2BBoundary);
    meta.setTerm(kB2BBoundaryTerm);
    *pstrBody = meta.snapshotJson();
    meta.close();
    return !pstrBody->empty();
}

bool prepareB2BRoot(const sp::Config &config, const std::string &strPayload,
                    uint64_t u64LastApplied, B2BPrepared *pOut) {
    pOut->m_strPayload = strPayload;
    return seedB2BLog(config, strPayload, u64LastApplied) &&
           buildB2BBody(config, strPayload, &pOut->m_strBody, &pOut->m_pair);
}

// 在已压缩现场上追加并提交/施加一个新的真实边界条目。
bool appendCommitB2BBoundary(const sp::Config &config, uint64_t u64Index, uint64_t u64Term) {
    using namespace sp::engine;
    RaftLog log(config, "node-1");
    log.open();
    bool bOk = log.append({{u64Term, u64Index, "cmd-" + std::to_string(u64Index)}}, u64Index);
    bOk = bOk && log.setLastApplied(u64Index);
    log.close();
    return bOk;
}

// 稳定 MetaState 的 pair 保持不变，仅设置新的 commit/term 并捕获 format2 正文。
bool snapshotB2BAtBoundary(const sp::Config &config, uint64_t u64Index, uint64_t u64Term,
                           std::string *pstrBody, Cv13PairSnapshotForTest *pPair) {
    using namespace sp::engine;
    MetaState meta(config, "node-1");
    meta.open();
    meta.setCommitIndex(u64Index);
    meta.setTerm(u64Term);
    *pstrBody = meta.snapshotJson();
    if (pPair != nullptr) *pPair = readCv13PairForTest(meta);
    meta.close();
    return !pstrBody->empty();
}

// 从指定真实历史条目索引派生 context 并写入 B1.3 pair（用于 proof index 更高的外来源）。
bool writeB2BPairAt(const sp::Config &config, const std::string &strPayload, uint64_t u64Index,
                    Cv13PairSnapshotForTest *pPair) {
    using namespace sp::engine;
    std::optional<RaftLog::HistoricalApplyEvidence> optEvidence;
    {
        RaftLog logRead(config, "node-1");
        logRead.openReadOnly();
        optEvidence = logRead.historicalApplyEvidence(u64Index);
        logRead.close();
    }
    if (!optEvidence.has_value()) return false;
    MetaState meta(config, "node-1");
    meta.open();
    const MetaState::ActivationFixtureResult eResult =
        meta.persistFirstActivationForTest(strPayload, optEvidence->m_context);
    if (pPair != nullptr) *pPair = readCv13PairForTest(meta);
    meta.close();
    return eResult == MetaState::ActivationFixtureResult::kStored;
}

// 外来高 proof-index 源：真实激活@8、前置 conf@2 A；只为构造 boundary8 上“缺历史”的合法 pair。
bool prepareB2BHighIndexBody(const fs::path &pathNode, std::string *pstrBody,
                             Cv13PairSnapshotForTest *pPair) {
    using namespace sp::engine;
    fs::remove_all(pathNode);
    fs::create_directories(pathNode);
    const sp::Config config = makeB2BConfig(pathNode);
    const std::string strPayload = b2bActivationPayload("req-2b1b-high-index");
    RaftLog log(config, "node-1");
    log.open();
    bool bOk = log.seedConfState(b2bNodeSetA());
    bOk = bOk && log.append({{1, 1, "cmd-1"},
                             {1, 2, cvActivationConfPayload(2, b2bNodeSetA())},
                             {1, 3, "cmd-3"},
                             {1, 4, "cmd-4"},
                             {1, 5, "cmd-5"},
                             {1, 6, "cmd-6"},
                             {1, 7, "cmd-7"},
                             {1, 8, strPayload}},
                            8);
    bOk = bOk && log.setLastApplied(8);
    log.close();
    if (!bOk) return false;
    if (!writeB2BPairAt(config, strPayload, 8, pPair)) return false;
    return snapshotB2BAtBoundary(config, 8, 4, pstrBody, pPair);
}

struct B2BFingerprint {
    uint64_t m_u64SnapshotIndex = 0;
    uint64_t m_u64SnapshotTerm = 0;
    uint64_t m_u64LastIndex = 0;
    uint64_t m_u64CommitIndex = 0;
    uint64_t m_u64LastApplied = 0;
    bool m_bSnapshotPresent = false;
    std::string m_strSnapshotBody;
    std::string m_strConfJson;
    bool m_bEntry4Present = false;
    uint64_t m_u64Entry4Term = 0;
    std::string m_strEntry4Payload;
    bool m_bEvidence4Present = false;
    uint64_t m_u64PredecessorConfIndex = 0;
    std::string m_strEvidence4Payload;
    bool m_bMarkerPresent = false;
    uint64_t m_u64MarkerIndex = 0;
};

B2BFingerprint b2bFingerprint(const sp::engine::RaftLog &log) {
    using namespace sp::engine;
    B2BFingerprint out;
    out.m_u64SnapshotIndex = log.snapshotIndex();
    out.m_u64SnapshotTerm = log.snapshotTerm();
    out.m_u64LastIndex = log.lastIndex();
    out.m_u64CommitIndex = log.commitIndex();
    out.m_u64LastApplied = log.lastApplied();
    const auto optSnapshot = log.loadSnapshot();
    out.m_bSnapshotPresent = optSnapshot.has_value();
    if (optSnapshot.has_value()) out.m_strSnapshotBody = *optSnapshot;
    out.m_strConfJson = encodeConfStateJson(log.confState());
    const auto optEntry4 = log.entryAt(kB2BTargetIndex);
    out.m_bEntry4Present = optEntry4.has_value();
    if (optEntry4.has_value()) {
        out.m_u64Entry4Term = optEntry4->m_u64Term;
        out.m_strEntry4Payload = optEntry4->m_strPayload;
    }
    const auto optEvidence = log.historicalApplyEvidence(kB2BTargetIndex);
    out.m_bEvidence4Present = optEvidence.has_value();
    if (optEvidence.has_value()) {
        out.m_u64PredecessorConfIndex =
            optEvidence->m_context.m_predecessorConf.m_u64ConfIndex;
        out.m_strEvidence4Payload = optEvidence->m_entry.m_strPayload;
    }
    const auto optMarker = log.pendingSnapshotInstall();
    out.m_bMarkerPresent = optMarker.has_value();
    if (optMarker.has_value()) out.m_u64MarkerIndex = optMarker->m_u64Index;
    return out;
}

B2BFingerprint b2bFingerprint(const sp::Config &config) {
    using namespace sp::engine;
    RaftLog log(config, "node-1");
    log.openReadOnly();
    const B2BFingerprint out = b2bFingerprint(log);
    log.close();
    return out;
}

bool sameB2BFingerprint(const B2BFingerprint &left, const B2BFingerprint &right) {
    return left.m_u64SnapshotIndex == right.m_u64SnapshotIndex &&
           left.m_u64SnapshotTerm == right.m_u64SnapshotTerm &&
           left.m_u64LastIndex == right.m_u64LastIndex &&
           left.m_u64CommitIndex == right.m_u64CommitIndex &&
           left.m_u64LastApplied == right.m_u64LastApplied &&
           left.m_bSnapshotPresent == right.m_bSnapshotPresent &&
           left.m_strSnapshotBody == right.m_strSnapshotBody &&
           left.m_strConfJson == right.m_strConfJson &&
           left.m_bEntry4Present == right.m_bEntry4Present &&
           left.m_u64Entry4Term == right.m_u64Entry4Term &&
           left.m_strEntry4Payload == right.m_strEntry4Payload &&
           left.m_bEvidence4Present == right.m_bEvidence4Present &&
           left.m_u64PredecessorConfIndex == right.m_u64PredecessorConfIndex &&
           left.m_strEvidence4Payload == right.m_strEvidence4Payload &&
           left.m_bMarkerPresent == right.m_bMarkerPresent &&
           left.m_u64MarkerIndex == right.m_u64MarkerIndex;
}

enum class B2BRawKeyState { kPresent, kNotFound, kError };

// 独立只读打开**已关闭**的测试 Raft 库，直接判定原始键状态（不经过内存镜像或描述符）。
B2BRawKeyState b2bRawKeyState(const sp::Config &config, const std::string &strKey) {
    rocksdb::DB *pDb = nullptr;
    const auto opened = rocksdb::DB::OpenForReadOnly(
        rocksdb::Options{}, (config.m_pathRoot / "raft").string(), &pDb);
    std::unique_ptr<rocksdb::DB> upDb(pDb);
    if (!opened.ok() || upDb == nullptr) return B2BRawKeyState::kError;
    std::string strValue;
    const auto status = upDb->Get(rocksdb::ReadOptions{}, strKey, &strValue);
    if (status.ok()) return B2BRawKeyState::kPresent;
    if (status.IsNotFound()) return B2BRawKeyState::kNotFound;
    return B2BRawKeyState::kError;
}

// 基于真实主现场 format2 正文的有界解析负向（只读，不写盘）。
void checkB2BParserNegatives(const B2BPrepared &primary) {
    namespace las = sp::engine::lineage_activation_snapshot;
    const auto optBase = las::inspectInlinePair(primary.m_strBody, kB2BBoundary,
                                                kB2BBoundaryTerm);
    check(optBase.has_value(), "2B1a 解析负向：真实正文基线可提取");
    check(!las::inspectInlinePair(primary.m_strBody, kB2BBoundary + 1, kB2BBoundaryTerm)
               .has_value(),
          "2B1a 解析负向：正文坐标与期望 index 不同 -> 拒绝");
    check(!las::inspectInlinePair(primary.m_strBody, kB2BBoundary, kB2BBoundaryTerm + 1)
               .has_value(),
          "2B1a 解析负向：正文坐标与期望 term 不同 -> 拒绝");
    // 复制真实 meta 条目形成解码后重复键。
    {
        sp::Json jsBody = sp::parseJsonStrict(primary.m_strBody, "format2 body");
        sp::Json &jsMeta = jsBody["data"]["meta"];
        check(jsMeta.is_array() && !jsMeta.empty(), "2B1a 解析负向：真实正文 meta 非空");
        if (jsMeta.is_array() && !jsMeta.empty()) {
            const sp::Json jsCopiedEntry = jsMeta[0];
            jsMeta.push_back(jsCopiedEntry);
        }
        check(!las::inspectInlinePair(sp::dumpJson(jsBody), kB2BBoundary, kB2BBoundaryTerm)
                   .has_value(),
              "2B1a 解析负向：重复解码 meta 键 -> 拒绝");
    }
    // 目标 proof 值追加 padding，破坏 base64url 规范性（解码后可再编码不一致）。
    {
        sp::Json jsBody = sp::parseJsonStrict(primary.m_strBody, "format2 body");
        bool bPatched = false;
        for (sp::Json &jsEntry : jsBody["data"]["meta"]) {
            if (!jsEntry.is_object() || !jsEntry.contains("k") || !jsEntry["k"].is_string() ||
                !jsEntry.contains("v") || !jsEntry["v"].is_string()) {
                continue;
            }
            std::string strDecodedKey;
            if (!sp::base64UrlDecode(jsEntry["k"].get<std::string>(), strDecodedKey)) continue;
            if (strDecodedKey != "lineage/activation/v1") continue;
            jsEntry["v"] = jsEntry["v"].get<std::string>() + "=";
            bPatched = true;
            break;
        }
        check(bPatched, "2B1a 解析负向：定位到真实 proof meta 条目");
        check(!las::inspectInlinePair(sp::dumpJson(jsBody), kB2BBoundary, kB2BBoundaryTerm)
                   .has_value(),
              "2B1a 解析负向：非规范 base64url（追加 padding）-> 拒绝");
    }
    // 原始 NUL：解析前有界扫描拒绝。
    {
        std::string strNulBody = primary.m_strBody;
        strNulBody.push_back('\0');
        check(!las::inspectInlinePair(strNulBody, kB2BBoundary, kB2BBoundaryTerm).has_value(),
              "2B1a 解析负向：原始 NUL -> 拒绝");
    }
    // 容器深度超限：额外嵌套数组在解析前被深度扫描拒绝。
    {
        sp::Json jsBody = sp::parseJsonStrict(primary.m_strBody, "format2 body");
        sp::Json jsNest = sp::Json::array();
        for (int nDepth = 0; nDepth < 14; ++nDepth) {
            jsNest = sp::Json::array({jsNest});
        }
        jsBody["deep_probe"] = jsNest;
        check(!las::inspectInlinePair(sp::dumpJson(jsBody), kB2BBoundary, kB2BBoundaryTerm)
                   .has_value(),
              "2B1a 解析负向：容器深度超限 -> 拒绝");
    }
}

void testB2BPositive(const fs::path &pathRoot, const B2BPrepared &foreign) {
    using namespace sp::engine;
    namespace las = sp::engine::lineage_activation_snapshot;
    const fs::path pathNode = pathRoot / "p4-2b1a-positive";
    fs::remove_all(pathNode);
    fs::create_directories(pathNode);
    const sp::Config config = makeB2BConfig(pathNode);
    B2BPrepared primary;
    check(prepareB2BRoot(config, b2bActivationPayload("req-2b1a-primary"), kB2BBoundary,
                         &primary),
          "2B1a 正向：预置 conf@2 A/激活@4/conf@5 B/边界6、checkpoint==6");
    check(primary.m_pair.m_bProof && primary.m_pair.m_u64Watermark == 13,
          "2B1a 正向：B1.3 pair 为 proof+13");
    checkB2BParserNegatives(primary);
    const auto optInline = las::inspectInlinePair(primary.m_strBody, kB2BBoundary,
                                                  kB2BBoundaryTerm);
    check(optInline.has_value() &&
              optInline->m_strProof == primary.m_pair.m_strProof &&
              optInline->m_strWatermark == primary.m_pair.m_strWatermark,
          "2B1a 正向：header parser 从 inline body 提取 exact pair");
    {
        RaftLog logRead(config, "node-1");
        logRead.openReadOnly();
        check(!logRead.verifyLocalActivationSnapshotWitness(primary.m_pair.m_strProof,
                                                            primary.m_pair.m_strWatermark),
              "2B1a 正向：保存见证之前本地验证为 false");
        logRead.close();
    }
    bool bSaved = false;
    {
        RaftLog log(config, "node-1");
        log.open();
        bSaved = log.saveSnapshotWithActivationWitness(primary.m_strBody, kB2BBoundary,
                                                       kB2BBoundaryTerm);
        log.close();
    }
    check(bSaved, "2B1a 正向：saveSnapshotWithActivationWitness 成功");
    {
        RaftLog logRead(config, "node-1");
        logRead.openReadOnly();
        check(logRead.snapshotIndex() == kB2BBoundary &&
                  !logRead.entryAt(kB2BTargetIndex).has_value(),
              "2B1a 正向：entry4 已被压缩，边界为 6");
        check(logRead.confState().m_vVoters == b2bNodeSetB(),
              "2B1a 正向：边界处成员集已变为真实 set B");
        const auto optStored = logRead.loadSnapshot();
        check(optStored.has_value() && *optStored == primary.m_strBody,
              "2B1a 正向：快照正文逐字节不变");
        if (optStored.has_value()) {
            const auto optStoredPair = las::inspectInlinePair(
                *optStored, kB2BBoundary, kB2BBoundaryTerm);
            check(optStoredPair.has_value() &&
                      optStoredPair->m_strProof == primary.m_pair.m_strProof &&
                      optStoredPair->m_strWatermark == primary.m_pair.m_strWatermark,
                  "2B1a 正向：重开后 inline pair 仍 exact");
        }
        check(logRead.verifyLocalActivationSnapshotWitness(primary.m_pair.m_strProof,
                                                           primary.m_pair.m_strWatermark),
              "2B1a 正向：只读重开后 exact pair 的本地见证仍为 true（成员已变）");
        const B2BFingerprint beforeAltered = b2bFingerprint(logRead);
        check(!logRead.verifyLocalActivationSnapshotWitness(foreign.m_pair.m_strProof,
                                                            primary.m_pair.m_strWatermark),
              "2B1a 正向：形状有效但外来 proof 使验证失败");
        check(!logRead.verifyLocalActivationSnapshotWitness(
                  primary.m_pair.m_strProof,
                  sp::dumpJson({{"max_command_version", 12}})),
              "2B1a 正向：仅改水位为 12 使验证失败");
        check(logRead.verifyLocalActivationSnapshotWitness(primary.m_pair.m_strProof,
                                                           primary.m_pair.m_strWatermark),
              "2B1a 正向：篡改验证不改变原始见证的真实性");
        check(sameB2BFingerprint(beforeAltered, b2bFingerprint(logRead)),
              "2B1a 正向：篡改验证只读、不写日志/快照");
        logRead.close();
    }
}

void testB2BForgedBeforeWrite(const fs::path &pathRoot, const B2BPrepared &foreign) {
    using namespace sp::engine;
    namespace las = sp::engine::lineage_activation_snapshot;
    const fs::path pathNode = pathRoot / "p4-2b1a-forged";
    fs::remove_all(pathNode);
    fs::create_directories(pathNode);
    const sp::Config config = makeB2BConfig(pathNode);
    B2BPrepared primary;
    check(prepareB2BRoot(config, b2bActivationPayload("req-2b1a-forged"), kB2BBoundary,
                         &primary),
          "2B1a 伪造：预置真实目标/边界");
    const auto optForeign = las::inspectInlinePair(foreign.m_strBody, kB2BBoundary,
                                                   kB2BBoundaryTerm);
    check(optForeign.has_value() &&
              optForeign->m_strProof == foreign.m_pair.m_strProof &&
              optForeign->m_strWatermark == foreign.m_pair.m_strWatermark,
          "2B1a 伪造：外来 inline pair 形状有效");
    const B2BFingerprint before = b2bFingerprint(config);
    bool bSaved = true;
    {
        RaftLog log(config, "node-1");
        log.open();
        bSaved = log.saveSnapshotWithActivationWitness(foreign.m_strBody, kB2BBoundary,
                                                       kB2BBoundaryTerm);
        log.close();
    }
    check(!bSaved, "2B1a 伪造：形状有效但载荷不匹配本地历史的 pair 被拒绝");
    check(sameB2BFingerprint(before, b2bFingerprint(config)),
          "2B1a 伪造：拒绝后日志尾/边界/保留历史不变");
}

void testB2BCheckpointBehind(const fs::path &pathRoot) {
    using namespace sp::engine;
    const fs::path pathNode = pathRoot / "p4-2b1a-behind";
    fs::remove_all(pathNode);
    fs::create_directories(pathNode);
    const sp::Config config = makeB2BConfig(pathNode);
    B2BPrepared primary;
    check(prepareB2BRoot(config, b2bActivationPayload("req-2b1a-behind"),
                         kB2BBoundary - 1, &primary),
          "2B1a 落后：预置匹配 pair/正文，checkpoint=5 < 边界6");
    const B2BFingerprint before = b2bFingerprint(config);
    bool bSaved = true;
    {
        RaftLog log(config, "node-1");
        log.open();
        bSaved = log.saveSnapshotWithActivationWitness(primary.m_strBody, kB2BBoundary,
                                                       kB2BBoundaryTerm);
        log.close();
    }
    check(!bSaved, "2B1a 落后：checkpoint 未到边界时拒绝写见证");
    check(sameB2BFingerprint(before, b2bFingerprint(config)),
          "2B1a 落后：拒绝后日志尾/边界/保留历史不变");
}

bool saveB2BWitnessAndFingerprint(const sp::Config &config, const std::string &strBody,
                                  const Cv13PairSnapshotForTest &pair,
                                  B2BFingerprint *pAfter) {
    using namespace sp::engine;
    bool bSaved = false;
    {
        RaftLog log(config, "node-1");
        log.open();
        bSaved = log.saveSnapshotWithActivationWitness(strBody, kB2BBoundary,
                                                       kB2BBoundaryTerm);
        log.close();
    }
    if (!bSaved) return false;
    RaftLog logRead(config, "node-1");
    logRead.openReadOnly();
    const bool bVerified = logRead.verifyLocalActivationSnapshotWitness(
        pair.m_strProof, pair.m_strWatermark);
    if (pAfter != nullptr) *pAfter = b2bFingerprint(logRead);
    logRead.close();
    return bVerified;
}

void testB2BOrdinaryInlineWipe(const fs::path &pathRoot) {
    using namespace sp::engine;
    const fs::path pathNode = pathRoot / "p4-2b1a-inline-wipe";
    fs::remove_all(pathNode);
    fs::create_directories(pathNode);
    const sp::Config config = makeB2BConfig(pathNode);
    B2BPrepared primary;
    check(prepareB2BRoot(config, b2bActivationPayload("req-2b1a-inline-wipe"),
                         kB2BBoundary, &primary),
          "2B1a inline 清除：预置正向现场");
    B2BFingerprint beforeWipe;
    check(saveB2BWitnessAndFingerprint(config, primary.m_strBody, primary.m_pair,
                                       &beforeWipe),
          "2B1a inline 清除：见证保存且验证为 true");
    bool bSaved = false;
    {
        RaftLog log(config, "node-1");
        log.open();
        bSaved = log.saveSnapshot(primary.m_strBody, kB2BBoundary, kB2BBoundaryTerm);
        log.close();
    }
    check(bSaved, "2B1a inline 清除：同边界普通 saveSnapshot 成功");
    {
        RaftLog logRead(config, "node-1");
        logRead.openReadOnly();
        check(!logRead.verifyLocalActivationSnapshotWitness(primary.m_pair.m_strProof,
                                                            primary.m_pair.m_strWatermark),
              "2B1a inline 清除：普通 inline 保存后本地见证失效");
        check(sameB2BFingerprint(beforeWipe, b2bFingerprint(logRead)),
              "2B1a inline 清除：正文/边界/检查点相同，仅见证被删");
        logRead.close();
    }
}

void testB2BInstallWipe(const fs::path &pathRoot) {
    using namespace sp::engine;
    const fs::path pathNode = pathRoot / "p4-2b1a-install-wipe";
    fs::remove_all(pathNode);
    fs::create_directories(pathNode);
    const sp::Config config = makeB2BConfig(pathNode);
    B2BPrepared primary;
    check(prepareB2BRoot(config, b2bActivationPayload("req-2b1a-install-wipe"),
                         kB2BBoundary, &primary),
          "2B1a 安装清除：预置正向现场");
    B2BFingerprint beforeWipe;
    check(saveB2BWitnessAndFingerprint(config, primary.m_strBody, primary.m_pair,
                                       &beforeWipe),
          "2B1a 安装清除：见证保存且验证为 true");
    check(b2bRawKeyState(config, "snapshot_activation_witness_v1") ==
              B2BRawKeyState::kPresent,
          "2B1a 安装清除：写前独立只读可见原始见证键");
    {
        RaftLog log(config, "node-1");
        log.open();
        check(log.saveSnapshotForInstall(primary.m_strBody, kB2BBoundary,
                                         kB2BBoundaryTerm),
              "2B1a 安装清除：同边界 saveSnapshotForInstall 成功");
        log.close();
    }
    // 关闭写句柄后独立只读：安装尚未 complete 时见证键已被清除。
    check(b2bRawKeyState(config, "snapshot_activation_witness_v1") ==
              B2BRawKeyState::kNotFound,
          "2B1a 安装清除：complete 之前原始见证键已 IsNotFound");
    check(b2bRawKeyState(config, "snapshot_install_marker") == B2BRawKeyState::kPresent,
          "2B1a 安装清除：complete 之前安装标记仍在");
    {
        RaftLog log(config, "node-1");
        log.open();
        check(!log.verifyLocalActivationSnapshotWitness(primary.m_pair.m_strProof,
                                                        primary.m_pair.m_strWatermark),
              "2B1a 安装清除：安装标记在途时见证已失效");
        check(log.completeSnapshotInstall(kB2BBoundary),
              "2B1a 安装清除：completeSnapshotInstall 成功");
        check(!log.verifyLocalActivationSnapshotWitness(primary.m_pair.m_strProof,
                                                        primary.m_pair.m_strWatermark),
              "2B1a 安装清除：完成标记后见证仍失效");
        log.close();
    }
    check(b2bRawKeyState(config, "snapshot_activation_witness_v1") ==
              B2BRawKeyState::kNotFound,
          "2B1a 安装清除：完成后原始见证键仍 IsNotFound");
    {
        RaftLog logRead(config, "node-1");
        logRead.openReadOnly();
        check(!logRead.pendingSnapshotInstall().has_value(),
              "2B1a 安装清除：标记已清除");
        check(sameB2BFingerprint(beforeWipe, b2bFingerprint(logRead)),
              "2B1a 安装清除：正文/边界/检查点相同，仅见证被删");
        logRead.close();
    }
}

// 真实 format3 描述符发布只清除本机内联见证；不产生/接受 v3 见证。
void testB2BFormat3DescriptorWipe(const fs::path &pathRoot) {
    using namespace sp::engine;
    const fs::path pathNode = pathRoot / "p4-2b1a-format3-wipe";
    fs::remove_all(pathNode);
    fs::create_directories(pathNode);
    const sp::Config config = makeB2BConfig(pathNode);
    B2BPrepared primary;
    check(prepareB2BRoot(config, b2bActivationPayload("req-2b1a-format3-wipe"),
                         kB2BBoundary, &primary),
          "2B1a format3 清除：预置正向现场");
    B2BFingerprint beforeWipe;
    check(saveB2BWitnessAndFingerprint(config, primary.m_strBody, primary.m_pair,
                                       &beforeWipe),
          "2B1a format3 清除：见证保存且验证为 true");
    check(b2bRawKeyState(config, "snapshot_activation_witness_v1") ==
              B2BRawKeyState::kPresent,
          "2B1a format3 清除：写描述符前独立只读可见原始见证键");
    SnapshotFileDescriptor desc;
    {
        MetaState meta(config, "node-1");
        meta.open();
        meta.setCommitIndex(kB2BBoundary);
        meta.setTerm(kB2BBoundaryTerm);
        check(meta.exportSnapshotFile(kB2BBoundary, kB2BBoundaryTerm, &desc),
              "2B1a format3 清除：真实 MetaState 导出同边界描述符");
        meta.close();
    }
    check(desc.m_u64Index == kB2BBoundary && desc.m_u64Term == kB2BBoundaryTerm,
          "2B1a format3 清除：描述符边界与内联见证相同");
    {
        RaftLog log(config, "node-1");
        log.open();
        check(log.saveSnapshotFile(desc, false),
              "2B1a format3 清除：普通描述符发布成功");
        log.close();
    }
    check(b2bRawKeyState(config, "snapshot_activation_witness_v1") ==
              B2BRawKeyState::kNotFound,
          "2B1a format3 清除：独立只读确认原始见证键 IsNotFound");
    {
        RaftLog logRead(config, "node-1");
        logRead.openReadOnly();
        check(logRead.loadSnapshotFile().has_value(),
              "2B1a format3 清除：描述符确实存在（不是无快照导致的假阴性）");
        check(!logRead.loadSnapshot().has_value(),
              "2B1a format3 清除：内联正文已由描述符路径清除");
        check(!logRead.verifyLocalActivationSnapshotWitness(primary.m_pair.m_strProof,
                                                            primary.m_pair.m_strWatermark),
              "2B1a format3 清除：描述符路径不产生 positive v3 见证");
        logRead.close();
    }
}

// 2B1b：显式连续压缩时，只有“前一份本地见证完整通过”才允许把同一原始 pair 续到新边界。
void testB2BSuccessiveCompactionCarry(const fs::path &pathRoot,
                                      const std::string &strForeignBody7) {
    using namespace sp::engine;
    namespace las = sp::engine::lineage_activation_snapshot;
    const fs::path pathNode = pathRoot / "p4-2b1b-carry";
    fs::remove_all(pathNode);
    fs::create_directories(pathNode);
    const sp::Config config = makeB2BConfig(pathNode);
    B2BPrepared primary;
    check(prepareB2BRoot(config, b2bActivationPayload("req-2b1b-carry"), kB2BBoundary,
                         &primary),
          "2B1b carry：预置 boundary6 真实现场");
    B2BFingerprint witness6Fingerprint;
    check(saveB2BWitnessAndFingerprint(config, primary.m_strBody, primary.m_pair,
                                       &witness6Fingerprint),
          "2B1b carry：初始 boundary6 内联见证保存并验证");
    check(witness6Fingerprint.m_u64SnapshotIndex == kB2BBoundary,
          "2B1b carry：初始边界为 6");

    // 第一次显式压缩到 7/term3；先在正确新边界拒绝外来 body。
    check(appendCommitB2BBoundary(config, 7, 3),
          "2B1b carry：追加/提交/施加真实边界 7/term3");
    std::string strBody7;
    Cv13PairSnapshotForTest pair7;
    check(snapshotB2BAtBoundary(config, 7, 3, &strBody7, &pair7),
          "2B1b carry：稳定 MetaState 生成 boundary7 正文");
    check(pair7.m_strProof == primary.m_pair.m_strProof &&
              pair7.m_strWatermark == primary.m_pair.m_strWatermark,
          "2B1b carry：boundary7 正文仍含同一原始 pair");
    const auto optForeign7 = las::inspectInlinePair(strForeignBody7, 7, 3);
    check(optForeign7.has_value(), "2B1b carry：外来 body 在 boundary7 形状有效");
    const B2BFingerprint beforeForeign7 = b2bFingerprint(config);
    bool bSaved = true;
    {
        RaftLog log(config, "node-1");
        log.open();
        bSaved = log.saveSnapshotWithActivationWitness(strForeignBody7, 7, 3);
        log.close();
    }
    check(!bSaved, "2B1b carry：正确新边界上的外来 pair 在写前被拒绝");
    check(sameB2BFingerprint(beforeForeign7, b2bFingerprint(config)),
          "2B1b carry：外来拒绝后日志/正文/提交/检查点不变");
    {
        RaftLog logRead(config, "node-1");
        logRead.openReadOnly();
        check(logRead.verifyLocalActivationSnapshotWitness(primary.m_pair.m_strProof,
                                                           primary.m_pair.m_strWatermark),
              "2B1b carry：外来拒绝后前一份见证仍完整可用");
        logRead.close();
    }
    {
        RaftLog log(config, "node-1");
        log.open();
        check(log.saveSnapshotWithActivationWitness(strBody7, 7, 3),
              "2B1b carry：前一份见证有效时 boundary7 成功续用同一 pair");
        log.close();
    }
    {
        RaftLog logRead(config, "node-1");
        logRead.openReadOnly();
        check(logRead.snapshotIndex() == 7 && logRead.snapshotTerm() == 3,
              "2B1b carry：boundary7 精确发布");
        check(!logRead.entryAt(kB2BTargetIndex).has_value() &&
                  !logRead.entryAt(kB2BBoundary).has_value(),
              "2B1b carry：激活条目4与旧边界6均已压缩");
        const auto optStored = logRead.loadSnapshot();
        check(optStored.has_value() && *optStored == strBody7,
              "2B1b carry：持久化正文逐字节为 boundary7 正文");
        if (optStored.has_value()) {
            const auto optPair = las::inspectInlinePair(*optStored, 7, 3);
            check(optPair.has_value() &&
                      optPair->m_strProof == primary.m_pair.m_strProof &&
                      optPair->m_strWatermark == primary.m_pair.m_strWatermark,
                  "2B1b carry：boundary7 正文内的原始 pair 未变");
        }
        check(logRead.verifyLocalActivationSnapshotWitness(primary.m_pair.m_strProof,
                                                           primary.m_pair.m_strWatermark),
              "2B1b carry：boundary7 重开后同一 pair 验证通过");
        logRead.close();
    }

    // 第二次显式压缩到 8/term4；模拟 proof index 高于旧边界且历史缺失的外来 pair。
    check(appendCommitB2BBoundary(config, 8, 4),
          "2B1b carry：追加/提交/施加真实边界 8/term4");
    std::string strBody8;
    Cv13PairSnapshotForTest pair8;
    check(snapshotB2BAtBoundary(config, 8, 4, &strBody8, &pair8),
          "2B1b carry：稳定 MetaState 生成 boundary8 正文");
    check(pair8.m_strProof == primary.m_pair.m_strProof &&
              pair8.m_strWatermark == primary.m_pair.m_strWatermark,
          "2B1b carry：boundary8 正文仍含同一原始 pair");
    const fs::path pathHigh = pathRoot / "p4-2b1b-high-index-source";
    std::string strHighBody;
    Cv13PairSnapshotForTest highPair;
    check(prepareB2BHighIndexBody(pathHigh, &strHighBody, &highPair),
          "2B1b carry：预置 proof index 8 的外来合法 pair/body");
    const auto optHigh = las::inspectInlinePair(strHighBody, 8, 4);
    check(optHigh.has_value() && optHigh->m_strProof == highPair.m_strProof,
          "2B1b carry：高 proof-index body 在 boundary8 形状有效");
    {
        namespace pair_ns = sp::engine::lineage_activation_pair;
        const auto inspection = pair_ns::inspect(
            pair_ns::RawKey{pair_ns::KeyReadState::kPresent,
                            std::string_view(highPair.m_strProof)},
            pair_ns::RawKey{pair_ns::KeyReadState::kPresent,
                            std::string_view(highPair.m_strWatermark)});
        check(inspection.m_eVerdict == pair_ns::PairVerdict::kActivationPairShapeValid &&
                  inspection.m_optRecord.has_value() &&
                  inspection.m_optRecord->m_u64EntryIndex == 8,
              "2B1b carry：外来 proof 记录索引为 8（高于旧边界6/7）");
    }
    const B2BFingerprint beforeHigh = b2bFingerprint(config);
    bSaved = true;
    {
        RaftLog log(config, "node-1");
        log.open();
        bSaved = log.saveSnapshotWithActivationWitness(strHighBody, 8, 4);
        log.close();
    }
    check(!bSaved, "2B1b carry：旧边界之上、历史缺失的外来 proof 不得回退接受");
    check(sameB2BFingerprint(beforeHigh, b2bFingerprint(config)),
          "2B1b carry：高索引外来拒绝后现场不变");
    {
        RaftLog logRead(config, "node-1");
        logRead.openReadOnly();
        check(logRead.verifyLocalActivationSnapshotWitness(primary.m_pair.m_strProof,
                                                           primary.m_pair.m_strWatermark),
              "2B1b carry：高索引拒绝后 boundary7 见证仍完整");
        logRead.close();
    }
    {
        RaftLog log(config, "node-1");
        log.open();
        check(log.saveSnapshotWithActivationWitness(strBody8, 8, 4),
              "2B1b carry：boundary7 见证有效时 boundary8 成功续用同一 pair");
        log.close();
    }
    {
        RaftLog logRead(config, "node-1");
        logRead.openReadOnly();
        check(logRead.snapshotIndex() == 8 && logRead.snapshotTerm() == 4,
              "2B1b carry：boundary8 精确发布");
        check(!logRead.entryAt(4).has_value() && !logRead.entryAt(7).has_value(),
              "2B1b carry：激活条目4与上一边界7均已压缩");
        const auto optStored = logRead.loadSnapshot();
        check(optStored.has_value() && *optStored == strBody8,
              "2B1b carry：持久化正文逐字节为 boundary8 正文");
        check(logRead.verifyLocalActivationSnapshotWitness(primary.m_pair.m_strProof,
                                                           primary.m_pair.m_strWatermark),
              "2B1b carry：boundary8 重开后同一 pair 验证通过");
        logRead.close();
    }

    // 普通 inline 清除 witness 后，即使正文仍含 legitimate pair，也不能在更高边界续用。
    {
        RaftLog log(config, "node-1");
        log.open();
        check(log.saveSnapshot(strBody8, 8, 4),
              "2B1b carry：同边界普通 inline 清除 boundary8 见证");
        log.close();
    }
    check(appendCommitB2BBoundary(config, 9, 5),
          "2B1b carry：追加/提交/施加真实边界 9/term5");
    std::string strBody9;
    Cv13PairSnapshotForTest pair9;
    check(snapshotB2BAtBoundary(config, 9, 5, &strBody9, &pair9),
          "2B1b carry：生成 boundary9 正文");
    check(pair9.m_strProof == primary.m_pair.m_strProof,
          "2B1b carry：boundary9 仍含 legitimate pair");
    const B2BFingerprint beforeNoPrior = b2bFingerprint(config);
    bSaved = true;
    {
        RaftLog log(config, "node-1");
        log.open();
        bSaved = log.saveSnapshotWithActivationWitness(strBody9, 9, 5);
        log.close();
    }
    check(!bSaved, "2B1b carry：前一份见证缺失时 legitimate pair 也不得续用");
    check(sameB2BFingerprint(beforeNoPrior, b2bFingerprint(config)),
          "2B1b carry：缺前见证拒绝后日志/正文/提交/检查点不变");
}

// 2B1c：本地不可变 format3 文件见证。导出真实文件、首次铸造、一次 carry 与拒绝/清除。
bool exportB2BFileAt(const sp::Config &config, uint64_t u64Index, uint64_t u64Term,
                     sp::engine::SnapshotFileDescriptor *pDesc) {
    using namespace sp::engine;
    MetaState meta(config, "node-1");
    meta.open();
    meta.setCommitIndex(u64Index);
    meta.setTerm(u64Term);
    const bool bOk = meta.exportSnapshotFile(u64Index, u64Term, pDesc);
    meta.close();
    if (!bOk) return false;
    // 导出器只填 path/bytes/sha/index/term；fixture 按真实文件头把 commit 对齐到边界。
    pDesc->m_u64CommitIndex = u64Index;
    return pDesc->m_u64Index == u64Index && pDesc->m_u64Term == u64Term;
}

// 在独立副本上篡改真实 format3 文件；不触碰原文件。
bool makeTamperedB2BFileCopy(const sp::Config &config,
                             const sp::engine::SnapshotFileDescriptor &desc,
                             sp::engine::SnapshotFileDescriptor *pOut) {
    std::string strBytes = readFileBytesForTest(desc.m_strPath);
    if (strBytes.empty()) return false;
    std::string strTampered = strBytes;
    strTampered[strTampered.size() / 2] =
        static_cast<char>(strTampered[strTampered.size() / 2] ^ 0x01);
    const fs::path pathCopy = config.m_pathRoot / "snapshots" / "tampered_activation.snap";
    fs::create_directories(pathCopy.parent_path());
    writeFileBytesForTest(pathCopy.string(), strTampered);
    *pOut = desc;
    pOut->m_strPath = pathCopy.string();
    return true;
}

void testB2BFileWitnessLocalBinding(const fs::path &pathRoot) {
    using namespace sp::engine;
    namespace las = sp::engine::lineage_activation_snapshot;
    // 独立外来源：同坐标 boundary6/term2 与 boundary7/term3 的 shape-valid 文件。
    const fs::path pathForeign = pathRoot / "p4-2b1c-foreign";
    fs::remove_all(pathForeign);
    fs::create_directories(pathForeign);
    const sp::Config configForeign = makeB2BConfig(pathForeign);
    B2BPrepared foreign;
    check(prepareB2BRoot(configForeign, b2bActivationPayload("req-2b1c-foreign"),
                         kB2BBoundary, &foreign),
          "2B1c 文件：预置外来源 boundary6 pair");
    SnapshotFileDescriptor descForeign6;
    SnapshotFileDescriptor descForeign7;
    check(exportB2BFileAt(configForeign, 6, 2, &descForeign6) &&
              exportB2BFileAt(configForeign, 7, 3, &descForeign7),
          "2B1c 文件：外来源导出同坐标真实 format3 文件");
    const auto optForeignPair = las::inspectFilePair(descForeign6);
    check(optForeignPair.has_value() &&
              optForeignPair->m_strProof == foreign.m_pair.m_strProof,
          "2B1c 文件：外来源文件 pair 形状有效可读");

    const fs::path pathNode = pathRoot / "p4-2b1c-file";
    fs::remove_all(pathNode);
    fs::create_directories(pathNode);
    const sp::Config config = makeB2BConfig(pathNode);
    B2BPrepared primary;
    check(prepareB2BRoot(config, b2bActivationPayload("req-2b1c-file"), kB2BBoundary,
                         &primary),
          "2B1c 文件：预置 boundary6 真实现场");
    SnapshotFileDescriptor desc6;
    check(exportB2BFileAt(config, 6, 2, &desc6),
          "2B1c 文件：真实 MetaState 导出 header commit/boundary=6/term2 文件");
    const auto optPair6 = las::inspectFilePair(desc6);
    check(optPair6.has_value() &&
              optPair6->m_strProof == primary.m_pair.m_strProof &&
              optPair6->m_strWatermark == primary.m_pair.m_strWatermark,
          "2B1c 文件：真实文件含 activation@4 的同一原始 pair");
    const B2BFingerprint beforeMint = b2bFingerprint(config);

    // 同坐标外来 shape-valid 文件：绑定不匹配而非语法错误。
    bool bSaved = true;
    {
        RaftLog log(config, "node-1");
        log.open();
        bSaved = log.saveSnapshotFileWithActivationWitness(descForeign6);
        log.close();
    }
    check(!bSaved, "2B1c 文件：同坐标外来 shape-valid 文件被绑定拒绝");
    check(sameB2BFingerprint(beforeMint, b2bFingerprint(config)),
          "2B1c 文件：外来文件拒绝后日志/正文/提交/检查点不变");
    // 错误描述符摘要。
    SnapshotFileDescriptor descBadHash = desc6;
    if (!descBadHash.m_strSha256.empty()) {
        descBadHash.m_strSha256[0] = descBadHash.m_strSha256[0] == '0' ? '1' : '0';
    }
    bSaved = true;
    {
        RaftLog log(config, "node-1");
        log.open();
        bSaved = log.saveSnapshotFileWithActivationWitness(descBadHash);
        log.close();
    }
    check(!bSaved, "2B1c 文件：错误描述符摘要被拒绝");
    check(sameB2BFingerprint(beforeMint, b2bFingerprint(config)),
          "2B1c 文件：错误摘要拒绝后现场不变");
    // 错误坐标（描述符索引超前于 lastApplied）。
    SnapshotFileDescriptor descBadCoords = desc6;
    descBadCoords.m_u64Index = 7;
    bSaved = true;
    {
        RaftLog log(config, "node-1");
        log.open();
        bSaved = log.saveSnapshotFileWithActivationWitness(descBadCoords);
        log.close();
    }
    check(!bSaved, "2B1c 文件：错误描述符坐标被拒绝");
    check(sameB2BFingerprint(beforeMint, b2bFingerprint(config)),
          "2B1c 文件：错误坐标拒绝后现场不变");
    // 独立副本上的真实文件篡改。
    SnapshotFileDescriptor descTampered;
    check(makeTamperedB2BFileCopy(config, desc6, &descTampered),
          "2B1c 文件：生成独立篡改副本（原文件不动）");
    bSaved = true;
    {
        RaftLog log(config, "node-1");
        log.open();
        bSaved = log.saveSnapshotFileWithActivationWitness(descTampered);
        log.close();
    }
    check(!bSaved, "2B1c 文件：篡改副本被扫描/摘要拒绝");
    check(sameB2BFingerprint(beforeMint, b2bFingerprint(config)),
          "2B1c 文件：篡改副本拒绝后原现场不变");
    check(b2bRawKeyState(config, "snapshot_activation_file_witness_v1") ==
              B2BRawKeyState::kNotFound,
          "2B1c 文件：所有拒绝均未写原始文件见证键");

    // 首次真实铸造。
    {
        RaftLog log(config, "node-1");
        log.open();
        check(log.saveSnapshotFileWithActivationWitness(desc6),
              "2B1c 文件：首次 format3 文件见证保存成功");
        log.close();
    }
    check(b2bRawKeyState(config, "snapshot_activation_file_witness_v1") ==
              B2BRawKeyState::kPresent,
          "2B1c 文件：独立只读可见文件见证键");
    {
        RaftLog logRead(config, "node-1");
        logRead.openReadOnly();
        check(logRead.snapshotIndex() == 6 && logRead.snapshotTerm() == 2,
              "2B1c 文件：首次铸造边界 6/term2 精确");
        check(!logRead.entryAt(kB2BTargetIndex).has_value() &&
                  !logRead.entryAt(kB2BBoundary).has_value(),
              "2B1c 文件：激活条目4与旧边界6已实际压缩");
        check(logRead.loadSnapshotFile().has_value() && !logRead.loadSnapshot().has_value(),
              "2B1c 文件：描述符存在且内联正文不存在");
        check(logRead.verifyLocalActivationSnapshotFileWitness(
                  primary.m_pair.m_strProof, primary.m_pair.m_strWatermark),
              "2B1c 文件：只读重开后同一 pair 文件见证验证通过");
        check(!logRead.verifyLocalActivationSnapshotWitness(primary.m_pair.m_strProof,
                                                            primary.m_pair.m_strWatermark),
              "2B1c 文件：文件见证不产生 inline 正见证");
        logRead.close();
    }
    check(b2bRawKeyState(config, "snapshot_activation_witness_v1") ==
              B2BRawKeyState::kNotFound,
          "2B1c 文件：inline 见证键不存在（无跨格式携带）");
    check(fs::exists(desc6.m_strPath), "2B1c 文件：验证后文件仍在");

    // 一次真实 carry 到 boundary7/term3（同一 pair）。
    check(appendCommitB2BBoundary(config, 7, 3),
          "2B1c 文件：追加/提交/施加真实边界 7/term3");
    // 反向跨格式：只有文件见证时，inline carry 不得被授权。
    std::string strInlineBody7;
    Cv13PairSnapshotForTest inlinePair7;
    check(snapshotB2BAtBoundary(config, 7, 3, &strInlineBody7, &inlinePair7),
          "2B1c 文件：生成 boundary7 inline 正文");
    const B2BFingerprint beforeInlineCross = b2bFingerprint(config);
    bSaved = true;
    {
        RaftLog log(config, "node-1");
        log.open();
        bSaved = log.saveSnapshotWithActivationWitness(strInlineBody7, 7, 3);
        log.close();
    }
    check(!bSaved, "2B1c 文件：文件见证不得授权 inline carry（无跨格式回退）");
    check(sameB2BFingerprint(beforeInlineCross, b2bFingerprint(config)),
          "2B1c 文件：inline 跨格式拒绝后现场不变");
    {
        RaftLog logRead(config, "node-1");
        logRead.openReadOnly();
        check(logRead.verifyLocalActivationSnapshotFileWitness(
                  primary.m_pair.m_strProof, primary.m_pair.m_strWatermark),
              "2B1c 文件：inline 跨格式拒绝后文件见证仍有效");
        logRead.close();
    }
    SnapshotFileDescriptor desc7;
    check(exportB2BFileAt(config, 7, 3, &desc7),
          "2B1c 文件：导出 boundary7/term3 真实 format3 文件");
    const auto optPair7 = las::inspectFilePair(desc7);
    check(optPair7.has_value() &&
              optPair7->m_strProof == primary.m_pair.m_strProof &&
              optPair7->m_strWatermark == primary.m_pair.m_strWatermark,
          "2B1c 文件：boundary7 文件仍含同一 pair");
    const B2BFingerprint beforeCarry = b2bFingerprint(config);
    const auto optForeign7 = las::inspectFilePair(descForeign7);
    check(optForeign7.has_value(), "2B1c 文件：外来源 boundary7 文件形状有效");
    bSaved = true;
    {
        RaftLog log(config, "node-1");
        log.open();
        bSaved = log.saveSnapshotFileWithActivationWitness(descForeign7);
        log.close();
    }
    check(!bSaved, "2B1c 文件：正确新边界上的外来文件在 carry 前被拒绝");
    check(sameB2BFingerprint(beforeCarry, b2bFingerprint(config)),
          "2B1c 文件：外来 carry 拒绝后现场不变");
    {
        RaftLog log(config, "node-1");
        log.open();
        check(log.saveSnapshotFileWithActivationWitness(desc7),
              "2B1c 文件：前一份文件见证有效时 boundary7 成功 carry");
        log.close();
    }
    {
        RaftLog logRead(config, "node-1");
        logRead.openReadOnly();
        check(logRead.snapshotIndex() == 7 && logRead.snapshotTerm() == 3,
              "2B1c 文件：carry 后边界 7/term3 精确");
        check(!logRead.entryAt(4).has_value() && !logRead.entryAt(6).has_value() &&
                  !logRead.entryAt(7).has_value(),
              "2B1c 文件：激活4、旧边界6与新边界7均已压缩");
        const auto optDesc = logRead.loadSnapshotFile();
        check(optDesc.has_value() && optDesc->m_desc.m_u64Index == 7,
              "2B1c 文件：carry 后描述符为 boundary7");
        check(logRead.verifyLocalActivationSnapshotFileWitness(
                  primary.m_pair.m_strProof, primary.m_pair.m_strWatermark),
              "2B1c 文件：carry 后同一 pair 文件见证仍真");
        check(!logRead.verifyLocalActivationSnapshotWitness(primary.m_pair.m_strProof,
                                                            primary.m_pair.m_strWatermark),
              "2B1c 文件：carry 不产生 inline 正见证");
        logRead.close();
    }
    check(fs::exists(desc7.m_strPath), "2B1c 文件：carry 后文件仍在");

    // final verify-negative：只在此刻篡改原始文件，确认失败来自内容而非键缺失。
    {
        const std::string strOriginal = readFileBytesForTest(desc7.m_strPath);
        std::string strTampered = strOriginal;
        if (!strTampered.empty()) {
            strTampered[strTampered.size() / 2] =
                static_cast<char>(strTampered[strTampered.size() / 2] ^ 0x01);
        }
        writeFileBytesForTest(desc7.m_strPath, strTampered);
        RaftLog logRead(config, "node-1");
        logRead.openReadOnly();
        check(!logRead.verifyLocalActivationSnapshotFileWitness(
                  primary.m_pair.m_strProof, primary.m_pair.m_strWatermark),
              "2B1c 文件：最终篡改原始文件使文件见证失败");
        logRead.close();
        check(b2bRawKeyState(config, "snapshot_activation_file_witness_v1") ==
                  B2BRawKeyState::kPresent,
              "2B1c 文件：最终失败来自正文篡改而非见证键缺失");
        check(fs::exists(desc7.m_strPath), "2B1c 文件：篡改后文件路径仍存在");
    }
}

void testB2BFileOrdinaryDescriptorClear(const fs::path &pathRoot) {
    using namespace sp::engine;
    const fs::path pathNode = pathRoot / "p4-2b1c-ordinary-clear";
    fs::remove_all(pathNode);
    fs::create_directories(pathNode);
    const sp::Config config = makeB2BConfig(pathNode);
    B2BPrepared primary;
    check(prepareB2BRoot(config, b2bActivationPayload("req-2b1c-clear"), kB2BBoundary,
                         &primary),
          "2B1c 清除：预置真实现场");
    SnapshotFileDescriptor desc6;
    check(exportB2BFileAt(config, 6, 2, &desc6), "2B1c 清除：导出真实文件");
    {
        RaftLog log(config, "node-1");
        log.open();
        check(log.saveSnapshotFileWithActivationWitness(desc6),
              "2B1c 清除：文件见证首次保存");
        log.close();
    }
    check(b2bRawKeyState(config, "snapshot_activation_file_witness_v1") ==
              B2BRawKeyState::kPresent,
          "2B1c 清除：普通描述符发布前文件见证键存在");
    {
        RaftLog log(config, "node-1");
        log.open();
        check(log.saveSnapshotFile(desc6, false),
              "2B1c 清除：同边界普通描述符发布成功");
        log.close();
    }
    check(b2bRawKeyState(config, "snapshot_activation_file_witness_v1") ==
              B2BRawKeyState::kNotFound,
          "2B1c 清除：独立只读确认文件见证键 IsNotFound");
    {
        RaftLog logRead(config, "node-1");
        logRead.openReadOnly();
        check(logRead.loadSnapshotFile().has_value(),
              "2B1c 清除：描述符仍存在（不是无快照假阴性）");
        check(!logRead.verifyLocalActivationSnapshotFileWitness(
                  primary.m_pair.m_strProof, primary.m_pair.m_strWatermark),
              "2B1c 清除：普通描述符后文件见证失败");
        logRead.close();
    }
    check(fs::exists(desc6.m_strPath), "2B1c 清除：文件仍在");
}

void testB2BFileNoInlineCrossFormatCarry(const fs::path &pathRoot) {
    using namespace sp::engine;
    const fs::path pathNode = pathRoot / "p4-2b1c-inline-to-file";
    fs::remove_all(pathNode);
    fs::create_directories(pathNode);
    const sp::Config config = makeB2BConfig(pathNode);
    B2BPrepared primary;
    check(prepareB2BRoot(config, b2bActivationPayload("req-2b1c-cross"), kB2BBoundary,
                         &primary),
          "2B1c 跨格式：预置真实现场");
    {
        RaftLog log(config, "node-1");
        log.open();
        check(log.saveSnapshotWithActivationWitness(primary.m_strBody, 6, 2),
              "2B1c 跨格式：先建立 inline 见证并压缩激活");
        log.close();
    }
    check(appendCommitB2BBoundary(config, 7, 3),
          "2B1c 跨格式：追加/提交/施加真实边界 7/term3");
    SnapshotFileDescriptor desc7;
    check(exportB2BFileAt(config, 7, 3, &desc7),
          "2B1c 跨格式：导出 boundary7 真实 format3 文件");
    check(b2bRawKeyState(config, "snapshot_activation_file_witness_v1") ==
              B2BRawKeyState::kNotFound,
          "2B1c 跨格式：文件见证键在尝试前不存在");
    const B2BFingerprint before = b2bFingerprint(config);
    bool bSaved = true;
    {
        RaftLog log(config, "node-1");
        log.open();
        bSaved = log.saveSnapshotFileWithActivationWitness(desc7);
        log.close();
    }
    check(!bSaved,
          "2B1c 跨格式：激活已压缩时 inline 见证不得授权新的 sp3 文件见证");
    check(sameB2BFingerprint(before, b2bFingerprint(config)),
          "2B1c 跨格式：拒绝后日志/正文/提交/检查点不变");
    check(b2bRawKeyState(config, "snapshot_activation_file_witness_v1") ==
              B2BRawKeyState::kNotFound,
          "2B1c 跨格式：拒绝后仍无文件见证键");
    {
        RaftLog logRead(config, "node-1");
        logRead.openReadOnly();
        check(logRead.verifyLocalActivationSnapshotWitness(primary.m_pair.m_strProof,
                                                           primary.m_pair.m_strWatermark),
              "2B1c 跨格式：原 inline 见证保持有效（未被跨格式消费）");
        logRead.close();
    }
}

// ---- P4 2B1d：私有 kLocalSnapshotFixture 真实启动/恢复（仅测试构造点）----
constexpr char kLocalSnapshotSentinelKey[] = "test/2b1d/local-snapshot-sentinel";

bool seedLocalSnapshotLog(const sp::Config &config, const std::string &strPayload) {
    using namespace sp::engine;
    RaftLog log(config, "node-1");
    log.open();
    bool bOk = log.seedConfState({"node-1"});
    bOk = bOk && log.append({{1, 1, "cmd-1"},
                             {1, 2, cvActivationConfPayload(2, {"node-1"})},
                             {1, 3, "cmd-3"},
                             {1, kB2BTargetIndex, strPayload},
                             {1, 5, "cmd-5"},
                             {kB2BBoundaryTerm, kB2BBoundary, "cmd-6"}},
                            kB2BBoundary);
    bOk = bOk && log.setLastApplied(kB2BBoundary);
    log.close();
    return bOk;
}

bool writeLocalSnapshotSentinel(const sp::Config &config) {
    using namespace sp::engine;
    MetaState meta(config, "node-1");
    meta.open();
    const bool bOk = meta.putGeneric(MetaState::cfMeta(), kLocalSnapshotSentinelKey, "present");
    meta.close();
    return bOk;
}

bool readLocalSnapshotSentinel(const sp::Config &config) {
    using namespace sp::engine;
    MetaState meta(config, "node-1");
    meta.openReadOnly();
    const auto optValue = meta.getGeneric(MetaState::cfMeta(), kLocalSnapshotSentinelKey);
    meta.close();
    return optValue.has_value() && *optValue == "present";
}

Cv13PairSnapshotForTest readLocalSnapshotPair(const sp::Config &config) {
    using namespace sp::engine;
    MetaState meta(config, "node-1");
    meta.openReadOnly();
    const Cv13PairSnapshotForTest pair = readCv13PairForTest(meta);
    meta.close();
    return pair;
}

struct LocalSnapshotBase {
    sp::Config m_config;
    std::string m_strBody;
    Cv13PairSnapshotForTest m_pair;
    sp::engine::SnapshotFileDescriptor m_desc;
    bool m_bFile = false;
};

bool prepareLocalSnapshotBase(const fs::path &pathNode, bool bFile,
                              const std::string &strRequestId, LocalSnapshotBase *pOut) {
    using namespace sp::engine;
    fs::remove_all(pathNode);
    fs::create_directories(pathNode);
    pOut->m_config = makeRetainedStartupConfig(pathNode);
    pOut->m_bFile = bFile;
    const std::string strPayload = retainedActivationPayload(strRequestId);
    if (!seedLocalSnapshotLog(pOut->m_config, strPayload) ||
        !buildB2BBody(pOut->m_config, strPayload, &pOut->m_strBody, &pOut->m_pair)) {
        return false;
    }
    if (bFile && !exportB2BFileAt(pOut->m_config, kB2BBoundary, kB2BBoundaryTerm,
                                  &pOut->m_desc)) {
        return false;
    }
    bool bSaved = false;
    {
        RaftLog log(pOut->m_config, "node-1");
        log.open();
        bSaved = bFile ? log.saveSnapshotFileWithActivationWitness(pOut->m_desc)
                       : log.saveSnapshotWithActivationWitness(
                             pOut->m_strBody, kB2BBoundary, kB2BBoundaryTerm);
        log.close();
    }
    return bSaved && writeLocalSnapshotSentinel(pOut->m_config);
}

bool tryDefaultEngineStart(const sp::Config &config) {
    using namespace sp::engine;
    bool bStarted = false;
    try {
        auto upEngine = std::make_unique<DistributedEngine>(
            config, manualMetricsComponentsForTest());
        bStarted = upEngine->start();
        if (bStarted) stopEngineBackgroundForTest(*upEngine);
        upEngine->stop();
    } catch (const std::exception &) {
        bStarted = false;
    }
    return bStarted;
}

bool tryRetainedOnlyStart(const sp::Config &config) {
    using namespace sp::engine;
    bool bStarted = false;
    try {
        auto upEngine =
            sp::engine::lineage_evidence_fixture::CommittedActivationApplyHarness::
                MakeRetainedOnlyFixture(config);
        if (upEngine != nullptr) {
            bStarted = upEngine->start();
            if (bStarted) stopEngineBackgroundForTest(*upEngine);
            upEngine->stop();
        }
    } catch (const std::exception &) {
        bStarted = false;
    }
    return bStarted;
}

bool tryLocalSnapshotStart(const sp::Config &config) {
    using namespace sp::engine;
    bool bStarted = false;
    try {
        auto upEngine =
            sp::engine::lineage_evidence_fixture::CommittedActivationApplyHarness::
                MakeLocalSnapshotFixture(config);
        if (upEngine != nullptr) {
            bStarted = upEngine->start();
            if (bStarted) {
                // 2B1d：恢复成功不是对外服务；必须在停止前确认 ready() 仍为 false。
                std::string strReadyDetail;
                check(!upEngine->ready(strReadyDetail),
                      "2B1d 本地快照恢复：start() 成功但不发布 ready/服务");
                stopEngineBackgroundForTest(*upEngine);
            }
            upEngine->stop();
        }
    } catch (const std::exception &) {
        bStarted = false;
    }
    return bStarted;
}

void runLocalSnapshotPositive(const fs::path &pathRoot, bool bFile) {
    using namespace sp::engine;
    namespace las = sp::engine::lineage_activation_snapshot;
    const std::string strKind = bFile ? "format3" : "format2";
    LocalSnapshotBase base;
    check(prepareLocalSnapshotBase(pathRoot / ("p4-2b1d-positive-" + strKind), bFile,
                                   "req-2b1d-positive", &base),
          "2B1d 正向(" + strKind + ")：预置 solo self/conf@2、witness、sentinel");
    const B2BFingerprint before = b2bFingerprint(base.m_config);
    check(before.m_u64SnapshotIndex == kB2BBoundary &&
              before.m_u64CommitIndex == kB2BBoundary &&
              before.m_u64LastApplied == kB2BBoundary &&
              before.m_u64LastIndex == kB2BBoundary && !before.m_bMarkerPresent,
          "2B1d 正向(" + strKind + ")：commit=lastApplied=lastIndex=snapshotIndex=6、无后缀/标记");
    check(readLocalSnapshotSentinel(base.m_config),
          "2B1d 正向(" + strKind + ")：捕获后 sentinel 存在");
    check(!tryDefaultEngineStart(base.m_config),
          "2B1d 正向(" + strKind + ")：默认启动仍拒绝同一现场");
    check(readLocalSnapshotSentinel(base.m_config),
          "2B1d 正向(" + strKind + ")：默认拒绝未 Restore、sentinel 仍在");
    check(!tryRetainedOnlyStart(base.m_config),
          "2B1d 正向(" + strKind + ")：2A retained-only 仍拒绝带快照现场");
    check(readLocalSnapshotSentinel(base.m_config),
          "2B1d 正向(" + strKind + ")：2A 拒绝未 Restore、sentinel 仍在");
    const bool bStarted = tryLocalSnapshotStart(base.m_config);
    check(bStarted, "2B1d 正向(" + strKind + ")：私有本地快照模式实际 start() 成功");
    if (bStarted) {
        check(!readLocalSnapshotSentinel(base.m_config),
              "2B1d 正向(" + strKind + ")：真实 RestoreFn 用镜像替换了 sentinel");
        const Cv13PairSnapshotForTest pairAfter = readLocalSnapshotPair(base.m_config);
        check(pairAfter.m_strProof == base.m_pair.m_strProof &&
                  pairAfter.m_strWatermark == base.m_pair.m_strWatermark,
              "2B1d 正向(" + strKind + ")：恢复后 pair 原始字节保持不变");
        const B2BFingerprint after = b2bFingerprint(base.m_config);
        check(after.m_u64SnapshotIndex == kB2BBoundary &&
                  after.m_u64CommitIndex >= kB2BBoundary &&
                  after.m_u64LastApplied >= kB2BBoundary && !after.m_bMarkerPresent,
              "2B1d 正向(" + strKind + ")：恢复后边界/提交/检查点不倒退、无标记");
        RaftLog logRead(base.m_config, "node-1");
        logRead.openReadOnly();
        if (bFile) {
            check(logRead.loadSnapshotFile().has_value() && !logRead.loadSnapshot().has_value(),
                  "2B1d 正向(format3)：descriptor 存在、inline body 不存在");
            check(logRead.verifyLocalActivationSnapshotFileWitness(
                      base.m_pair.m_strProof, base.m_pair.m_strWatermark),
                  "2B1d 正向(format3)：恢复后文件见证仍与同一 pair 一致");
            check(!logRead.verifyLocalActivationSnapshotWitness(
                      base.m_pair.m_strProof, base.m_pair.m_strWatermark),
                  "2B1d 正向(format3)：不产生 inline 正见证");
        } else {
            const auto optBody = logRead.loadSnapshot();
            check(optBody.has_value() && *optBody == base.m_strBody,
                  "2B1d 正向(format2)：恢复后 inline 快照正文逐字节一致");
            check(logRead.verifyLocalActivationSnapshotWitness(
                      base.m_pair.m_strProof, base.m_pair.m_strWatermark),
                  "2B1d 正向(format2)：恢复后 inline 见证仍与同一 pair 一致");
            check(!logRead.verifyLocalActivationSnapshotFileWitness(
                      base.m_pair.m_strProof, base.m_pair.m_strWatermark),
                  "2B1d 正向(format2)：不产生文件正见证");
        }
        logRead.close();
    }
}

// 拒绝必须在 RestoreFn 之前：sentinel/pair/boundary/标记均不变。
void expectLocalSnapshotRejected(const LocalSnapshotBase &base, const std::string &strLabel) {
    const Cv13PairSnapshotForTest pairBefore = readLocalSnapshotPair(base.m_config);
    const B2BFingerprint before = b2bFingerprint(base.m_config);
    const bool bStarted = tryLocalSnapshotStart(base.m_config);
    check(!bStarted, "2B1d 拒绝(" + strLabel + ")：私有本地快照模式不启动");
    check(readLocalSnapshotSentinel(base.m_config),
          "2B1d 拒绝(" + strLabel + ")：未 Restore、sentinel 仍在");
    const Cv13PairSnapshotForTest pairAfter = readLocalSnapshotPair(base.m_config);
    check(pairAfter.m_strProof == pairBefore.m_strProof &&
              pairAfter.m_strWatermark == pairBefore.m_strWatermark,
          "2B1d 拒绝(" + strLabel + ")：pair 原始字节未被改写");
    check(sameB2BFingerprint(before, b2bFingerprint(base.m_config)),
          "2B1d 拒绝(" + strLabel + ")：边界/标记/提交/检查点未被改写");
}

void testLocalSnapshotFixtureRejections(const fs::path &pathRoot) {
    using namespace sp::engine;
    // 1) 同一快照被普通 inline save 清除 witness。
    {
        LocalSnapshotBase base;
        check(prepareLocalSnapshotBase(pathRoot / "p4-2b1d-wipe", false,
                                       "req-2b1d-wipe", &base),
              "2B1d 拒绝(wipe)：预置现场");
        {
            RaftLog log(base.m_config, "node-1");
            log.open();
            check(log.saveSnapshot(base.m_strBody, kB2BBoundary, kB2BBoundaryTerm),
                  "2B1d 拒绝(wipe)：普通 inline save 清除 witness");
            log.close();
        }
        expectLocalSnapshotRejected(base, "inline-witness-wiped");
    }
    // 2) 原始 pair 与快照/witness 不匹配（shape-valid 的另一种 request）。
    {
        LocalSnapshotBase base;
        check(prepareLocalSnapshotBase(pathRoot / "p4-2b1d-pair-mismatch", false,
                                       "req-2b1d-pair", &base),
              "2B1d 拒绝(pair)：预置现场");
        sp::Json jsProof = sp::parseJsonStrict(base.m_pair.m_strProof, "proof");
        jsProof["payload"]["request_id"] = "req-2b1d-mismatch";
        const std::string strChangedProof = sp::dumpJson(jsProof);
        MetaState meta(base.m_config, "node-1");
        meta.open();
        check(meta.putGeneric(MetaState::cfMeta(), kActivationRecordKey, strChangedProof),
              "2B1d 拒绝(pair)：写入 shape-valid 但不匹配的 proof");
        meta.close();
        expectLocalSnapshotRejected(base, "raw-pair-mismatch");
        const Cv13PairSnapshotForTest pairAfter = readLocalSnapshotPair(base.m_config);
        check(pairAfter.m_strProof == strChangedProof,
              "2B1d 拒绝(pair)：拒绝未回写原始 pair");
    }
    // 3) 真实 format3 文件被篡改（disposable 原文件）。
    {
        LocalSnapshotBase base;
        check(prepareLocalSnapshotBase(pathRoot / "p4-2b1d-file-tamper", true,
                                       "req-2b1d-tamper", &base),
              "2B1d 拒绝(tamper)：预置 format3 现场");
        std::string strBytes = readFileBytesForTest(base.m_desc.m_strPath);
        check(!strBytes.empty(), "2B1d 拒绝(tamper)：读取真实文件");
        strBytes[strBytes.size() / 2] = static_cast<char>(strBytes[strBytes.size() / 2] ^ 0x01);
        writeFileBytesForTest(base.m_desc.m_strPath, strBytes);
        expectLocalSnapshotRejected(base, "format3-file-tampered");
        check(readFileBytesForTest(base.m_desc.m_strPath) == strBytes,
              "2B1d 拒绝(tamper)：拒绝未改写被篡改文件");
    }
    // 4) 快照边界之后存在持久化后缀。
    {
        LocalSnapshotBase base;
        check(prepareLocalSnapshotBase(pathRoot / "p4-2b1d-suffix", false,
                                       "req-2b1d-suffix", &base),
              "2B1d 拒绝(suffix)：预置现场");
        check(appendCommitB2BBoundary(base.m_config, 7, 3),
              "2B1d 拒绝(suffix)：制造真实持久化后缀 7/term3");
        expectLocalSnapshotRejected(base, "durable-suffix");
    }
}

// ---- P4 2B2a：入站快照激活分类（只分类，不接收/不安装）----
std::string makeFormat2Inbound(uint64_t u64Index, uint64_t u64Term,
                               const std::vector<std::pair<std::string, std::string>> &vMeta) {
    sp::Json jsMeta = sp::Json::array();
    for (const auto &[strKey, strValue] : vMeta) {
        jsMeta.push_back({{"k", sp::base64UrlEncode(strKey)},
                          {"v", sp::base64UrlEncode(strValue)}});
    }
    return sp::canonicalJson({{"commit_index", u64Index},
                              {"term", u64Term},
                              {"format", 2},
                              {"data", sp::Json{{"meta", jsMeta}}}});
}

std::string makeLegacyRawInbound(uint64_t u64Index, uint64_t u64Term, const sp::Json &jsMeta) {
    return sp::canonicalJson(
        {{"commit_index", u64Index}, {"term", u64Term}, {"data", sp::Json{{"meta", jsMeta}}}});
}

// 真实 MetaState 导出旧式 format3：先落 raw 水位，再在期望缓存口径下导出。
bool exportLegacyFormat3(const fs::path &pathNode,
                         const std::optional<std::string> &optRawWatermark,
                         uint64_t u64Index, uint64_t u64Term,
                         sp::engine::SnapshotFileDescriptor *pDesc) {
    using namespace sp::engine;
    fs::remove_all(pathNode);
    fs::create_directories(pathNode);
    sp::Config config = makeEngineConfig(pathNode);
    config.m_strNodeId = "node-1";
    {
        MetaState meta(config, "node-1");
        meta.open();
        if (optRawWatermark.has_value() &&
            !meta.putGeneric(MetaState::cfMeta(), keyMaxCommandVersion(), *optRawWatermark)) {
            meta.close();
            return false;
        }
        meta.close();
    }
    MetaState meta(config, "node-1");
    meta.open();  // 重新打开后缓存值等于刚写入的 raw 水位。
    meta.setCommitIndex(u64Index);
    meta.setTerm(u64Term);
    const bool bOk = meta.exportSnapshotFile(u64Index, u64Term, pDesc);
    meta.close();
    if (!bOk) return false;
    pDesc->m_u64CommitIndex = u64Index;
    return true;
}

// 头部缓存 4、raw 水位 5：两值都是旧版本，但不一致。
bool exportHeaderMismatchLegacyFormat3(const fs::path &pathNode,
                                       sp::engine::SnapshotFileDescriptor *pDesc) {
    using namespace sp::engine;
    fs::remove_all(pathNode);
    fs::create_directories(pathNode);
    sp::Config config = makeEngineConfig(pathNode);
    config.m_strNodeId = "node-1";
    {
        MetaState meta(config, "node-1");
        meta.open();
        const bool bOk = meta.putGeneric(MetaState::cfMeta(), keyMaxCommandVersion(),
                                          sp::dumpJson({{"max_command_version", 4}}));
        meta.close();
        if (!bOk) return false;
    }
    MetaState meta(config, "node-1");
    meta.open();  // 缓存镜像 = 4
    const bool bRaw = meta.putGeneric(MetaState::cfMeta(), keyMaxCommandVersion(),
                                      sp::dumpJson({{"max_command_version", 5}}));
    meta.setCommitIndex(3);
    meta.setTerm(1);
    const bool bOk = bRaw && meta.exportSnapshotFile(3, 1, pDesc);
    meta.close();
    if (!bOk) return false;
    pDesc->m_u64CommitIndex = 3;
    return true;
}

void testInboundSnapshotActivationClassification(const fs::path &pathRoot) {
    using namespace sp::engine;
    namespace las = sp::engine::lineage_activation_snapshot;
    using las::SnapshotActivationClass;
    const std::string strWm5 = sp::dumpJson({{"max_command_version", 5}});
    const std::string strWm12 = sp::dumpJson({{"max_command_version", 12}});
    const std::string strWm13 = sp::dumpJson({{"max_command_version", 13}});

    // 真实本地激活图像（format2 + format3）。
    const fs::path pathReal = pathRoot / "p4-2b2a-real";
    fs::remove_all(pathReal);
    fs::create_directories(pathReal);
    const sp::Config configReal = makeB2BConfig(pathReal);
    B2BPrepared real;
    check(prepareB2BRoot(configReal, b2bActivationPayload("req-2b2a-real"),
                         kB2BBoundary, &real),
          "2B2a：预置真实 2B 激活图像");
    SnapshotFileDescriptor descReal;
    check(exportB2BFileAt(configReal, kB2BBoundary, kB2BBoundaryTerm, &descReal),
          "2B2a：导出真实 format3 激活图像");
    check(las::classifyInboundInline(real.m_strBody, kB2BBoundary, kB2BBoundaryTerm) ==
              SnapshotActivationClass::kActivationPresent,
          "2B2a：真实 format2 激活图像 -> kActivationPresent（非准入）");
    check(las::classifyInboundFile(descReal) == SnapshotActivationClass::kActivationPresent,
          "2B2a：真实 format3 激活图像 -> kActivationPresent（非准入）");

    // format2 legacy：缺失水位与显式 <=11。
    check(las::classifyInboundInline(makeFormat2Inbound(3, 1, {}), 3, 1) ==
              SnapshotActivationClass::kLegacy,
          "2B2a：format2 缺失 pair -> kLegacy");
    check(las::classifyInboundInline(
              makeFormat2Inbound(3, 1, {{keyMaxCommandVersion(), strWm5}}), 3, 1) ==
              SnapshotActivationClass::kLegacy,
          "2B2a：format2 显式 legacy 水位 5 -> kLegacy");

    // format3 legacy：真实导出的缺键状态及显式水位。
    SnapshotFileDescriptor descLegacyAbsent;
    check(exportLegacyFormat3(pathRoot / "p4-2b2a-legacy-absent", std::nullopt,
                              3, 1, &descLegacyAbsent) &&
              las::classifyInboundFile(descLegacyAbsent) == SnapshotActivationClass::kLegacy,
          "2B2a：真实 format3 导出没有水位键、头部镜像为 0 -> kLegacy");
    SnapshotFileDescriptor descLegacy1;
    SnapshotFileDescriptor descLegacy5;
    check(exportLegacyFormat3(pathRoot / "p4-2b2a-legacy1",
                              sp::dumpJson({{"max_command_version", 1}}), 3, 1, &descLegacy1),
          "2B2a：真实 format3 导出 legacy 水位 1");
    check(exportLegacyFormat3(pathRoot / "p4-2b2a-legacy5", strWm5, 3, 1, &descLegacy5),
          "2B2a：真实 format3 导出 legacy 水位 5");
    check(las::classifyInboundFile(descLegacy1) == SnapshotActivationClass::kLegacy,
          "2B2a：format3 水位 1 -> kLegacy");
    check(las::classifyInboundFile(descLegacy5) == SnapshotActivationClass::kLegacy,
          "2B2a：format3 水位 5 -> kLegacy");

    const std::string strProofOnly = makeFormat2Inbound(
        3, 1, {{"lineage/activation/v1", real.m_pair.m_strProof}});
    check(las::classifyInboundInline(strProofOnly, 3, 1) ==
              SnapshotActivationClass::kInvalidOrUnavailable,
          "2B2a：只有 proof、缺水位 -> invalid");
    check(las::classifyInboundInline(
              makeFormat2Inbound(3, 1, {{keyMaxCommandVersion(), strWm13}}), 3, 1) ==
              SnapshotActivationClass::kInvalidOrUnavailable,
          "2B2a：只有精确 13、缺 proof -> invalid");
    check(las::classifyInboundInline(
              makeFormat2Inbound(3, 1, {{keyMaxCommandVersion(), strWm12}}), 3, 1) ==
              SnapshotActivationClass::kInvalidOrUnavailable,
          "2B2a：保留 12 且无 proof -> invalid");
    check(las::classifyInboundInline(
              makeFormat2Inbound(3, 1, {{"lineage/activation/v1", "not-json"},
                                        {keyMaxCommandVersion(), strWm13}}),
              3, 1) == SnapshotActivationClass::kInvalidOrUnavailable,
          "2B2a：畸形 proof + 13 -> invalid");
    check(las::classifyInboundInline(
              makeFormat2Inbound(3, 1, {{"lineage/activation/v1",
                                         std::string(200 * 1024, 'x')},
                                        {keyMaxCommandVersion(), strWm13}}),
              3, 1) == SnapshotActivationClass::kInvalidOrUnavailable,
          "2B2a：超限 proof + 13 -> invalid");
    check(las::classifyInboundInline(
              makeFormat2Inbound(3, 1, {{keyMaxCommandVersion(), strWm5},
                                        {keyMaxCommandVersion(), strWm5}}),
              3, 1) == SnapshotActivationClass::kInvalidOrUnavailable,
          "2B2a：format2 重复解码 meta 键 -> invalid");
    check(las::classifyInboundInline(real.m_strBody, kB2BBoundary + 1, kB2BBoundaryTerm) ==
              SnapshotActivationClass::kInvalidOrUnavailable,
          "2B2a：inline 期望坐标不匹配 -> invalid");

    // 旧式（无 format）原生 meta：activation 键值非字符串必须 invalid（source correcting）。
    sp::Json jsLegacyMeta = sp::Json::object();
    jsLegacyMeta["lineage/activation/v1"] = 123;
    jsLegacyMeta[keyMaxCommandVersion()] = strWm5;
    check(las::classifyInboundInline(makeLegacyRawInbound(3, 1, jsLegacyMeta), 3, 1) ==
              SnapshotActivationClass::kInvalidOrUnavailable,
          "2B2a：旧式原生 activation 键非字符串 -> invalid");

    // 文件：坐标/摘要/内容/头部口径不一致。
    SnapshotFileDescriptor descBadCoords = descReal;
    descBadCoords.m_u64Index = kB2BBoundary + 1;
    check(las::classifyInboundFile(descBadCoords) ==
              SnapshotActivationClass::kInvalidOrUnavailable,
          "2B2a：format3 描述符坐标不匹配 -> invalid");
    SnapshotFileDescriptor descBadHash = descReal;
    if (!descBadHash.m_strSha256.empty()) {
        descBadHash.m_strSha256[0] = descBadHash.m_strSha256[0] == '0' ? '1' : '0';
    }
    check(las::classifyInboundFile(descBadHash) ==
              SnapshotActivationClass::kInvalidOrUnavailable,
          "2B2a：format3 描述符摘要错误 -> invalid");
    SnapshotFileDescriptor descTampered;
    if (makeTamperedB2BFileCopy(configReal, descReal, &descTampered)) {
        check(las::classifyInboundFile(descTampered) ==
                  SnapshotActivationClass::kInvalidOrUnavailable,
              "2B2a：format3 文件篡改副本 -> invalid");
    }
    SnapshotFileDescriptor descHeaderMismatch;
    check(exportHeaderMismatchLegacyFormat3(pathRoot / "p4-2b2a-header-mismatch",
                                            &descHeaderMismatch),
           "2B2a：导出头部4/raw水位5的 legacy 文件");
    check(las::classifyInboundFile(descHeaderMismatch) ==
              SnapshotActivationClass::kInvalidOrUnavailable,
          "2B2a：头部 cv 不等于有效 legacy raw 水位 -> invalid");
}

// ---- P4 2B2b：入站安装激活 fence（scoped inline，仅测试 friend 指针）----
struct InstallFenceNode {
    sp::Config m_config;
    std::unique_ptr<sp::engine::MetaState> m_upMeta;
    std::unique_ptr<sp::engine::RaftNode> m_upNode;
    sp::engine::SnapshotFileRegistry m_registry;
    std::atomic<int> m_nRestoreCalls{0};
    std::atomic<int> m_nFileRestoreCalls{0};
    bool m_bFailFirstRestore = false;
    bool m_bFailFirstFileRestore = false;

    bool Open(const fs::path &pathNode,
              const std::function<void(sp::engine::MetaState &)> &fnPre) {
        using namespace sp::engine;
        fs::remove_all(pathNode);
        fs::create_directories(pathNode);
        m_config = makeEngineConfig(pathNode);
        m_config.m_strNodeId = "node-1";
        m_config.m_vClusterNodes = {"node-1", "node-2"};
        m_upMeta = std::make_unique<MetaState>(m_config, "node-1");
        m_upMeta->open();
        if (fnPre) fnPre(*m_upMeta);
        RaftLog log(m_config, "node-1");
        log.open();
        const bool bOk = log.seedConfState({"node-1", "node-2"});
        log.close();
        return bOk;
    }

    void Start() {
        using namespace sp::engine;
        m_upNode = std::make_unique<RaftNode>(
            m_config, "node-1", nullptr,
            [](uint64_t, const std::string &) { return std::string("{}"); },
            [this]() { return m_upMeta->snapshotJson(); },
            [this](const std::string &strSnapshot) {
                const int nCall = m_nRestoreCalls.fetch_add(1);
                if (m_bFailFirstRestore && nCall == 0) return false;  // 逻辑失败，非物理 IO
                return m_upMeta->restoreSnapshotJson(strSnapshot);
            },
            nullptr, nullptr,
            [this](const SnapshotFileDescriptor &desc, uint64_t u64Index, uint64_t u64Term) {
                const int nCall = m_nFileRestoreCalls.fetch_add(1);
                if (m_bFailFirstFileRestore && nCall == 0) return false;  // 逻辑失败
                return m_upMeta->restoreSnapshotFile(desc, u64Index, u64Term);
            },
            nullptr);
        m_upNode->setSnapshotFileRegistry(&m_registry);
        sp::engine::lineage_evidence_fixture::InboundActivationFenceHarness::Attach(
            *m_upNode, *m_upMeta);
        m_upNode->start();
    }

    bool Install(uint64_t u64Index, uint64_t u64Term, const std::string &strBody) {
        return m_upNode->handleInstallSnapshot(1, "node-2", u64Index, u64Term, strBody);
    }

    bool InstallFile(const SnapshotFileDescriptor &desc, uint64_t u64Index, uint64_t u64Term) {
        return m_upNode->installSnapshotFile(desc, 1, "node-2", u64Index, u64Term);
    }

    bool StageFile(const std::string &strBytes, uint64_t u64Index, uint64_t u64Term) {
        return m_upNode->stageAndInstallSnapshotFile(strBytes, 1, "node-2", u64Index, u64Term);
    }

    void Stop() {
        if (m_upNode != nullptr) {
            m_upNode->stop();
            m_upNode.reset();
        }
        if (m_upMeta != nullptr) {
            m_upMeta->close();
            m_upMeta.reset();
        }
    }
};

bool buildLegacyInstallBody(const fs::path &pathSrc, uint64_t u64Index, uint64_t u64Term,
                            const std::string &strSentinelKey, std::string *pstrBody) {
    using namespace sp::engine;
    fs::remove_all(pathSrc);
    fs::create_directories(pathSrc);
    sp::Config config = makeEngineConfig(pathSrc);
    config.m_strNodeId = "node-1";
    MetaState meta(config, "node-1");
    meta.open();
    const bool bOk = meta.putGeneric(MetaState::cfMeta(), strSentinelKey, "installed") &&
                     [&]() {
                         meta.setCommitIndex(u64Index);
                         meta.setTerm(u64Term);
                         *pstrBody = meta.snapshotJson();
                         return !pstrBody->empty();
                     }();
    meta.close();
    return bOk;
}

bool localSentinelPresent(const fs::path &pathNode) {
    using namespace sp::engine;
    sp::Config config = makeEngineConfig(pathNode);
    config.m_strNodeId = "node-1";
    MetaState meta(config, "node-1");
    meta.openReadOnly();
    const auto optValue = meta.getGeneric(MetaState::cfMeta(), "test/2b2b/local");
    meta.close();
    return optValue.has_value() && *optValue == "local";
}

std::optional<std::string> localMetaValue(const fs::path &pathNode, const std::string &strKey) {
    using namespace sp::engine;
    sp::Config config = makeEngineConfig(pathNode);
    config.m_strNodeId = "node-1";
    MetaState meta(config, "node-1");
    meta.openReadOnly();
    const auto optValue = meta.getGeneric(MetaState::cfMeta(), strKey);
    meta.close();
    return optValue;
}

Cv13PairSnapshotForTest readLocalInstallPair(const fs::path &pathNode) {
    using namespace sp::engine;
    sp::Config config = makeEngineConfig(pathNode);
    config.m_strNodeId = "node-1";
    MetaState meta(config, "node-1");
    meta.openReadOnly();
    const Cv13PairSnapshotForTest pair = readCv13PairForTest(meta);
    meta.close();
    return pair;
}

void testInboundInstallActivationFence(const fs::path &pathRoot) {
    using namespace sp::engine;
    namespace las = sp::engine::lineage_activation_snapshot;
    using las::SnapshotActivationClass;

    // 真实激活 body（format2 pair+13）与外来源 legacy body。
    const fs::path pathActivation = pathRoot / "p4-2b2b-activation-src";
    fs::remove_all(pathActivation);
    fs::create_directories(pathActivation);
    const sp::Config configActivation = makeB2BConfig(pathActivation);
    B2BPrepared activation;
    check(prepareB2BRoot(configActivation, b2bActivationPayload("req-2b2b-activation"),
                         kB2BBoundary, &activation),
          "2B2b：预置真实 format2 激活 body");
    check(las::classifyInboundInline(activation.m_strBody, kB2BBoundary,
                                     kB2BBoundaryTerm) ==
              SnapshotActivationClass::kActivationPresent,
          "2B2b：激活 body 分类为 kActivationPresent");

    // 1) 合法 legacy 安装：成功、真实 RestoreFn、检查点/标记完成。
    {
        const fs::path pathNode = pathRoot / "p4-2b2b-legacy-ok";
        std::string strLegacyBody;
        check(buildLegacyInstallBody(pathRoot / "p4-2b2b-legacy-src", 5, 1,
                                     "test/2b2b/installed", &strLegacyBody),
              "2B2b legacy：真实 MetaState 导出 legacy body");
        check(las::classifyInboundInline(strLegacyBody, 5, 1) ==
                  SnapshotActivationClass::kLegacy,
              "2B2b legacy：来源 body 分类为 kLegacy");
        InstallFenceNode fixture;
        check(fixture.Open(pathNode, [](MetaState &meta) {
                  (void)meta.putGeneric(MetaState::cfMeta(), "test/2b2b/local", "local");
              }),
              "2B2b legacy：预置稳定 scratch 节点与本地 MetaState");
        fixture.Start();
        const bool bInstalled = fixture.Install(5, 1, strLegacyBody);
        check(bInstalled, "2B2b legacy：合法 legacy inline 安装成功");
        check(fixture.m_nRestoreCalls.load() == 1,
              "2B2b legacy：真实 RestoreFn 恰调用一次");
        check(fixture.m_upNode->appliedIndex() == 5 &&
                  fixture.m_upNode->commitIndex() == 5,
              "2B2b legacy：节点检查点推进到 5");
        fixture.Stop();
        const B2BFingerprint raft = b2bFingerprint([&]() {
            sp::Config config = makeEngineConfig(pathNode);
            config.m_strNodeId = "node-1";
            return config;
        }());
        check(raft.m_u64SnapshotIndex == 5 && raft.m_u64LastApplied == 5 &&
                  raft.m_u64CommitIndex == 5 && !raft.m_bMarkerPresent,
              "2B2b legacy：停止后 Raft 边界/检查点完成且无标记");
        check(localMetaValue(pathNode, "test/2b2b/installed").has_value(),
              "2B2b legacy：镜像安装了来源 sentinel");
        check(!localSentinelPresent(pathNode),
              "2B2b legacy：旧本地 sentinel 被真实 resture 镜像替换");
    }

    // 2) 入站激活/13-only/畸形必须在 prewrite 前拒绝，且不 Restore。
    {
        const fs::path pathNode = pathRoot / "p4-2b2b-activation-refused";
        InstallFenceNode fixture;
        check(fixture.Open(pathNode, [](MetaState &meta) {
                  (void)meta.putGeneric(MetaState::cfMeta(), "test/2b2b/local", "local");
              }),
              "2B2b 激活拒绝：预置节点/本地 MetaState");
        fixture.Start();
        check(!fixture.Install(kB2BBoundary, kB2BBoundaryTerm, activation.m_strBody),
              "2B2b 激活拒绝：入站激活 body 被拒绝");
        check(fixture.m_nRestoreCalls.load() == 0,
              "2B2b 激活拒绝：未调用 RestoreFn");
        const std::string strWm13 =
            sp::dumpJson({{"max_command_version", 13}});
        const std::string strWm13Only = makeFormat2Inbound(
            kB2BBoundary, kB2BBoundaryTerm, {{keyMaxCommandVersion(), strWm13}});
        check(!fixture.Install(kB2BBoundary, kB2BBoundaryTerm, strWm13Only),
              "2B2b 激活拒绝：仅水位 13 -> 拒绝");
        check(!fixture.Install(kB2BBoundary, kB2BBoundaryTerm, "{not-json"),
              "2B2b 激活拒绝：畸形 body -> 拒绝");
        check(fixture.m_nRestoreCalls.load() == 0,
              "2B2b 激活拒绝：所有拒绝均未 Restore");
        fixture.Stop();
        const B2BFingerprint raft = b2bFingerprint([&]() {
            sp::Config config = makeEngineConfig(pathNode);
            config.m_strNodeId = "node-1";
            return config;
        }());
        check(raft.m_u64SnapshotIndex == 0 && raft.m_u64LastApplied == 0 &&
                  !raft.m_bMarkerPresent,
              "2B2b 激活拒绝：Raft 边界/标记未变");
        check(localSentinelPresent(pathNode),
              "2B2b 激活拒绝：本地 MetaState 未被 Restore 改写");
    }

    // 3) 本地已有有效激活 pair：入站 legacy 必须拒绝，本地证据不变。
    {
        const fs::path pathNode = pathRoot / "p4-2b2b-local-conflict";
        std::string strLegacyBody;
        check(buildLegacyInstallBody(pathRoot / "p4-2b2b-legacy-src2", 5, 1,
                                     "test/2b2b/installed2", &strLegacyBody),
              "2B2b 本地冲突：准备 legacy body");
        InstallFenceNode fixture;
        check(fixture.Open(pathNode, [&](MetaState &meta) {
                  (void)meta.putGeneric(MetaState::cfMeta(), kActivationRecordKey,
                                        activation.m_pair.m_strProof);
                  (void)meta.putGeneric(MetaState::cfMeta(), keyMaxCommandVersion(),
                                        activation.m_pair.m_strWatermark);
              }),
              "2B2b 本地冲突：预置本地有效激活 pair");
        fixture.Start();
        check(!fixture.Install(5, 1, strLegacyBody),
              "2B2b 本地冲突：本地有证明时入站 legacy 被拒绝");
        check(fixture.m_nRestoreCalls.load() == 0,
              "2B2b 本地冲突：未 Restore");
        fixture.Stop();
        const Cv13PairSnapshotForTest after = readLocalInstallPair(pathNode);
        check(after.m_strProof == activation.m_pair.m_strProof &&
                  after.m_strWatermark == activation.m_pair.m_strWatermark,
              "2B2b 本地冲突：本地 pair 原始字节不变");
        const B2BFingerprint raft = b2bFingerprint([&]() {
            sp::Config config = makeEngineConfig(pathNode);
            config.m_strNodeId = "node-1";
            return config;
        }());
        check(raft.m_u64SnapshotIndex == 0 && !raft.m_bMarkerPresent,
              "2B2b 本地冲突：Raft 边界/标记未变");
    }

    // 4) 逻辑 RestoreFn 失败保留 pending；后续激活拒绝不得清除或隐式 resume。
    {
        const fs::path pathNode = pathRoot / "p4-2b2b-pending";
        std::string strLegacyBody;
        check(buildLegacyInstallBody(pathRoot / "p4-2b2b-legacy-src3", 5, 1,
                                     "test/2b2b/installed3", &strLegacyBody),
              "2B2b pending：准备 legacy body");
        InstallFenceNode fixture;
        check(fixture.Open(pathNode, [](MetaState &meta) {
                  (void)meta.putGeneric(MetaState::cfMeta(), "test/2b2b/local", "local");
              }),
              "2B2b pending：预置节点/本地 MetaState");
        fixture.m_bFailFirstRestore = true;
        fixture.Start();
        check(!fixture.Install(5, 1, strLegacyBody),
              "2B2b pending：首次合法 legacy 安装因逻辑 RestoreFn 失败而拒绝");
        check(fixture.m_nRestoreCalls.load() == 1,
              "2B2b pending：首次安装调用一次 RestoreFn");
        check(fixture.m_upNode->snapshotInstallPending(),
              "2B2b pending：持久化安装标记保持");
        check(!fixture.Install(kB2BBoundary, kB2BBoundaryTerm, activation.m_strBody),
              "2B2b pending：随后的激活安装被拒绝");
        check(fixture.m_nRestoreCalls.load() == 1,
              "2B2b pending：激活拒绝未隐式 resume / 未二次 Restore");
        check(fixture.m_upNode->snapshotInstallPending(),
              "2B2b pending：激活拒绝未清除安装标记");
        check(!fixture.Install(5, 1, strLegacyBody) && fixture.m_nRestoreCalls.load() == 1 &&
                  fixture.m_upNode->snapshotInstallPending(),
              "2B2b pending：正常旧版重发也不会隐式恢复或清除已有标记");
        fixture.Stop();
        RaftLog logRead([&]() {
            sp::Config config = makeEngineConfig(pathNode);
            config.m_strNodeId = "node-1";
            return config;
        }(), "node-1");
        logRead.openReadOnly();
        const auto optMarker = logRead.pendingSnapshotInstall();
        check(optMarker.has_value() && optMarker->m_u64Index == 5 &&
                  logRead.snapshotIndex() == 5,
              "2B2b pending：停止后标记/边界保持，未完成第二次安装");
        logRead.close();
        check(localSentinelPresent(pathNode),
              "2B2b pending：本地 MetaState 未被失败的 Restore 改写");
    }
}

// 2B2c：真实 format3 旧式文件（含哨兵）导出，供 direct/staged fence 正例。
bool exportLegacyFormat3WithSentinel(const fs::path &pathNode,
                                     const std::string &strRawWatermark,
                                     uint64_t u64Index, uint64_t u64Term,
                                     const std::string &strSentinelKey,
                                     sp::engine::SnapshotFileDescriptor *pDesc) {
    using namespace sp::engine;
    fs::remove_all(pathNode);
    fs::create_directories(pathNode);
    sp::Config config = makeEngineConfig(pathNode);
    config.m_strNodeId = "node-1";
    {
        MetaState meta(config, "node-1");
        meta.open();
        if (!meta.putGeneric(MetaState::cfMeta(), keyMaxCommandVersion(), strRawWatermark)) {
            meta.close();
            return false;
        }
        meta.close();
    }
    MetaState meta(config, "node-1");
    meta.open();
    bool bOk = meta.putGeneric(MetaState::cfMeta(), strSentinelKey, "installed");
    meta.setCommitIndex(u64Index);
    meta.setTerm(u64Term);
    bOk = bOk && meta.exportSnapshotFile(u64Index, u64Term, pDesc);
    meta.close();
    if (!bOk) return false;
    pDesc->m_u64CommitIndex = u64Index;
    return true;
}

void testInboundFormat3InstallFence(const fs::path &pathRoot) {
    using namespace sp::engine;
    namespace las = sp::engine::lineage_activation_snapshot;
    using las::SnapshotActivationClass;
    const std::string strWm5 = sp::dumpJson({{"max_command_version", 5}});

    // 合法 legacy format3 源（真实 MetaState 导出，header/cv=5，含 sentinel）。
    const fs::path pathLegacySrc = pathRoot / "p4-2b2c-legacy-src";
    SnapshotFileDescriptor descLegacy;
    check(exportLegacyFormat3WithSentinel(pathLegacySrc, strWm5, 5, 1,
                                          "test/2b2c/installed", &descLegacy),
          "2B2c：真实 format3 legacy 文件导出");
    check(las::classifyInboundFile(descLegacy) == SnapshotActivationClass::kLegacy,
          "2B2c：legacy 文件分类为 kLegacy");
    const std::string strLegacyBytes = readFileBytesForTest(descLegacy.m_strPath);
    check(!strLegacyBytes.empty(), "2B2c：读取真实 legacy 文件字节");

    // 真实激活文件（拒绝用）。
    const fs::path pathActivation = pathRoot / "p4-2b2c-activation-src";
    fs::remove_all(pathActivation);
    fs::create_directories(pathActivation);
    const sp::Config configActivation = makeB2BConfig(pathActivation);
    B2BPrepared activation;
    check(prepareB2BRoot(configActivation, b2bActivationPayload("req-2b2c-activation"),
                         kB2BBoundary, &activation),
          "2B2c：预置真实激活格式源");
    SnapshotFileDescriptor descActivation;
    check(exportB2BFileAt(configActivation, kB2BBoundary, kB2BBoundaryTerm, &descActivation),
          "2B2c：导出真实 format3 激活文件");
    check(las::classifyInboundFile(descActivation) ==
              SnapshotActivationClass::kActivationPresent,
          "2B2c：激活文件分类为 kActivationPresent");

    const auto fnConfig = [](const fs::path &pathNode) {
        sp::Config config = makeEngineConfig(pathNode);
        config.m_strNodeId = "node-1";
        return config;
    };

    // 1) direct 文件安装成功 + 真实 restoreSnapshotFile。
    {
        const fs::path pathNode = pathRoot / "p4-2b2c-direct";
        InstallFenceNode fixture;
        check(fixture.Open(pathNode, [](MetaState &meta) {
                  (void)meta.putGeneric(MetaState::cfMeta(), "test/2b2b/local", "local");
              }),
              "2B2c direct：预置节点/本地 MetaState/真实 registry");
        fixture.Start();
        check(fixture.InstallFile(descLegacy, 5, 1),
              "2B2c direct：legacy format3 安装成功");
        check(fixture.m_nFileRestoreCalls.load() == 1,
              "2B2c direct：真实 restoreSnapshotFile 恰一次");
        check(fixture.m_upNode->appliedIndex() == 5 &&
                  fixture.m_upNode->commitIndex() == 5,
              "2B2c direct：检查点推进到 5");
        fixture.Stop();
        const B2BFingerprint raft = b2bFingerprint(fnConfig(pathNode));
        check(raft.m_u64SnapshotIndex == 5 && raft.m_u64LastApplied == 5 &&
                  raft.m_u64CommitIndex == 5 && !raft.m_bMarkerPresent,
              "2B2c direct：停止后边界/检查点完成、无标记");
        RaftLog logRead(fnConfig(pathNode), "node-1");
        logRead.openReadOnly();
        check(logRead.loadSnapshotFile().has_value(),
              "2B2c direct：持久化描述符存在");
        logRead.close();
        check(localMetaValue(pathNode, "test/2b2c/installed").has_value(),
              "2B2c direct：真实文件镜像安装了 sentinel");
        check(!localSentinelPresent(pathNode),
              "2B2c direct：本地旧 sentinel 被 restoreSnapshotFile 替换");
    }

    // 2) staged 文件安装成功（stageAndInstallSnapshotFile + 实际 lease）。
    {
        const fs::path pathNode = pathRoot / "p4-2b2c-staged";
        InstallFenceNode fixture;
        check(fixture.Open(pathNode, [](MetaState &meta) {
                  (void)meta.putGeneric(MetaState::cfMeta(), "test/2b2b/local", "local");
              }),
              "2B2c staged：预置节点/本地 MetaState/真实 registry");
        fixture.Start();
        check(fixture.StageFile(strLegacyBytes, 5, 1),
              "2B2c staged：真实文件字节 staged 安装成功");
        check(fixture.m_nFileRestoreCalls.load() == 1,
              "2B2c staged：真实 restoreSnapshotFile 恰一次");
        check(fixture.m_upNode->appliedIndex() == 5,
              "2B2c staged：检查点推进到 5");
        fixture.Stop();
        const B2BFingerprint raft = b2bFingerprint(fnConfig(pathNode));
        check(raft.m_u64SnapshotIndex == 5 && raft.m_u64LastApplied == 5 &&
                  !raft.m_bMarkerPresent,
              "2B2c staged：停止后边界/检查点完成、无标记");
        check(localMetaValue(pathNode, "test/2b2c/installed").has_value() &&
                  !localSentinelPresent(pathNode),
              "2B2c staged：真实镜像替换本地 sentinel");
    }

    // 3) 激活文件必须在描述符/边界/标记/MetaState 变更前拒绝。
    {
        const fs::path pathNode = pathRoot / "p4-2b2c-activation-refused";
        InstallFenceNode fixture;
        check(fixture.Open(pathNode, [](MetaState &meta) {
                  (void)meta.putGeneric(MetaState::cfMeta(), "test/2b2b/local", "local");
              }),
              "2B2c 激活拒绝：预置节点/本地 MetaState");
        fixture.Start();
        check(!fixture.InstallFile(descActivation, kB2BBoundary, kB2BBoundaryTerm),
              "2B2c 激活拒绝：shape-valid pair+13 文件被拒绝");
        check(fixture.m_nFileRestoreCalls.load() == 0,
              "2B2c 激活拒绝：未调用 restoreSnapshotFile");
        SnapshotChunkMessage chunk;
        chunk.m_strLeaderId = "node-2";
        chunk.m_u64Term = 1;
        chunk.m_u64SnapshotIndex = 9;
        chunk.m_u64SnapshotTerm = 1;
        check(!fixture.m_upNode->handleInstallSnapshotChunked(chunk),
              "2B2c 激活拒绝：chunk 仍被拒绝");
        check(fixture.m_nFileRestoreCalls.load() == 0,
              "2B2c 激活拒绝：chunk 拒绝也未 Restore");
        fixture.Stop();
        const B2BFingerprint raft = b2bFingerprint(fnConfig(pathNode));
        check(raft.m_u64SnapshotIndex == 0 && raft.m_u64LastApplied == 0 &&
                  !raft.m_bMarkerPresent,
              "2B2c 激活拒绝：Raft 边界/标记未变");
        RaftLog logRead(fnConfig(pathNode), "node-1");
        logRead.openReadOnly();
        check(!logRead.loadSnapshotFile().has_value(),
              "2B2c 激活拒绝：未发布描述符");
        logRead.close();
        check(localSentinelPresent(pathNode),
              "2B2c 激活拒绝：本地 MetaState 未被 Restore");
    }

    // 4) 损坏摘要/篡改文件拒绝。
    {
        SnapshotFileDescriptor descBadHash = descLegacy;
        if (!descBadHash.m_strSha256.empty()) {
            descBadHash.m_strSha256[0] = descBadHash.m_strSha256[0] == '0' ? '1' : '0';
        }
        const fs::path pathNode = pathRoot / "p4-2b2c-badhash";
        InstallFenceNode fixture;
        check(fixture.Open(pathNode, [](MetaState &meta) {
                  (void)meta.putGeneric(MetaState::cfMeta(), "test/2b2b/local", "local");
              }),
              "2B2c 坏摘要：预置节点");
        fixture.Start();
        check(!fixture.InstallFile(descBadHash, 5, 1),
              "2B2c 坏摘要：描述符摘要错误文件被拒绝");
        check(fixture.m_nFileRestoreCalls.load() == 0,
              "2B2c 坏摘要：未 Restore");
        fixture.Stop();
        const B2BFingerprint raft = b2bFingerprint(fnConfig(pathNode));
        check(raft.m_u64SnapshotIndex == 0 && !raft.m_bMarkerPresent,
              "2B2c 坏摘要：边界/标记未变");
    }
    {
        const fs::path pathTamper = pathRoot / "p4-2b2c-tamper-root";
        fs::remove_all(pathTamper);
        fs::create_directories(pathTamper);
        sp::Config tamperConfig = makeEngineConfig(pathTamper);
        tamperConfig.m_strNodeId = "node-1";
        SnapshotFileDescriptor descTampered;
        check(makeTamperedB2BFileCopy(tamperConfig, descLegacy, &descTampered),
              "2B2c 篡改：生成独立篡改副本");
        const fs::path pathNode = pathRoot / "p4-2b2c-tampered";
        InstallFenceNode fixture;
        check(fixture.Open(pathNode, [](MetaState &meta) {
                  (void)meta.putGeneric(MetaState::cfMeta(), "test/2b2b/local", "local");
              }),
              "2B2c 篡改：预置节点");
        fixture.Start();
        check(!fixture.InstallFile(descTampered, 5, 1),
              "2B2c 篡改：篡改文件被扫描/摘要拒绝");
        check(fixture.m_nFileRestoreCalls.load() == 0,
              "2B2c 篡改：未 Restore");
        fixture.Stop();
        const B2BFingerprint raft = b2bFingerprint(fnConfig(pathNode));
        check(raft.m_u64SnapshotIndex == 0 && !raft.m_bMarkerPresent,
              "2B2c 篡改：边界/标记未变");
    }

    // 5) 本地已有有效激活：入站 legacy 文件拒绝，本地证据不变。
    {
        const fs::path pathNode = pathRoot / "p4-2b2c-local-conflict";
        InstallFenceNode fixture;
        check(fixture.Open(pathNode, [&](MetaState &meta) {
                  (void)meta.putGeneric(MetaState::cfMeta(), kActivationRecordKey,
                                        activation.m_pair.m_strProof);
                  (void)meta.putGeneric(MetaState::cfMeta(), keyMaxCommandVersion(),
                                        activation.m_pair.m_strWatermark);
              }),
              "2B2c 本地冲突：预置本地有效激活 pair");
        fixture.Start();
        check(!fixture.InstallFile(descLegacy, 5, 1),
              "2B2c 本地冲突：本地有证明时 legacy 文件被拒绝");
        check(fixture.m_nFileRestoreCalls.load() == 0,
              "2B2c 本地冲突：未 Restore");
        fixture.Stop();
        const Cv13PairSnapshotForTest after = readLocalInstallPair(pathNode);
        check(after.m_strProof == activation.m_pair.m_strProof &&
                  after.m_strWatermark == activation.m_pair.m_strWatermark,
              "2B2c 本地冲突：本地 pair 原始字节不变");
        const B2BFingerprint raft = b2bFingerprint(fnConfig(pathNode));
        check(raft.m_u64SnapshotIndex == 0 && !raft.m_bMarkerPresent,
              "2B2c 本地冲突：边界/标记未变");
    }

    // 6) 逻辑 file Restore 失败保留 pending；后续激活文件拒绝不得清除/隐式 resume。
    {
        const fs::path pathNode = pathRoot / "p4-2b2c-pending";
        InstallFenceNode fixture;
        check(fixture.Open(pathNode, [](MetaState &meta) {
                  (void)meta.putGeneric(MetaState::cfMeta(), "test/2b2b/local", "local");
              }),
              "2B2c pending：预置节点/本地 MetaState");
        fixture.m_bFailFirstFileRestore = true;
        fixture.Start();
        check(!fixture.InstallFile(descLegacy, 5, 1),
              "2B2c pending：首次 legacy 文件安装因逻辑 Restore 失败而拒绝");
        check(fixture.m_nFileRestoreCalls.load() == 1,
              "2B2c pending：首次安装调用一次 restoreSnapshotFile");
        check(fixture.m_upNode->snapshotInstallPending(),
              "2B2c pending：安装标记保持");
        check(!fixture.InstallFile(descActivation, kB2BBoundary, kB2BBoundaryTerm),
              "2B2c pending：随后激活文件被拒绝");
        check(fixture.m_nFileRestoreCalls.load() == 1,
              "2B2c pending：激活拒绝未隐式 resume / 未二次 Restore");
        check(fixture.m_upNode->snapshotInstallPending(),
              "2B2c pending：激活拒绝未清除标记");
        fixture.Stop();
        RaftLog logRead(fnConfig(pathNode), "node-1");
        logRead.openReadOnly();
        const auto optMarker = logRead.pendingSnapshotInstall();
        check(optMarker.has_value() && optMarker->m_u64Index == 5 &&
                  logRead.snapshotIndex() == 5,
              "2B2c pending：停止后标记/边界保持");
        logRead.close();
        check(localSentinelPresent(pathNode),
              "2B2c pending：本地 MetaState 未被失败的 Restore 改写");
    }
}

// 2B2d：真实 .sp3 字节的 2+ 块序列（中间块只暂存，done 才走 guarded 文件安装）。
SnapshotChunkMessage makeSnapshotChunk(const sp::engine::SnapshotFileDescriptor &desc,
                                       const std::string &strAllBytes, uint64_t u64Offset,
                                       const std::string &strChunk, bool bDone,
                                       uint64_t u64Term = 1) {
    sp::engine::SnapshotChunkMessage msg;
    msg.m_strLeaderId = "node-2";
    msg.m_u64Term = u64Term;
    msg.m_u64SnapshotIndex = desc.m_u64Index;
    msg.m_u64SnapshotTerm = desc.m_u64Term;
    msg.m_u64TotalSize = strAllBytes.size();
    msg.m_strTotalSha256 = desc.m_strSha256;
    msg.m_u64Offset = u64Offset;
    msg.m_bDone = bDone;
    msg.m_strChunkData = strChunk;
    msg.m_u32Format = static_cast<uint32_t>(sp::engine::kSnapshotFormat);
    return msg;
}

// snapshots/ 根下的常规 .sp3 文件数（不把 incoming/ 子目录或其残留计入）。
size_t countRegularSp3InSnapshots(const fs::path &pathRoot) {
    const fs::path pathDir = sp::engine::snapshotDirForRoot(pathRoot);
    std::error_code ec;
    if (!fs::is_directory(pathDir, ec) || ec) return 0;
    size_t nCount = 0;
    for (const auto &entry : fs::directory_iterator(pathDir, ec)) {
        if (ec) break;
        std::error_code fileEc;
        if (entry.is_regular_file(fileEc) && !fileEc) ++nCount;
    }
    return nCount;
}

void testInboundChunkInstallFence(const fs::path &pathRoot) {
    using namespace sp::engine;
    namespace las = sp::engine::lineage_activation_snapshot;
    using las::SnapshotActivationClass;
    const std::string strWm5 = sp::dumpJson({{"max_command_version", 5}});

    const fs::path pathLegacySrc = pathRoot / "p4-2b2d-legacy-src";
    SnapshotFileDescriptor descLegacy;
    check(exportLegacyFormat3WithSentinel(pathLegacySrc, strWm5, 5, 1,
                                          "test/2b2d/installed", &descLegacy),
          "2B2d：真实 legacy .sp3 导出");
    check(las::classifyInboundFile(descLegacy) == SnapshotActivationClass::kLegacy,
          "2B2d：legacy .sp3 分类为 kLegacy");
    const std::string strLegacyBytes = readFileBytesForTest(descLegacy.m_strPath);
    check(strLegacyBytes.size() > 2, "2B2d：真实 .sp3 字节可切分");

    const fs::path pathActivation = pathRoot / "p4-2b2d-activation-src";
    fs::remove_all(pathActivation);
    fs::create_directories(pathActivation);
    const sp::Config configActivation = makeB2BConfig(pathActivation);
    B2BPrepared activation;
    check(prepareB2BRoot(configActivation, b2bActivationPayload("req-2b2d-activation"),
                         kB2BBoundary, &activation),
          "2B2d：预置真实激活图像");
    SnapshotFileDescriptor descActivation;
    check(exportB2BFileAt(configActivation, kB2BBoundary, kB2BBoundaryTerm, &descActivation),
          "2B2d：导出真实激活 .sp3");
    check(las::classifyInboundFile(descActivation) == SnapshotActivationClass::kActivationPresent,
          "2B2d：激活 .sp3 分类为 kActivationPresent");
    const std::string strActivationBytes = readFileBytesForTest(descActivation.m_strPath);
    check(strActivationBytes.size() > 2, "2B2d：激活 .sp3 字节可切分");

    const auto fnConfig = [](const fs::path &pathNode) {
        sp::Config config = makeEngineConfig(pathNode);
        config.m_strNodeId = "node-1";
        return config;
    };

    // 1) 合法 legacy：中间块 ACK 只暂存；done 真实安装并恢复。
    {
        const fs::path pathNode = pathRoot / "p4-2b2d-legacy";
        InstallFenceNode fixture;
        check(fixture.Open(pathNode, [](MetaState &meta) {
                  (void)meta.putGeneric(MetaState::cfMeta(), "test/2b2b/local", "local");
              }),
              "2B2d legacy：预置节点/本地 MetaState");
        fixture.Start();
        const size_t nMid = strLegacyBytes.size() / 2;
        check(fixture.m_upNode->handleInstallSnapshotChunked(
                  makeSnapshotChunk(descLegacy, strLegacyBytes, 0,
                                    strLegacyBytes.substr(0, nMid), false)),
              "2B2d legacy：非 done 块仅暂存 ACK");
        check(fixture.m_nFileRestoreCalls.load() == 0 &&
                  fixture.m_upNode->appliedIndex() == 0,
              "2B2d legacy：中间块未 Restore、未推进检查点");
        check(!fixture.m_upNode->snapshotInstallPending() &&
                  fixture.m_upNode->snapshotIndex() == 0,
              "2B2d legacy：中间块未写边界/标记（节点内观测）");
        check(fixture.m_upNode->handleInstallSnapshotChunked(
                  makeSnapshotChunk(descLegacy, strLegacyBytes, nMid,
                                    strLegacyBytes.substr(nMid), true)),
              "2B2d legacy：done 块经 guarded 文件路径安装成功");
        check(fixture.m_nFileRestoreCalls.load() == 1,
              "2B2d legacy：done 调用真实 restoreSnapshotFile 恰一次");
        check(fixture.m_upNode->appliedIndex() == 5 &&
                  fixture.m_upNode->commitIndex() == 5,
              "2B2d legacy：检查点推进到 5");
        fixture.Stop();
        const B2BFingerprint raft = b2bFingerprint(fnConfig(pathNode));
        check(raft.m_u64SnapshotIndex == 5 && raft.m_u64LastApplied == 5 &&
                  !raft.m_bMarkerPresent,
              "2B2d legacy：停止后边界完成、无标记");
        RaftLog logRead(fnConfig(pathNode), "node-1");
        logRead.openReadOnly();
        check(logRead.loadSnapshotFile().has_value(),
              "2B2d legacy：持久化描述符存在");
        logRead.close();
        check(localMetaValue(pathNode, "test/2b2d/installed").has_value() &&
                  !localSentinelPresent(pathNode),
              "2B2d legacy：真实文件镜像替换本地 sentinel");
    }

    // 2) 形状有效激活 pair+13：中间块 ACK，done 拒绝；零 Restore/描述符/标记。
    {
        const fs::path pathNode = pathRoot / "p4-2b2d-activation";
        InstallFenceNode fixture;
        check(fixture.Open(pathNode, [](MetaState &meta) {
                  (void)meta.putGeneric(MetaState::cfMeta(), "test/2b2b/local", "local");
              }),
              "2B2d 激活：预置节点/本地 MetaState");
        fixture.Start();
        const size_t nMid = strActivationBytes.size() / 2;
        check(fixture.m_upNode->handleInstallSnapshotChunked(
                  makeSnapshotChunk(descActivation, strActivationBytes, 0,
                                    strActivationBytes.substr(0, nMid), false)),
              "2B2d 激活：中间块暂存 ACK");
        check(fixture.m_nFileRestoreCalls.load() == 0,
              "2B2d 激活：中间块未 Restore");
        check(!fixture.m_upNode->handleInstallSnapshotChunked(
                  makeSnapshotChunk(descActivation, strActivationBytes, nMid,
                                    strActivationBytes.substr(nMid), true)),
              "2B2d 激活：done 块被拒绝");
        check(fixture.m_nFileRestoreCalls.load() == 0,
              "2B2d 激活：done 拒绝未 Restore");
        check(!fixture.m_upNode->chunkReceiverForTest()->hasSessionForTest(),
              "2B2d 激活：done 拒绝后无活动接收会话");
        check(countRegularSp3InSnapshots(fixture.m_config.m_pathRoot) == 0,
              "2B2d 激活：done 拒绝后 snapshots/ 无常规 .sp3（incoming 子目录不计）");
        fixture.Stop();
        const B2BFingerprint raft = b2bFingerprint(fnConfig(pathNode));
        check(raft.m_u64SnapshotIndex == 0 && !raft.m_bMarkerPresent,
              "2B2d 激活：无持久边界/标记");
        RaftLog logRead(fnConfig(pathNode), "node-1");
        logRead.openReadOnly();
        check(!logRead.loadSnapshotFile().has_value(),
              "2B2d 激活：未发布描述符");
        logRead.close();
        check(localSentinelPresent(pathNode),
              "2B2d 激活：本地 MetaState 未变");
    }

    // 2b) 真实 late DONE：锁外写盘窗口内提升 term，已完成的 .sp3 必须在 stop 前清理；
    //     若容易，新 term 重发可正常安装。
    {
        const fs::path pathNode = pathRoot / "p4-2b2d-late-done";
        InstallFenceNode fixture;
        check(fixture.Open(pathNode, [](MetaState &meta) {
                  (void)meta.putGeneric(MetaState::cfMeta(), "test/2b2b/local", "local");
              }),
              "2B2d late-done：预置节点/本地 MetaState");
        fixture.Start();
        const size_t nMid = strLegacyBytes.size() / 2;
        check(fixture.m_upNode->handleInstallSnapshotChunked(
                  makeSnapshotChunk(descLegacy, strLegacyBytes, 0,
                                    strLegacyBytes.substr(0, nMid), false)),
              "2B2d late-done：首块建立接收会话");
        const uint64_t u64TermBefore = fixture.m_upNode->currentTerm();
        std::atomic<bool> bHookRan{false};
        fixture.m_upNode->chunkReceiverForTest()->setReceiveBeforeWriteHookForTest([&]() {
            RequestVoteArgs args;
            args.m_u64Term = fixture.m_upNode->currentTerm() + 5;
            args.m_strCandidateId = "node-2";
            args.m_u64LastLogIndex = 0;
            args.m_u64LastLogTerm = 0;
            (void)fixture.m_upNode->handleRequestVote(args);
            bHookRan.store(true);
        });
        check(!fixture.m_upNode->handleInstallSnapshotChunked(
                  makeSnapshotChunk(descLegacy, strLegacyBytes, nMid,
                                    strLegacyBytes.substr(nMid), true)),
              "2B2d late-done：写盘窗口换 term 后 done 失败");
        check(bHookRan.load(), "2B2d late-done：锁外写盘前钩子确实执行");
        check(fixture.m_upNode->currentTerm() > u64TermBefore,
              "2B2d late-done：term 已在接收期间推进");
        check(fixture.m_nFileRestoreCalls.load() == 0,
              "2B2d late-done：迟到 done 未调用 restoreSnapshotFile");
        check(!fixture.m_upNode->snapshotInstallPending() &&
                  fixture.m_upNode->snapshotIndex() == 0 &&
                  fixture.m_upNode->appliedIndex() == 0,
              "2B2d late-done：无描述符/标记/边界推进");
        check(!fixture.m_upNode->chunkReceiverForTest()->hasSessionForTest(),
              "2B2d late-done：done 后无活动接收会话");
        check(countRegularSp3InSnapshots(fixture.m_config.m_pathRoot) == 0,
              "2B2d late-done：已完成 .sp3 在 stop 前被清理");
        // 新 term 重发（简单路径）：同一真实字节应可正常安装。
        const uint64_t u64NewTerm = fixture.m_upNode->currentTerm();
        check(fixture.m_upNode->handleInstallSnapshotChunked(
                  makeSnapshotChunk(descLegacy, strLegacyBytes, 0,
                                    strLegacyBytes.substr(0, nMid), false, u64NewTerm)),
              "2B2d late-done：新 term 首块被接受");
        check(fixture.m_upNode->handleInstallSnapshotChunked(
                  makeSnapshotChunk(descLegacy, strLegacyBytes, nMid,
                                    strLegacyBytes.substr(nMid), true, u64NewTerm)),
              "2B2d late-done：新 term done 安装成功");
        check(fixture.m_nFileRestoreCalls.load() == 1 &&
                  fixture.m_upNode->appliedIndex() == 5,
              "2B2d late-done：新 term 重试完成真实 Restore/检查点");
        fixture.Stop();
        const B2BFingerprint raft = b2bFingerprint(fnConfig(pathNode));
        check(raft.m_u64SnapshotIndex == 5 && raft.m_u64LastApplied == 5 &&
                  !raft.m_bMarkerPresent,
              "2B2d late-done：停止后边界完成、无标记");
        check(localMetaValue(pathNode, "test/2b2d/installed").has_value() &&
                  !localSentinelPresent(pathNode),
              "2B2d late-done：重试后镜像替换本地 sentinel");
    }

    // 3) 本地已有有效激活：legacy done 被拒绝，本地证据不变。
    {
        const fs::path pathNode = pathRoot / "p4-2b2d-local-conflict";
        InstallFenceNode fixture;
        check(fixture.Open(pathNode, [&](MetaState &meta) {
                  (void)meta.putGeneric(MetaState::cfMeta(), kActivationRecordKey,
                                        activation.m_pair.m_strProof);
                  (void)meta.putGeneric(MetaState::cfMeta(), keyMaxCommandVersion(),
                                        activation.m_pair.m_strWatermark);
              }),
              "2B2d 本地冲突：预置本地有效激活 pair");
        fixture.Start();
        const size_t nMid = strLegacyBytes.size() / 2;
        check(fixture.m_upNode->handleInstallSnapshotChunked(
                  makeSnapshotChunk(descLegacy, strLegacyBytes, 0,
                                    strLegacyBytes.substr(0, nMid), false)),
              "2B2d 本地冲突：中间块暂存 ACK");
        check(!fixture.m_upNode->handleInstallSnapshotChunked(
                  makeSnapshotChunk(descLegacy, strLegacyBytes, nMid,
                                    strLegacyBytes.substr(nMid), true)),
              "2B2d 本地冲突：legacy done 被本地证明拒绝");
        check(fixture.m_nFileRestoreCalls.load() == 0,
              "2B2d 本地冲突：未 Restore");
        fixture.Stop();
        const Cv13PairSnapshotForTest after = readLocalInstallPair(pathNode);
        check(after.m_strProof == activation.m_pair.m_strProof &&
                  after.m_strWatermark == activation.m_pair.m_strWatermark,
              "2B2d 本地冲突：本地 pair 不变");
        const B2BFingerprint raft = b2bFingerprint(fnConfig(pathNode));
        check(raft.m_u64SnapshotIndex == 0 && !raft.m_bMarkerPresent,
              "2B2d 本地冲突：无边界/标记");
    }

    // 4) pending：done 后 Restore 失败留下标记与暂存文件；重发不重试 Restore。
    {
        const fs::path pathNode = pathRoot / "p4-2b2d-pending";
        InstallFenceNode fixture;
        check(fixture.Open(pathNode, [](MetaState &meta) {
                  (void)meta.putGeneric(MetaState::cfMeta(), "test/2b2b/local", "local");
              }),
              "2B2d pending：预置节点/本地 MetaState");
        fixture.m_bFailFirstFileRestore = true;
        fixture.Start();
        check(!fixture.m_upNode->handleInstallSnapshotChunked(
                  makeSnapshotChunk(descLegacy, strLegacyBytes, 0, strLegacyBytes, true)),
              "2B2d pending：done 首次 Restore 失败");
        check(fixture.m_nFileRestoreCalls.load() == 1,
              "2B2d pending：首次 Restore 一次");
        check(fixture.m_upNode->snapshotInstallPending(),
              "2B2d pending：标记保持");
        check(!fixture.m_upNode->handleInstallSnapshotChunked(
                  makeSnapshotChunk(descLegacy, strLegacyBytes, 0, strLegacyBytes, true)),
              "2B2d pending：fenced chunk 被拒绝");
        check(fixture.m_nFileRestoreCalls.load() == 1,
              "2B2d pending：chunk 未重试 Restore");
        check(fixture.m_upNode->snapshotInstallPending(),
              "2B2d pending：chunk 未清除标记");
        const size_t nPendingMid = strLegacyBytes.size() / 2;
        check(!fixture.m_upNode->handleInstallSnapshotChunked(
                  makeSnapshotChunk(descLegacy, strLegacyBytes, 0,
                                    strLegacyBytes.substr(0, nPendingMid), false)),
              "2B2d pending：非 done 块在 pending 时也被拒绝（不开始 staging）");
        check(!fixture.m_upNode->chunkReceiverForTest()->hasSessionForTest(),
              "2B2d pending：pending 拒绝未创建接收会话");
        check(fixture.m_nFileRestoreCalls.load() == 1 &&
                  fixture.m_upNode->snapshotInstallPending(),
              "2B2d pending：pending 拒绝仍不重试/不清标记");
        fixture.Stop();
        RaftLog logRead(fnConfig(pathNode), "node-1");
        logRead.openReadOnly();
        const auto optMarker = logRead.pendingSnapshotInstall();
        check(optMarker.has_value() && optMarker->m_u64Index == 5,
              "2B2d pending：停止后持久标记仍在");
        const auto optFile = logRead.loadSnapshotFile();
        check(optFile.has_value() && fs::is_regular_file(optFile->m_desc.m_strPath),
              "2B2d pending：暂存文件未被回收");
        logRead.close();
        check(localSentinelPresent(pathNode),
              "2B2d pending：本地 MetaState 未被改写");
    }

    // 5) 超限声明总长：在 staging 之前拒绝。
    {
        const fs::path pathNode = pathRoot / "p4-2b2d-oversize";
        InstallFenceNode fixture;
        check(fixture.Open(pathNode, [](MetaState &meta) {
                  (void)meta.putGeneric(MetaState::cfMeta(), "test/2b2b/local", "local");
              }),
              "2B2d 超限：预置节点");
        fixture.Start();
        SnapshotChunkMessage msg;
        msg.m_strLeaderId = "node-2";
        msg.m_u64Term = 1;
        msg.m_u64SnapshotIndex = 5;
        msg.m_u64SnapshotTerm = 1;
        msg.m_u64TotalSize = las::kMaxFilePairScanBytes + 1;
        msg.m_strTotalSha256 = descLegacy.m_strSha256;
        msg.m_u64Offset = 0;
        msg.m_bDone = false;
        msg.m_strChunkData = "x";
        msg.m_u32Format = static_cast<uint32_t>(kSnapshotFormat);
        check(!fixture.m_upNode->handleInstallSnapshotChunked(msg),
              "2B2d 超限：声明超限文件在 staging 前拒绝");
        check(fixture.m_nFileRestoreCalls.load() == 0,
              "2B2d 超限：未 Restore");
        check(!fixture.m_upNode->chunkReceiverForTest()->hasSessionForTest(),
              "2B2d 超限：未创建接收会话/未 staging");
        check(countRegularSp3InSnapshots(fixture.m_config.m_pathRoot) == 0,
              "2B2d 超限：snapshots/ 无常规 .sp3");
        fixture.Stop();
        const B2BFingerprint raft = b2bFingerprint(fnConfig(pathNode));
        check(raft.m_u64SnapshotIndex == 0 && !raft.m_bMarkerPresent,
              "2B2d 超限：无边界/标记");
    }
}

// ---- P4 2C1：自动 format2 快照的 inline 激活见证（手动驱动 maybeSnapshot）----
struct AutomaticSnapshotNode {
    sp::Config m_config;
    std::unique_ptr<sp::engine::MetaState> m_upMeta;
    std::unique_ptr<sp::engine::RaftNode> m_upNode;
    std::atomic<int> m_nFileExports{0};

    bool Open(const sp::Config &config,
              const std::function<void(sp::engine::MetaState &)> &fnPre) {
        using namespace sp::engine;
        m_config = config;
        m_upMeta = std::make_unique<MetaState>(m_config, "node-1");
        m_upMeta->open();
        if (fnPre) fnPre(*m_upMeta);
        return true;
    }

    void Start(bool bFileMode = false) {
        using namespace sp::engine;
        m_upNode = std::make_unique<RaftNode>(
            m_config, "node-1", nullptr,
            [](uint64_t, const std::string &) { return std::string("{}"); },
            [this]() { return m_upMeta->snapshotJson(); },
            [this](const std::string &strSnapshot) {
                return m_upMeta->restoreSnapshotJson(strSnapshot);
            },
            [this](uint64_t u64Index, uint64_t u64Term) {
                return m_upMeta->beginSnapshotExport(u64Index, u64Term);
            },
            nullptr,
            [this](const SnapshotFileDescriptor &desc, uint64_t u64Index, uint64_t u64Term) {
                return m_upMeta->restoreSnapshotFile(desc, u64Index, u64Term);
            },
            nullptr);
        m_upNode->setJsonSnapshotExporter(
            [this](const std::shared_ptr<SnapshotExportHandle> &handle) {
                return m_upMeta->finishSnapshotJsonExport(handle);
            });
        if (bFileMode) {
            sp::engine::lineage_evidence_fixture::AutomaticActivationSnapshotHarness::
                EnableFile(*m_upNode, *m_upMeta, &m_nFileExports);
        } else {
            sp::engine::lineage_evidence_fixture::AutomaticActivationSnapshotHarness::
                Enable(*m_upNode);
        }
        m_upNode->start();
    }

    void Stop() {
        if (m_upNode != nullptr) {
            m_upNode->stop();
            m_upNode.reset();
        }
    }

    void CloseMeta() {
        if (m_upMeta != nullptr) {
            m_upMeta->close();
            m_upMeta.reset();
        }
    }
};

sp::Config makeAutomaticSnapshotConfig(const fs::path &pathNode) {
    sp::Config config = makeRetainedStartupConfig(pathNode);
    config.m_u64SnapshotThreshold = 1;
    config.m_u64SnapshotMinIntervalMs = 0;
    config.m_u32SnapshotSendFormat = 2;
    return config;
}

sp::Config makeAutomaticSnapshotFileConfig(const fs::path &pathNode) {
    sp::Config config = makeRetainedStartupConfig(pathNode);
    config.m_u64SnapshotThreshold = 1;
    config.m_u64SnapshotMinIntervalMs = 0;
    config.m_u32SnapshotSendFormat = 3;
    return config;
}

// seedLocalSnapshotLog 的条目含 term2 但未持久化 currentTerm；本切片在 forceLeader 前
// 显式落 term=2，避免从虚构的 term0 起选主。
bool seed2C1Log(const sp::Config &config, const std::string &strPayload) {
    using namespace sp::engine;
    if (!seedLocalSnapshotLog(config, strPayload)) return false;
    RaftLog log(config, "node-1");
    log.open();
    log.setCurrentTerm(kB2BBoundaryTerm);
    log.close();
    return true;
}

// 有界等待 apply 释放 m_mtxApply：maybeSnapshot 的 try_lock 可能因刚返回的 propose 暂时忙。
// 负例必须确实观察到导出 finished hook 后才接受拒绝，避免把 busy 当成真实拒绝。
bool maybeSnapshotDeterministic(RaftNode &node, bool bExpectSuccess, bool *pbExportObserved) {
    std::atomic<bool> bExportObserved{false};
    node.setTestAfterExportFinishHookForTest(
        [&bExportObserved]() { bExportObserved.store(true); });
    bool bResult = false;
    int nAfterObserved = 0;
    const auto tpDeadline = std::chrono::steady_clock::now() + std::chrono::seconds(5);
    while (std::chrono::steady_clock::now() < tpDeadline) {
        bResult = node.maybeSnapshot();
        if (bResult) break;
        if (bExportObserved.load()) {
            // 导出已发生；给刚返回的 propose 释放 m_mtxApply 留出有界窗口，避免把 busy
            // 当成真实拒绝。负例仍需在本窗口后持续失败且 hook 已观察到。
            if (++nAfterObserved >= 200) break;
        }
        std::this_thread::sleep_for(std::chrono::milliseconds(1));
    }
    node.setTestAfterExportFinishHookForTest(nullptr);
    if (pbExportObserved != nullptr) *pbExportObserved = bExportObserved.load();
    if (bExpectSuccess && !bResult) return false;
    return bResult;
}

bool advanceLocalBoundary(AutomaticSnapshotNode &fixture, const std::string &strRequestId,
                          uint64_t *pu64Boundary, uint64_t *pu64Term) {
    using namespace sp::engine;
    if (!fixture.m_upNode->isLeader()) {
        fixture.m_upNode->forceBecomeLeaderForTest();
    }
    const auto optPropose = fixture.m_upNode->propose(
        sp::dumpJson({{"op", "purge_object"},
                      {"object_id", strRequestId},
                      {"cv", 1}}));
    if (!optPropose.has_value()) return false;
    const uint64_t u64Boundary = fixture.m_upNode->appliedIndex();
    const uint64_t u64Term = fixture.m_upNode->currentTerm();
    if (u64Boundary <= kB2BBoundary) return false;
    // 本地 stub ApplyFn 只返回 "{}"；为真实 MetaState 导出对齐边界/任期。
    fixture.m_upMeta->setCommitIndex(u64Boundary);
    fixture.m_upMeta->setTerm(u64Term);
    if (pu64Boundary != nullptr) *pu64Boundary = u64Boundary;
    if (pu64Term != nullptr) *pu64Term = u64Term;
    return true;
}

bool advanceAndMaybeSnapshot(AutomaticSnapshotNode &fixture, uint64_t *pu64Boundary,
                             uint64_t *pu64Term, bool bExpectSnapshotSuccess,
                             bool *pbExportObserved) {
    if (!advanceLocalBoundary(fixture, "2c1-probe", pu64Boundary, pu64Term)) return false;
    return maybeSnapshotDeterministic(*fixture.m_upNode, bExpectSnapshotSuccess,
                                      pbExportObserved);
}

// 只在特殊文件 exporter 真正成功后停止：用于“prepare 失败但 busy 不应被当拒绝”的负例。
bool maybeSnapshotUntilFileExport(AutomaticSnapshotNode &fixture, bool *pbFileExportObserved) {
    const int nBefore = fixture.m_nFileExports.load(std::memory_order_acquire);
    bool bResult = false;
    const auto tpDeadline = std::chrono::steady_clock::now() + std::chrono::seconds(5);
    while (std::chrono::steady_clock::now() < tpDeadline) {
        bResult = fixture.m_upNode->maybeSnapshot();
        if (bResult) break;
        if (fixture.m_nFileExports.load(std::memory_order_acquire) > nBefore) break;
        std::this_thread::sleep_for(std::chrono::milliseconds(1));
    }
    if (pbFileExportObserved != nullptr) {
        *pbFileExportObserved =
            fixture.m_nFileExports.load(std::memory_order_acquire) > nBefore;
    }
    return bResult;
}

void testAutomaticActivationSnapshotWitness(const fs::path &pathRoot) {
    using namespace sp::engine;
    namespace las = sp::engine::lineage_activation_snapshot;

    // 1) 首次 mint + in-place 真实命令推进后的 same-format carry。
    {
        const fs::path pathNode = pathRoot / "p4-2c1-positive";
        fs::remove_all(pathNode);
        fs::create_directories(pathNode);
        const sp::Config config = makeAutomaticSnapshotConfig(pathNode);
        const std::string strPayload = retainedActivationPayload("req-2c1-positive");
        check(seed2C1Log(config, strPayload),
              "2C1 正向：预置单例 conf@2/激活@4/边界6、currentTerm=2");
        std::string strBody6;
        Cv13PairSnapshotForTest pair6;
        check(buildB2BBody(config, strPayload, &strBody6, &pair6),
              "2C1 正向：真实 B1.3 pair + boundary6 正文");
        AutomaticSnapshotNode fixture;
        check(fixture.Open(config, [](MetaState &meta) {
                  meta.setCommitIndex(kB2BBoundary);
                  meta.setTerm(kB2BBoundaryTerm);
              }),
              "2C1 正向：打开 fixture MetaState 并恢复 6/term2 坐标");
        fixture.Start();
        bool bMintObserved = false;
        check(maybeSnapshotDeterministic(*fixture.m_upNode, true, &bMintObserved) &&
                  bMintObserved,
              "2C1 正向：自动入口首次 mint 成功且导出 hook 已观察到");
        check(fixture.m_upNode->snapshotIndex() == kB2BBoundary,
              "2C1 正向：首次边界为 6");
        uint64_t u64NewBoundary = 0;
        uint64_t u64NewTerm = 0;
        bool bCarryObserved = false;
        check(advanceAndMaybeSnapshot(fixture, &u64NewBoundary, &u64NewTerm, true,
                                      &bCarryObserved) &&
                  bCarryObserved,
              "2C1 正向：真实本地命令推进后 same-format carry 成功");
        check(u64NewBoundary > kB2BBoundary &&
                  fixture.m_upNode->snapshotIndex() == u64NewBoundary,
              "2C1 正向：新快照边界为真实推进后的检查点");
        const Cv13PairSnapshotForTest pairNow =
            readCv13PairForTest(*fixture.m_upMeta);
        check(pairNow.m_strProof == pair6.m_strProof &&
                  pairNow.m_strWatermark == pair6.m_strWatermark,
              "2C1 正向：carry 后 pair 原始字节不变");
        fixture.Stop();
        const B2BFingerprint raft = b2bFingerprint(config);
        check(raft.m_u64SnapshotIndex == u64NewBoundary &&
                  raft.m_u64LastApplied == u64NewBoundary &&
                  raft.m_u64CommitIndex == u64NewBoundary && !raft.m_bMarkerPresent,
              "2C1 正向：停止后新边界/检查点完成、无标记");
        RaftLog logRead(config, "node-1");
        logRead.openReadOnly();
        check(!logRead.entryAt(kB2BTargetIndex).has_value() &&
                  !logRead.entryAt(kB2BBoundary).has_value(),
              "2C1 正向：激活4与旧边界6已压缩");
        const auto optSnapshot = logRead.loadSnapshot();
        check(optSnapshot.has_value(), "2C1 正向：inline body 存在");
        if (optSnapshot.has_value()) {
            const auto optPair = las::inspectInlinePair(*optSnapshot, u64NewBoundary,
                                                        u64NewTerm);
            check(optPair.has_value() &&
                      optPair->m_strProof == pair6.m_strProof &&
                      optPair->m_strWatermark == pair6.m_strWatermark,
                  "2C1 正向：新正文内 pair 与新边界精确一致");
        }
        check(logRead.verifyLocalActivationSnapshotWitness(pair6.m_strProof,
                                                           pair6.m_strWatermark),
              "2C1 正向：实际 inline witness 在新边界仍验证通过");
        logRead.close();
        check(b2bRawKeyState(config, "snapshot_activation_witness_v1") ==
                  B2BRawKeyState::kPresent,
              "2C1 正向：原始 inline witness 键存在");

        // 现有 2B1d 控制：默认启动拒绝；本地快照模式成功并替换 sentinel。
        check(fixture.m_upMeta->putGeneric(MetaState::cfMeta(), kLocalSnapshotSentinelKey,
                                           "present"),
              "2C1 控制：写入 sentinel");
        fixture.CloseMeta();
        check(!tryDefaultEngineStart(config),
              "2C1 控制：默认启动仍拒绝同一边界");
        check(readLocalSnapshotSentinel(config),
              "2C1 控制：默认拒绝未 Restore、sentinel 仍在");
        check(tryLocalSnapshotStart(config),
              "2C1 控制：2B1d 本地快照启动成功");
        check(!readLocalSnapshotSentinel(config),
              "2C1 控制：真实 Restore 替换 sentinel");
        const Cv13PairSnapshotForTest pairAfterLocal = readLocalSnapshotPair(config);
        check(pairAfterLocal.m_strProof == pair6.m_strProof &&
                  pairAfterLocal.m_strWatermark == pair6.m_strWatermark,
              "2C1 控制：本地恢复后 pair 不变");
    }

    // 2) legacy/无 pair：自动见证路径 fail-closed，不回退普通快照。
    {
        const fs::path pathNode = pathRoot / "p4-2c1-legacy";
        fs::remove_all(pathNode);
        fs::create_directories(pathNode);
        const sp::Config config = makeAutomaticSnapshotConfig(pathNode);
        check(seed2C1Log(config, retainedActivationPayload("req-2c1-legacy")),
              "2C1 legacy：预置日志但无 pair、currentTerm=2");
        AutomaticSnapshotNode fixture;
        check(fixture.Open(config, [](MetaState &meta) {
                  meta.setCommitIndex(kB2BBoundary);
                  meta.setTerm(kB2BBoundaryTerm);
              }),
              "2C1 legacy：打开 fixture MetaState");
        fixture.Start();
        bool bLegacyExport = false;
        const bool bLegacySnapshot =
            maybeSnapshotDeterministic(*fixture.m_upNode, false, &bLegacyExport);
        check(!bLegacySnapshot && bLegacyExport,
              "2C1 legacy：导出已发生但无 pair 时拒绝，未把 busy 当拒绝");
        check(fixture.m_upNode->snapshotIndex() == 0,
              "2C1 legacy：未回退普通快照/未推进边界");
        const Cv13PairSnapshotForTest pairLegacy = readCv13PairForTest(*fixture.m_upMeta);
        check(!pairLegacy.m_bProof, "2C1 legacy：本地仍未写 proof");
        fixture.Stop();
        fixture.CloseMeta();
        const B2BFingerprint raft = b2bFingerprint(config);
        check(raft.m_u64SnapshotIndex == 0 && raft.m_u64LastApplied == kB2BBoundary &&
                  !raft.m_bMarkerPresent,
              "2C1 legacy：边界/检查点/标记均未变");
        check(b2bRawKeyState(config, "snapshot_activation_witness_v1") ==
                  B2BRawKeyState::kNotFound,
              "2C1 legacy：未写 witness");
    }

    // 3) invalid pair：自动见证失败关闭，不回退。
    {
        const fs::path pathNode = pathRoot / "p4-2c1-invalid";
        fs::remove_all(pathNode);
        fs::create_directories(pathNode);
        const sp::Config config = makeAutomaticSnapshotConfig(pathNode);
        check(seed2C1Log(config, retainedActivationPayload("req-2c1-invalid")),
              "2C1 invalid：预置日志、currentTerm=2");
        AutomaticSnapshotNode fixture;
        check(fixture.Open(config, [](MetaState &meta) {
                  meta.setCommitIndex(kB2BBoundary);
                  meta.setTerm(kB2BBoundaryTerm);
                  (void)meta.putGeneric(MetaState::cfMeta(), kActivationRecordKey,
                                        "{not-json");
                  (void)meta.putGeneric(
                      MetaState::cfMeta(), keyMaxCommandVersion(),
                      sp::dumpJson({{"max_command_version", 13}}));
              }),
              "2C1 invalid：写入畸形 pair");
        fixture.Start();
        bool bInvalidExport = false;
        const bool bInvalidSnapshot =
            maybeSnapshotDeterministic(*fixture.m_upNode, false, &bInvalidExport);
        check(!bInvalidSnapshot && bInvalidExport,
              "2C1 invalid：导出已发生但畸形 pair 自动见证失败关闭");
        check(fixture.m_upNode->snapshotIndex() == 0,
              "2C1 invalid：未回退普通快照");
        fixture.Stop();
        fixture.CloseMeta();
        const B2BFingerprint raft = b2bFingerprint(config);
        check(raft.m_u64SnapshotIndex == 0 && !raft.m_bMarkerPresent,
              "2C1 invalid：边界/标记未变");
        check(b2bRawKeyState(config, "snapshot_activation_witness_v1") ==
                  B2BRawKeyState::kNotFound,
              "2C1 invalid：未写 witness");
    }

    // 4) 缺失 carry witness：已有边界后推进，自动见证不得回退普通快照。
    {
        const fs::path pathNode = pathRoot / "p4-2c1-missing-witness";
        fs::remove_all(pathNode);
        fs::create_directories(pathNode);
        const sp::Config config = makeAutomaticSnapshotConfig(pathNode);
        const std::string strPayload = retainedActivationPayload("req-2c1-missing");
        check(seed2C1Log(config, strPayload),
              "2C1 missing：预置边界6、currentTerm=2");
        std::string strBody6;
        Cv13PairSnapshotForTest pair6;
        check(buildB2BBody(config, strPayload, &strBody6, &pair6),
              "2C1 missing：真实 pair/正文");
        AutomaticSnapshotNode fixture;
        check(fixture.Open(config, [](MetaState &meta) {
                  meta.setCommitIndex(kB2BBoundary);
                  meta.setTerm(kB2BBoundaryTerm);
              }),
              "2C1 missing：打开 MetaState 并恢复 6/term2 坐标");
        fixture.Start();
        bool bFirstMintObserved = false;
        check(maybeSnapshotDeterministic(*fixture.m_upNode, true,
                                         &bFirstMintObserved) &&
                  bFirstMintObserved,
              "2C1 missing：首次 mint 成功且导出 hook 观察到");
        fixture.Stop();
        std::optional<std::string> optPublishedBody;
        bool bClearedWitness = false;
        {
            RaftLog log(config, "node-1");
            log.open();
            // 保留自动快照注入的成员配置，只用同一正文清除见证。
            optPublishedBody = log.loadSnapshot();
            bClearedWitness = optPublishedBody.has_value() &&
                log.saveSnapshot(*optPublishedBody, kB2BBoundary, kB2BBoundaryTerm);
            log.close();
        }
        check(bClearedWitness, "2C1 missing：用已发布正文清除 inline witness");
        if (!bClearedWitness) return;
        check(b2bRawKeyState(config, "snapshot_activation_witness_v1") ==
                  B2BRawKeyState::kNotFound,
              "2C1 missing：witness 已缺失");
        fixture.Start();  // 重启后从 boundary6 inline body 恢复
        uint64_t u64NewBoundary = 0;
        uint64_t u64NewTerm = 0;
        bool bMissingExport = false;
        check(!advanceAndMaybeSnapshot(fixture, &u64NewBoundary, &u64NewTerm, false,
                                       &bMissingExport) &&
                  u64NewBoundary > kB2BBoundary && bMissingExport,
              "2C1 missing：推进且导出后自动见证失败关闭（非 busy）");
        check(fixture.m_upNode->snapshotIndex() == kB2BBoundary,
              "2C1 missing：未回退普通快照（边界仍6）");
        fixture.Stop();
        fixture.CloseMeta();
        const B2BFingerprint raft = b2bFingerprint(config);
        check(raft.m_u64SnapshotIndex == kB2BBoundary &&
                  raft.m_u64CommitIndex == u64NewBoundary &&
                  raft.m_u64LastApplied == u64NewBoundary && !raft.m_bMarkerPresent,
              "2C1 missing：log/提交前进但快照边界未变、无标记");
        RaftLog logRead(config, "node-1");
        logRead.openReadOnly();
        const auto optBody = logRead.loadSnapshot();
        check(optBody.has_value() && optBody == optPublishedBody,
              "2C1 missing：旧 inline body 未被普通快照覆盖");
        logRead.close();
    }
}

// ---- P4 2C2a：激活文件快照 prepare/publish 两阶段（私有友元夹具）----
struct PreparedFileState {
    B2BFingerprint m_log;
    bool m_bDescriptor = false;
    std::string m_strPath;
    std::string m_strSha256;
    bool m_bFileWitness = false;
    bool m_bInlineBody = false;
    std::string m_strBody;
};

PreparedFileState capturePreparedFileState(const sp::engine::RaftLog &log,
                                           const Cv13PairSnapshotForTest &pair) {
    PreparedFileState out;
    out.m_log = b2bFingerprint(log);
    const auto optDesc = log.loadSnapshotFile();
    out.m_bDescriptor = optDesc.has_value();
    if (optDesc.has_value()) {
        out.m_strPath = optDesc->m_desc.m_strPath;
        out.m_strSha256 = optDesc->m_desc.m_strSha256;
    }
    out.m_bFileWitness = log.verifyLocalActivationSnapshotFileWitness(
        pair.m_strProof, pair.m_strWatermark);
    const auto optBody = log.loadSnapshot();
    out.m_bInlineBody = optBody.has_value();
    if (optBody.has_value()) out.m_strBody = *optBody;
    return out;
}

bool samePreparedFileState(const PreparedFileState &left, const PreparedFileState &right) {
    return sameB2BFingerprint(left.m_log, right.m_log) &&
           left.m_bDescriptor == right.m_bDescriptor &&
           left.m_strPath == right.m_strPath &&
           left.m_strSha256 == right.m_strSha256 &&
           left.m_bFileWitness == right.m_bFileWitness &&
           left.m_bInlineBody == right.m_bInlineBody &&
           left.m_strBody == right.m_strBody;
}

void testPreparedActivationFileSnapshotPublication(const fs::path &pathRoot) {
    using namespace sp::engine;
    const std::string strPayload = b2bActivationPayload("req-2c2a");

    // 1) 直接 prepared mint：prepare 不改现场，publish 才发布。
    const fs::path pathNode = pathRoot / "p4-2c2a-direct";
    fs::remove_all(pathNode);
    fs::create_directories(pathNode);
    const sp::Config config = makeB2BConfig(pathNode);
    B2BPrepared prepared;
    check(prepareB2BRoot(config, strPayload, kB2BBoundary, &prepared),
          "2C2a direct：预置真实 B2B pair/正文");
    SnapshotFileDescriptor desc6;
    check(exportB2BFileAt(config, kB2BBoundary, kB2BBoundaryTerm, &desc6),
          "2C2a direct：真实 format3 文件导出");
    {
        RaftLog log(config, "node-1");
        log.open();
        const PreparedFileState before = capturePreparedFileState(log, prepared.m_pair);
        auto token = sp::engine::lineage_evidence_fixture::
            PreparedActivationFileSnapshotHarness::Prepare(log, desc6);
        auto superseded = sp::engine::lineage_evidence_fixture::
            PreparedActivationFileSnapshotHarness::Prepare(log, desc6);
        const PreparedFileState afterPrepare =
            capturePreparedFileState(log, prepared.m_pair);
        check(static_cast<bool>(token), "2C2a direct：prepare 返回 token");
        check(static_cast<bool>(superseded), "2C2a direct：发布前可准备第二份 token");
        check(samePreparedFileState(before, afterPrepare),
              "2C2a direct：prepare 本身不改变边界/正文/描述符/见证/标记");
        check(sp::engine::lineage_evidence_fixture::
                  PreparedActivationFileSnapshotHarness::Publish(log, std::move(token)),
              "2C2a direct：publish 成功发布 prepared mint");
        const PreparedFileState afterPublish = capturePreparedFileState(log, prepared.m_pair);
        check(!sp::engine::lineage_evidence_fixture::
                   PreparedActivationFileSnapshotHarness::Publish(log, std::move(superseded)) &&
                  samePreparedFileState(afterPublish, capturePreparedFileState(log, prepared.m_pair)),
              "2C2a direct：同边界的过期 mint token 拒绝且不改变已发布状态");
        log.close();
    }
    {
        RaftLog logRead(config, "node-1");
        logRead.openReadOnly();
        check(logRead.snapshotIndex() == kB2BBoundary &&
                  !logRead.entryAt(kB2BTargetIndex).has_value(),
              "2C2a direct：重开后边界6且激活已压缩");
        check(logRead.loadSnapshotFile().has_value() &&
                  logRead.loadSnapshotFile()->m_desc.m_strPath == desc6.m_strPath,
              "2C2a direct：描述符为 prepared 文件");
        check(logRead.verifyLocalActivationSnapshotFileWitness(
                  prepared.m_pair.m_strProof, prepared.m_pair.m_strWatermark),
              "2C2a direct：重开后文件见证验证通过");
        logRead.close();
    }

    // 2) carry 6→7：wrong/empty requiredCarryPath 拒绝且不改现场；正确路径成功。
    check(appendCommitB2BBoundary(config, 7, 3),
          "2C2a carry：推进真实边界 7/term3");
    SnapshotFileDescriptor desc7;
    check(exportB2BFileAt(config, 7, 3, &desc7),
          "2C2a carry：导出 boundary7 文件");
    {
        RaftLog log(config, "node-1");
        log.open();
        const PreparedFileState beforeCarry =
            capturePreparedFileState(log, prepared.m_pair);
        const std::string strWrongPath = desc6.m_strPath + ".wrong";
        auto tokenWrong = sp::engine::lineage_evidence_fixture::
            PreparedActivationFileSnapshotHarness::Prepare(
                log, desc7, std::optional<std::string_view>{strWrongPath});
        const PreparedFileState afterWrongPrepare =
            capturePreparedFileState(log, prepared.m_pair);
        check(samePreparedFileState(beforeCarry, afterWrongPrepare),
              "2C2a carry：wrong carry path prepare 不改现场");
        check(!tokenWrong, "2C2a carry：wrong carry path 在 prepare 拒绝");
        check(samePreparedFileState(afterWrongPrepare,
                                    capturePreparedFileState(log, prepared.m_pair)),
              "2C2a carry：wrong path 拒绝后现场不变");

        const std::string strEmptyCarryPath;
        auto tokenEmpty = sp::engine::lineage_evidence_fixture::
            PreparedActivationFileSnapshotHarness::Prepare(
                log, desc7,
                std::optional<std::string_view>{std::string_view(strEmptyCarryPath)});
        const PreparedFileState afterEmptyPrepare =
            capturePreparedFileState(log, prepared.m_pair);
        check(samePreparedFileState(afterWrongPrepare, afterEmptyPrepare),
              "2C2a carry：empty carry path prepare 不改现场");
        check(!tokenEmpty, "2C2a carry：empty carry path 在 prepare 拒绝");
        check(samePreparedFileState(afterEmptyPrepare,
                                    capturePreparedFileState(log, prepared.m_pair)),
              "2C2a carry：empty path 拒绝后现场不变");

        auto tokenGood = sp::engine::lineage_evidence_fixture::
            PreparedActivationFileSnapshotHarness::Prepare(
                log, desc7, std::optional<std::string_view>{desc6.m_strPath});
        const PreparedFileState afterGoodPrepare =
            capturePreparedFileState(log, prepared.m_pair);
        check(samePreparedFileState(afterEmptyPrepare, afterGoodPrepare),
              "2C2a carry：true carry path prepare 不改现场");
        check(static_cast<bool>(tokenGood), "2C2a carry：true path 返回 token");
        check(sp::engine::lineage_evidence_fixture::
                  PreparedActivationFileSnapshotHarness::Publish(log, std::move(tokenGood)),
              "2C2a carry：true carry path 发布成功");
        log.close();
    }
    {
        RaftLog logRead(config, "node-1");
        logRead.openReadOnly();
        check(logRead.snapshotIndex() == 7 && logRead.snapshotTerm() == 3,
              "2C2a carry：重开后边界7/term3");
        check(logRead.verifyLocalActivationSnapshotFileWitness(
                  prepared.m_pair.m_strProof, prepared.m_pair.m_strWatermark),
              "2C2a carry：重开后同一 pair 文件见证通过");
        logRead.close();
    }

    // 3) stale prepared carry：先 prepare，再用普通同描述符写入清除旧 carry witness；
    //    finalize 必须拒绝且不改变这次故意变更后的现场。
    const fs::path pathStale = pathRoot / "p4-2c2a-stale";
    fs::remove_all(pathStale);
    fs::create_directories(pathStale);
    const sp::Config configStale = makeB2BConfig(pathStale);
    B2BPrepared stale;
    check(prepareB2BRoot(configStale, b2bActivationPayload("req-2c2a-stale"),
                         kB2BBoundary, &stale),
          "2C2a stale：预置现场");
    SnapshotFileDescriptor staleDesc6;
    SnapshotFileDescriptor staleDesc7;
    check(exportB2BFileAt(configStale, 6, 2, &staleDesc6),
          "2C2a stale：导出描述符6");
    {
        RaftLog log(configStale, "node-1");
        log.open();
        check(log.saveSnapshotFileWithActivationWitness(staleDesc6),
              "2C2a stale：wrapper 先铸造 boundary6 文件见证");
        log.close();
    }
    check(appendCommitB2BBoundary(configStale, 7, 3),
          "2C2a stale：推进边界7");
    check(exportB2BFileAt(configStale, 7, 3, &staleDesc7),
          "2C2a stale：导出描述符7");
    {
        RaftLog log(configStale, "node-1");
        log.open();
        auto token = sp::engine::lineage_evidence_fixture::
            PreparedActivationFileSnapshotHarness::Prepare(
                log, staleDesc7, std::optional<std::string_view>{staleDesc6.m_strPath});
        check(static_cast<bool>(token), "2C2a stale：prepare 成功");
        check(log.saveSnapshotFile(staleDesc6, false),
              "2C2a stale：普通同描述符写入清除旧 carry witness");
        const PreparedFileState afterMutation =
            capturePreparedFileState(log, stale.m_pair);
        check(!afterMutation.m_bFileWitness,
              "2C2a stale：旧 carry witness 已被普通写入清除");
        const bool bPublished = sp::engine::lineage_evidence_fixture::
            PreparedActivationFileSnapshotHarness::Publish(log, std::move(token));
        check(!bPublished, "2C2a stale：prepared token finalize 被拒绝");
        check(samePreparedFileState(afterMutation,
                                    capturePreparedFileState(log, stale.m_pair)),
              "2C2a stale：finalize 未改变故意变更后的现场");
        log.close();
    }
    check(b2bRawKeyState(configStale, "snapshot_activation_file_witness_v1") ==
              B2BRawKeyState::kNotFound,
          "2C2a stale：关闭后原始见证键仍然不存在");
}

bool isActivationExportPath(const std::string &strPath) {
    return fs::path(strPath).filename().string().rfind("activation-export-", 0) == 0;
}

std::optional<std::string> findOtherActivationExportFile(const fs::path &pathRoot,
                                                         const std::string &strExceptPath) {
    const fs::path pathDir = sp::engine::snapshotDirForRoot(pathRoot);
    std::error_code ec;
    if (!fs::is_directory(pathDir, ec) || ec) return std::nullopt;
    for (const auto &entry : fs::directory_iterator(pathDir, ec)) {
        if (ec) break;
        std::error_code fileEc;
        if (!entry.is_regular_file(fileEc) || fileEc) continue;
        const std::string strPath = entry.path().string();
        if (strPath != strExceptPath && isActivationExportPath(strPath)) {
            return strPath;
        }
    }
    return std::nullopt;
}

void testAutomaticActivationFileSnapshotWitness(const fs::path &pathRoot) {
    using namespace sp::engine;

    // 1) 文件模式首次 mint + in-place 真实边界推进后的 same-format carry。
    {
        const fs::path pathNode = pathRoot / "p4-2c2b-positive";
        fs::remove_all(pathNode);
        fs::create_directories(pathNode);
        const sp::Config config = makeAutomaticSnapshotFileConfig(pathNode);
        const std::string strPayload = retainedActivationPayload("req-2c2b-positive");
        check(seed2C1Log(config, strPayload),
              "2C2b 正向：预置单例日志/currentTerm=2");
        std::string strBody6;
        Cv13PairSnapshotForTest pair6;
        check(buildB2BBody(config, strPayload, &strBody6, &pair6),
              "2C2b 正向：真实 B1.3 pair");
        AutomaticSnapshotNode fixture;
        check(fixture.Open(config, [](MetaState &meta) {
                  meta.setCommitIndex(kB2BBoundary);
                  meta.setTerm(kB2BBoundaryTerm);
              }),
              "2C2b 正向：MetaState 6/term2 + 自有 registry");
        fixture.Start(/*bFileMode=*/true);
        check(maybeSnapshotDeterministic(*fixture.m_upNode, true, nullptr),
              "2C2b 正向：自动文件 mint 成功");
        const auto optMintFile =
            sp::engine::lineage_evidence_fixture::AutomaticActivationSnapshotHarness::
                SnapshotFileForTest(*fixture.m_upNode);
        check(optMintFile.has_value() &&
                  isActivationExportPath(optMintFile->m_desc.m_strPath) &&
                  optMintFile->m_desc.m_u64Index == kB2BBoundary &&
                  optMintFile->m_desc.m_u64Term == kB2BBoundaryTerm &&
                  optMintFile->m_desc.m_u64CommitIndex == kB2BBoundary,
              "2C2b 正向：mint 使用 activation-export-*.sp3 且坐标/commit 正确");
        check(fixture.m_upNode->snapshotIndex() == kB2BBoundary,
               "2C2b 正向：首次文件边界为 6");
        if (!optMintFile.has_value()) {
            fixture.Stop();
            return;
        }
        const std::string strOldPath = optMintFile->m_desc.m_strPath;
        uint64_t u64CandidateBoundary = 0;
        uint64_t u64CandidateTerm = 0;
        check(advanceLocalBoundary(fixture, "2c2b-candidate", &u64CandidateBoundary,
                                   &u64CandidateTerm) &&
                  u64CandidateBoundary > kB2BBoundary,
              "2C2b 正向：先建立初始候选后缀");
        std::atomic<bool> bHookFired{false};
        std::atomic<bool> bSawOldRootAndCarry{false};
        std::atomic<bool> bSawNewLease{false};
        std::string strNewCandidatePath;
        uint64_t u64SupersededBoundary = 0;
        uint64_t u64SupersededTerm = 0;
        auto &registry = fixture.m_upMeta->snapshotFileRegistry();
        fixture.m_upNode->setTestAfterExportFinishHookForTest([&]() {
            if (registry.referenced(strOldPath) && registry.refCount(strOldPath) >= 2) {
                bSawOldRootAndCarry.store(true);
            }
            const auto optNew =
                findOtherActivationExportFile(fixture.m_config.m_pathRoot, strOldPath);
            if (optNew.has_value()) {
                strNewCandidatePath = *optNew;
                if (registry.referenced(*optNew) && registry.refCount(*optNew) >= 1) {
                    bSawNewLease.store(true);
                }
            }
            (void)advanceLocalBoundary(fixture, "2c2b-supersede", &u64SupersededBoundary,
                                       &u64SupersededTerm);
            const auto tpLockDeadline =
                std::chrono::steady_clock::now() + std::chrono::seconds(2);
            while (std::chrono::steady_clock::now() < tpLockDeadline &&
                   !sp::engine::lineage_evidence_fixture::
                       AutomaticActivationSnapshotHarness::LocksFreeForTest(
                           *fixture.m_upNode)) {
                std::this_thread::sleep_for(std::chrono::milliseconds(1));
            }
            bHookFired.store(true);
        });
        bool bSupersededResult = false;
        bool bHookSeen = false;
        const auto tpDeadline =
            std::chrono::steady_clock::now() + std::chrono::seconds(5);
        while (std::chrono::steady_clock::now() < tpDeadline) {
            bSupersededResult = fixture.m_upNode->maybeSnapshot();
            bHookSeen = bHookFired.load();
            if (bHookSeen) break;      // hook 之后绝不重试
            if (bSupersededResult) break;
            std::this_thread::sleep_for(std::chrono::milliseconds(1));
        }
        fixture.m_upNode->setTestAfterExportFinishHookForTest(nullptr);
        check(bHookSeen, "2C2b 正向：after-prepare supersession hook 已触发");
        check(!bSupersededResult, "2C2b 正向：superseded 候选 must refuse");
        check(bSawOldRootAndCarry.load() && bSawNewLease.load(),
              "2C2b 正向：hook 内可见旧 root+carry 引用与新文件 lease");
        check(u64SupersededBoundary > u64CandidateBoundary &&
                  u64SupersededTerm > 0,
              "2C2b 正向：hook 内已推进真实日志并更新 Meta 坐标");
        check(!strNewCandidatePath.empty() && !fs::exists(strNewCandidatePath),
              "2C2b 正向：失败候选的唯一新文件在 stop 前被回收");
        check(fixture.m_upNode->snapshotIndex() == kB2BBoundary,
              "2C2b 正向：superseded 拒绝保留旧快照边界6");
        const auto optOldNow =
            sp::engine::lineage_evidence_fixture::AutomaticActivationSnapshotHarness::
                SnapshotFileForTest(*fixture.m_upNode);
        check(optOldNow.has_value() && optOldNow->m_desc.m_strPath == strOldPath &&
                  fs::exists(strOldPath),
              "2C2b 正向：旧 current 描述符/文件仍存在");
        // 下一次 capture 在 hook 推进后的真实边界成功 carry。
        const uint64_t u64NewBoundary = u64SupersededBoundary;
        const uint64_t u64NewTerm = u64SupersededTerm;
        check(maybeSnapshotDeterministic(*fixture.m_upNode, true, nullptr),
              "2C2b 正向：superseded 后下一次 capture 成功");
        check(fixture.m_upNode->snapshotIndex() == u64NewBoundary,
              "2C2b 正向：下一次 capture 达到 hook 推进后的边界");
        const auto optCarryFile =
            sp::engine::lineage_evidence_fixture::AutomaticActivationSnapshotHarness::
                SnapshotFileForTest(*fixture.m_upNode);
        check(optCarryFile.has_value() &&
                  isActivationExportPath(optCarryFile->m_desc.m_strPath) &&
                  optCarryFile->m_desc.m_u64Index == u64NewBoundary &&
                  optCarryFile->m_desc.m_u64Term == u64NewTerm &&
                  optCarryFile->m_desc.m_u64CommitIndex == u64NewBoundary,
              "2C2b 正向：carry 使用新的 activation-export-*.sp3 且坐标/commit 正确");
        const Cv13PairSnapshotForTest pairNow =
            readCv13PairForTest(*fixture.m_upMeta);
        check(pairNow.m_strProof == pair6.m_strProof &&
                  pairNow.m_strWatermark == pair6.m_strWatermark,
              "2C2b 正向：carry 后 pair 原始字节不变");
        fixture.Stop();
        fixture.CloseMeta();
        const B2BFingerprint raft = b2bFingerprint(config);
        check(raft.m_u64SnapshotIndex == u64NewBoundary &&
                  raft.m_u64LastApplied == u64NewBoundary &&
                  raft.m_u64CommitIndex == u64NewBoundary && !raft.m_bMarkerPresent,
              "2C2b 正向：停止后文件边界/检查点完成、无标记");
        RaftLog logRead(config, "node-1");
        logRead.openReadOnly();
        const auto optPersistFile = logRead.loadSnapshotFile();
        check(optPersistFile.has_value() &&
                  isActivationExportPath(optPersistFile->m_desc.m_strPath) &&
                  optPersistFile->m_desc.m_u64Index == u64NewBoundary &&
                  optPersistFile->m_desc.m_u64CommitIndex == u64NewBoundary,
              "2C2b 正向：重开后持久描述符为 activation-export 文件且坐标正确");
        check(!logRead.loadSnapshot().has_value(),
              "2C2b 正向：文件模式无 inline body");
        check(!logRead.entryAt(kB2BTargetIndex).has_value() &&
                  !logRead.entryAt(kB2BBoundary).has_value(),
              "2C2b 正向：激活4与旧边界6已压缩");
        check(logRead.verifyLocalActivationSnapshotFileWitness(
                  pair6.m_strProof, pair6.m_strWatermark),
              "2C2b 正向：重开后文件见证验证通过");
        logRead.close();
        check(b2bRawKeyState(config, "snapshot_activation_witness_v1") ==
                  B2BRawKeyState::kNotFound,
              "2C2b 正向：无 inline witness");
        check(!tryDefaultEngineStart(config),
              "2C2b 正向：默认启动仍拒绝文件快照边界");
        check(tryLocalSnapshotStart(config),
              "2C2b 正向：2B1d 本地快照启动接受该文件见证");
        const Cv13PairSnapshotForTest pairAfterLocal = readLocalSnapshotPair(config);
        check(pairAfterLocal.m_strProof == pair6.m_strProof &&
                  pairAfterLocal.m_strWatermark == pair6.m_strWatermark,
              "2C2b 正向：本地文件恢复后 pair 不变");
    }

    // 2) 旧文件 witness 被普通同描述符写入清除后：carry 失败关闭、不回退普通快照。
    {
        const fs::path pathNode = pathRoot / "p4-2c2b-missing-witness";
        fs::remove_all(pathNode);
        fs::create_directories(pathNode);
        const sp::Config config = makeAutomaticSnapshotFileConfig(pathNode);
        const std::string strPayload = retainedActivationPayload("req-2c2b-missing");
        check(seed2C1Log(config, strPayload),
              "2C2b missing：预置日志/currentTerm=2");
        std::string strBody6;
        Cv13PairSnapshotForTest pair6;
        check(buildB2BBody(config, strPayload, &strBody6, &pair6),
              "2C2b missing：真实 pair");
        AutomaticSnapshotNode fixture;
        check(fixture.Open(config, [](MetaState &meta) {
                  meta.setCommitIndex(kB2BBoundary);
                  meta.setTerm(kB2BBoundaryTerm);
              }),
              "2C2b missing：打开 MetaState");
        fixture.Start(true);
        check(maybeSnapshotDeterministic(*fixture.m_upNode, true, nullptr),
              "2C2b missing：首次文件 mint");
        const auto optMintFile =
            sp::engine::lineage_evidence_fixture::AutomaticActivationSnapshotHarness::
                SnapshotFileForTest(*fixture.m_upNode);
        const std::string strOldPath =
            optMintFile.has_value() ? optMintFile->m_desc.m_strPath : std::string();
        const SnapshotFileDescriptor oldDesc =
            optMintFile.has_value() ? optMintFile->m_desc : SnapshotFileDescriptor{};
        fixture.Stop();
        check(!strOldPath.empty(), "2C2b missing：捕获旧描述符路径");
        {
            RaftLog log(config, "node-1");
            log.open();
            check(log.saveSnapshotFile(oldDesc, false),
                  "2C2b missing：普通同描述符写入清除旧文件 witness");
            log.close();
        }
        check(b2bRawKeyState(config, "snapshot_activation_file_witness_v1") ==
                  B2BRawKeyState::kNotFound,
              "2C2b missing：文件 witness 已缺失");
        fixture.Start(true);  // 从旧文件描述符恢复 MetaState
        uint64_t u64NewBoundary = 0;
        uint64_t u64NewTerm = 0;
        check(advanceLocalBoundary(fixture, "2c2b-missing-probe", &u64NewBoundary,
                                   &u64NewTerm) &&
                  u64NewBoundary > kB2BBoundary,
              "2C2b missing：推进真实候选边界");
        bool bMissingExport = false;
        check(!maybeSnapshotUntilFileExport(fixture, &bMissingExport) && bMissingExport,
              "2C2b missing：特殊 exporter 成功后 prepare 失败关闭（非 busy）");
        check(fixture.m_upNode->snapshotIndex() == kB2BBoundary,
              "2C2b missing：未回退普通快照（边界仍6）");
        fixture.Stop();
        fixture.CloseMeta();
        const B2BFingerprint raft = b2bFingerprint(config);
        check(raft.m_u64SnapshotIndex == kB2BBoundary &&
                  raft.m_u64CommitIndex == u64NewBoundary &&
                  raft.m_u64LastApplied == u64NewBoundary && !raft.m_bMarkerPresent,
              "2C2b missing：日志/提交前进但快照边界未变、无标记");
        RaftLog logRead(config, "node-1");
        logRead.openReadOnly();
        const auto optFile = logRead.loadSnapshotFile();
        check(optFile.has_value() && optFile->m_desc.m_strPath == strOldPath,
              "2C2b missing：旧描述符仍为 current，未被普通快照覆盖");
        check(!logRead.verifyLocalActivationSnapshotFileWitness(
                  pair6.m_strProof, pair6.m_strWatermark),
              "2C2b missing：旧文件见证仍失效");
        logRead.close();
    }
}

// ---- P4 2D-a：密封自有日志的只读激活观察（三固定 voter 夹具）----
enum class SealedOwnLogVerdict {
    kAccepted,
    kWorkloadBound,
    kUnavailable,
    kSnapshotEvidence,
    kLocalNotVoter,
    kConfigMismatch,
    kUncommitted,
    kTargetAbsent,
    kSuffix,
    kCheckpointBehind,
    kInvalidWatermarkOrder,
    kNotExactActivation,
    kHistoricalUnavailable,
    kPairUnavailable,
    kPairAbsentLegacy,
    kPairMalformed,
    kBindingMismatch,
};

const std::vector<std::string> k2DVoters = {"node-1", "node-2", "node-3"};

std::string make2DPayload(const std::string &strRequestId) {
    const auto opt = sp::engine::lineage_cv13::encodeActivationPayload(
        {strRequestId, 2, k2DVoters, {}});
    return opt.value_or(std::string());
}

bool same2DRoles(const std::vector<std::string> &left,
                 const std::vector<std::string> &right) {
    if (left.size() != right.size()) return false;
    std::vector<std::string> a = left;
    std::vector<std::string> b = right;
    std::sort(a.begin(), a.end());
    std::sort(b.begin(), b.end());
    return a == b;
}

bool seed2DLog(const sp::Config &config, const std::string &strTargetPayload,
               uint64_t u64Commit, uint64_t u64LastApplied, bool bHaveTarget,
               bool bSuffix, const std::vector<std::string> &vCurrentVoters,
               bool bIncludeConfEntry = true) {
    using namespace sp::engine;
    const std::string strNode = config.m_strNodeId.empty() ? "node-1" : config.m_strNodeId;
    RaftLog log(config, strNode);
    log.open();
    std::vector<LogEntry> vEntries = {
        {1, 1, "cmd-1"},
        {1, 2, bIncludeConfEntry ? cvActivationConfPayload(2, k2DVoters) : std::string("cmd-2")},
        {1, 3, "cmd-3"}};
    if (bHaveTarget) vEntries.push_back({1, 4, strTargetPayload});
    if (bSuffix) vEntries.push_back({1, 5, "cmd-5"});
    const uint64_t u64LastIndex = vEntries.back().m_u64Index;
    bool bOk = log.seedConfState(k2DVoters);
    bOk = bOk && log.append(vEntries, std::min(u64Commit, u64LastIndex));
    if (u64Commit > u64LastIndex) bOk = bOk && log.setCommitIndex(u64Commit);
    RaftConfState conf;
    conf.m_bSeeded = true;
    conf.m_u64ConfIndex = 2;
    conf.m_u64CommittedIndex = 2;
    conf.m_vVoters = vCurrentVoters;
    bOk = bOk && log.saveConfState(conf);
    bOk = bOk && log.setLastApplied(u64LastApplied);
    log.close();
    return bOk;
}

bool write2DPairFromEvidence(const sp::Config &config, const std::string &strPayload,
                             Cv13PairSnapshotForTest *pOut) {
    using namespace sp::engine;
    const std::string strNode = config.m_strNodeId.empty() ? "node-1" : config.m_strNodeId;
    std::optional<RaftLog::HistoricalApplyEvidence> optEvidence;
    {
        RaftLog logRead(config, strNode);
        logRead.openReadOnly();
        optEvidence = logRead.historicalApplyEvidence(4);
        logRead.close();
    }
    if (!optEvidence.has_value()) return false;
    MetaState meta(config, strNode);
    meta.open();
    const MetaState::ActivationFixtureResult eResult =
        meta.persistFirstActivationForTest(strPayload, optEvidence->m_context);
    if (pOut != nullptr) *pOut = readCv13PairForTest(meta);
    meta.close();
    return eResult == MetaState::ActivationFixtureResult::kStored;
}

bool write2DRawPair(const sp::Config &config, const std::optional<std::string> &optProof,
                    const std::optional<std::string> &optWatermark,
                    const std::string &strNodeId = "") {
    using namespace sp::engine;
    const std::string strNode = strNodeId.empty() ? config.m_strNodeId : strNodeId;
    MetaState meta(config, strNode);
    meta.open();
    bool bOk = true;
    if (optProof.has_value()) {
        bOk = bOk && meta.putGeneric(MetaState::cfMeta(), kActivationRecordKey, *optProof);
    }
    if (optWatermark.has_value()) {
        bOk = bOk && meta.putGeneric(MetaState::cfMeta(), keyMaxCommandVersion(),
                                     *optWatermark);
    }
    meta.close();
    return bOk;
}

// 只读、密封：先单独读一次原始 Meta 成对键并关闭，再在同一 RaftLog 只读句柄上取一次目标
// 历史证据。无 replay、无运行时模式、无跨成员授权推断。
SealedOwnLogVerdict observeSealedOwnLogActivation(const sp::Config &config,
                                                  const std::string &strLocalNode,
                                                  uint64_t u64Target) {
    using namespace sp::engine;
    if (u64Target == 0 || u64Target > 64) return SealedOwnLogVerdict::kWorkloadBound;
    MetaState::ActivationPairRead pair;
    bool bPairAvailable = false;
    try {
        MetaState meta(config, strLocalNode);
        meta.openReadOnly();
        pair = meta.readActivationPairEvidence();
        meta.close();
        bPairAvailable = true;
    } catch (const std::exception &) {
        bPairAvailable = false;
    }
    std::unique_ptr<RaftLog> upLog;
    try {
        upLog = std::make_unique<RaftLog>(config, strLocalNode);
        upLog->openReadOnly();
    } catch (const std::exception &) {
        return SealedOwnLogVerdict::kUnavailable;
    }
    try {
        RaftLog &log = *upLog;
        // Config 必须与实际 local ID、固定三 voter、无 endpoints 完全一致。
        if (config.m_strNodeId != strLocalNode ||
            config.m_vClusterNodes.size() != k2DVoters.size() ||
            !same2DRoles(config.m_vClusterNodes, k2DVoters) ||
            !config.m_vNodeEndpoints.empty()) {
            return SealedOwnLogVerdict::kConfigMismatch;
        }
        if (!log.hasNoSnapshotEvidenceForRetainedStartup()) {
            return SealedOwnLogVerdict::kSnapshotEvidence;
        }
        if (log.lastIndex() > 64) return SealedOwnLogVerdict::kWorkloadBound;
        const RaftConfState conf = log.confState();
        if (!conf.m_bSeeded || std::find(conf.m_vVoters.begin(), conf.m_vVoters.end(),
                                         strLocalNode) == conf.m_vVoters.end()) {
            return SealedOwnLogVerdict::kLocalNotVoter;
        }
        if (!conf.m_vLearners.empty() || conf.m_u64ConfIndex == 0 ||
            conf.m_u64CommittedIndex != conf.m_u64ConfIndex ||
            conf.m_u64ConfIndex >= u64Target ||
            !same2DRoles(conf.m_vVoters, k2DVoters)) {
            return SealedOwnLogVerdict::kConfigMismatch;
        }
        // 先以真实目标条目区分 absent 与 uncommitted；不再伪造 commit>lastIndex。
        const auto optTargetEntry = log.entryAt(u64Target);
        if (!optTargetEntry.has_value()) return SealedOwnLogVerdict::kTargetAbsent;
        const LogEntry &targetEntry = *optTargetEntry;
        if (targetEntry.m_u64Term == 0) return SealedOwnLogVerdict::kTargetAbsent;
        if (log.lastApplied() > log.commitIndex() ||
            log.commitIndex() > log.lastIndex()) {
            return SealedOwnLogVerdict::kInvalidWatermarkOrder;
        }
        if (log.commitIndex() < u64Target) return SealedOwnLogVerdict::kUncommitted;
        if (log.lastIndex() > u64Target) return SealedOwnLogVerdict::kSuffix;
        // 唯一一次历史证据读取；不可用与 target absent 分开。
        const auto optEvidence = log.historicalApplyEvidence(u64Target);
        if (!optEvidence.has_value() ||
            optEvidence->m_entry.m_u64Index != targetEntry.m_u64Index ||
            optEvidence->m_entry.m_u64Term != targetEntry.m_u64Term ||
            optEvidence->m_entry.m_strPayload != targetEntry.m_strPayload) {
            return SealedOwnLogVerdict::kHistoricalUnavailable;
        }
        const LogEntry &entry = optEvidence->m_entry;
        const auto optPayload = lineage_cv13::decodeActivationPayload(entry.m_strPayload);
        if (!optPayload.has_value()) return SealedOwnLogVerdict::kNotExactActivation;
        const auto optCanonical = lineage_cv13::encodeActivationPayload(*optPayload);
        if (!optCanonical.has_value() || *optCanonical != entry.m_strPayload) {
            return SealedOwnLogVerdict::kNotExactActivation;
        }
        const RaftConfState &pred = optEvidence->m_context.m_predecessorConf;
        if (!pred.m_bSeeded || pred.m_u64ConfIndex == 0 ||
            pred.m_u64ConfIndex != conf.m_u64ConfIndex ||
            pred.m_u64CommittedIndex != pred.m_u64ConfIndex ||
            !same2DRoles(pred.m_vVoters, conf.m_vVoters) ||
            !same2DRoles(pred.m_vLearners, conf.m_vLearners)) {
            return SealedOwnLogVerdict::kConfigMismatch;
        }
        if (!bPairAvailable) return SealedOwnLogVerdict::kPairUnavailable;
        namespace pair_ns = lineage_activation_pair;
        const auto fnUnavailableState = [](MetaState::ActivationKeyReadState eState) {
            return eState == MetaState::ActivationKeyReadState::kReadError ||
                   eState == MetaState::ActivationKeyReadState::kTooLarge;
        };
        // kTooLarge 不是 absent：失败关闭为 unavailable。
        if (fnUnavailableState(pair.m_proof.m_eState) ||
            fnUnavailableState(pair.m_watermark.m_eState)) {
            return SealedOwnLogVerdict::kPairUnavailable;
        }
        if (pair.m_proof.m_eState != MetaState::ActivationKeyReadState::kPresent) {
            if (pair.m_watermark.m_eState == MetaState::ActivationKeyReadState::kPresent) {
                const auto verdict = pair_ns::classify(
                    pair_ns::RawKey{pair_ns::KeyReadState::kAbsent, {}},
                    pair_ns::RawKey{pair_ns::KeyReadState::kPresent,
                                    pair.m_watermark.m_strBytes});
                if (verdict == pair_ns::PairVerdict::kAbsent ||
                    verdict == pair_ns::PairVerdict::kLegacyWatermark) {
                    return SealedOwnLogVerdict::kPairAbsentLegacy;
                }
                return SealedOwnLogVerdict::kPairMalformed;
            }
            return SealedOwnLogVerdict::kPairAbsentLegacy;
        }
        if (pair.m_watermark.m_eState != MetaState::ActivationKeyReadState::kPresent) {
            return SealedOwnLogVerdict::kPairMalformed;
        }
        const std::string strCanonical13 =
            sp::canonicalJson(sp::Json{{"max_command_version", 13}});
        if (pair.m_watermark.m_strBytes != strCanonical13) {
            return SealedOwnLogVerdict::kPairMalformed;
        }
        const auto inspection = pair_ns::inspect(
            pair_ns::RawKey{pair_ns::KeyReadState::kPresent, pair.m_proof.m_strBytes},
            pair_ns::RawKey{pair_ns::KeyReadState::kPresent,
                            pair.m_watermark.m_strBytes});
        if (inspection.m_eVerdict != pair_ns::PairVerdict::kActivationPairShapeValid ||
            !inspection.m_optRecord.has_value()) {
            return SealedOwnLogVerdict::kPairMalformed;
        }
        if (lineage_activation_binding::verify(
                pair_ns::RawKey{pair_ns::KeyReadState::kPresent, pair.m_proof.m_strBytes},
                pair_ns::RawKey{pair_ns::KeyReadState::kPresent,
                                pair.m_watermark.m_strBytes},
                &entry, &optEvidence->m_context) !=
            lineage_activation_binding::BindingVerdict::kMatchesRetainedEntry) {
            return SealedOwnLogVerdict::kBindingMismatch;
        }
        // pair 形状/绑定检查之后，才把真实 checkpoint 落后与可接受区分开。
        if (log.lastApplied() < u64Target) return SealedOwnLogVerdict::kCheckpointBehind;
        if (log.commitIndex() != u64Target || log.lastApplied() != u64Target ||
            log.lastIndex() != u64Target) {
            return SealedOwnLogVerdict::kCheckpointBehind;
        }
        return SealedOwnLogVerdict::kAccepted;
    } catch (const std::exception &) {
        return SealedOwnLogVerdict::kUnavailable;
    }
}

void testSealedOwnLogActivationObservation(const fs::path &pathRoot) {
    using namespace sp::engine;
    const std::string strPayload = make2DPayload("req-2d-a");
    check(!strPayload.empty(), "2D-a：规范三 voter 激活载荷");

    // 三个独立密封根：各自 local self 是固定三 voter 成员。
    for (const std::string &strNode : k2DVoters) {
        const fs::path pathNode = pathRoot / ("p4-2d-a-" + strNode);
        fs::remove_all(pathNode);
        fs::create_directories(pathNode);
        sp::Config config = makeRetainedStartupConfig(pathNode);
        config.m_strNodeId = strNode;
        config.m_vClusterNodes = k2DVoters;
        config.m_vNodeEndpoints.clear();
        check(seed2DLog(config, strPayload, 4, 4, true, false, k2DVoters),
              "2D-a(" + strNode + ")：密封日志/conf@2/目标4");
        Cv13PairSnapshotForTest pair;
        check(write2DPairFromEvidence(config, strPayload, &pair),
              "2D-a(" + strNode + ")：本地 ID 的真实 B1.3 成对字节");
        check(observeSealedOwnLogActivation(config, strNode, 4) ==
                  SealedOwnLogVerdict::kAccepted,
              "2D-a(" + strNode + ")：独立密封根接受");
    }

    // 非成员的第四节点独立根：siblings 不授予本地资格。
    {
        const fs::path pathNode = pathRoot / "p4-2d-a-node-4";
        fs::remove_all(pathNode);
        fs::create_directories(pathNode);
        sp::Config config = makeRetainedStartupConfig(pathNode);
        config.m_strNodeId = "node-4";
        config.m_vClusterNodes = k2DVoters;
        config.m_vNodeEndpoints.clear();
        check(seed2DLog(config, strPayload, 4, 4, true, false, k2DVoters),
              "2D-a(node-4)：密封日志");
        Cv13PairSnapshotForTest pair;
        check(write2DPairFromEvidence(config, strPayload, &pair),
              "2D-a(node-4)：真实成对字节");
        check(observeSealedOwnLogActivation(config, "node-4", 4) ==
                  SealedOwnLogVerdict::kLocalNotVoter,
              "2D-a(node-4)：非本地 voter 拒绝，siblings 不授予资格");
    }

    const auto runCase = [&](const std::string &strName,
                             const std::function<bool(const sp::Config &)> &fnPrepare,
                             SealedOwnLogVerdict eExpected) {
        const fs::path pathNode = pathRoot / ("p4-2d-a-neg-" + strName);
        fs::remove_all(pathNode);
        fs::create_directories(pathNode);
        sp::Config config = makeRetainedStartupConfig(pathNode);
        config.m_strNodeId = "node-1";
        config.m_vClusterNodes = k2DVoters;
        config.m_vNodeEndpoints.clear();
        check(fnPrepare(config), "2D-a 负例(" + strName + ")：预置现场");
        check(observeSealedOwnLogActivation(config, "node-1", 4) == eExpected,
              "2D-a 负例(" + strName + ")：期望拒绝类别");
    };

    const std::string strWm5 = sp::dumpJson({{"max_command_version", 5}});
    const std::string strWm13 = sp::dumpJson({{"max_command_version", 13}});
    runCase("pair-absent-legacy-before-pair",
            [&](const sp::Config &config) {
                return seed2DLog(config, strPayload, 4, 3, true, false, k2DVoters) &&
                       write2DRawPair(config, std::nullopt, strWm5);
            },
            SealedOwnLogVerdict::kPairAbsentLegacy);
    runCase("checkpoint-behind-pair13",
            [&](const sp::Config &config) {
                Cv13PairSnapshotForTest pair;
                return seed2DLog(config, strPayload, 4, 3, true, false, k2DVoters) &&
                       write2DPairFromEvidence(config, strPayload, &pair);
            },
            SealedOwnLogVerdict::kCheckpointBehind);
    runCase("suffix",
            [&](const sp::Config &config) {
                Cv13PairSnapshotForTest pair;
                return seed2DLog(config, strPayload, 5, 5, true, true, k2DVoters) &&
                       write2DPairFromEvidence(config, strPayload, &pair);
            },
            SealedOwnLogVerdict::kSuffix);
    runCase("uncommitted-target",
            [&](const sp::Config &config) {
                return seed2DLog(config, strPayload, 3, 3, true, false, k2DVoters);
            },
            SealedOwnLogVerdict::kUncommitted);
    runCase("target-absent-real-tail-3",
            [&](const sp::Config &config) {
                return seed2DLog(config, strPayload, 3, 3, false, false, k2DVoters);
            },
            SealedOwnLogVerdict::kTargetAbsent);
    runCase("not-exact-activation",
            [&](const sp::Config &config) {
                return seed2DLog(config, "not-activation", 4, 4, true, false, k2DVoters);
            },
            SealedOwnLogVerdict::kNotExactActivation);
    runCase("historical-unavailable",
            [&](const sp::Config &config) {
                return seed2DLog(config, strPayload, 4, 4, true, false, k2DVoters,
                                 /*bIncludeConfEntry=*/false);
            },
            SealedOwnLogVerdict::kHistoricalUnavailable);
    runCase("invalid-last-applied-order",
            [&](const sp::Config &config) {
                return seed2DLog(config, strPayload, 4, 5, true, false, k2DVoters);
            },
            SealedOwnLogVerdict::kInvalidWatermarkOrder);
    runCase("proof-term-mismatch",
            [&](const sp::Config &config) {
                Cv13PairSnapshotForTest pair;
                if (!seed2DLog(config, strPayload, 4, 4, true, false, k2DVoters) ||
                    !write2DPairFromEvidence(config, strPayload, &pair)) {
                    return false;
                }
                sp::Json js = sp::parseJsonStrict(pair.m_strProof, "proof");
                js["entry_term"] = 2;
                return write2DRawPair(config, sp::dumpJson(js), pair.m_strWatermark);
            },
            SealedOwnLogVerdict::kBindingMismatch);
    runCase("config-history-mismatch",
            [&](const sp::Config &config) {
                Cv13PairSnapshotForTest pair;
                return seed2DLog(config, strPayload, 4, 4, true, false,
                                 {"node-1", "node-2", "node-4"}) &&
                       write2DPairFromEvidence(config, strPayload, &pair);
            },
            SealedOwnLogVerdict::kConfigMismatch);
    runCase("malformed-pair",
            [&](const sp::Config &config) {
                return seed2DLog(config, strPayload, 4, 4, true, false, k2DVoters) &&
                       write2DRawPair(config, "{not-json", strWm13);
            },
            SealedOwnLogVerdict::kPairMalformed);
    runCase("noncanonical-13",
            [&](const sp::Config &config) {
                Cv13PairSnapshotForTest pair;
                return seed2DLog(config, strPayload, 4, 4, true, false, k2DVoters) &&
                       write2DPairFromEvidence(config, strPayload, &pair) &&
                       write2DRawPair(config, pair.m_strProof,
                                      "{\"max_command_version\": 13}");
            },
            SealedOwnLogVerdict::kPairMalformed);
    runCase("oversize-watermark",
            [&](const sp::Config &config) {
                Cv13PairSnapshotForTest pair;
                return seed2DLog(config, strPayload, 4, 4, true, false, k2DVoters) &&
                       write2DPairFromEvidence(config, strPayload, &pair) &&
                       write2DRawPair(config, pair.m_strProof,
                                      std::string(300, 'x'));
            },
            SealedOwnLogVerdict::kPairUnavailable);
    runCase("snapshot-evidence",
            [&](const sp::Config &config) {
                Cv13PairSnapshotForTest pair;
                return seed2DLog(config, strPayload, 4, 4, true, false, k2DVoters) &&
                       write2DPairFromEvidence(config, strPayload, &pair) &&
                       markRetainedPendingInstall(config);
            },
            SealedOwnLogVerdict::kSnapshotEvidence);
    runCase("pair-io-unavailable",
            [&](const sp::Config &config) {
                return seed2DLog(config, strPayload, 4, 4, true, false, k2DVoters);
            },
            SealedOwnLogVerdict::kPairUnavailable);

    // 显式小工作集上限：target 65 直接拒绝（不是运行期日志策略）。
    {
        const fs::path pathNode = pathRoot / "p4-2d-a-bound";
        fs::remove_all(pathNode);
        fs::create_directories(pathNode);
        sp::Config config = makeRetainedStartupConfig(pathNode);
        config.m_strNodeId = "node-1";
        config.m_vClusterNodes = k2DVoters;
        config.m_vNodeEndpoints.clear();
        check(observeSealedOwnLogActivation(config, "node-1", 65) ==
                  SealedOwnLogVerdict::kWorkloadBound,
              "2D-a：显式 <=64 工作集上界拒绝 target 65");
    }
}

// ---- P4 2D-b1：每根真实 RaftNode::start() retained committed 重放（真实 checked apply）----
struct SealedReplayState {
    bool m_bSnapshotAbsent = false;
    bool m_bPairPresent = false;
    std::string m_strProof;
    std::string m_strWatermark;
    uint64_t m_u64Commit = 0;
    uint64_t m_u64LastApplied = 0;
    uint64_t m_u64LastIndex = 0;
    bool m_bEntry4 = false;
    bool m_bEntry5 = false;
    bool m_bEntry6 = false;
    uint64_t m_u64Term4 = 0;
    uint64_t m_u64Term5 = 0;
    uint64_t m_u64Term6 = 0;
    std::string m_strPayload4;
    std::string m_strPayload5;
    std::string m_strPayload6;
    bool m_bConfOk = false;
    bool m_bBinding = false;
};

bool captureSealedReplayState(const sp::Config &config, const std::string &strLocalNode,
                              SealedReplayState *pOut) {
    using namespace sp::engine;
    try {
        MetaState meta(config, strLocalNode);
        meta.openReadOnly();
        const MetaState::ActivationPairRead pair = meta.readActivationPairEvidence();
        using KeyState = MetaState::ActivationKeyReadState;
        if (!((pair.m_proof.m_eState == KeyState::kPresent &&
               pair.m_watermark.m_eState == KeyState::kPresent) ||
              (pair.m_proof.m_eState == KeyState::kAbsent &&
               pair.m_watermark.m_eState == KeyState::kAbsent))) {
            return false;
        }
        pOut->m_bPairPresent =
            pair.m_proof.m_eState == MetaState::ActivationKeyReadState::kPresent &&
            pair.m_watermark.m_eState == MetaState::ActivationKeyReadState::kPresent;
        if (pOut->m_bPairPresent) {
            pOut->m_strProof = pair.m_proof.m_strBytes;
            pOut->m_strWatermark = pair.m_watermark.m_strBytes;
        }
        meta.close();
    } catch (const std::exception &) {
        return false;
    }
    try {
        RaftLog log(config, strLocalNode);
        log.openReadOnly();
        pOut->m_bSnapshotAbsent = log.hasNoSnapshotEvidenceForRetainedStartup();
        pOut->m_u64Commit = log.commitIndex();
        pOut->m_u64LastApplied = log.lastApplied();
        pOut->m_u64LastIndex = log.lastIndex();
        const RaftConfState conf = log.confState();
        pOut->m_bConfOk = conf.m_bSeeded && conf.m_u64ConfIndex == 2 &&
                          conf.m_u64CommittedIndex == 2 && same2DRoles(conf.m_vVoters, k2DVoters) &&
                          conf.m_vLearners.empty();
        const auto opt4 = log.entryAt(4);
        const auto opt5 = log.entryAt(5);
        const auto opt6 = log.entryAt(6);
        pOut->m_bEntry4 = opt4.has_value();
        pOut->m_bEntry5 = opt5.has_value();
        pOut->m_bEntry6 = opt6.has_value();
        if (opt4.has_value()) {
            pOut->m_u64Term4 = opt4->m_u64Term;
            pOut->m_strPayload4 = opt4->m_strPayload;
        }
        if (opt5.has_value()) {
            pOut->m_u64Term5 = opt5->m_u64Term;
            pOut->m_strPayload5 = opt5->m_strPayload;
        }
        if (opt6.has_value()) {
            pOut->m_u64Term6 = opt6->m_u64Term;
            pOut->m_strPayload6 = opt6->m_strPayload;
        }
        const auto optEvidence = log.historicalApplyEvidence(4);
        if (pOut->m_bPairPresent && optEvidence.has_value()) {
            pOut->m_bBinding = lineage_activation_binding::verify(
                                   lineage_activation_pair::RawKey{
                                       lineage_activation_pair::KeyReadState::kPresent,
                                       pOut->m_strProof},
                                   lineage_activation_pair::RawKey{
                                       lineage_activation_pair::KeyReadState::kPresent,
                                       pOut->m_strWatermark},
                                   &optEvidence->m_entry, &optEvidence->m_context) ==
                               lineage_activation_binding::BindingVerdict::kMatchesRetainedEntry;
        }
        log.close();
        return true;
    } catch (const std::exception &) {
        return false;
    }
}

bool sameSealedTail(const SealedReplayState &left, const SealedReplayState &right) {
    return left.m_bSnapshotAbsent == right.m_bSnapshotAbsent &&
           left.m_bEntry4 == right.m_bEntry4 && left.m_bEntry5 == right.m_bEntry5 &&
           left.m_bEntry6 == right.m_bEntry6 &&
           left.m_u64Term4 == right.m_u64Term4 &&
           left.m_u64Term5 == right.m_u64Term5 &&
           left.m_u64Term6 == right.m_u64Term6 &&
           left.m_strPayload4 == right.m_strPayload4 &&
           left.m_strPayload5 == right.m_strPayload5 &&
           left.m_strPayload6 == right.m_strPayload6 &&
           left.m_bConfOk == right.m_bConfOk;
}

bool seed2DB1Root(const sp::Config &config, const std::string &strPayload,
                  const std::string &strCommittedCmd, const std::string &strUncommittedCmd,
                  bool bWritePair, uint64_t u64LastApplied) {
    using namespace sp::engine;
    const std::string strNode = config.m_strNodeId;
    RaftLog log(config, strNode);
    log.open();
    bool bOk = log.seedConfState(k2DVoters);
    bOk = bOk && log.append({{1, 1, "cmd-1"},
                             {1, 2, cvActivationConfPayload(2, k2DVoters)},
                             {1, 3, "cmd-3"},
                             {1, 4, strPayload},
                             {2, 5, strCommittedCmd},
                              {2, 6, strUncommittedCmd}},
                             5);
    log.setCurrentTerm(2);
    RaftConfState conf;
    conf.m_bSeeded = true;
    conf.m_u64ConfIndex = 2;
    conf.m_u64CommittedIndex = 2;
    conf.m_vVoters = k2DVoters;
    bOk = bOk && log.saveConfState(conf);
    bOk = bOk && log.setLastApplied(u64LastApplied);
    log.close();
    if (!bOk) return false;
    if (bWritePair) {
        Cv13PairSnapshotForTest pair;
        return write2DPairFromEvidence(config, strPayload, &pair);
    }
    MetaState meta(config, strNode);
    meta.open();
    meta.close();
    return true;
}

void testRetainedCommittedReplayWithCheckedApply(const fs::path &pathRoot) {
    using namespace sp::engine;
    const std::string strPayload = make2DPayload("req-2d-b1");
    ObjectRecord committed;
    committed.m_strObjectId = "2db1-committed-object";
    committed.m_strTenant = "project-2db1";
    committed.m_u64Size = 0;
    committed.m_u32ChunkCount = 0;
    committed.m_u64Version = 1;
    committed.m_strSha256 = sp::sha256Hex(std::string_view{});
    committed.i64CreatedAtMs = 1;
    ObjectRecord uncommitted = committed;
    uncommitted.m_strObjectId = "2db1-uncommitted-object";
    const std::string strCommittedCmd = cmd::encodePutObject(committed);
    const std::string strUncommittedCmd = cmd::encodePutObject(uncommitted);
    check(!strPayload.empty() && !strCommittedCmd.empty() && !strUncommittedCmd.empty(),
          "2D-b1：固定载荷/cv1 put_object 命令");

    struct RootExpectation {
        const char *m_szNode;
        uint64_t m_u64LastApplied;
        bool m_bPair;
        int m_nFirstCommittedCalls;
        uint64_t m_u64FirstBatchDelta;
    };
    const std::vector<RootExpectation> vRoots = {
        {"node-1", 3, false, 1, 2},
        {"node-2", 3, true, 1, 1},
        {"node-3", 4, true, 0, 1},
    };

    for (const RootExpectation &expect : vRoots) {
        const std::string strNode = expect.m_szNode;
        const fs::path pathNode = pathRoot / ("p4-2d-b1-" + strNode);
        fs::remove_all(pathNode);
        fs::create_directories(pathNode);
        sp::Config config = makeRetainedStartupConfig(pathNode);
        config.m_strNodeId = strNode;
        config.m_vClusterNodes = k2DVoters;
        config.m_vNodeEndpoints.clear();
        config.m_u64SnapshotThreshold = 0;
        check(seed2DB1Root(config, strPayload, strCommittedCmd, strUncommittedCmd,
                           expect.m_bPair, expect.m_u64LastApplied),
              "2D-b1(" + strNode + ")：冻结日志/commit5/lastIndex6");
        SealedReplayState before;
        check(captureSealedReplayState(config, strNode, &before),
              "2D-b1(" + strNode + ")：启动前密封短读");
        check(before.m_bSnapshotAbsent && before.m_bConfOk &&
                  before.m_u64Commit == 5 && before.m_u64LastApplied == expect.m_u64LastApplied &&
                   before.m_u64LastIndex == 6 && before.m_bEntry4 && before.m_bEntry5 &&
                   before.m_bEntry6 && before.m_u64Term4 == 1 && before.m_u64Term5 == 2 &&
                   before.m_u64Term6 == 2 && before.m_strPayload4 == strPayload &&
                   before.m_strPayload5 == strCommittedCmd &&
                   before.m_strPayload6 == strUncommittedCmd,
              "2D-b1(" + strNode + ")：启动前边界/尾字节/term 精确");
        check(before.m_bPairPresent == expect.m_bPair,
              "2D-b1(" + strNode + ")：启动前成对键存在性与冻结现场一致");
        if (expect.m_bPair) {
            check(before.m_bBinding, "2D-b1(" + strNode + ")：启动前历史绑定通过");
        }
        const std::string strPairProofBefore = before.m_strProof;
        const std::string strPairWatermarkBefore = before.m_strWatermark;

        {
            CommittedActivationApplyHarness harness(config);
            harness.Attach();
            check(!harness.Meta().getObject(committed.m_strObjectId).has_value() &&
                      !harness.Meta().getObject(uncommitted.m_strObjectId).has_value(),
                  "2D-b1(" + strNode + ")：启动前无普通对象持久效果");
            const uint64_t u64BatchBefore = harness.Meta().batchWriteCountForTest();
            harness.Start();
            check(harness.Node().appliedIndex() == 5 && harness.Node().commitIndex() == 5,
                  "2D-b1(" + strNode + ")：真实 start 重放到 committed 5");
            check(harness.CommittedCalls() == expect.m_nFirstCommittedCalls,
                  "2D-b1(" + strNode + ")：激活回调次数符合 checkpoint 预期");
            check(harness.Meta().batchWriteCountForTest() - u64BatchBefore ==
                      expect.m_u64FirstBatchDelta,
                  "2D-b1(" + strNode + ")：Meta 成功批次数与“激活写+普通@5”精确一致");
            const auto optCommitted = harness.Meta().getObject(committed.m_strObjectId);
            check(optCommitted.has_value() && optCommitted->m_eState == ObjectState::kCommitted,
                  "2D-b1(" + strNode + ")：committed @5 对象真实落盘");
            check(!harness.Meta().getObject(uncommitted.m_strObjectId).has_value(),
                  "2D-b1(" + strNode + ")：uncommitted @6 对象未施加");
            harness.Shutdown();
        }

        SealedReplayState after;
        check(captureSealedReplayState(config, strNode, &after),
              "2D-b1(" + strNode + ")：首次启动后密封短读");
        check(after.m_bSnapshotAbsent && after.m_u64Commit == 5 &&
                  after.m_u64LastApplied == 5 && after.m_u64LastIndex == 6 &&
                  after.m_bPairPresent && after.m_bBinding,
              "2D-b1(" + strNode + ")：首次启动后无快照、检查点5、成对绑定通过");
        check(sameSealedTail(before, after),
              "2D-b1(" + strNode + ")：保留尾条目字节/term/配置不变");
        check(after.m_strWatermark ==
                  sp::canonicalJson(sp::Json{{"max_command_version", 13}}),
              "2D-b1(" + strNode + ")：成对水位为规范 13");
        if (expect.m_bPair) {
            check(after.m_strProof == strPairProofBefore &&
                      after.m_strWatermark == strPairWatermarkBefore,
                  "2D-b1(" + strNode + ")：既有 pair 字节不变");
        }

        // 第二次干净重启：无激活重放、无新普通批次、pair 不变。
        {
            CommittedActivationApplyHarness harness(config);
            harness.Attach();
            const uint64_t u64BatchBefore = harness.Meta().batchWriteCountForTest();
            harness.Start();
            check(harness.Node().appliedIndex() == 5 && harness.Node().commitIndex() == 5,
                  "2D-b1(" + strNode + ")：第二次重启 applied/commit 仍5");
            check(harness.CommittedCalls() == 0,
                  "2D-b1(" + strNode + ")：第二次重启无激活回调");
            check(harness.Meta().batchWriteCountForTest() == u64BatchBefore,
                  "2D-b1(" + strNode + ")：第二次重启无新 Meta 批次");
            const auto optCommitted = harness.Meta().getObject(committed.m_strObjectId);
            check(optCommitted.has_value() && optCommitted->m_eState == ObjectState::kCommitted,
                  "2D-b1(" + strNode + ")：第二次重启仍可读取已提交对象记录");
            check(!harness.Meta().getObject(uncommitted.m_strObjectId).has_value(),
                  "2D-b1(" + strNode + ")：第二次重启仍不施加 uncommitted @6");
            harness.Shutdown();
        }
        SealedReplayState after2;
        check(captureSealedReplayState(config, strNode, &after2),
              "2D-b1(" + strNode + ")：第二次重启后密封短读");
        check(after2.m_bPairPresent && after2.m_bBinding &&
                  after2.m_u64Commit == 5 && after2.m_u64LastApplied == 5 &&
                  after2.m_u64LastIndex == 6 && after2.m_strProof == after.m_strProof &&
                  after2.m_strWatermark == after.m_strWatermark,
              "2D-b1(" + strNode + ")：第二次重启 pair/边界不变");
        check(sameSealedTail(after, after2),
              "2D-b1(" + strNode + ")：第二次重启保留尾字节不变");
    }
}

// ---- P4 2D-b2：真实进程内 transport 的三节点选举/分区/durable 新证据 ----
struct B2TransportRegistry;

class B2InProcessTransport : public sp::engine::RaftTransport {
public:
    B2InProcessTransport(B2TransportRegistry *pRegistry, int nSource)
        : m_pRegistry(pRegistry), m_nSource(nSource) {}
    std::optional<sp::engine::RequestVoteReply> requestVote(
        const std::string &strPeerId, const sp::engine::RequestVoteArgs &args) override;
    std::optional<sp::engine::AppendEntriesReply> appendEntries(
        const std::string &strPeerId, const sp::engine::AppendEntriesArgs &args) override;
    std::optional<sp::engine::InstallSnapshotReply> installSnapshot(
        const std::string &, uint64_t, const std::string &, uint64_t, uint64_t,
        const std::string &) override;
    std::optional<sp::engine::InstallSnapshotReply> installSnapshotChunked(
        const std::string &strPeerId,
        const sp::engine::SnapshotChunkMessage &msg) override;

private:
    B2TransportRegistry *m_pRegistry = nullptr;
    int m_nSource = 0;
};

struct B2TransportRegistry {
    B2TransportRegistry() {
        for (auto &row : m_bLink) {
            for (auto &cell : row) cell.store(true, std::memory_order_release);
        }
    }
    B2InProcessTransport *MakeTransport(int nSource) {
        auto upTransport = std::make_unique<B2InProcessTransport>(this, nSource);
        B2InProcessTransport *pOut = upTransport.get();
        m_upTransports[static_cast<size_t>(nSource)] = std::move(upTransport);
        return pOut;
    }
    B2InProcessTransport *TransportFor(int nSource) {
        // 适配器只在 Build（任何 start 之前）创建一次；重建 harness 复用同一指针。
        return m_upTransports[static_cast<size_t>(nSource)].get();
    }
    void PublishTargets(const std::array<sp::engine::RaftNode *, 3> &targets) {
        // 与读取同一把门：发布前（或发布瞬间仍在途）的调用必须得到不可用，
        // 不允许看到半发布的目标指针。
        std::unique_lock<std::shared_mutex> lkGuard(m_mtxGate);
        m_pTargets = targets;
        m_bPublished.store(true, std::memory_order_release);
    }
    void UnpublishTarget(int nIndex) {
        // 仅摘除指定目标；其它目标保持不变。unique 锁排空在途 handler 后返回。
        std::unique_lock<std::shared_mutex> lkGuard(m_mtxGate);
        m_pTargets[static_cast<size_t>(nIndex)] = nullptr;
    }
    void RejoinOldLeader(int nOld, sp::engine::RaftNode *pOldNode) {
        // 发布精确的旧节点新指针，并双向重新连通；unique 锁同时排空在途调用。
        std::unique_lock<std::shared_mutex> lkGuard(m_mtxGate);
        m_pTargets[static_cast<size_t>(nOld)] = pOldNode;
        m_bPublished.store(true, std::memory_order_release);
        for (int nOther = 0; nOther < 3; ++nOther) {
            if (nOther == nOld) continue;
            m_bLink[static_cast<size_t>(nOld)][static_cast<size_t>(nOther)].store(
                true, std::memory_order_release);
            m_bLink[static_cast<size_t>(nOther)][static_cast<size_t>(nOld)].store(
                true, std::memory_order_release);
        }
    }
    void PartitionOldLeader(int nOld) {
        // unique 锁同时充当分区边界：先排空在途调用，再双向断开旧 leader。
        // 本作用域不 stop/close 节点；调用方在锁释放后才继续。
        std::unique_lock<std::shared_mutex> lkGuard(m_mtxGate);
        for (int nOther = 0; nOther < 3; ++nOther) {
            if (nOther == nOld) continue;
            m_bLink[static_cast<size_t>(nOld)][static_cast<size_t>(nOther)].store(
                false, std::memory_order_release);
            m_bLink[static_cast<size_t>(nOther)][static_cast<size_t>(nOld)].store(
                false, std::memory_order_release);
        }
    }
    void Quiesce() {
        // 先置关闭标志，再取 unique 锁排空在途调用。
        //
        // - 复制工作线程会持续重试，先关闭可避免写锁被不断新到的 shared 读锁饿死。
        // - unique 锁只在排空期间持有；本作用域不 stop/join 节点，调用方随后才 Shutdown。
        m_bClosed.store(true, std::memory_order_release);
        std::unique_lock<std::shared_mutex> lkGuard(m_mtxGate);
    }
    int NodeIndex(const std::string &strNode) const {
        for (int nIndex = 0; nIndex < 3; ++nIndex) {
            if (strNode == k2DVoters[static_cast<size_t>(nIndex)]) return nIndex;
        }
        return -1;
    }
    std::optional<sp::engine::RequestVoteReply> Vote(
        int nSource, const std::string &strPeer, const sp::engine::RequestVoteArgs &args) {
        if (m_bClosed.load(std::memory_order_acquire) ||
            !m_bPublished.load(std::memory_order_acquire)) {
            return std::nullopt;
        }
        std::shared_lock<std::shared_mutex> lkGuard(m_mtxGate);
        if (m_bClosed.load(std::memory_order_acquire) ||
            !m_bPublished.load(std::memory_order_acquire)) {
            return std::nullopt;
        }
        const int nTarget = NodeIndex(strPeer);
        if (nTarget < 0 || nTarget == nSource ||
            !m_bLink[static_cast<size_t>(nSource)][static_cast<size_t>(nTarget)].load(
                std::memory_order_acquire) ||
            !m_bLink[static_cast<size_t>(nTarget)][static_cast<size_t>(nSource)].load(
                std::memory_order_acquire)) {
            return std::nullopt;
        }
        sp::engine::RaftNode *pTarget = m_pTargets[static_cast<size_t>(nTarget)];
        if (pTarget == nullptr) return std::nullopt;
        // handler 非递归、不会同步调用 transport；shared 锁在真实 handler 返回后释放。
        return pTarget->handleRequestVote(args);
    }
    std::optional<sp::engine::AppendEntriesReply> Append(
        int nSource, const std::string &strPeer, const sp::engine::AppendEntriesArgs &args) {
        if (m_bClosed.load(std::memory_order_acquire) ||
            !m_bPublished.load(std::memory_order_acquire)) {
            return std::nullopt;
        }
        std::shared_lock<std::shared_mutex> lkGuard(m_mtxGate);
        if (m_bClosed.load(std::memory_order_acquire) ||
            !m_bPublished.load(std::memory_order_acquire)) {
            return std::nullopt;
        }
        const int nTarget = NodeIndex(strPeer);
        if (nTarget < 0 || nTarget == nSource ||
            !m_bLink[static_cast<size_t>(nSource)][static_cast<size_t>(nTarget)].load(
                std::memory_order_acquire) ||
            !m_bLink[static_cast<size_t>(nTarget)][static_cast<size_t>(nSource)].load(
                std::memory_order_acquire)) {
            return std::nullopt;
        }
        sp::engine::RaftNode *pTarget = m_pTargets[static_cast<size_t>(nTarget)];
        if (pTarget == nullptr) return std::nullopt;
        return pTarget->handleAppendEntries(args);
    }

    std::shared_mutex m_mtxGate;
    std::atomic<bool> m_bClosed{false};
    std::atomic<bool> m_bPublished{false};
    std::array<std::array<std::atomic<bool>, 3>, 3> m_bLink;
    std::array<sp::engine::RaftNode *, 3> m_pTargets{};
    std::array<std::unique_ptr<B2InProcessTransport>, 3> m_upTransports;
    std::atomic<int> m_nSnapshotAttempts{0};
    std::atomic<int> m_nChunkSnapshotAttempts{0};
};

std::optional<sp::engine::RequestVoteReply> B2InProcessTransport::requestVote(
    const std::string &strPeerId, const sp::engine::RequestVoteArgs &args) {
    return m_pRegistry->Vote(m_nSource, strPeerId, args);
}
std::optional<sp::engine::AppendEntriesReply> B2InProcessTransport::appendEntries(
    const std::string &strPeerId, const sp::engine::AppendEntriesArgs &args) {
    return m_pRegistry->Append(m_nSource, strPeerId, args);
}
std::optional<sp::engine::InstallSnapshotReply> B2InProcessTransport::installSnapshot(
    const std::string &, uint64_t, const std::string &, uint64_t, uint64_t,
    const std::string &) {
    m_pRegistry->m_nSnapshotAttempts.fetch_add(1, std::memory_order_acq_rel);
    return std::nullopt;
}
std::optional<sp::engine::InstallSnapshotReply> B2InProcessTransport::installSnapshotChunked(
    const std::string &, const sp::engine::SnapshotChunkMessage &) {
    m_pRegistry->m_nChunkSnapshotAttempts.fetch_add(1, std::memory_order_acq_rel);
    return std::nullopt;
}

struct B2ReplayCluster {
    B2TransportRegistry m_registry;
    std::vector<std::unique_ptr<CommittedActivationApplyHarness>> m_harnesses;

    ~B2ReplayCluster() { QuiesceAndStop(); }

    bool Build(const std::array<sp::Config, 3> &configs,
               bool bBindActivationProbeMeta = false) {
        for (int nIndex = 0; nIndex < 3; ++nIndex) {
            auto upHarness =
                std::make_unique<CommittedActivationApplyHarness>(configs[static_cast<size_t>(nIndex)]);
            upHarness->Attach(m_registry.MakeTransport(nIndex), bBindActivationProbeMeta);
            m_harnesses.push_back(std::move(upHarness));
        }
        return m_harnesses.size() == 3;
    }
    void StartAll() {
        for (auto &upHarness : m_harnesses) upHarness->Start();
    }
    void PublishAllTargets() {
        // 发布在所有 start() 之后；写入与读取共用同一把门。
        std::array<sp::engine::RaftNode *, 3> targets{};
        for (int nIndex = 0; nIndex < 3; ++nIndex) {
            targets[static_cast<size_t>(nIndex)] = &m_harnesses[static_cast<size_t>(nIndex)]->Node();
        }
        m_registry.PublishTargets(targets);
    }
    void QuiesceAndStop() {
        m_registry.Quiesce();
        for (auto &upHarness : m_harnesses) {
            if (upHarness != nullptr) upHarness->Shutdown();
        }
        m_harnesses.clear();
    }
};

bool pumpRaftUntil(sp::engine::RaftNode &node,
                   const std::function<bool()> &fnDone, int nMaxMs = 8000) {
    const auto tpDeadline = std::chrono::steady_clock::now() +
                            std::chrono::milliseconds(nMaxMs);
    while (std::chrono::steady_clock::now() < tpDeadline) {
        if (fnDone()) return true;
        node.tick();
        if (fnDone()) return true;
        std::this_thread::sleep_for(std::chrono::milliseconds(2));
    }
    return fnDone();
}

std::optional<sp::engine::ObjectRecord> readObjectReadOnly(
    const sp::Config &config, const std::string &strNode, const std::string &strObjectId) {
    using namespace sp::engine;
    MetaState meta(config, strNode);
    meta.openReadOnly();
    const auto optObject = meta.getObject(strObjectId);
    meta.close();
    return optObject;
}

bool seedB2TermOne(const sp::Config &config) {
    // 冻结 tip@4 的条目已是 term 1；只为夹具把持久化 currentTerm 也置 1，
    // 不改动已接受的 2D-a seeder。
    using namespace sp::engine;
    RaftLog log(config, config.m_strNodeId);
    log.open();
    log.setCurrentTerm(1);
    const bool bOk = log.currentTerm() == 1;
    log.close();
    return bOk;
}

void testPartitionedElectionNewDurableEvidence(const fs::path &pathRoot) {
    using namespace sp::engine;
    const std::string strPayload = make2DPayload("req-2d-b2");
    auto fnEmptyObjectCmd = [](const std::string &strObjectId) {
        ObjectRecord record;
        record.m_strObjectId = strObjectId;
        record.m_strTenant = "project-2db2";
        record.m_u64Size = 0;
        record.m_u32ChunkCount = 0;
        record.m_u64Version = 1;
        record.m_strSha256 = sp::sha256Hex(std::string_view{});
        record.i64CreatedAtMs = 1;
        return cmd::encodePutObject(record);
    };
    const std::string strBaselineId = "2db2-baseline-object";
    const std::string strNewId = "2db2-new-object";
    const std::string strBaselineCmd = fnEmptyObjectCmd(strBaselineId);
    const std::string strNewCmd = fnEmptyObjectCmd(strNewId);
    const auto fnZeroObjectCommitted = [](const std::optional<ObjectRecord> &optObject,
                                          const std::string &strId) {
        return optObject.has_value() && optObject->m_eState == ObjectState::kCommitted &&
               optObject->m_strObjectId == strId && optObject->m_strTenant == "project-2db2" &&
               optObject->m_u64Size == 0 && optObject->m_u32ChunkCount == 0 &&
               optObject->m_vChunks.empty();
    };
    check(!strPayload.empty() && !strBaselineCmd.empty() && !strNewCmd.empty(),
          "2D-b2：固定激活载荷/两条 cv1 put_object");

    std::array<sp::Config, 3> configs;
    for (int nIndex = 0; nIndex < 3; ++nIndex) {
        const fs::path pathNode = pathRoot / ("p4-2d-b2-" + k2DVoters[static_cast<size_t>(nIndex)]);
        fs::remove_all(pathNode);
        fs::create_directories(pathNode);
        configs[static_cast<size_t>(nIndex)] = makeRetainedStartupConfig(pathNode);
        configs[static_cast<size_t>(nIndex)].m_strNodeId =
            k2DVoters[static_cast<size_t>(nIndex)];
        configs[static_cast<size_t>(nIndex)].m_vClusterNodes = k2DVoters;
        configs[static_cast<size_t>(nIndex)].m_vNodeEndpoints.clear();
        configs[static_cast<size_t>(nIndex)].m_u64SnapshotThreshold = 0;
        check(seed2DLog(configs[static_cast<size_t>(nIndex)], strPayload, 4, 4, true, false,
                        k2DVoters),
              "2D-b2：独立根 tip4/conf@2");
        check(seedB2TermOne(configs[static_cast<size_t>(nIndex)]),
              "2D-b2：独立根持久化 currentTerm=1");
        Cv13PairSnapshotForTest pair;
        check(write2DPairFromEvidence(configs[static_cast<size_t>(nIndex)], strPayload, &pair),
              "2D-b2：本地真实 pair");
    }
    std::array<SealedReplayState, 3> sealedBefore;
    for (int nIndex = 0; nIndex < 3; ++nIndex) {
        const std::string &strNode = k2DVoters[static_cast<size_t>(nIndex)];
        check(captureSealedReplayState(configs[static_cast<size_t>(nIndex)], strNode,
                                       &sealedBefore[static_cast<size_t>(nIndex)]),
              "2D-b2(" + strNode + ")：启动前独立只读密封短读");
        const SealedReplayState &state = sealedBefore[static_cast<size_t>(nIndex)];
        check(state.m_bSnapshotAbsent && state.m_bConfOk && state.m_bPairPresent &&
                  state.m_bBinding && state.m_u64Commit == 4 &&
                  state.m_u64LastApplied == 4 && state.m_u64LastIndex == 4 &&
                  state.m_bEntry4 && state.m_strPayload4 == strPayload &&
                  !state.m_bEntry5 && !state.m_bEntry6 &&
                  state.m_u64Term4 == 1,
              "2D-b2(" + strNode + ")：冻结 tip4/conf@2/无快照/自有 pair 绑定");
    }

    B2ReplayCluster cluster;
    check(cluster.Build(configs), "2D-b2：构造三节点真实 in-process transport");
    cluster.StartAll();
    RaftNode *pNode1 = &cluster.m_harnesses[0]->Node();
    RaftNode *pNode2 = &cluster.m_harnesses[1]->Node();
    RaftNode *pNode3 = &cluster.m_harnesses[2]->Node();

    // 任何 tick 之前：真实 start() 只恢复持久化边界，角色仍为 follower。
    for (int nIndex = 0; nIndex < 3; ++nIndex) {
        const std::string &strNode = k2DVoters[static_cast<size_t>(nIndex)];
        RaftNode &node = cluster.m_harnesses[static_cast<size_t>(nIndex)]->Node();
        check(node.role() == RaftRole::kFollower && node.currentTerm() == 1 &&
                  node.appliedIndex() == 4 && node.commitIndex() == 4,
              "2D-b2(" + strNode + ")：启动即 follower/term1/commit=applied=4");
    }
    // 目标尚未发布：任何早到调用都必须不可用，而不是看到空/半发布指针。
    check(!cluster.m_registry.Vote(0, "node-2", sp::engine::RequestVoteArgs{}).has_value() &&
              !cluster.m_registry.Append(0, "node-2", sp::engine::AppendEntriesArgs{})
                   .has_value(),
          "2D-b2：发布前 transport 调用不可用");
    cluster.PublishAllTargets();

    check(pumpRaftUntil(*pNode1, [&]() { return pNode1->isLeader(); }, 10000),
          "2D-b2：仅首候选手动 tick 后真实当选");
    check(pumpRaftUntil(*pNode1,
                        [&]() {
                            return pNode1->commitIndex() > 4 && pNode1->appliedIndex() > 4;
                        },
                        4000),
          "2D-b2：当选 no-op 已真实提交/施加");

    const uint64_t u64BaselineTerm = pNode1->currentTerm();
    const auto optBaseline = pNode1->propose(strBaselineCmd);
    check(optBaseline.has_value(), "2D-b2：旧 leader 真实 ack 基线 cv1 put_object");
    if (!optBaseline.has_value()) return;
    const uint64_t u64BaselineIndex = optBaseline->first;
    check(pumpRaftUntil(*pNode1,
                        [&]() {
                            return pNode2->appliedIndex() >= u64BaselineIndex &&
                                   pNode3->appliedIndex() >= u64BaselineIndex;
                        },
                        8000),
          "2D-b2：基线命令在全部成员真实施加");
    for (auto &upHarness : cluster.m_harnesses) {
        const auto optObject = upHarness->Meta().getObject(strBaselineId);
        check(optObject.has_value() && optObject->m_eState == ObjectState::kCommitted,
              "2D-b2：基线对象在三根真实落盘");
        check(!upHarness->Meta().getObject(strNewId).has_value(),
              "2D-b2：新对象在分区前不存在");
        check(upHarness->CommittedCalls() == 0,
              "2D-b2：tip4 启动无激活 apply 回调");
    }

    // 双向切断旧 leader 与两个 survivor；voter 集合不变。旧 leader 之后不再 tick。
    // 先记录旧 election term，再以同一把门原子建立分区（并排空在途调用）。
    const uint64_t u64OldTermBeforePartition = pNode1->currentTerm();
    cluster.m_registry.PartitionOldLeader(0);
    check(pumpRaftUntil(*pNode2, [&]() { return pNode2->isLeader(); }, 12000),
          "2D-b2：survivor 经真实投票选出新 leader");
    const uint64_t u64NewTerm = pNode2->currentTerm();
    check(u64NewTerm > u64OldTermBeforePartition,
          "2D-b2：新 leader 为真实更高 term");
    const auto optNew = pNode2->propose(strNewCmd);
    check(optNew.has_value(), "2D-b2：survivor leader 真实 ack 新 cv1 put_object");
    if (!optNew.has_value()) return;
    const uint64_t u64NewIndex = optNew->first;
    check(u64NewIndex > u64BaselineIndex, "2D-b2：新条目索引严格大于基线");
    check(pumpRaftUntil(*pNode2,
                        [&]() {
                            return pNode2->appliedIndex() >= u64NewIndex &&
                                   pNode3->appliedIndex() >= u64NewIndex &&
                                   cluster.m_harnesses[1]
                                       ->Meta()
                                       .getObject(strNewId)
                                       .has_value() &&
                                   cluster.m_harnesses[2]
                                       ->Meta()
                                       .getObject(strNewId)
                                       .has_value();
                        },
                        10000),
          "2D-b2：新对象在两个 survivor 真实施加");
    check(pNode1->appliedIndex() >= u64BaselineIndex &&
              pNode1->commitIndex() < u64NewIndex &&
              pNode1->appliedIndex() < u64NewIndex,
          "2D-b2：旧 leader 仅达基线、未随新提交前进");
    check(!cluster.m_harnesses[0]->Meta().getObject(strNewId).has_value(),
          "2D-b2：旧 leader 无新对象效果");
    for (auto &upHarness : cluster.m_harnesses) {
        check(upHarness->CommittedCalls() == 0,
              "2D-b2：选举/分区/普通命令全程无激活 apply 回调");
    }

    // ---- 2D-b3：隔离旧 leader 的同 ID/同盘干净重建与真实日志追赶 ----
    // 旧 leader 仍双向隔离且未被 tick。先只在门内摘除它的目标指针（其它目标不变、
    // 链接继续断开），释放门后才 stop/join，再只读检查其持久化现场。
    // 期间只 tick 当前 leader，保持其 quorum 新鲜度；绝不 tick 旧节点。
    pNode2->tick();
    cluster.m_registry.UnpublishTarget(0);
    cluster.m_harnesses[0]->Shutdown();
    cluster.m_harnesses[0].reset();
    pNode2->tick();

    SealedReplayState oldSealed;
    uint64_t u64OldPersistedTerm = 0;
    check(captureSealedReplayState(configs[0], "node-1", &oldSealed),
          "2D-b3(node-1)：停机后只读密封短读");
    {
        RaftLog logOld(configs[0], "node-1");
        logOld.openReadOnly();
        u64OldPersistedTerm = logOld.currentTerm();
        const auto optOldBaselineEntry = logOld.entryAt(u64BaselineIndex);
        check(optOldBaselineEntry.has_value() &&
                  optOldBaselineEntry->m_strPayload == strBaselineCmd &&
                  optOldBaselineEntry->m_u64Term == u64BaselineTerm &&
                  !logOld.entryAt(u64NewIndex).has_value(),
              "2D-b3(node-1)：重启前仅含基线、无新条目");
        check(logOld.commitIndex() < u64NewIndex && logOld.lastApplied() < u64NewIndex,
              "2D-b3(node-1)：重启前持久化 commit/applied 落后新索引");
        logOld.close();
    }
    const uint64_t u64RecordedLocalCommit = oldSealed.m_u64Commit;
    const uint64_t u64RecordedLocalApplied = oldSealed.m_u64LastApplied;
    check(oldSealed.m_bSnapshotAbsent && oldSealed.m_bConfOk && oldSealed.m_bPairPresent &&
              oldSealed.m_bBinding && oldSealed.m_bEntry4 &&
              oldSealed.m_strPayload4 == strPayload &&
              oldSealed.m_u64Commit < u64NewIndex &&
              oldSealed.m_u64LastApplied < u64NewIndex &&
              oldSealed.m_u64LastIndex < u64NewIndex,
          "2D-b3(node-1)：重启前 pair/固定角色/无快照/落后边界");
    check(oldSealed.m_strProof == sealedBefore[0].m_strProof &&
              oldSealed.m_strWatermark == sealedBefore[0].m_strWatermark,
          "2D-b3(node-1)：重启前 proof/水位原始字节未变");
    check(readObjectReadOnly(configs[0], "node-1", strBaselineId).has_value() &&
              !readObjectReadOnly(configs[0], "node-1", strNewId).has_value(),
          "2D-b3(node-1)：重启前基线在盘、新对象不存在");

    pNode2->tick();
    // 同 config/ID/root、同一适配器重建；Attach 后先入库再由簇持有，早退也由簇收尾。
    auto upRestarted = std::make_unique<CommittedActivationApplyHarness>(configs[0]);
    upRestarted->Attach(cluster.m_registry.TransportFor(0));
    cluster.m_harnesses[0] = std::move(upRestarted);
    CommittedActivationApplyHarness &restarted = *cluster.m_harnesses[0];
    RaftNode *pOldRecreated = &restarted.Node();
    const uint64_t u64MetaWritesAtAttach = restarted.Meta().batchWriteCountForTest();
    restarted.Start();
    check(restarted.Node().role() == RaftRole::kFollower &&
              restarted.Node().currentTerm() == u64OldPersistedTerm &&
              restarted.Node().commitIndex() == u64RecordedLocalCommit &&
              restarted.Node().appliedIndex() == u64RecordedLocalApplied,
          "2D-b3(node-1)：同盘重建后 follower 且边界不前进");
    check(restarted.CommittedCalls() == 0 &&
              restarted.Meta().batchWriteCountForTest() == u64MetaWritesAtAttach,
          "2D-b3(node-1)：重建不重放未施加值/无意外 Meta 批次");
    check(fnZeroObjectCommitted(restarted.Meta().getObject(strBaselineId), strBaselineId) &&
              !restarted.Meta().getObject(strNewId).has_value(),
          "2D-b3(node-1)：重建后基线在盘、新对象仍不存在");

    pNode2->tick();
    // 发布精确的新指针并双向重连；只 tick 当前 leader，观察旧节点经真实 AppendEntries 追平。
    cluster.m_registry.RejoinOldLeader(0, pOldRecreated);
    check(pumpRaftUntil(*pNode2,
                        [&]() {
                            return pOldRecreated->currentTerm() >= u64NewTerm &&
                                   pOldRecreated->commitIndex() >= u64NewIndex &&
                                   pOldRecreated->appliedIndex() >= u64NewIndex &&
                                   restarted.Meta().getObject(strNewId).has_value();
                        },
                        12000),
          "2D-b3(node-1)：经真实 AppendEntries 追平新条目");
    check(pNode2->isLeader() && pNode2->currentTerm() == u64NewTerm &&
              pNode2->commitIndex() == u64NewIndex,
          "2D-b3：追赶期间 leader 任期和提交边界不变");
    check(pOldRecreated->role() == RaftRole::kFollower &&
              pOldRecreated->leaderId() == "node-2" &&
              pOldRecreated->currentTerm() == u64NewTerm &&
              pOldRecreated->commitIndex() >= u64NewIndex &&
              pOldRecreated->appliedIndex() >= u64NewIndex &&
              fnZeroObjectCommitted(restarted.Meta().getObject(strNewId), strNewId) &&
              fnZeroObjectCommitted(restarted.Meta().getObject(strBaselineId), strBaselineId) &&
              restarted.CommittedCalls() == 0,
          "2D-b3(node-1)：追随更高 term/边界/对象，全程无激活回调");

    cluster.QuiesceAndStop();
    // Stop/join 之后再看计数：覆盖 Stop 前可能尚未返回的迟到派发。
    check(cluster.m_registry.m_nSnapshotAttempts.load() == 0 &&
              cluster.m_registry.m_nChunkSnapshotAttempts.load() == 0,
          "2D-b2/b3：Stop 后两种 snapshot 方法仍零尝试");
    for (int nIndex = 0; nIndex < 3; ++nIndex) {
        const sp::Config &config = configs[static_cast<size_t>(nIndex)];
        const std::string &strNode = k2DVoters[static_cast<size_t>(nIndex)];
        SealedReplayState state;
        check(captureSealedReplayState(config, strNode, &state),
              "2D-b3(" + strNode + ")：独立只读密封短读");
        check(state.m_bPairPresent && state.m_bBinding && state.m_bSnapshotAbsent &&
                  state.m_bConfOk && state.m_bEntry4 &&
                  state.m_strPayload4 == strPayload && state.m_u64Term4 == 1 &&
                  state.m_u64LastIndex <= 64,
              "2D-b2/b3(" + strNode + ")：pair 绑定/无快照/固定 conf/<=64");
        check(state.m_strProof == sealedBefore[static_cast<size_t>(nIndex)].m_strProof &&
                  state.m_strWatermark ==
                      sealedBefore[static_cast<size_t>(nIndex)].m_strWatermark,
              "2D-b2/b3(" + strNode + ")：独立重开后 pair 原始字节不变");
        RaftLog logRead(config, strNode);
        logRead.openReadOnly();
        const auto optBaselineEntry = logRead.entryAt(u64BaselineIndex);
        check(optBaselineEntry.has_value() &&
                  optBaselineEntry->m_strPayload == strBaselineCmd &&
                  optBaselineEntry->m_u64Term == u64BaselineTerm &&
                  logRead.commitIndex() >= u64BaselineIndex &&
                  logRead.lastApplied() >= u64BaselineIndex,
              "2D-b2/b3(" + strNode + ")：基线 payload/term/提交/施加真实");
        const auto optNewEntry = logRead.entryAt(u64NewIndex);
        check(optNewEntry.has_value() && optNewEntry->m_strPayload == strNewCmd &&
                  optNewEntry->m_u64Term == u64NewTerm &&
                  logRead.commitIndex() == u64NewIndex &&
                  logRead.lastApplied() == u64NewIndex &&
                  logRead.lastIndex() == u64NewIndex,
              "2D-b3(" + strNode + ")：新条目 payload/term/提交/施加真实且无额外后缀");
        logRead.close();
        check(fnZeroObjectCommitted(readObjectReadOnly(config, strNode, strBaselineId),
                                    strBaselineId) &&
                  fnZeroObjectCommitted(readObjectReadOnly(config, strNode, strNewId),
                                        strNewId),
              "2D-b3(" + strNode + ")：基线/新对象精确落盘");
    }
}

// ---- P4 3A1：真实三库 + 回环 gRPC 探测许可 + 私有激活追加（仅 SP_HAVE_NODE_RPC）----
#ifdef SP_HAVE_NODE_RPC
namespace a1 {

namespace lp = sp::engine::lineage_probe_fixture;

constexpr const char *kClusterId = "cluster-3a1";
constexpr const char *kTipPayload = R"({"op":"noop"})";
constexpr uint64_t kPredecessorTip = 4;
constexpr uint64_t kPredecessorConfIndex = 2;

struct Listener {
    std::unique_ptr<grpc::Server> m_upServer;
    std::uint16_t m_u16Port = 0;
    ~Listener() {
        if (m_upServer != nullptr) {
            m_upServer->Shutdown();
            m_upServer.reset();
        }
    }
};

bool startListener(const lp::ProbeTlsPem &pemServer, grpc::Service *pService, Listener *pOut) {
    int nPort = 0;
    grpc::ServerBuilder builder;
    builder.SetMaxReceiveMessageSize(128 * 1024);
    builder.SetMaxSendMessageSize(128 * 1024);
    builder.AddListeningPort("127.0.0.1:0", lp::makeProbeFixtureServerCredentials(pemServer),
                             &nPort);
    builder.RegisterService(pService);
    std::unique_ptr<grpc::Server> upServer = builder.BuildAndStart();
    if (upServer == nullptr || nPort <= 0 || nPort > 65535) return false;
    pOut->m_upServer = std::move(upServer);
    pOut->m_u16Port = static_cast<std::uint16_t>(nPort);
    return true;
}

lp::ProbeTlsPem toTlsPem(const lp::ProbeTestCa &ca, const lp::ProbeTestPemPair &pair) {
    lp::ProbeTlsPem pem;
    pem.m_strRootCa = ca.rootPem();
    pem.m_strCertChain = pair.m_strCert;
    pem.m_strPrivateKey = pair.m_strKey;
    return pem;
}

std::chrono::steady_clock::time_point mintDeadline() {
    return std::chrono::steady_clock::now() + std::chrono::milliseconds(3000);
}

// 预置：conf@2 已提交、稳定三投票；tip 4 均为 term1 普通条目，无任何 cv13。
bool seedRoot(const sp::Config &config) {
    using namespace sp::engine;
    RaftLog log(config, config.m_strNodeId);
    log.open();
    bool bOk = log.seedConfState(k2DVoters);
    bOk = bOk && log.append({{1, 1, kTipPayload},
                             {1, 2, cvActivationConfPayload(kPredecessorConfIndex, k2DVoters)},
                             {1, 3, kTipPayload},
                             {1, kPredecessorTip, kTipPayload}},
                            kPredecessorTip);
    RaftConfState conf;
    conf.m_bSeeded = true;
    conf.m_u64ConfIndex = kPredecessorConfIndex;
    conf.m_u64CommittedIndex = kPredecessorConfIndex;
    conf.m_vVoters = k2DVoters;
    bOk = bOk && log.saveConfState(conf);
    bOk = bOk && log.setLastApplied(kPredecessorTip);
    log.setCurrentTerm(1);
    bOk = bOk && log.currentTerm() == 1;
    log.close();
    if (!bOk) return false;
    MetaState meta(config, config.m_strNodeId);
    meta.open();  // 建空 Meta；随后只读检查 legacy（无 proof/水位）。
    meta.close();
    return true;
}

bool legacyPairAbsent(const sp::Config &config, const std::string &strNode) {
    using namespace sp::engine;
    MetaState meta(config, strNode);
    meta.openReadOnly();
    const MetaState::ActivationPairRead read = meta.readActivationPairEvidence();
    meta.close();
    return read.m_proof.m_eState == MetaState::ActivationKeyReadState::kAbsent &&
           read.m_watermark.m_eState == MetaState::ActivationKeyReadState::kAbsent;
}

}  // namespace a1

void testLineageActivationProbeIntegration3A1(const fs::path &pathRoot) {
    using namespace sp::engine;
    const std::string strPayloadRequestId = "req-3a1-positive";
    lineage_cv13::ActivationPayload payload;
    payload.m_strRequestId = strPayloadRequestId;
    payload.m_u64ConfIndex = a1::kPredecessorConfIndex;
    payload.m_vVoters = k2DVoters;
    payload.m_vLearners.clear();
    const std::string strCanonical =
        lineage_cv13::encodeActivationPayload(payload).value_or(std::string());
    check(!strCanonical.empty(), "3A1：规范激活命令构造");
    if (strCanonical.empty()) return;

    std::array<sp::Config, 3> configs;
    std::array<SealedReplayState, 3> legacyBefore;
    for (int nIndex = 0; nIndex < 3; ++nIndex) {
        const std::string &strNode = k2DVoters[static_cast<size_t>(nIndex)];
        const fs::path pathNode = pathRoot / ("p4-3a1-" + strNode);
        fs::remove_all(pathNode);
        fs::create_directories(pathNode);
        configs[static_cast<size_t>(nIndex)] = makeRetainedStartupConfig(pathNode);
        configs[static_cast<size_t>(nIndex)].m_strNodeId = strNode;
        configs[static_cast<size_t>(nIndex)].m_vClusterNodes = k2DVoters;
        configs[static_cast<size_t>(nIndex)].m_vNodeEndpoints.clear();
        configs[static_cast<size_t>(nIndex)].m_u64SnapshotThreshold = 0;
        check(a1::seedRoot(configs[static_cast<size_t>(nIndex)]),
              "3A1(" + strNode + ")：预置 conf@2 稳定前任/tip4/无 cv13");
        check(captureSealedReplayState(configs[static_cast<size_t>(nIndex)], strNode,
                                       &legacyBefore[static_cast<size_t>(nIndex)]),
              "3A1(" + strNode + ")：启动前只读密封短读");
        const SealedReplayState &state = legacyBefore[static_cast<size_t>(nIndex)];
        check(state.m_bSnapshotAbsent && state.m_bConfOk && !state.m_bPairPresent &&
                  state.m_u64Commit == a1::kPredecessorTip &&
                  state.m_u64LastApplied == a1::kPredecessorTip &&
                  state.m_u64LastIndex == a1::kPredecessorTip && state.m_bEntry4 &&
                  state.m_strPayload4 == a1::kTipPayload && state.m_u64Term4 == 1,
              "3A1(" + strNode + ")：legacy tip/conf/term 精确");
        check(a1::legacyPairAbsent(configs[static_cast<size_t>(nIndex)], strNode),
               "3A1(" + strNode + ")：实际空 Meta 无 proof 或水位键");
    }

    B2ReplayCluster cluster;
    check(cluster.Build(configs, /*bBindActivationProbeMeta=*/true),
          "3A1：构造三节点真实 in-process transport + 激活探测 Meta 绑定");
    cluster.StartAll();
    RaftNode *pLeader = &cluster.m_harnesses[0]->Node();
    cluster.PublishAllTargets();
    CommittedActivationApplyHarness *pLeaderHarness = cluster.m_harnesses[0].get();

    check(pumpRaftUntil(*pLeader, [&]() { return pLeader->isLeader(); }, 12000),
          "3A1：只 tick 首候选完成真实选举");
    const uint64_t u64NoopIndex = pLeaderHarness->LiveLogLastIndexForTest();
    check(u64NoopIndex >= a1::kPredecessorTip + 1, "3A1：当选已追加本任期 no-op");
    check(pumpRaftUntil(*pLeader,
                        [&]() {
                            if (pLeader->commitIndex() < u64NoopIndex) return false;
                            for (auto &upHarness : cluster.m_harnesses) {
                                if (upHarness->Node().appliedIndex() < u64NoopIndex) return false;
                            }
                            return true;
                        },
                        10000),
          "3A1：no-op 在全部根真实提交/施加");
    for (auto &upHarness : cluster.m_harnesses) {
        const Cv13PairSnapshotForTest pair = readCv13PairForTest(upHarness->Meta());
        const RaftConfState conf = upHarness->Node().committedConf();
        check(!pair.m_bProof && !pair.m_bWatermarkKey,
              "3A1：选后各根仍无 proof/水位（未预置 cv13）");
        check(conf.m_bSeeded && conf.m_u64ConfIndex == a1::kPredecessorConfIndex &&
                  conf.m_u64CommittedIndex == a1::kPredecessorConfIndex &&
                  same2DRoles(conf.m_vVoters, k2DVoters) && conf.m_vLearners.empty(),
              "3A1：选后各根已提交角色仍为固定三投票");
        check(upHarness->CommittedCalls() == 0, "3A1：选后无激活 apply 回调");
    }

    uint64_t u64ActivationIndex = 0;
    uint64_t u64ActivationTerm = 0;
    {
        std::unique_ptr<lineage_probe_fixture::ProbeTestCa> upCa =
            std::make_unique<lineage_probe_fixture::ProbeTestCa>();
        lineage_probe_fixture::ProbeTestCa &ca = *upCa;
        const auto srv1 = ca.issueLeaf("node-1", "DNS:node-1,IP:127.0.0.1");
        const auto srv2 = ca.issueLeaf("node-2", "DNS:node-2,IP:127.0.0.1");
        const auto srv3 = ca.issueLeaf("node-3", "DNS:node-3,IP:127.0.0.1");
        const auto srvWrong = ca.issueLeaf("node-3", "DNS:node-3,IP:127.0.0.1");
        // leader 的 caller 凭据与任何服务端叶都不是同一张证书。
        const auto cliLeader = ca.issueLeaf("node-1", "DNS:node-1,IP:127.0.0.1");

        lineage_probe_fixture::ProbeFixtureService service1(a1::kClusterId, "node-1");
        lineage_probe_fixture::ProbeFixtureService service2(a1::kClusterId, "node-2");
        lineage_probe_fixture::ProbeFixtureService service3(a1::kClusterId, "node-3");
        lineage_probe_fixture::ProbeFixtureService serviceWrong(a1::kClusterId, "node-3",
                                                               /*bWrongEchoForTest=*/true);
        // 探测只证明对端持同一 CA 的叶证书并回显质询；不声称其检查 Raft 盘/incarnation/
        // retirement。根库的 legacy/激活状态由本地只读读取独立核对。
        a1::Listener listener1;
        a1::Listener listener2;
        a1::Listener listener3;
        a1::Listener listenerWrong;
        const bool bServers =
            a1::startListener(a1::toTlsPem(ca, srv1), &service1, &listener1) &&
            a1::startListener(a1::toTlsPem(ca, srv2), &service2, &listener2) &&
            a1::startListener(a1::toTlsPem(ca, srv3), &service3, &listener3) &&
            a1::startListener(a1::toTlsPem(ca, srvWrong), &serviceWrong, &listenerWrong);
        check(bServers, "3A1：三个真实回环探测监听启动");
        if (!bServers) return;

        const std::vector<lineage_probe_fixture::ProbeAppendMemberEndpoint> vMembers = {
            {"node-1", listener1.m_u16Port},
            {"node-2", listener2.m_u16Port},
            {"node-3", listener3.m_u16Port},
        };
        const lineage_probe_fixture::ProbeTlsPem pemCaller = a1::toTlsPem(ca, cliLeader);
        lineage_probe_fixture::ProbeAppendPermitIssuer issuer(
            pLeader, a1::kClusterId, "node-1", pemCaller, vMembers);

        // ---- 红灯：不完整名册 / 缺失端点 / 错误回显，均不得签发许可 ----
        const uint64_t u64TailBeforeRed = pLeaderHarness->LiveLogLastIndexForTest();
        const uint64_t u64CommitBeforeRed = pLeader->commitIndex();
        const int64_t i64BatchesBeforeRed = p2CounterValue("sp_raft_propose_append_batches_total");
        const int64_t i64EntriesBeforeRed =
            p2CounterValue("sp_raft_propose_appended_entries_total");

        std::vector<lineage_probe_fixture::ProbeAppendMemberEndpoint> vPartial = {
            vMembers[0], vMembers[1]};
        lineage_probe_fixture::ProbeAppendPermitIssuer partialIssuer(
            pLeader, a1::kClusterId, "node-1", pemCaller, vPartial);
        check(partialIssuer.mint(strCanonical, a1::mintDeadline()) == nullptr,
              "3A1 红灯：名册不完整 -> 不签发");

        std::vector<lineage_probe_fixture::ProbeAppendMemberEndpoint> vMissing = vMembers;
        vMissing[2].m_u16Port = 0;
        lineage_probe_fixture::ProbeAppendPermitIssuer missingIssuer(
            pLeader, a1::kClusterId, "node-1", pemCaller, vMissing);
        check(missingIssuer.mint(strCanonical, a1::mintDeadline()) == nullptr,
              "3A1 红灯：端点缺失 -> 不签发");

        std::vector<lineage_probe_fixture::ProbeAppendMemberEndpoint> vWrongEcho = vMembers;
        vWrongEcho[2].m_u16Port = listenerWrong.m_u16Port;
        lineage_probe_fixture::ProbeAppendPermitIssuer wrongEchoIssuer(
            pLeader, a1::kClusterId, "node-1", pemCaller, vWrongEcho);
        const std::size_t nWrongBefore = serviceWrong.requestCount();
        check(wrongEchoIssuer.mint(strCanonical, a1::mintDeadline()) == nullptr,
              "3A1 红灯：错误回显 -> 不签发");
        check(serviceWrong.requestCount() == nWrongBefore + 1,
              "3A1 红灯：错误回显服务确实被真实探测一次");

        // ---- 红灯：有效许可但载荷配置错误；旧 cv1 路径的规范激活字节；P3 raw 激活 ----
        lineage_cv13::ActivationPayload wrongPayload;
        wrongPayload.m_strRequestId = "req-3a1-wrong-config";
        wrongPayload.m_u64ConfIndex = 1;
        wrongPayload.m_vVoters = {"node-1", "node-2"};
        const std::string strWrongConfig =
            lineage_cv13::encodeActivationPayload(wrongPayload).value_or(std::string());
        check(!strWrongConfig.empty(), "3A1：错误配置载荷构造");

        auto upWrongConfig = issuer.mint(strWrongConfig, a1::mintDeadline());
        check(upWrongConfig != nullptr, "3A1 红灯：错误配置也拿到一张真实许可");
        if (upWrongConfig != nullptr) {
            const auto optWrong = pLeaderHarness->ProposeActivationWithLineageProbeForTest(
                std::move(upWrongConfig));
            check(!optWrong.has_value(), "3A1 红灯：错误配置许可在追加前被拒绝");
        }
        auto upRaw = issuer.mint(strCanonical, a1::mintDeadline());
        check(upRaw != nullptr, "3A1 红灯：规范激活字节拿到真实许可");
        if (upRaw != nullptr) {
            const auto optRawOld = pLeader->proposeWithLineageProbeForTest(std::move(upRaw));
            check(!optRawOld.has_value(), "3A1 红灯：旧 cv1 探测入口仍拒绝规范激活字节");
        }
        const auto optRawP3 = pLeader->propose(strCanonical);
        check(!optRawP3.has_value(), "3A1 红灯：P3 普通路径的 raw 激活被阻止");
        // 私有夹具模式的新同守卫：转义激活 op 且缺 cv（绕过字面量/版本提示），以及
        // 无激活字面量的超预算 cv13 普通命令，都必须仍不追加。
        const std::string strEscapedActivationOp =
            R"({"op":"lineage_activate_write_v\u0032"})";
        check(!pLeader->propose(strEscapedActivationOp).has_value(),
              "3A1 红灯：同守卫拒绝转义激活 op/缺 cv 的不可分类命令");
        const sp::Json jsOversizeCv13 = {
            {"op", "noop"},
            {"cv", 13ULL},
            {"padding", std::string(static_cast<std::size_t>(100 * 1024), 'x')},
        };
        const std::string strOversizeCv13 = sp::dumpJson(jsOversizeCv13);
        check(strOversizeCv13.find("lineage_activate_write_v2") == std::string::npos,
              "3A1 红灯：超预算命令不含激活字面量（构造前置）");
        check(!pLeader->propose(strOversizeCv13).has_value(),
              "3A1 红灯：同守卫拒绝无激活字面量的超预算 cv13 普通命令");
        check(pLeaderHarness->LiveLogLastIndexForTest() == u64TailBeforeRed &&
                  pLeader->commitIndex() == u64CommitBeforeRed &&
                  p2CounterValue("sp_raft_propose_append_batches_total") ==
                      i64BatchesBeforeRed &&
                  p2CounterValue("sp_raft_propose_appended_entries_total") ==
                      i64EntriesBeforeRed,
              "3A1 红灯：所有拒绝均未追加/未推进 commit/未增 append 指标");

        // ---- 红灯（同锁截止复核）：完整名册真实许可，等待共享 deadline 到期后再调用 ----
        // 夹具无 ticker，故等待期绝不驱动 tick：只按既有 3s 共享截止做有界本地等待，
        // 避免孤立等待窗口触发 check-quorum 让位。到期后先用真实 readIndex 通过现有
        // AppendEntries 刷新 quorum，再提交过期许可；没有伪时钟、伪应答或控制面改写。
        const auto tpExpiringDeadline = a1::mintDeadline();
        auto upExpiring = issuer.mint(strCanonical, tpExpiringDeadline);
        check(upExpiring != nullptr, "3A1 红灯：截止前完整名册许可真实签发");
        const uint64_t u64TailBeforeExpiry = pLeaderHarness->LiveLogLastIndexForTest();
        const uint64_t u64CommitBeforeExpiry = pLeader->commitIndex();
        const uint64_t u64AppliedBeforeExpiry = pLeader->appliedIndex();
        const int64_t i64BatchesBeforeExpiry =
            p2CounterValue("sp_raft_propose_append_batches_total");
        const int64_t i64EntriesBeforeExpiry =
            p2CounterValue("sp_raft_propose_appended_entries_total");
        const uint64_t u64TermBeforeExpiry = pLeader->currentTerm();
        const RaftConfState confBeforeExpiry = pLeader->committedConf();
        const RaftNode::LineageAppendContext ctxBeforeExpiry =
            pLeader->lineageAppendContext();
        std::this_thread::sleep_until(tpExpiringDeadline);
        check(std::chrono::steady_clock::now() >= tpExpiringDeadline,
              "3A1 红灯：许可共享截止确已到期");
        uint64_t u64ReadBoundary = 0;
        check(pLeader->readIndex(&u64ReadBoundary),
              "3A1 红灯：readIndex 经真实 AppendEntries 刷新 quorum");
        check(u64ReadBoundary == u64CommitBeforeExpiry,
              "3A1 红灯：readIndex 边界等于截止前 commit");
        const RaftConfState confAtExpiry = pLeader->committedConf();
        const RaftNode::LineageAppendContext ctxAtExpiry = pLeader->lineageAppendContext();
        check(pLeader->currentTerm() == u64TermBeforeExpiry &&
                  pLeaderHarness->LiveLogLastIndexForTest() == u64TailBeforeExpiry &&
                  pLeader->commitIndex() == u64CommitBeforeExpiry &&
                  pLeader->appliedIndex() == u64AppliedBeforeExpiry &&
                  pLeader->commitIndex() >= u64NoopIndex &&
                  pLeader->appliedIndex() >= u64NoopIndex &&
                  pLeader->proposeWaitingForTest() == 0 &&
                  p2CounterValue("sp_raft_propose_append_batches_total") ==
                      i64BatchesBeforeExpiry &&
                  p2CounterValue("sp_raft_propose_appended_entries_total") ==
                      i64EntriesBeforeExpiry &&
                  ctxAtExpiry.m_bIsLeader &&
                  ctxAtExpiry.m_u64Term == ctxBeforeExpiry.m_u64Term &&
                  ctxAtExpiry.m_u64LeaderEpoch == ctxBeforeExpiry.m_u64LeaderEpoch &&
                  ctxAtExpiry.m_u64ConfPendingIndex == 0 &&
                  !ctxAtExpiry.m_bSnapshotInstallPending &&
                  confAtExpiry.m_bSeeded == confBeforeExpiry.m_bSeeded &&
                  confAtExpiry.m_u64ConfIndex == confBeforeExpiry.m_u64ConfIndex &&
                  confAtExpiry.m_u64CommittedIndex ==
                      confBeforeExpiry.m_u64CommittedIndex &&
                  confAtExpiry.m_u64ConfIndex == a1::kPredecessorConfIndex &&
                  confAtExpiry.m_u64CommittedIndex == a1::kPredecessorConfIndex &&
                  same2DRoles(confAtExpiry.m_vVoters, confBeforeExpiry.m_vVoters) &&
                  same2DRoles(confAtExpiry.m_vLearners, confBeforeExpiry.m_vLearners) &&
                  same2DRoles(confAtExpiry.m_vVoters, k2DVoters) &&
                  confAtExpiry.m_vLearners.empty(),
              "3A1 红灯：截止等待/readIndex 后 leader term/epoch/conf/尾/commit 稳定且无待提交");
        if (upExpiring != nullptr) {
            const auto optExpired = pLeaderHarness->ProposeActivationWithLineageProbeForTest(
                std::move(upExpiring));
            check(!optExpired.has_value(), "3A1 红灯：同锁截止复核拒绝过期许可");
        }
        check(pLeaderHarness->LiveLogLastIndexForTest() == u64TailBeforeExpiry &&
                  pLeader->commitIndex() == u64CommitBeforeExpiry &&
                  p2CounterValue("sp_raft_propose_append_batches_total") ==
                      i64BatchesBeforeExpiry &&
                  p2CounterValue("sp_raft_propose_appended_entries_total") ==
                      i64EntriesBeforeExpiry,
              "3A1 红灯：过期许可不追加/不推进 commit/不增 append 指标");

        // ---- 绿灯：真实签发器逐成员探测（恰三肯定），再经私有入口追加规范激活一次 ----
        const auto tpPositiveDeadline = a1::mintDeadline();
        const std::size_t n1Before = service1.requestCount();
        const std::size_t n2Before = service2.requestCount();
        const std::size_t n3Before = service3.requestCount();
        auto upPositive = issuer.mint(strCanonical, tpPositiveDeadline);
        check(upPositive != nullptr, "3A1 绿灯：三个成员全部肯定后签发许可");
        check(service1.requestCount() == n1Before + 1 &&
                  service2.requestCount() == n2Before + 1 &&
                  service3.requestCount() == n3Before + 1,
              "3A1 绿灯：三个探测服务各恰被真实调用一次");
        check(std::chrono::steady_clock::now() < tpPositiveDeadline,
              "3A1 绿灯：共享 steady 预算未耗尽");
        if (upPositive == nullptr) return;

        const uint64_t u64TailBefore = pLeaderHarness->LiveLogLastIndexForTest();
        const uint64_t u64CommitBefore = pLeader->commitIndex();
        const int64_t i64BatchesBefore = p2CounterValue("sp_raft_propose_append_batches_total");
        const int64_t i64EntriesBefore =
            p2CounterValue("sp_raft_propose_appended_entries_total");
        const uint64_t u64LeaderTermBefore = pLeader->currentTerm();
        check(pLeader->proposeWaitingForTest() == 0, "3A1：追加前无其它待提交提案");

        const auto optPositive =
            pLeaderHarness->ProposeActivationWithLineageProbeForTest(std::move(upPositive));
        check(optPositive.has_value(), "3A1 绿灯：私有激活追加返回索引/结果");
        if (!optPositive.has_value()) return;
        u64ActivationIndex = optPositive->first;
        u64ActivationTerm = pLeader->currentTerm();
        check(u64ActivationTerm == u64LeaderTermBefore, "3A1：追加未改变当前任期");
        check(optPositive->second == "{}", "3A1：激活 apply 返回规范成功信封");
        check(u64ActivationIndex == u64TailBefore + 1,
              "3A1：激活条目索引严格等于旧尾+1");
        check(pLeaderHarness->LiveLogLastIndexForTest() == u64TailBefore + 1,
              "3A1：私有模式恰追加一个条目");
        check(pLeader->commitIndex() >= u64ActivationIndex,
              "3A1：leader 已提交激活条目");
        check(p2CounterValue("sp_raft_propose_append_batches_total") == i64BatchesBefore + 1 &&
                  p2CounterValue("sp_raft_propose_appended_entries_total") ==
                      i64EntriesBefore + 1,
              "3A1：追加指标恰增 1 批/1 条目");
        check(pLeader->commitIndex() > u64CommitBefore,
              "3A1：commit 边界已推进");
        check(pLeader->proposeWaitingForTest() == 0, "3A1：追加后无其它待提交提案");

        check(pumpRaftUntil(*pLeader,
                            [&]() {
                                for (auto &upHarness : cluster.m_harnesses) {
                                    if (upHarness->Node().appliedIndex() < u64ActivationIndex) {
                                        return false;
                                    }
                                    if (!readCv13PairForTest(upHarness->Meta()).m_bProof) {
                                        return false;
                                    }
                                }
                                return true;
                            },
                            15000),
              "3A1：激活条目在全部根真实复制并施加");
        check(pLeaderHarness->LiveLogLastIndexForTest() == u64ActivationIndex,
              "3A1：施加期间无后续提案");

        for (auto &upHarness : cluster.m_harnesses) {
            const Cv13PairSnapshotForTest pair = readCv13PairForTest(upHarness->Meta());
            const RaftConfState conf = upHarness->Node().committedConf();
            check(pair.m_bProof && pair.m_bWatermarkKey && pair.m_u64Watermark == 13 &&
                      pair.m_u64EntryIndex == u64ActivationIndex &&
                      pair.m_u64EntryTerm == u64ActivationTerm,
                  "3A1：各根 pair 指向本条历史激活且水位 13");
            check(upHarness->Node().appliedIndex() >= u64ActivationIndex &&
                      upHarness->CommittedCalls() == 1,
                  "3A1：各根真实 checked apply 恰一次激活回调");
            check(conf.m_bSeeded && conf.m_u64ConfIndex == a1::kPredecessorConfIndex &&
                      conf.m_u64CommittedIndex == a1::kPredecessorConfIndex &&
                      same2DRoles(conf.m_vVoters, k2DVoters) && conf.m_vLearners.empty(),
                  "3A1：激活后已提交角色未变");
        }

        // ---- 成功后第二次同字节许可：探测仍全肯定，但不得再追加/推进/重写 ----
        // 只断言效果；拒绝可能来自 latch 或 raw pair，不在本用例区分机制。
        const std::size_t n1Second = service1.requestCount();
        const std::size_t n2Second = service2.requestCount();
        const std::size_t n3Second = service3.requestCount();
        auto upSecond = issuer.mint(strCanonical, a1::mintDeadline());
        check(upSecond != nullptr, "3A1：成功后第二次同字节许可仍可真实签发");
        check(service1.requestCount() == n1Second + 1 &&
                  service2.requestCount() == n2Second + 1 &&
                  service3.requestCount() == n3Second + 1,
              "3A1：第二次仍由三个成员各恰一次肯定探测");
        const uint64_t u64TailBeforeSecond = pLeaderHarness->LiveLogLastIndexForTest();
        const uint64_t u64CommitBeforeSecond = pLeader->commitIndex();
        const int64_t i64BatchesBeforeSecond =
            p2CounterValue("sp_raft_propose_append_batches_total");
        const int64_t i64EntriesBeforeSecond =
            p2CounterValue("sp_raft_propose_appended_entries_total");
        std::array<uint64_t, 3> appliedBeforeSecond{};
        std::array<int, 3> callsBeforeSecond{};
        std::array<std::string, 3> proofBeforeSecond{};
        std::array<std::string, 3> watermarkBeforeSecond{};
        for (int nIndex = 0; nIndex < 3; ++nIndex) {
            CommittedActivationApplyHarness *pHarness =
                cluster.m_harnesses[static_cast<size_t>(nIndex)].get();
            appliedBeforeSecond[static_cast<size_t>(nIndex)] =
                pHarness->Node().appliedIndex();
            callsBeforeSecond[static_cast<size_t>(nIndex)] = pHarness->CommittedCalls();
            const MetaState::ActivationPairRead read =
                pHarness->Meta().readActivationPairEvidence();
            proofBeforeSecond[static_cast<size_t>(nIndex)] = read.m_proof.m_strBytes;
            watermarkBeforeSecond[static_cast<size_t>(nIndex)] =
                read.m_watermark.m_strBytes;
        }
        if (upSecond != nullptr) {
            const auto optSecond = pLeaderHarness->ProposeActivationWithLineageProbeForTest(
                std::move(upSecond));
            (void)optSecond;  // 不按返回形状或 latch/raw-pair 机制归因。
        }
        check(pLeaderHarness->LiveLogLastIndexForTest() == u64TailBeforeSecond &&
                  pLeader->commitIndex() == u64CommitBeforeSecond &&
                  p2CounterValue("sp_raft_propose_append_batches_total") ==
                      i64BatchesBeforeSecond &&
                  p2CounterValue("sp_raft_propose_appended_entries_total") ==
                      i64EntriesBeforeSecond,
              "3A1：第二次请求不追加/不推进 commit/不增 append 指标");
        for (int nIndex = 0; nIndex < 3; ++nIndex) {
            CommittedActivationApplyHarness *pHarness =
                cluster.m_harnesses[static_cast<size_t>(nIndex)].get();
            check(pHarness->Node().appliedIndex() ==
                          appliedBeforeSecond[static_cast<size_t>(nIndex)] &&
                      pHarness->CommittedCalls() ==
                          callsBeforeSecond[static_cast<size_t>(nIndex)],
                  "3A1：第二次请求不重新施加/不增激活回调");
            const MetaState::ActivationPairRead read =
                pHarness->Meta().readActivationPairEvidence();
            check(read.m_proof.m_strBytes ==
                          proofBeforeSecond[static_cast<size_t>(nIndex)] &&
                      read.m_watermark.m_strBytes ==
                          watermarkBeforeSecond[static_cast<size_t>(nIndex)],
                  "3A1：第二次请求不重写 pair（latch 或 raw pair，不归因）");
        }
    }

    cluster.QuiesceAndStop();
    check(cluster.m_registry.m_nSnapshotAttempts.load() == 0 &&
              cluster.m_registry.m_nChunkSnapshotAttempts.load() == 0,
          "3A1：Stop 后两种 snapshot 方法零尝试");

    const sp::Json jsActivation = sp::parseJsonStrict(strCanonical, "activation payload");
    const std::string strExpectedProof = sp::canonicalJson(
        sp::Json{{"version", 1ULL},
                 {"entry_index", u64ActivationIndex},
                 {"entry_term", u64ActivationTerm},
                 {"payload", jsActivation}});
    const std::string strExpectedWatermark = sp::dumpJson({{"max_command_version", 13}});

    for (int nIndex = 0; nIndex < 3; ++nIndex) {
        const sp::Config &config = configs[static_cast<size_t>(nIndex)];
        const std::string &strNode = k2DVoters[static_cast<size_t>(nIndex)];
        RaftLog logRead(config, strNode);
        logRead.openReadOnly();
        const RaftConfState confRead = logRead.confState();
        check(confRead.m_bSeeded && confRead.m_u64ConfIndex == a1::kPredecessorConfIndex &&
                  confRead.m_u64CommittedIndex == a1::kPredecessorConfIndex &&
                  same2DRoles(confRead.m_vVoters, k2DVoters) &&
                  confRead.m_vLearners.empty(),
              "3A1(" + strNode + ")：停机后固定已提交角色");
        check(logRead.hasNoSnapshotEvidenceForRetainedStartup(),
              "3A1(" + strNode + ")：停机后无快照证据");
        check(logRead.lastIndex() <= 64, "3A1(" + strNode + ")：最终索引 <=64");
        check(logRead.commitIndex() == u64ActivationIndex &&
                  logRead.lastApplied() == u64ActivationIndex &&
                  logRead.lastIndex() == u64ActivationIndex,
              "3A1(" + strNode + ")：最终 commit==applied==lastIndex==激活条目");
        const auto optEntry = logRead.entryAt(u64ActivationIndex);
        check(optEntry.has_value() && optEntry->m_strPayload == strCanonical &&
                  optEntry->m_u64Term == u64ActivationTerm,
              "3A1(" + strNode + ")：激活条目 payload/term 精确");
        check(logRead.commitIndex() >= u64ActivationIndex &&
                  logRead.lastApplied() >= u64ActivationIndex,
              "3A1(" + strNode + ")：激活条目已提交且已施加");
        const auto optEvidence = logRead.historicalApplyEvidence(u64ActivationIndex);
        check(optEvidence.has_value() &&
                  optEvidence->m_entry.m_strPayload == strCanonical &&
                  optEvidence->m_entry.m_u64Term == u64ActivationTerm &&
                  optEvidence->m_context.m_predecessorConf.m_bSeeded &&
                  optEvidence->m_context.m_predecessorConf.m_u64ConfIndex ==
                      a1::kPredecessorConfIndex &&
                  optEvidence->m_context.m_predecessorConf.m_u64CommittedIndex ==
                      a1::kPredecessorConfIndex &&
                  optEvidence->m_context.m_predecessorConf.m_u64ConfIndex <
                      u64ActivationIndex,
              "3A1(" + strNode + ")：历史证据绑定 conf@2 前任");
        logRead.close();

        MetaState metaRead(config, strNode);
        metaRead.openReadOnly();
        const MetaState::ActivationPairRead pairRead = metaRead.readActivationPairEvidence();
        metaRead.close();
        check(pairRead.m_proof.m_eState == MetaState::ActivationKeyReadState::kPresent &&
                  pairRead.m_watermark.m_eState == MetaState::ActivationKeyReadState::kPresent,
              "3A1(" + strNode + ")：停机后 proof/水位两键均存在");
        check(pairRead.m_proof.m_strBytes == strExpectedProof &&
                  pairRead.m_watermark.m_strBytes == strExpectedWatermark,
              "3A1(" + strNode + ")：proof/水位精确字节（含本条 entry/term）");
        if (optEvidence.has_value()) {
            check(lineage_activation_binding::verify(
                      lineage_activation_pair::RawKey{
                          lineage_activation_pair::KeyReadState::kPresent,
                          pairRead.m_proof.m_strBytes},
                      lineage_activation_pair::RawKey{
                          lineage_activation_pair::KeyReadState::kPresent,
                          pairRead.m_watermark.m_strBytes},
                      &optEvidence->m_entry, &optEvidence->m_context) ==
                      lineage_activation_binding::BindingVerdict::kMatchesRetainedEntry,
                  "3A1(" + strNode + ")：自有历史 proof 与保留条目逐项绑定");
        } else {
            check(false, "3A1(" + strNode + ")：历史证据不可用，无法验证绑定");
        }
    }

    // ---- P4 3A2：同一批已认证三根上的普通日志/对象故障转移与重连追赶 ----
    // 不重播种、不改 proof/commit；旧 registry 已永久 quiesced，新簇重新打开同一批根。
    const std::string strA2BaselineId = "3a2-baseline-object";
    const std::string strA2NewId = "3a2-new-object";
    const auto fnA2ObjectCmd = [](const std::string &strObjectId) {
        ObjectRecord record;
        record.m_strObjectId = strObjectId;
        record.m_strTenant = "project-3a2";
        record.m_u64Size = 0;
        record.m_u32ChunkCount = 0;
        record.m_u64Version = 1;
        record.m_strSha256 = sp::sha256Hex(std::string_view{});
        record.i64CreatedAtMs = 1;
        return cmd::encodePutObject(record);
    };
    const std::string strA2BaselineCmd = fnA2ObjectCmd(strA2BaselineId);
    const std::string strA2NewCmd = fnA2ObjectCmd(strA2NewId);
    check(!strA2BaselineCmd.empty() && !strA2NewCmd.empty(), "3A2：零块对象命令构造");

    B2ReplayCluster clusterA2;
    check(clusterA2.Build(configs, /*bBindActivationProbeMeta=*/false),
          "3A2：激活提案选择器 OFF、checked apply 组合仍保留");
    std::array<uint64_t, 3> metaWritesAtAttach{};
    for (int nIndex = 0; nIndex < 3; ++nIndex) {
        metaWritesAtAttach[static_cast<size_t>(nIndex)] =
            clusterA2.m_harnesses[static_cast<size_t>(nIndex)]->Meta().batchWriteCountForTest();
    }
    clusterA2.StartAll();

    auto fnA2AllAppliedAtLeast = [&](uint64_t u64Index) {
        for (auto &upHarness : clusterA2.m_harnesses) {
            if (upHarness->Node().appliedIndex() < u64Index) return false;
        }
        return true;
    };
    auto fnA2AllHaveCommittedObject = [&](const std::string &strObjectId) {
        for (auto &upHarness : clusterA2.m_harnesses) {
            const auto optObject = upHarness->Meta().getObject(strObjectId);
            if (!optObject.has_value() || optObject->m_eState != ObjectState::kCommitted ||
                optObject->m_strObjectId != strObjectId) {
                return false;
            }
        }
        return true;
    };

    // 首 tick 之前：真实 start() 只恢复已激活边界，不重放激活、不写 Meta。
    for (int nIndex = 0; nIndex < 3; ++nIndex) {
        const std::string &strNode = k2DVoters[static_cast<size_t>(nIndex)];
        CommittedActivationApplyHarness *pHarness =
            clusterA2.m_harnesses[static_cast<size_t>(nIndex)].get();
        check(pHarness->Node().role() == RaftRole::kFollower &&
                  pHarness->Node().currentTerm() == u64ActivationTerm &&
                  pHarness->Node().commitIndex() == u64ActivationIndex &&
                  pHarness->Node().appliedIndex() == u64ActivationIndex &&
                  pHarness->LiveLogLastIndexForTest() == u64ActivationIndex,
              "3A2(" + strNode + ")：重启即 follower/保留激活边界");
        check(pHarness->CommittedCalls() == 0 &&
                  pHarness->Meta().batchWriteCountForTest() ==
                      metaWritesAtAttach[static_cast<size_t>(nIndex)],
              "3A2(" + strNode + ")：重启无激活回调/无 Meta apply 批增加");
        const MetaState::ActivationPairRead pairRead =
            pHarness->Meta().readActivationPairEvidence();
        check(pairRead.m_proof.m_eState == MetaState::ActivationKeyReadState::kPresent &&
                  pairRead.m_watermark.m_eState == MetaState::ActivationKeyReadState::kPresent &&
                  pairRead.m_proof.m_strBytes == strExpectedProof &&
                  pairRead.m_watermark.m_strBytes == strExpectedWatermark,
              "3A2(" + strNode + ")：本地 proof/水位字节未变");
        check(!pHarness->Meta().getObject(strA2NewId).has_value(),
              "3A2(" + strNode + ")：选举前新对象不存在");
    }

    clusterA2.PublishAllTargets();
    RaftNode *pA2Leader = &clusterA2.m_harnesses[0]->Node();
    RaftNode *pA2Survivor = &clusterA2.m_harnesses[1]->Node();
    check(pumpRaftUntil(*pA2Leader, [&]() { return pA2Leader->isLeader(); }, 12000),
          "3A2：只 tick 首候选完成真实选举");
    const uint64_t u64ElectionNoop =
        clusterA2.m_harnesses[0]->LiveLogLastIndexForTest();
    check(u64ElectionNoop >= u64ActivationIndex + 1,
          "3A2：当选追加本任期 no-op");
    check(pumpRaftUntil(*pA2Leader,
                        [&]() {
                            if (pA2Leader->commitIndex() < u64ElectionNoop) return false;
                            return fnA2AllAppliedAtLeast(u64ElectionNoop);
                        },
                        12000),
          "3A2：选举 no-op 在全部根提交/施加");

    const auto optA2Baseline = pA2Leader->propose(strA2BaselineCmd);
    check(optA2Baseline.has_value(), "3A2：旧 leader 真实 ack 基线对象");
    if (!optA2Baseline.has_value()) return;
    const uint64_t u64A2BaselineIndex = optA2Baseline->first;
    const uint64_t u64A2BaselineTerm = pA2Leader->currentTerm();
    check(pumpRaftUntil(*pA2Leader,
                        [&]() {
                            if (pA2Leader->commitIndex() < u64A2BaselineIndex) return false;
                            return fnA2AllAppliedAtLeast(u64A2BaselineIndex) &&
                                   fnA2AllHaveCommittedObject(strA2BaselineId);
                        },
                        12000),
          "3A2：基线对象在三根真实提交/施加");
    for (auto &upHarness : clusterA2.m_harnesses) {
        check(!upHarness->Meta().getObject(strA2NewId).has_value(),
              "3A2：分区前新对象仍不存在");
    }

    const uint64_t u64A2OldTerm = pA2Leader->currentTerm();
    clusterA2.m_registry.PartitionOldLeader(0);
    check(pumpRaftUntil(*pA2Survivor, [&]() { return pA2Survivor->isLeader(); }, 15000),
          "3A2：survivor 经真实投票选出更高 term leader");
    check(pA2Survivor->currentTerm() > u64A2OldTerm,
          "3A2：新 leader 任期严格更高");
    const auto optA2New = pA2Survivor->propose(strA2NewCmd);
    check(optA2New.has_value(), "3A2：survivor leader 真实 ack 新对象");
    if (!optA2New.has_value()) return;
    const uint64_t u64A2NewIndex = optA2New->first;
    const uint64_t u64A2NewTerm = pA2Survivor->currentTerm();
    check(u64A2NewIndex > u64A2BaselineIndex, "3A2：新对象索引大于基线");
    check(pumpRaftUntil(*pA2Survivor,
                        [&]() {
                            if (clusterA2.m_harnesses[1]->Node().appliedIndex() <
                                u64A2NewIndex) {
                                return false;
                            }
                            if (clusterA2.m_harnesses[2]->Node().appliedIndex() <
                                u64A2NewIndex) {
                                return false;
                            }
                            for (int nIndex = 1; nIndex < 3; ++nIndex) {
                                const auto optObject =
                                    clusterA2.m_harnesses[static_cast<size_t>(nIndex)]
                                        ->Meta()
                                        .getObject(strA2NewId);
                                if (!optObject.has_value() ||
                                    optObject->m_eState != ObjectState::kCommitted ||
                                    optObject->m_strObjectId != strA2NewId) {
                                    return false;
                                }
                            }
                            return true;
                        },
                        12000),
          "3A2：两个 survivor 真实施加新对象");
    check(clusterA2.m_harnesses[0]->LiveLogLastIndexForTest() < u64A2NewIndex &&
              pA2Leader->commitIndex() < u64A2NewIndex &&
              pA2Leader->appliedIndex() < u64A2NewIndex,
          "3A2：隔离旧 leader 无新条目且未随新提交前进");
    check(!clusterA2.m_harnesses[0]->Meta().getObject(strA2NewId).has_value(),
          "3A2：隔离旧 leader 无新对象效果");
    check(fnA2AllHaveCommittedObject(strA2BaselineId),
          "3A2：基线对象仍在全部根");

    const uint64_t u64A2LeaderTailBeforeRejoin =
        clusterA2.m_harnesses[1]->LiveLogLastIndexForTest();
    clusterA2.m_registry.RejoinOldLeader(0, pA2Leader);
    check(pumpRaftUntil(*pA2Survivor,
                        [&]() {
                            if (!pA2Survivor->isLeader()) return false;
                            return fnA2AllAppliedAtLeast(u64A2NewIndex) &&
                                   fnA2AllHaveCommittedObject(strA2NewId);
                        },
                        15000),
          "3A2：旧节点经真实 AppendEntries 追平新条目");
    check(clusterA2.m_harnesses[1]->LiveLogLastIndexForTest() ==
              u64A2LeaderTailBeforeRejoin,
          "3A2：追赶期间无新提案/无复制旁路");
    check(pA2Survivor->isLeader() && pA2Survivor->currentTerm() == u64A2NewTerm &&
              pA2Leader->role() == RaftRole::kFollower &&
              pA2Leader->currentTerm() == u64A2NewTerm && pA2Leader->leaderId() == "node-2",
          "3A2：旧节点追随同一新 leader/任期");
    for (const auto &upHarness : clusterA2.m_harnesses) {
        check(upHarness->CommittedCalls() == 0,
              "3A2：选举、写入和追赶未重新施加激活");
    }

    clusterA2.QuiesceAndStop();
    check(clusterA2.m_registry.m_nSnapshotAttempts.load() == 0 &&
              clusterA2.m_registry.m_nChunkSnapshotAttempts.load() == 0,
          "3A2：Stop 后两种 snapshot 方法零尝试");

    for (int nIndex = 0; nIndex < 3; ++nIndex) {
        const sp::Config &config = configs[static_cast<size_t>(nIndex)];
        const std::string &strNode = k2DVoters[static_cast<size_t>(nIndex)];
        RaftLog logRead(config, strNode);
        logRead.openReadOnly();
        const RaftConfState confRead = logRead.confState();
        check(confRead.m_bSeeded && confRead.m_u64ConfIndex == a1::kPredecessorConfIndex &&
                  confRead.m_u64CommittedIndex == a1::kPredecessorConfIndex &&
                  same2DRoles(confRead.m_vVoters, k2DVoters) &&
                  confRead.m_vLearners.empty(),
              "3A2(" + strNode + ")：停机后固定已提交角色");
        check(logRead.snapshotIndex() == 0 &&
                  logRead.hasNoSnapshotEvidenceForRetainedStartup(),
              "3A2(" + strNode + ")：无压缩/无快照证据");
        check(logRead.commitIndex() == u64A2NewIndex &&
                  logRead.lastApplied() == u64A2NewIndex &&
                  logRead.lastIndex() == u64A2NewIndex,
              "3A2(" + strNode + ")：尾/commit/applied 恰为新普通条目");
        const auto optNewEntry = logRead.entryAt(u64A2NewIndex);
        check(optNewEntry.has_value() && optNewEntry->m_strPayload == strA2NewCmd &&
                  optNewEntry->m_u64Term == u64A2NewTerm,
              "3A2(" + strNode + ")：新条目字节/term 精确");
        const auto optBaselineEntry = logRead.entryAt(u64A2BaselineIndex);
        check(optBaselineEntry.has_value() &&
                  optBaselineEntry->m_strPayload == strA2BaselineCmd &&
                  optBaselineEntry->m_u64Term == u64A2BaselineTerm,
              "3A2(" + strNode + ")：基线条目字节/term 精确");
        const auto optActivationEntry = logRead.entryAt(u64ActivationIndex);
        check(optActivationEntry.has_value() &&
                  optActivationEntry->m_strPayload == strCanonical &&
                  optActivationEntry->m_u64Term == u64ActivationTerm,
              "3A2(" + strNode + ")：激活条目本身未被改写");
        const auto optEvidence = logRead.historicalApplyEvidence(u64ActivationIndex);
        check(optEvidence.has_value() &&
                  optEvidence->m_entry.m_strPayload == strCanonical &&
                  optEvidence->m_entry.m_u64Term == u64ActivationTerm &&
                  optEvidence->m_context.m_predecessorConf.m_bSeeded &&
                  optEvidence->m_context.m_predecessorConf.m_u64ConfIndex ==
                      a1::kPredecessorConfIndex &&
                  optEvidence->m_context.m_predecessorConf.m_u64CommittedIndex ==
                      a1::kPredecessorConfIndex,
              "3A2(" + strNode + ")：激活历史证据仍绑定 conf@2");
        logRead.close();

        MetaState metaRead(config, strNode);
        metaRead.openReadOnly();
        const MetaState::ActivationPairRead pairRead =
            metaRead.readActivationPairEvidence();
        const auto optBaselineObject = metaRead.getObject(strA2BaselineId);
        const auto optNewObject = metaRead.getObject(strA2NewId);
        metaRead.close();
        check(pairRead.m_proof.m_eState == MetaState::ActivationKeyReadState::kPresent &&
                  pairRead.m_watermark.m_eState == MetaState::ActivationKeyReadState::kPresent &&
                  pairRead.m_proof.m_strBytes == strExpectedProof &&
                  pairRead.m_watermark.m_strBytes == strExpectedWatermark,
              "3A2(" + strNode + ")：raw pair 字节仍未改写");
        if (optEvidence.has_value()) {
            check(lineage_activation_binding::verify(
                      lineage_activation_pair::RawKey{
                          lineage_activation_pair::KeyReadState::kPresent,
                          pairRead.m_proof.m_strBytes},
                      lineage_activation_pair::RawKey{
                          lineage_activation_pair::KeyReadState::kPresent,
                          pairRead.m_watermark.m_strBytes},
                      &optEvidence->m_entry, &optEvidence->m_context) ==
                      lineage_activation_binding::BindingVerdict::kMatchesRetainedEntry,
                  "3A2(" + strNode + ")：激活 proof 仍绑定同一条历史条目");
        } else {
            check(false, "3A2(" + strNode + ")：激活历史证据不可用");
        }
        check(optBaselineObject.has_value() &&
                  optBaselineObject->m_eState == ObjectState::kCommitted &&
                  optBaselineObject->m_strObjectId == strA2BaselineId &&
                  optBaselineObject->m_u64Size == 0 &&
                  optBaselineObject->m_u32ChunkCount == 0,
              "3A2(" + strNode + ")：基线零块对象仍持久");
        check(optNewObject.has_value() &&
                  optNewObject->m_eState == ObjectState::kCommitted &&
                  optNewObject->m_strObjectId == strA2NewId &&
                  optNewObject->m_u64Size == 0 &&
                  optNewObject->m_u32ChunkCount == 0,
              "3A2(" + strNode + ")：新零块对象持久");
    }
}
#endif  // SP_HAVE_NODE_RPC

void testActivationSnapshotWitnessLocalBinding(const fs::path &pathRoot) {
    using namespace sp::engine;
    // 外来 scratch 源：与主目标同坐标但不匹配的 shape-valid pair。
    const fs::path pathForeign = pathRoot / "p4-2b1a-foreign";
    fs::remove_all(pathForeign);
    fs::create_directories(pathForeign);
    const sp::Config configForeign = makeB2BConfig(pathForeign);
    B2BPrepared foreign;
    check(prepareB2BRoot(configForeign, b2bActivationPayload("req-2b1a-foreign"),
                         kB2BBoundary, &foreign),
          "2B1a 外来源：预置 shape-valid pair");
    if (!foreign.m_pair.m_bProof) {
        check(false, "2B1a 外来源：pair 不可用，后续负向不成立");
        return;
    }
    // 2B1b：把外来源 pair 放到“正确的新边界 7/term3”正文中（形状有效、内容不匹配）。
    std::string strForeignBody7;
    Cv13PairSnapshotForTest foreignPair7;
    check(snapshotB2BAtBoundary(configForeign, 7, 3, &strForeignBody7, &foreignPair7),
          "2B1b carry：外来源生成 boundary7 正文");
    if (strForeignBody7.empty()) {
        check(false, "2B1b carry：外来源 boundary7 正文不可用");
        return;
    }
    testB2BPositive(pathRoot, foreign);
    testB2BForgedBeforeWrite(pathRoot, foreign);
    testB2BCheckpointBehind(pathRoot);
    testB2BOrdinaryInlineWipe(pathRoot);
    testB2BInstallWipe(pathRoot);
    testB2BFormat3DescriptorWipe(pathRoot);
    testB2BSuccessiveCompactionCarry(pathRoot, strForeignBody7);
    testB2BFileWitnessLocalBinding(pathRoot);
    testB2BFileOrdinaryDescriptorClear(pathRoot);
    testB2BFileNoInlineCrossFormatCarry(pathRoot);
    runLocalSnapshotPositive(pathRoot, false);
    runLocalSnapshotPositive(pathRoot, true);
    testLocalSnapshotFixtureRejections(pathRoot);
    testInboundSnapshotActivationClassification(pathRoot);
    testInboundInstallActivationFence(pathRoot);
    testInboundFormat3InstallFence(pathRoot);
    testInboundChunkInstallFence(pathRoot);
    testAutomaticActivationSnapshotWitness(pathRoot);
    testPreparedActivationFileSnapshotPublication(pathRoot);
    testAutomaticActivationFileSnapshotWitness(pathRoot);
    testSealedOwnLogActivationObservation(pathRoot);
    testRetainedCommittedReplayWithCheckedApply(pathRoot);
    testPartitionedElectionNewDurableEvidence(pathRoot);
#ifdef SP_HAVE_NODE_RPC
    testLineageActivationProbeIntegration3A1(pathRoot);
#endif
    // Format3 见证删除现在由真实描述符路径覆盖；仍不声明 v3 正见证或启动集成。
}

}  // namespace
#else   // !defined(__linux__)
void testActivationSnapshotWitnessLocalBinding(const fs::path &pathRoot) {
    (void)pathRoot;
    std::cout << "SKIP: 非 Linux 平台，跳过「激活快照本地见证」用例\n";
}
#endif  // defined(__linux__)

// 线上反馈预留目标的 Manifest CAS：两个并发合法辅助清单只能第一个生效；
// 精确重放成功但不改写；首个清单摘要必须由正文重算。
void testFeedbackReservationManifestCas(const fs::path &pathRoot) {
    using namespace sp::engine;
    using namespace sp;
    fs::remove_all(pathRoot / "feedback-reserve-cas");
    sp::Config config = makeEngineConfig(pathRoot / "feedback-reserve-cas");
    config.m_strNodeId = "node-1";
    config.m_vClusterNodes = {"node-1"};
    DistributedEngine engine(config, manualMetricsComponentsForTest());
    check(engine.start(), "反馈预留 CAS：引擎启动");
    waitEngineLeader(engine, "反馈预留 CAS");
    MetaState *pMeta = metaStateForTest(engine);

    const std::string strProject(32, 'p');
    const std::string strPkg(32, 'a');
    const std::string strRawSha(64, 'b');
    const std::string strAuxASha(64, 'c');
    const std::string strAuxBSha(64, 'd');
    const std::string strRawBlob(32, '1');
    const std::string strAuxABlob(32, '2');
    const std::string strAuxBBlob(32, '3');
    const std::string strRawPath = "raw/a.hdf5";
    const std::string strAuxPath = "online-feedback/source.json";
    const uint64_t u64Size = 1234;

    const auto fnBlob = [&](const std::string &strId, const std::string &strSha,
                            uint64_t u64Bytes) {
        ObjectRecord blob;
        blob.m_strObjectId = strId;
        blob.m_strTenant = strProject;
        blob.m_strSha256 = strSha;
        blob.m_u64Size = u64Bytes;
        blob.m_u64Version = 1;
        blob.m_eState = ObjectState::kCommitted;
        check(pMeta->putObject(blob), "反馈预留 CAS：写入已提交 Blob " + strId);
    };
    fnBlob(strRawBlob, strRawSha, u64Size);
    fnBlob(strAuxABlob, strAuxASha, 10);
    fnBlob(strAuxBBlob, strAuxBSha, 11);

    PackageStore packageEntry;
    packageEntry.m_strPackageId = strPkg;
    packageEntry.m_strProjectId = strProject;
    packageEntry.m_u64NextVersion = 2;
    packageEntry.m_u64LatestVersion = 0;
    packageEntry.m_strCreatedAt = "2026-11-28T00:00:00Z";
    VersionStore version;
    version.m_strPackageId = strPkg;
    version.m_u64Version = 1;
    version.m_u64ExpectedParent = 0;
    version.m_strState = "DRAFT";
    version.m_strNote = "online feedback raw";
    version.m_strCreatedAt = packageEntry.m_strCreatedAt;
    check(pMeta->putGeneric(MetaState::cfMeta(), keyPackageMeta(strPkg),
                            packageToJson(packageEntry)),
          "反馈预留 CAS：写包元数据");
    check(pMeta->putGeneric(MetaState::cfMeta(), keyPackageVersion(strPkg, 1),
                            dumpJson(versionToJson(version, 0))),
          "反馈预留 CAS：写草稿版本");

    feedback_reservation::Reservation reservation;
    reservation.m_strProjectId = strProject;
    reservation.m_strEpisodeId = "robot-1/batch-1/attempt-1";
    reservation.m_strRobotId = "robot-1";
    reservation.m_strCollectionBatchId = "batch-1";
    reservation.m_i64AttemptIndex = 1;
    reservation.m_strRawSha256 = strRawSha;
    reservation.m_u64SizeBytes = u64Size;
    reservation.m_strRawPath = strRawPath;
    reservation.m_strTransferId = "transfer-1";
    reservation.m_jsTags = Json{{"kind", "online_feedback_raw"},
                                {"online_feedback_episode_id", reservation.m_strEpisodeId},
                                {"online_feedback_raw_sha256", strRawSha},
                                {"transfer_id", "transfer-1"}};
    reservation.m_strPackageId = strPkg;
    reservation.m_u64Version = 1;
    reservation.m_strState = "reserved";
    reservation.m_strCreatedAt = packageEntry.m_strCreatedAt;
    const std::string strEpisodeKey = feedback_reservation::episodeKey(
        strProject, reservation.m_strRobotId, reservation.m_strCollectionBatchId,
        reservation.m_i64AttemptIndex);
    check(pMeta->putGeneric(MetaState::cfMeta(), strEpisodeKey,
                            dumpJson(feedback_reservation::reservationToJson(reservation))),
          "反馈预留 CAS：写预留记录");
    check(pMeta->putGeneric(
              MetaState::cfMeta(), feedback_reservation::packageKey(strProject, strPkg, 1),
              dumpJson(Json{{"project_id", strProject},
                            {"package_id", strPkg},
                            {"version", 1},
                            {"episode_key", strEpisodeKey}})),
          "反馈预留 CAS：写反向索引");

    const auto fnManifest = [&](const std::string &strAuxBlob, const std::string &strAuxSha) {
        Json jsTags = reservation.m_jsTags;
        jsTags["online_feedback_source_schema"] = "1";
        return Json{{"metadata", {{"tags", jsTags}}},
                    {"entries", Json::array(
                         {Json{{"path", strRawPath}, {"role", "raw"},
                               {"blob_id", strRawBlob}, {"sha256", strRawSha}},
                          Json{{"path", strAuxPath}, {"role", "auxiliary"},
                               {"blob_id", strAuxBlob}, {"sha256", strAuxSha}}})}};
    };
    const Json jsManifestA = fnManifest(strAuxABlob, strAuxASha);
    const Json jsManifestB = fnManifest(strAuxBBlob, strAuxBSha);
    const std::string strDigestA = sha256Hex(canonicalJson(jsManifestA));
    const std::string strDigestB = sha256Hex(canonicalJson(jsManifestB));

    const auto fnVersionJson = [&](const Json &jsManifest, const std::string &strDigest) {
        Json js = versionToJson(version, 0);
        js["manifest"] = jsManifest;
        js["manifest_digest"] = strDigest;
        return dumpJson(js);
    };
    const std::string strCommandA = cmd::encodePutPackageVersionIfState(
        strPkg, 1, fnVersionJson(jsManifestA, strDigestA), "DRAFT");
    const std::string strCommandB = cmd::encodePutPackageVersionIfState(
        strPkg, 1, fnVersionJson(jsManifestB, strDigestB), "DRAFT");

    // 两个 Leader 预读都可能看到“无清单”；状态机串行后只有第一个可写。
    const std::string strFirst = applyCommandForTest(engine, strCommandA);
    check(strFirst.find("\"ok\":false") == std::string::npos,
          "反馈预留 CAS：首个合法辅助清单写入成功: " + strFirst);
    const std::string strSecond = applyCommandForTest(engine, strCommandB);
    check(strSecond.find("invalid_state") != std::string::npos,
          "反馈预留 CAS：第二个不同辅助清单被拒绝: " + strSecond);
    // 精确重放：摘要/正文/包/版本/状态一致时成功且不回写调用方 JSON。
    const std::string strReplay = applyCommandForTest(engine, strCommandA);
    check(strReplay.find("\"ok\":true") != std::string::npos,
          "反馈预留 CAS：完全相同的清单幂等重放成功: " + strReplay);
    const auto optStored = pMeta->getPackageVersion(strPkg, 1);
    check(optStored.has_value(), "反馈预留 CAS：版本仍存在");
    const VersionStore stored = versionFromJson(*optStored);
    check(stored.m_strManifestDigest == strDigestA,
          "反馈预留 CAS：重放后摘要仍为首个清单");

    // 首个清单的摘要必须在 apply 内由正文重算；伪造 caller 摘要被拒。
    const std::string strPkg2(32, 'e');
    packageEntry.m_strPackageId = strPkg2;
    version.m_strPackageId = strPkg2;
    check(pMeta->putGeneric(MetaState::cfMeta(), keyPackageMeta(strPkg2),
                            packageToJson(packageEntry)),
          "反馈预留 CAS：写第二个包");
    check(pMeta->putGeneric(MetaState::cfMeta(), keyPackageVersion(strPkg2, 1),
                            dumpJson(versionToJson(version, 0))),
          "反馈预留 CAS：写第二个草稿");
    feedback_reservation::Reservation secondRes = reservation;
    secondRes.m_strPackageId = strPkg2;
    secondRes.m_strEpisodeId = "robot-1/batch-1/attempt-2";
    secondRes.m_i64AttemptIndex = 2;
    secondRes.m_jsTags["online_feedback_episode_id"] = secondRes.m_strEpisodeId;
    const std::string strEpisodeKey2 = feedback_reservation::episodeKey(
        strProject, secondRes.m_strRobotId, secondRes.m_strCollectionBatchId,
        secondRes.m_i64AttemptIndex);
    check(pMeta->putGeneric(MetaState::cfMeta(), strEpisodeKey2,
                            dumpJson(feedback_reservation::reservationToJson(secondRes))),
          "反馈预留 CAS：写第二个预留");
    check(pMeta->putGeneric(
              MetaState::cfMeta(), feedback_reservation::packageKey(strProject, strPkg2, 1),
              dumpJson(Json{{"project_id", strProject}, {"package_id", strPkg2},
                            {"version", 1}, {"episode_key", strEpisodeKey2}})),
          "反馈预留 CAS：写第二个反向索引");
    const std::string strBadDigest(64, '0');
    const std::string strBadCommand = cmd::encodePutPackageVersionIfState(
        strPkg2, 1, fnVersionJson(jsManifestA, strBadDigest), "DRAFT");
    const std::string strBad = applyCommandForTest(engine, strBadCommand);
    check(strBad.find("invalid_manifest") != std::string::npos,
          "反馈预留 CAS：首个清单摘要与正文不一致被拒: " + strBad);
}


// ---- 反馈旧包接管：cv26 完整校验 / cv25 历史重放 ----
//
// 评审发现 #2：旧实现在 apply 内用 `value<uint64_t>()` 提取 adopt.version，字符串/浮点/
// 空值/负数会抛 JSON 异常并被转成 halt。回归分三层：
//   1) 纯解析契约：同一解析器在 cv25/cv26 两种解释下的 absent/valid/invalid 判定。
//   2) 入口：非法载荷在 freshness/读/提交之前返回 400，不产生包/索引。
//   3) apply：cv25 合法重放保持 25 水位；cv25 窄类确定性 invalid_request 且水位抬到 26；
//      cv26 校验既有 pin 摘要，任何拒绝后下一条命令仍可 apply。

void testFeedbackAdoptParserContracts() {
    using namespace sp;
    using namespace sp::engine::feedback_reservation;
    const std::string strPkg(32, 'a');
    const std::string strDigest(64, 'b');

    const auto fnParse = [](const Json &jsCommand, bool bStrict, AdoptRequest &adopt,
                            std::string &strError, bool *pbNarrow = nullptr) {
        return parseAdopt(jsCommand, bStrict, adopt, strError, pbNarrow);
    };
    AdoptRequest adopt;
    std::string strError;

    check(fnParse(Json::object(), true, adopt, strError) == AdoptParse::kAbsent,
          "解析契约：未携带 adopt 为 kAbsent");
    check(fnParse(Json{{"adopt", "x"}}, true, adopt, strError) == AdoptParse::kInvalid,
          "解析契约：cv26 非对象 adopt 为 kInvalid");
    check(fnParse(Json{{"adopt", Json::object()}}, true, adopt, strError) ==
              AdoptParse::kInvalid,
          "解析契约：cv26 空对象 adopt 为 kInvalid");
    check(fnParse(Json{{"adopt", Json{{"package_id", std::string(32, 'p')},
                                      {"version", uint64_t{1}},
                                      {"manifest_digest", strDigest}}}},
                  true, adopt, strError) == AdoptParse::kInvalid,
          "解析契约：cv26 包 ID 非小写十六进制为 kInvalid");
    check(fnParse(Json{{"adopt", Json{{"package_id", strPkg},
                                      {"version", uint64_t{0}},
                                      {"manifest_digest", strDigest}}}},
                  true, adopt, strError) == AdoptParse::kInvalid,
          "解析契约：cv26 零版本为 kInvalid");
    check(fnParse(Json{{"adopt", Json{{"package_id", strPkg},
                                      {"version", -1},
                                      {"manifest_digest", strDigest}}}},
                  true, adopt, strError) == AdoptParse::kInvalid,
          "解析契约：cv26 负版本为 kInvalid");
    check(fnParse(Json{{"adopt", Json{{"package_id", strPkg},
                                      {"version", "1"},
                                      {"manifest_digest", strDigest}}}},
                  true, adopt, strError) == AdoptParse::kInvalid,
          "解析契约：cv26 字符串版本为 kInvalid");
    check(fnParse(Json{{"adopt", Json{{"package_id", strPkg},
                                      {"version", 1.5},
                                      {"manifest_digest", strDigest}}}},
                  true, adopt, strError) == AdoptParse::kInvalid,
          "解析契约：cv26 浮点版本为 kInvalid");
    check(fnParse(Json{{"adopt", Json{{"package_id", strPkg},
                                      {"version", uint64_t{1}},
                                      {"manifest_digest", std::string(64, 'B')}}}},
                  true, adopt, strError) == AdoptParse::kInvalid,
          "解析契约：cv26 大写摘要为 kInvalid");
    check(fnParse(Json{{"adopt", Json{{"package_id", strPkg},
                                      {"version", uint64_t{1}},
                                      {"manifest_digest", strDigest}}}},
                  true, adopt, strError) == AdoptParse::kValid &&
              adopt.m_strPackageId == strPkg && adopt.m_u64Version == 1 &&
              adopt.m_strManifestDigest == strDigest,
          "解析契约：cv26 合法载荷为 kValid");
    check(fnParse(Json{{"adopt", Json{{"package_id", strPkg},
                                      {"version", 1},
                                      {"manifest_digest", strDigest}}}},
                  true, adopt, strError) == AdoptParse::kValid,
          "解析契约：cv26 显式正整数（number_integer）不隐式转换也接受");

    check(fnParse(Json{{"adopt", "x"}}, false, adopt, strError) == AdoptParse::kAbsent,
          "解析契约：cv25 非对象 adopt 维持旧语义（忽略）");
    check(fnParse(Json{{"adopt", Json::object()}}, false, adopt, strError) ==
              AdoptParse::kAbsent,
          "解析契约：cv25 空对象 adopt 维持旧语义（忽略）");
    check(fnParse(Json{{"adopt", Json{{"package_id", strPkg}, {"version", "1"},
                                      {"manifest_digest", strDigest}}}},
                  false, adopt, strError) == AdoptParse::kInvalid,
          "解析契约：cv25 字符串 version 从 halt 窄类转为 kInvalid");
    check(fnParse(Json{{"adopt", Json{{"package_id", strPkg}, {"version", 1.5},
                                      {"manifest_digest", strDigest}}}},
                  false, adopt, strError) == AdoptParse::kValid &&
              adopt.m_u64Version == 1,
          "解析契约：cv25 浮点 version 保持旧截断语义（非 halt 类）");
    check(fnParse(Json{{"adopt", Json{{"package_id", strPkg}, {"version", -1},
                                      {"manifest_digest", strDigest}}}},
                  false, adopt, strError) == AdoptParse::kValid &&
              adopt.m_u64Version == UINT64_MAX,
          "解析契约：cv25 负 version 保持旧回绕语义（非 halt 类）");
    check(fnParse(Json{{"adopt", Json{{"package_id", strPkg}}}}, false, adopt, strError) ==
              AdoptParse::kInvalid,
          "解析契约：cv25 缺 version 仍按旧 invalid_request");
    check(fnParse(Json{{"adopt", Json{{"package_id", strPkg},
                                      {"version", 1},
                                      {"manifest_digest", strDigest}}}},
                  false, adopt, strError) == AdoptParse::kValid,
          "解析契约：cv25 正整数 version 保持 kValid");
    check(fnParse(Json{{"adopt", Json{{"package_id", strPkg},
                                      {"version", uint64_t{1}},
                                      {"manifest_digest", 7}}}},
                  false, adopt, strError) == AdoptParse::kValid &&
              adopt.m_strManifestDigest.empty(),
          "解析契约：cv25 非字符串摘要仍走旧 invalid_state 路径（解析层不新增拒绝）");

    bool bNarrow = false;
    check(fnParse(Json{{"adopt", Json{{"package_id", strPkg}, {"version", "1"},
                                      {"manifest_digest", strDigest}}}},
                  false, adopt, strError, &bNarrow) == AdoptParse::kInvalid &&
              bNarrow,
          "解析契约：cv25 字符串 version 标记为历史窄类拒绝");
    bNarrow = false;
    check(fnParse(Json{{"adopt", Json{{"package_id", strPkg}, {"version", 1.5},
                                      {"manifest_digest", strDigest}}}},
                  false, adopt, strError, &bNarrow) == AdoptParse::kValid && !bNarrow,
          "解析契约：cv25 浮点 version 不是窄类（旧实现截断不抛）");
    bNarrow = false;
    check(fnParse(Json{{"adopt", Json{{"package_id", strPkg}, {"version", -1},
                                      {"manifest_digest", strDigest}}}},
                  false, adopt, strError, &bNarrow) == AdoptParse::kValid && !bNarrow,
          "解析契约：cv25 负 version 不是窄类（旧实现回绕不抛）");
    bNarrow = false;
    check(fnParse(Json{{"adopt", Json{{"package_id", strPkg}}}}, false, adopt, strError,
                  &bNarrow) == AdoptParse::kInvalid && !bNarrow,
          "解析契约：cv25 缺 version 的普通 invalid_request 不抬水位");
    bNarrow = false;
    check(fnParse(Json{{"adopt", Json{{"package_id", strPkg}, {"version", "1"},
                                      {"manifest_digest", strDigest}}}},
                  true, adopt, strError, &bNarrow) == AdoptParse::kInvalid && !bNarrow,
          "解析契约：cv26 严格拒绝不标记为历史窄类");

    check(sp::engine::cmd::kStateConsistencyCommandVersion == 26 &&
              sp::engine::cmd::kAiOpenAiCommandVersion == 27 &&
              sp::engine::cmd::kAiControlCommandVersion == 28 &&
              sp::engine::cmd::kAiFrozenTaskCommandVersion == 29 &&
              sp::engine::cmd::kAiAnnotationProvenanceCommandVersion == 30 &&
              sp::engine::cmd::kAiAnnotationDraftCommandVersion == 31 &&
              sp::engine::cmd::kAiAnnotationSubmitCommandVersion == 32 &&
              sp::engine::cmd::kAiProductionCommandVersion == 33 &&
              sp::engine::cmd::kAiConfigMetadataCommandVersion == 34 &&
              sp::engine::cmd::kAiQcActivationCommandVersion == 35 &&
              sp::engine::cmd::kAiQcEpisodeCommandVersion == 36 &&
              sp::engine::cmd::kAiQcSyncEpisodeCommandVersion == 37 &&
              sp::engine::cmd::kAnnotationRebindPreviewCommandVersion == 38 &&
              sp::engine::cmd::kSelectWebProjectV2CommandVersion == 39 &&
              sp::engine::cmd::kTrainingFreezeUniqueSourceCommandVersion == 40 &&
              sp::engine::cmd::kCurrentCommandVersion >=
                  sp::engine::cmd::kTrainingFreezeUniqueSourceCommandVersion &&
              sp::engine::cmd::minimumCommandVersionForOp(
                  "select_web_project_v2") == 39 &&
              sp::engine::cmd::minimumCommandVersionForOp("select_web_project") ==
                  sp::engine::cmd::kCommandVersionBaseline &&
              sp::engine::cmd::minimumCommandVersionForOp(
                  "ai_project_activation_set_qc_v1") == 35 &&
              sp::engine::cmd::minimumCommandVersionForOp(
                  "ai_project_activation_disable_qc_v1") == 35 &&
              sp::engine::cmd::minimumCommandVersionForOp(
                  "ai_task_create_qc_v1") == 35 &&
              sp::engine::cmd::minimumCommandVersionForOp(
                  "ai_worker_credential_issue_qc_v1") == 35 &&
              sp::engine::cmd::minimumCommandVersionForOp(
                  "ai_project_activation_set_qc_episode_v1") == 36 &&
              sp::engine::cmd::minimumCommandVersionForOp(
                  "ai_project_activation_disable_qc_episode_v1") == 36 &&
              sp::engine::cmd::minimumCommandVersionForOp(
                  "ai_task_create_qc_episode_v1") == 36 &&
              sp::engine::cmd::minimumCommandVersionForOp(
                  "ai_worker_credential_issue_qc_episode_v1") == 36 &&
              sp::engine::cmd::minimumCommandVersionForOp(
                  "ai_project_activation_set_qc_sync_episode_v1") == 37 &&
              sp::engine::cmd::minimumCommandVersionForOp(
                  "ai_project_activation_disable_qc_sync_episode_v1") == 37 &&
              sp::engine::cmd::minimumCommandVersionForOp(
                  "ai_task_create_qc_sync_episode_v1") == 37 &&
              sp::engine::cmd::minimumCommandVersionForOp(
                  "ai_worker_credential_issue_qc_sync_episode_v1") == 37 &&
              sp::engine::cmd::minimumCommandVersionForOp(
                  "rebind_annotation_preview_v1") == 38 &&
              sp::engine::cmd::minimumCommandVersionForOp(
                  "ai_project_activation_set_v1") == 33 &&
              sp::engine::cmd::minimumCommandVersionForOp("ai_config_set_v3") == 34,
          "解析契约：最高命令版本至少 cv40（39 选项目/40 训练冻结）；"
          "cv38 及更早边界不变");
    check(sp::engine::cmd::kFeedbackReservationCommandVersion == 25 &&
              sp::engine::cmd::minimumCommandVersionForOp("reserve_feedback_raw_v1") == 25,
          "解析契约：反馈接管的历史登记最低版本仍为 25");
}

void testFeedbackReservationAdoptApplyIsolation(const fs::path &pathRoot) {
    using namespace sp;
    using namespace sp::engine;
    const std::string strProject(32, 'a');
    const std::string strPkg(32, 'b');
    const std::string strRawSha(64, 'c');
    const std::string strEpisode = "robot-1/batch-1/attempt-1";
    const std::string strTransfer = "transfer-1";
    const std::string strRawPath = "raw/a.hdf5";
    const std::string strBlobId(32, 'd');
    const uint64_t u64Size = 1234;
    const int64_t i64NowMs = reclaimEpochMsNow();
    const int64_t i64CreatedMs = i64NowMs - 1000;
    const int64_t i64ExpiresMs = i64NowMs + 3600000;

    const Json jsManifest = {{"metadata",
                              {{"tags", Json{{"kind", "online_feedback_raw"},
                                             {"online_feedback_episode_id", strEpisode},
                                             {"online_feedback_raw_sha256", strRawSha},
                                             {"transfer_id", strTransfer}}}}},
                             {"entries", Json::array({Json{{"path", strRawPath},
                                                           {"role", "raw"},
                                                           {"blob_id", strBlobId},
                                                           {"sha256", strRawSha}}})}};
    const std::string strDigest = sha256Hex(canonicalJson(jsManifest));

    const auto fnSeedFixture = [&](DistributedEngine &engine) {
        MetaState *pMeta = metaStateForTest(engine);
        ObjectRecord blob;
        blob.m_strObjectId = strBlobId;
        blob.m_strTenant = strProject;
        blob.m_strSha256 = strRawSha;
        blob.m_u64Size = u64Size;
        blob.m_u64Version = 1;
        blob.m_eState = ObjectState::kCommitted;
        check(pMeta->putObject(blob), "反馈接管夹具：写已提交 Blob");
        PackageStore packageEntry;
        packageEntry.m_strPackageId = strPkg;
        packageEntry.m_strProjectId = strProject;
        packageEntry.m_u64NextVersion = 2;
        packageEntry.m_u64LatestVersion = 1;
        packageEntry.m_strCreatedAt = "2026-11-30T00:00:00Z";
        check(pMeta->putGeneric(MetaState::cfMeta(), keyPackageMeta(strPkg),
                                packageToJson(packageEntry)),
              "反馈接管夹具：写包元数据");
        VersionStore version;
        version.m_strPackageId = strPkg;
        version.m_u64Version = 1;
        version.m_u64ExpectedParent = 0;
        version.m_strState = "PUBLISHED";
        version.m_strManifestDigest = strDigest;
        version.m_optManifest = jsManifest;
        version.m_strCreatedAt = "2026-11-30T00:00:00Z";
        version.m_strPublishedAt = std::string("2026-11-30T00:00:00Z");
        check(pMeta->putGeneric(MetaState::cfMeta(), keyPackageVersion(strPkg, 1),
                                dumpJson(versionToJson(version, 1))),
              "反馈接管夹具：写已发布版本");
    };
    const auto fnRequest = [&]() {
        return Json{{"episode_id", strEpisode},
                    {"robot_id", "robot-1"},
                    {"collection_batch_id", "batch-1"},
                    {"attempt_index", 1},
                    {"raw_sha256", strRawSha},
                    {"size_bytes", u64Size},
                    {"raw_path", strRawPath},
                    {"transfer_id", strTransfer},
                    {"tags", Json{{"kind", "online_feedback_raw"},
                                  {"online_feedback_episode_id", strEpisode},
                                  {"online_feedback_raw_sha256", strRawSha},
                                  {"transfer_id", strTransfer}}}};
    };
    const auto fnAuth = [&](const std::string &strUser, const std::string &strSession) {
        return Json{{"project_id", strProject},
                    {"user_id", strUser},
                    {"session_digest", strSession},
                    {"permission", "data.manage"},
                    {"now_ms", i64NowMs}};
    };
    const auto fnAdopt = [&](const Json &jsVersion) {
        return Json{{"package_id", strPkg},
                    {"version", jsVersion},
                    {"manifest_digest", strDigest}};
    };
    const std::string strEpisodeKey =
        feedback_reservation::episodeKey(strProject, "robot-1", "batch-1", 1);

    // ---- 1) 入口：非法载荷在 freshness/读/提交之前 400，不产生任何包/索引 ----
    {
        const fs::path pathCase = pathRoot / "feedback-adopt-entry";
        fs::remove_all(pathCase);
        sp::Config config = makeEngineConfig(pathCase);
        config.m_strNodeId = "node-1";
        config.m_vClusterNodes = {"node-1"};
        DistributedEngine engine(config, manualMetricsComponentsForTest());
        check(engine.start(), "反馈接管入口：引擎启动");
        waitEngineLeader(engine, "反馈接管入口");
        const auto [strUser, strSession] =
            seedAdminAndSession(engine, std::string(32, 'e'), "feedback-admin", i64CreatedMs,
                                i64ExpiresMs);
        check(metaStateForTest(engine)->putGeneric(MetaState::cfMeta(), keyProject(strProject),
                                                   "{}"),
              "反馈接管入口：写项目记录");
        fnSeedFixture(engine);

        RequestAuthorization authorization;
        authorization.m_pEngine = &engine;
        authorization.m_strProject = strProject;
        authorization.m_strUser = strUser;
        authorization.m_strSessionDigest = strSession;
        authorization.m_strPermission = "data.manage";
        RequestAuthorizationScope scope(authorization);

        Json jsBad = fnRequest();
        jsBad["adopt"] = fnAdopt("1");
        const EngineResult resBad = engine.reserveFeedbackRaw(strProject, jsBad, "");
        check(resBad.m_nStatus == 400 &&
                  resBad.m_jsBody.value("error", Json::object()).value("code", "") ==
                      "invalid_request",
              "反馈接管入口：字符串 version 返回 400 invalid_request");
        check(!metaStateForTest(engine)->getGeneric(MetaState::cfMeta(), strEpisodeKey)
                   .has_value(),
              "反馈接管入口：非法载荷未写预留索引");

        Json jsGood = fnRequest();
        jsGood["adopt"] = fnAdopt(uint64_t{1});
        const EngineResult resGood = engine.reserveFeedbackRaw(strProject, jsGood, "");
        check(resGood.m_nStatus == 200 &&
                  resGood.m_jsBody.value("claimed", false) &&
                  resGood.m_jsBody.value("package_id", "") == strPkg,
              "反馈接管入口：合法载荷接管既有已发布包（200 claimed）");
        check(metaStateForTest(engine)->getGeneric(MetaState::cfMeta(), strEpisodeKey)
                  .has_value(),
              "反馈接管入口：合法载荷写入预留索引");
        engine.stop();
    }

    // ---- 2) cv25：合法重放保持 25 水位；窄类确定性拒绝并把解释水位抬到 26 ----
    {
        const fs::path pathCase = pathRoot / "feedback-adopt-legacy";
        fs::remove_all(pathCase);
        sp::Config config = makeEngineConfig(pathCase);
        config.m_strNodeId = "node-1";
        config.m_vClusterNodes = {"node-1"};
        DistributedEngine engine(config, manualMetricsComponentsForTest());
        check(engine.start(), "反馈接管 cv25：引擎启动");
        waitEngineLeader(engine, "反馈接管 cv25");
        const auto [strUser, strSession] =
            seedAdminAndSession(engine, std::string(32, 'f'), "feedback-legacy-admin",
                                i64CreatedMs, i64ExpiresMs);
        check(metaStateForTest(engine)->putGeneric(MetaState::cfMeta(), keyProject(strProject),
                                                   "{}"),
              "反馈接管 cv25：写项目记录");
        fnSeedFixture(engine);

        const auto fnCommand = [&](const Json &jsAdopt) {
            return dumpJson(Json{{"op", feedback_reservation::kReserveOp},
                                 {"cv", feedback_reservation::kLegacyCommandVersion},
                                 {"project_id", strProject},
                                 {"reservation", fnRequest()},
                                 {"request_authorization", fnAuth(strUser, strSession)},
                                 {"adopt", jsAdopt}});
        };

        // 合法 cv25：按旧语义成功，水位保持 25（不无谓阻断回退）。
        const std::string strLegacyValid = fnCommand(fnAdopt(uint64_t{1}));
        const std::string strApplyValid = applyCommandForTest(engine, strLegacyValid);
        check(strApplyValid.find("\"ok\":true") != std::string::npos &&
                  strApplyValid.find("apply_halted") == std::string::npos,
              "反馈接管 cv25：合法接管重放成功");
        check(metaStateForTest(engine)->maxCommandVersion() ==
                  feedback_reservation::kLegacyCommandVersion,
              "反馈接管 cv25：合法历史命令的水位保持 25");
        const uint64_t u64ReplayIndex = 900000;
        const std::string strReplayAgain =
            applyCommandForTest(engine, strLegacyValid, u64ReplayIndex);
        check(strReplayAgain.find("\"ok\":true") != std::string::npos &&
                  !engine.applyHalted(),
              "反馈接管 cv25：同索引幂等重放仍成功且不 halt");

        // 非 halt 的旧 invalid_request（缺 package_id）不得抬解释水位：这类命令旧实现
        // 本来就在 adopt 前确定性拒绝，不属于需要阻断回退的窄类。
        const std::string strNonHaltInput =
            fnCommand(Json{{"version", uint64_t{1}}, {"manifest_digest", strDigest}});
        const std::string strApplyNonHalt = applyCommandForTest(engine, strNonHaltInput);
        check(strApplyNonHalt.find("invalid_request") != std::string::npos &&
                  !engine.applyHalted(),
              "反馈接管 cv25：非 halt 的普通 invalid_request 不置 halt");
        check(metaStateForTest(engine)->maxCommandVersion() ==
                  feedback_reservation::kLegacyCommandVersion,
              "反馈接管 cv25：非 halt 的旧拒绝不抬水位（仍为 25）");

        // 窄类：version 字符串历史上会抛异常。现在确定性 invalid_request，且水位抬到 26。
        const std::string strLegacyHalt = fnCommand(fnAdopt("1"));
        // 解释水位补写失败时不得确认 applied：同一路径先注入一次水位写失败。
        metaStateForTest(engine)->failNextCommandVersionWriteForTest();
        const std::string strPromoteFail = applyCommandForTest(engine, strLegacyHalt);
        check(strPromoteFail.find("storage_failure") != std::string::npos &&
                  strPromoteFail.find("apply_halted") == std::string::npos &&
                  !engine.applyHalted(),
              "反馈接管 cv25：解释水位写失败返回 storage_failure 且不 halt");
        check(metaStateForTest(engine)->maxCommandVersion() ==
                  feedback_reservation::kLegacyCommandVersion,
              "反馈接管 cv25：解释水位写失败不确认 applied（水位仍为 25）");
        const std::string strApplyHalt = applyCommandForTest(engine, strLegacyHalt);
        check(strApplyHalt.find("invalid_request") != std::string::npos &&
                  strApplyHalt.find("apply_halted") == std::string::npos,
              "反馈接管 cv25：历史上 halt 的窄类转为确定性 invalid_request");
        check(!engine.applyHalted(), "反馈接管 cv25：窄类拒绝不置 halt");
        check(metaStateForTest(engine)->maxCommandVersion() >=
                  cmd::kStateConsistencyCommandVersion,
              "反馈接管 cv25：窄类拒绝把持久化解释水位抬到 26");
        // 拒绝之后下一条命令仍可 apply（lastApplied 正常推进）。
        const std::string strNext = applyCommandForTest(engine, cmd::encodePurgeObject("nope"));
        check(strNext.find("apply_halted") == std::string::npos &&
                  !engine.applyHalted(),
              "反馈接管 cv25：拒绝之后下一条命令仍可 apply");
        engine.stop();
    }

    // ---- 3) cv26：既有 pin 摘要必须一致；不一致拒绝后下一条命令仍可 apply ----
    {
        const fs::path pathCase = pathRoot / "feedback-adopt-cv26";
        fs::remove_all(pathCase);
        sp::Config config = makeEngineConfig(pathCase);
        config.m_strNodeId = "node-1";
        config.m_vClusterNodes = {"node-1"};
        DistributedEngine engine(config, manualMetricsComponentsForTest());
        check(engine.start(), "反馈接管 cv26：引擎启动");
        waitEngineLeader(engine, "反馈接管 cv26");
        const auto [strUser, strSession] =
            seedAdminAndSession(engine, std::string(32, '1'), "feedback-cv26-admin",
                                i64CreatedMs, i64ExpiresMs);
        check(metaStateForTest(engine)->putGeneric(MetaState::cfMeta(), keyProject(strProject),
                                                   "{}"),
              "反馈接管 cv26：写项目记录");
        fnSeedFixture(engine);
        const auto fnCommand = [&](const Json &jsAdopt) {
            return dumpJson(Json{{"op", feedback_reservation::kReserveOp},
                                 {"cv", feedback_reservation::kCommandVersion},
                                 {"project_id", strProject},
                                 {"reservation", fnRequest()},
                                 {"request_authorization", fnAuth(strUser, strSession)},
                                 {"adopt", jsAdopt}});
        };
        const std::string strFirst = applyCommandForTest(engine, fnCommand(fnAdopt(uint64_t{1})));
        check(strFirst.find("\"ok\":true") != std::string::npos,
              "反馈接管 cv26：首次合法接管成功");
        const std::string strOtherDigest(64, 'e');
        const std::string strMismatch = applyCommandForTest(
            engine, fnCommand(Json{{"package_id", strPkg},
                                   {"version", uint64_t{1}},
                                   {"manifest_digest", strOtherDigest}}));
        check(strMismatch.find("invalid_state") != std::string::npos &&
                  strMismatch.find("apply_halted") == std::string::npos && !engine.applyHalted(),
              "反馈接管 cv26：既有 pin 摘要不一致被确定性拒绝");
        const std::string strNext = applyCommandForTest(engine, cmd::encodePurgeObject("nope"));
        check(strNext.find("apply_halted") == std::string::npos && !engine.applyHalted(),
              "反馈接管 cv26：拒绝之后下一条命令仍可 apply");

        // 版本门：cv24 不得按反馈接管 op 施加（halt 是既有 fail-stop 语义）。
        const std::string strOldCv = dumpJson(Json{{"op", feedback_reservation::kReserveOp},
                                                   {"cv", uint64_t{24}},
                                                   {"project_id", strProject},
                                                   {"reservation", fnRequest()}});
        const std::string strOldResult = applyCommandForTest(engine, strOldCv);
        check(strOldResult.find("apply_halted") != std::string::npos && engine.applyHalted(),
              "反馈接管版本门：cv24 不得按该 op 施加");
        engine.stop();
    }

    // ---- 4) cv26：普通预留的 Version 已写固定 Manifest，但登记记录摘要仍为空 ----
    // 响应本来就从 Version 派生 manifest_set/digest；既有 pin 的严格校验也必须看同一份
    // Version，允许“同包/版、DRAFT 且已有固定清单”的普通预留，拒绝错误/缺失摘要。
    {
        const fs::path pathCase = pathRoot / "feedback-adopt-cv26-draft";
        fs::remove_all(pathCase);
        sp::Config config = makeEngineConfig(pathCase);
        config.m_strNodeId = "node-1";
        config.m_vClusterNodes = {"node-1"};
        DistributedEngine engine(config, manualMetricsComponentsForTest());
        check(engine.start(), "反馈接管 cv26 DRAFT：引擎启动");
        waitEngineLeader(engine, "反馈接管 cv26 DRAFT");
        const auto [strUser, strSession] =
            seedAdminAndSession(engine, std::string(32, '7'), "feedback-cv26-draft-admin",
                                i64CreatedMs, i64ExpiresMs);
        MetaState *pMeta = metaStateForTest(engine);
        check(pMeta->putGeneric(MetaState::cfMeta(), keyProject(strProject), "{}"),
              "反馈接管 cv26 DRAFT：写项目记录");

        const std::string strPkgDraft(32, '2');
        const std::string strBlobDraft(32, '3');
        const std::string strRawDraft(64, '4');
        const std::string strEpisodeDraft = "robot-1/batch-1/attempt-2";
        const std::string strTransferDraft = "transfer-2";
        const std::string strPathDraft = "raw/draft.hdf5";
        const uint64_t u64SizeDraft = 4321;
        const std::string strCreatedDraft = "2026-11-30T00:00:00Z";

        ObjectRecord blobDraft;
        blobDraft.m_strObjectId = strBlobDraft;
        blobDraft.m_strTenant = strProject;
        blobDraft.m_strSha256 = strRawDraft;
        blobDraft.m_u64Size = u64SizeDraft;
        blobDraft.m_u64Version = 1;
        blobDraft.m_eState = ObjectState::kCommitted;
        check(pMeta->putObject(blobDraft), "反馈接管 cv26 DRAFT：写已提交 Blob");

        const Json jsDraftManifest =
            {{"metadata",
              {{"tags", Json{{"kind", "online_feedback_raw"},
                             {"online_feedback_episode_id", strEpisodeDraft},
                             {"online_feedback_raw_sha256", strRawDraft},
                             {"transfer_id", strTransferDraft}}}}},
             {"entries", Json::array({Json{{"path", strPathDraft},
                                           {"role", "raw"},
                                           {"blob_id", strBlobDraft},
                                           {"sha256", strRawDraft}}})}};
        const std::string strDraftDigest = sha256Hex(canonicalJson(jsDraftManifest));

        PackageStore packageDraft;
        packageDraft.m_strPackageId = strPkgDraft;
        packageDraft.m_strProjectId = strProject;
        packageDraft.m_u64NextVersion = 2;
        packageDraft.m_u64LatestVersion = 0;
        packageDraft.m_strCreatedAt = strCreatedDraft;
        check(pMeta->putGeneric(MetaState::cfMeta(), keyPackageMeta(strPkgDraft),
                                packageToJson(packageDraft)),
              "反馈接管 cv26 DRAFT：写包元数据");
        VersionStore versionDraft;
        versionDraft.m_strPackageId = strPkgDraft;
        versionDraft.m_u64Version = 1;
        versionDraft.m_u64ExpectedParent = 0;
        versionDraft.m_strState = "DRAFT";
        versionDraft.m_strManifestDigest = strDraftDigest;
        versionDraft.m_optManifest = jsDraftManifest;
        versionDraft.m_strCreatedAt = strCreatedDraft;
        check(pMeta->putGeneric(MetaState::cfMeta(), keyPackageVersion(strPkgDraft, 1),
                                dumpJson(versionToJson(versionDraft, 0))),
              "反馈接管 cv26 DRAFT：写已写固定清单的 DRAFT 版本");

        feedback_reservation::Reservation pinDraft;
        pinDraft.m_strProjectId = strProject;
        pinDraft.m_strEpisodeId = strEpisodeDraft;
        pinDraft.m_strRobotId = "robot-1";
        pinDraft.m_strCollectionBatchId = "batch-1";
        pinDraft.m_i64AttemptIndex = 2;
        pinDraft.m_strRawSha256 = strRawDraft;
        pinDraft.m_u64SizeBytes = u64SizeDraft;
        pinDraft.m_strRawPath = strPathDraft;
        pinDraft.m_strTransferId = strTransferDraft;
        pinDraft.m_jsTags = Json{{"kind", "online_feedback_raw"},
                                 {"online_feedback_episode_id", strEpisodeDraft},
                                 {"online_feedback_raw_sha256", strRawDraft},
                                 {"transfer_id", strTransferDraft}};
        pinDraft.m_strPackageId = strPkgDraft;
        pinDraft.m_u64Version = 1;
        pinDraft.m_strState = "reserved";
        pinDraft.m_strCreatedAt = strCreatedDraft;  // 普通预留：摘要仍为空
        const std::string strDraftEpisodeKey = feedback_reservation::episodeKey(
            strProject, "robot-1", "batch-1", 2);
        check(pMeta->putGeneric(MetaState::cfMeta(), strDraftEpisodeKey,
                                dumpJson(feedback_reservation::reservationToJson(pinDraft))),
              "反馈接管 cv26 DRAFT：写摘要为空的预留记录");
        check(pMeta->putGeneric(
                  MetaState::cfMeta(),
                  feedback_reservation::packageKey(strProject, strPkgDraft, 1),
                  dumpJson(Json{{"project_id", strProject},
                                {"package_id", strPkgDraft},
                                {"version", 1},
                                {"episode_key", strDraftEpisodeKey}})),
              "反馈接管 cv26 DRAFT：写反向索引");

        const auto fnDraftRequest = [&]() {
            return Json{{"episode_id", strEpisodeDraft},
                        {"robot_id", "robot-1"},
                        {"collection_batch_id", "batch-1"},
                        {"attempt_index", 2},
                        {"raw_sha256", strRawDraft},
                        {"size_bytes", u64SizeDraft},
                        {"raw_path", strPathDraft},
                        {"transfer_id", strTransferDraft},
                        {"tags", pinDraft.m_jsTags}};
        };
        const auto fnDraftCommand = [&](const Json &jsReservation,
                                        const std::string &strAdoptPkgDraft,
                                        const std::string &strAdoptDigestDraft) {
            return dumpJson(Json{{"op", feedback_reservation::kReserveOp},
                                 {"cv", feedback_reservation::kCommandVersion},
                                 {"project_id", strProject},
                                 {"reservation", jsReservation},
                                 {"request_authorization", fnAuth(strUser, strSession)},
                                 {"adopt", Json{{"package_id", strAdoptPkgDraft},
                                                {"version", uint64_t{1}},
                                                {"manifest_digest", strAdoptDigestDraft}}}});
        };

        const std::string strDraftOk = applyCommandForTest(
            engine, fnDraftCommand(fnDraftRequest(), strPkgDraft, strDraftDigest));
        check(strDraftOk.find("\"ok\":true") != std::string::npos,
              "反馈接管 cv26 DRAFT：按 Version 固定摘要接管普通预留成功");
        feedback_reservation::Reservation storedDraft;
        std::string strStoredError;
        const auto optStoredDraft = pMeta->getGeneric(MetaState::cfMeta(), strDraftEpisodeKey);
        check(optStoredDraft.has_value() &&
                  feedback_reservation::reservationFromJson(*optStoredDraft, storedDraft,
                                                            strStoredError) &&
                  storedDraft.m_strManifestDigest.empty(),
              "反馈接管 cv26 DRAFT：验证来自 Version，登记记录摘要仍为空");

        const std::string strWrongDraftDigest(64, '5');
        const std::string strDraftBad = applyCommandForTest(
            engine, fnDraftCommand(fnDraftRequest(), strPkgDraft, strWrongDraftDigest));
        check(strDraftBad.find("invalid_state") != std::string::npos &&
                  strDraftBad.find("apply_halted") == std::string::npos && !engine.applyHalted(),
              "反馈接管 cv26 DRAFT：错误摘要被拒");

        // 同包/版但没有固定清单的 DRAFT 不能接管。
        const std::string strPkgNoManifest(32, '6');
        const std::string strEpisodeNoManifest = "robot-1/batch-1/attempt-3";
        PackageStore packageNoManifest = packageDraft;
        packageNoManifest.m_strPackageId = strPkgNoManifest;
        check(pMeta->putGeneric(MetaState::cfMeta(), keyPackageMeta(strPkgNoManifest),
                                packageToJson(packageNoManifest)),
              "反馈接管 cv26 DRAFT：写无清单包");
        VersionStore versionNoManifest;
        versionNoManifest.m_strPackageId = strPkgNoManifest;
        versionNoManifest.m_u64Version = 1;
        versionNoManifest.m_u64ExpectedParent = 0;
        versionNoManifest.m_strState = "DRAFT";
        versionNoManifest.m_strCreatedAt = strCreatedDraft;
        check(pMeta->putGeneric(MetaState::cfMeta(), keyPackageVersion(strPkgNoManifest, 1),
                                dumpJson(versionToJson(versionNoManifest, 0))),
              "反馈接管 cv26 DRAFT：写无清单 DRAFT 版本");
        feedback_reservation::Reservation pinNoManifest = pinDraft;
        pinNoManifest.m_strEpisodeId = strEpisodeNoManifest;
        pinNoManifest.m_i64AttemptIndex = 3;
        pinNoManifest.m_strPackageId = strPkgNoManifest;
        pinNoManifest.m_jsTags["online_feedback_episode_id"] = strEpisodeNoManifest;
        const std::string strNoManifestKey = feedback_reservation::episodeKey(
            strProject, "robot-1", "batch-1", 3);
        check(pMeta->putGeneric(MetaState::cfMeta(), strNoManifestKey,
                                dumpJson(feedback_reservation::reservationToJson(pinNoManifest))),
              "反馈接管 cv26 DRAFT：写无清单预留记录");
        check(pMeta->putGeneric(
                  MetaState::cfMeta(),
                  feedback_reservation::packageKey(strProject, strPkgNoManifest, 1),
                  dumpJson(Json{{"project_id", strProject},
                                {"package_id", strPkgNoManifest},
                                {"version", 1},
                                {"episode_key", strNoManifestKey}})),
              "反馈接管 cv26 DRAFT：写无清单反向索引");
        const auto fnNoManifestRequest = [&]() {
            return Json{{"episode_id", strEpisodeNoManifest},
                        {"robot_id", "robot-1"},
                        {"collection_batch_id", "batch-1"},
                        {"attempt_index", 3},
                        {"raw_sha256", strRawDraft},
                        {"size_bytes", u64SizeDraft},
                        {"raw_path", strPathDraft},
                        {"transfer_id", strTransferDraft},
                        {"tags", pinNoManifest.m_jsTags}};
        };
        const std::string strNoManifest = applyCommandForTest(
            engine, fnDraftCommand(fnNoManifestRequest(), strPkgNoManifest, strDraftDigest));
        check(strNoManifest.find("invalid_state") != std::string::npos &&
                  !engine.applyHalted(),
              "反馈接管 cv26 DRAFT：无固定清单的 DRAFT 拒绝接管");
        engine.stop();
    }
}

void testRecollectionStrictCloseCv49ReplayAndGate(const fs::path &pathRoot) {
    using namespace sp;
    using namespace sp::engine;
    const fs::path pathCase = pathRoot / "recollection-strict-close-cv49";
    const int64_t i64NowMs = 1770000000000LL;
    const std::string strProject = "proj-cv49";
    const std::string strTaskId = std::string(32, '3');
    const std::string strOrderDone = std::string(32, '4');
    const std::string strOrderCancel = std::string(32, '5');
    const std::string strPlanId = std::string(32, '6');
    const std::string strSha(64, 'a');
    const std::string strProposalSha(64, 'b');

    const auto fnSeedFixture = [&](DistributedEngine &engine, const std::string &strUser) {
        MetaState *pMeta = metaStateForTest(engine);
        check(pMeta->putGeneric(MetaState::cfMeta(), keyProject(strProject), "{}"),
              "cv49 测试：写项目");
        const Json jsPlanRef = {{"plan_id", strPlanId}, {"revision", 1}, {"sha256", strSha}};
        const Json jsState = {
            {"schema_version", 1},
            {"project_id", strProject},
            {"collection_task_id", strTaskId},
            {"task_id", "pick_cup"},
            {"scene_id", "table_01"},
            {"instruction", "Pick the cup"},
            {"owner_id", strUser},
            {"reason", "recollect"},
            {"target_count", 0},
            {"qualified_count", 0},
            {"target_met", 1},
            {"status", "in_progress"},
            {"active_revision", 1},
            {"created_at", "2026-12-11T00:00:00Z"},
            {"updated_at", "2026-12-11T00:00:01Z"},
            {"confirmed_at", "2026-12-11T00:00:00Z"},
            {"state_version", 3},
            {"recollection_allocation",
             {{"plan_ref", jsPlanRef}, {"proposal_digest", strProposalSha}, {"target_count", 1}}},
            {"ref", {{"collection_task_id", strTaskId}, {"revision", 1}}}};
        const Json jsOrder1 = {
            {"project_id", strProject},
            {"collection_task_id", strTaskId},
            {"execution_order_id", strOrderDone},
            {"created_at", "2026-12-11T00:00:00Z"},
            {"status", "closed"},
            {"disposition", "reported_done"},
            {"ref", {{"execution_order_id", strOrderDone}, {"revision", 1}, {"sha256", std::string(64, 'c')}}}};
        const Json jsOrder2 = {
            {"project_id", strProject},
            {"collection_task_id", strTaskId},
            {"execution_order_id", strOrderCancel},
            {"created_at", "2026-12-11T00:00:01Z"},
            {"status", "cancelled"},
            {"disposition", "cancel_unconfirmed"},
            {"ref", {{"execution_order_id", strOrderCancel}, {"revision", 1}, {"sha256", std::string(64, 'd')}}}};
        check(pMeta->putGeneric(MetaState::cfMeta(),
                                "collection-task/state/" + encodeSegment(strProject) + "/" +
                                    encodeSegment(strTaskId),
                                dumpJson(jsState)),
              "cv49 测试：写任务状态");
        check(pMeta->putGeneric(MetaState::cfMeta(),
                                "collection-task/order/" + encodeSegment(strProject) + "/" +
                                    encodeSegment(strTaskId) + "/" + encodeSegment(strOrderDone),
                                dumpJson(jsOrder1)),
              "cv49 测试：写已完成执行单");
        check(pMeta->putGeneric(MetaState::cfMeta(),
                                "collection-task/order/" + encodeSegment(strProject) + "/" +
                                    encodeSegment(strTaskId) + "/" + encodeSegment(strOrderCancel),
                                dumpJson(jsOrder2)),
              "cv49 测试：写 cancel_unconfirmed 执行单");
    };

    // 1) 同库/同状态：cv=17 close 重放维持历史语义（completed + 1 closure）；
    //    cv=49 close 拒绝 cancel_unconfirmed 并保持 in_progress；
    //    完成后旧 cv=18 cancel-request 被拒，而 cv=49 cancel-request 成功。
    for (const bool bStrict : {false, true}) {
        fs::remove_all(pathCase);
        sp::Config config = makeEngineConfig(pathCase);
        config.m_strNodeId = "node-1";
        config.m_vClusterNodes = {"node-1"};
        DistributedEngine engine(config, manualMetricsComponentsForTest());
        check(engine.start(), "cv49 重放对照：引擎启动");
        waitEngineLeader(engine, "cv49 重放对照");
        const auto [strUser, strSession] = seedAdminAndSession(
            engine, std::string(32, 'e'), "cv49-admin", i64NowMs - 1000, i64NowMs + 600000);
        fnSeedFixture(engine, strUser);

        const uint64_t u64Cv =
            bStrict ? cmd::kRecollectionStrictCloseCommandVersion : cmd::kCollectionTaskCommandVersion;
        const std::string strKey = bStrict ? "k-strict" : "k-legacy";
        const std::string strCloseCmd = dumpJson(Json{
            {"op", cmd::kCollectionTaskV1},
            {"cv", u64Cv},
            {"operation", "close"},
            {"project_id", strProject},
            {"actor_id", strUser},
            {"session_digest", strSession},
            {"permission", "data.manage"},
            {"now_ms", i64NowMs},
            {"created_at", "2026-12-11T00:00:02Z"},
            {"idempotency_tenant", strProject},
            {"idempotency_key", strKey},
            {"idempotency_fingerprint", std::string(64, bStrict ? '1' : '2')},
            {"idempotency_status", 200},
            {"idempotency_created_at_ms", i64NowMs},
            {"input",
             {{"collection_task_id", strTaskId},
              {"expected_state_version", 3},
              {"episode_ids", Json::array()},
              {"observations", Json::array()},
              {"unavailable", Json::array()},
              {"reason", "legacy vs cv49 close"}}}});
        const std::string strCloseRes = applyCommandForTest(engine, strCloseCmd);
        const auto optAfter = metaStateForTest(engine)->getGeneric(
            MetaState::cfMeta(),
            "collection-task/state/" + encodeSegment(strProject) + "/" + encodeSegment(strTaskId));
        check(optAfter.has_value(), "cv49 重放对照：读取结果状态");
        const Json jsAfter = parseJsonStrict(*optAfter, "cv49 close state");
        if (!bStrict) {
            check(strCloseRes.find("\"ok\":true") != std::string::npos &&
                      jsAfter.value("status", "") == "completed" &&
                      !engine.applyHalted(),
                  "cv17 历史重放保持完成态 completed（与旧版兼容）: " + strCloseRes);

            // 历史 cv=18 cancel-request 对 completed 任务仍拒绝；新 cv=49 允许补齐停单回执。
            const auto fnCancelReqCmd = [&](uint64_t u64CancelCv, const std::string &strReqKey) {
                return dumpJson(Json{
                    {"op", cmd::kCollectionTaskV2},
                    {"cv", u64CancelCv},
                    {"operation", "cancel-request"},
                    {"project_id", strProject},
                    {"actor_id", strUser},
                    {"session_digest", strSession},
                    {"permission", "data.manage"},
                    {"now_ms", i64NowMs},
                    {"created_at", "2026-12-14T00:00:03Z"},
                    {"idempotency_tenant", strProject},
                    {"idempotency_key", strReqKey},
                    {"idempotency_fingerprint", std::string(64, u64CancelCv >= 49 ? '3' : '4')},
                    {"idempotency_status", 200},
                    {"idempotency_created_at_ms", i64NowMs},
                    {"input",
                     {{"collection_task_id", strTaskId},
                      {"execution_order_id", strOrderCancel},
                      {"execution_order_ref",
                       {{"execution_order_id", strOrderCancel},
                        {"revision", 1},
                        {"sha256", std::string(64, 'd')}}},
                      {"expected_state_version", 4},
                      {"request_id", "req-legacy-check"},
                      {"reason", "补发停单确认"}}}});
            };
            const std::string strLegacyCancel =
                applyCommandForTest(engine, fnCancelReqCmd(cmd::kCollectionTaskV2CommandVersion, "k-creq-18"));
            check(strLegacyCancel.find("\"ok\":false") != std::string::npos &&
                      strLegacyCancel.find("invalid_state") != std::string::npos &&
                      !engine.applyHalted(),
                  "cv18 cancel-request 对 completed 任务保持历史拒绝语义: " + strLegacyCancel);
            const std::string strStrictCancel =
                applyCommandForTest(engine, fnCancelReqCmd(cmd::kRecollectionStrictCloseCommandVersion, "k-creq-49"));
            check(strStrictCancel.find("\"ok\":true") != std::string::npos &&
                      !engine.applyHalted(),
                  "cv49 cancel-request 对 completed 任务允许恢复停单回执: " + strStrictCancel);
        } else {
            check(strCloseRes.find("\"ok\":false") != std::string::npos &&
                      strCloseRes.find("invalid_state") != std::string::npos &&
                      jsAfter.value("status", "") == "in_progress" &&
                      !engine.applyHalted(),
                  "cv49 close 对带 cancel_unconfirmed 复采任务拒绝结项并保持 in_progress: " +
                      strCloseRes);
        }
        engine.stop();
    }

    // 2) 混跑版本门控：上报版本或 peer 版本为 48 时，网关/提交均拒绝带 recollection_allocation 的普通结项（503）。
    const std::string strCv49Raw = dumpJson(Json{
        {"op", cmd::kCollectionTaskV1},
        {"cv", cmd::kRecollectionStrictCloseCommandVersion},
        {"operation", "close"},
        {"input", Json::object()}});
    {
        fs::remove_all(pathCase);
        sp::Config config = makeEngineConfig(pathCase);
        config.m_strNodeId = "node-1";
        config.m_vClusterNodes = {"node-1"};
        DistributedEngine engine(config, manualMetricsComponentsForTest());
        check(engine.start(), "cv49 混跑门控：引擎启动");
        waitEngineLeader(engine, "cv49 混跑门控");
        const int64_t i64GateNowMs = epochMsNow();
        const auto [strUser, strSession] = seedAdminAndSession(
            engine, std::string(32, 'e'), "cv49-gate", i64GateNowMs - 1000,
            i64GateNowMs + 600000);
        fnSeedFixture(engine, strUser);

        setCommandVersionReportForTest(engine, cmd::kQcWorkerReadinessCommandVersion);
        const EngineResult resOld = engine.collectionTaskRequest(
            strProject, strUser, strSession, "close", "key-cv49-mixed-close",
            {{"collection_task_id", strTaskId},
             {"expected_state_version", 3},
             {"episode_ids", Json::array()},
             {"observations", Json::array()},
             {"unavailable", Json::array()},
             {"reason", "mixed version close"}});
        check(resOld.m_nStatus == 503 &&
                  resOld.m_jsBody.value("error", Json::object()).value("code", "") ==
                      "cluster_version_too_old",
              "cv49 混跑门控：peer/report=48 时复采普通结项被网关拒绝（503 "
              "cluster_version_too_old）, actual=" +
                  std::to_string(resOld.m_nStatus) + " " + dumpJson(resOld.m_jsBody));

        const auto optGateReject = commitForTest(engine, strCv49Raw);
        check(optGateReject.has_value() &&
                  sp::parseJsonStrict(*optGateReject, "cv49 gate").value("code", "") ==
                      "cluster_version_too_old",
              "cv49 提交门控：report=48 时 commitForTest 拒绝 cv49 命令");

        setCommandVersionReportForTest(engine, 0);
        const auto optGatePass = commitForTest(engine, strCv49Raw);
        check(!optGatePass.has_value() ||
                  sp::parseJsonStrict(*optGatePass, "cv49 pass").value("code", "") !=
                      "cluster_version_too_old",
              "cv49 提交门控：report=49 时通过版本门控");
        engine.stop();
    }
    {
        fs::remove_all(pathCase);
        sp::Config config = makeEngineConfig(pathCase);
        config.m_strNodeId = "node-1";
        config.m_vClusterNodes = {"node-1", "node-2"};
        DistributedEngine engine(config, manualMetricsComponentsForTest());
        setPeerCommandVersionForTest(engine, "node-2", cmd::kQcWorkerReadinessCommandVersion);
        const auto optPeerReject = commitForTest(engine, strCv49Raw);
        check(optPeerReject.has_value() &&
                  sp::parseJsonStrict(*optPeerReject, "cv49 peer gate").value("code", "") ==
                      "cluster_version_too_old",
              "cv49 peer 门控：node-2=48 时 commitForTest 拒绝 cv49 命令");
        setPeerCommandVersionForTest(engine, "node-2", cmd::kRecollectionStrictCloseCommandVersion);
        const auto optPeerPass = commitForTest(engine, strCv49Raw);
        check(!optPeerPass.has_value() ||
                  sp::parseJsonStrict(*optPeerPass, "cv49 peer pass").value("code", "") !=
                      "cluster_version_too_old",
              "cv49 peer 门控：node-2=49 时通过版本门控");
    }
    fs::remove_all(pathCase);
}

int runEngineCommandVersionUnitTests(const fs::path &pathRoot) {
    testAuthorizationPreservesAtomicPartCommandVersion(pathRoot);
    testAtomicUploadPartVersionGate(pathRoot);
    testAtomicUploadPartActivatedGate(pathRoot);
    testSelectV2ActivatedGate(pathRoot);
    testActivatedAtomicPartConcurrentSubmission(pathRoot);
    // 命令版本与滚动升级（fail-stop）。
    testFeedbackReservationManifestCas(pathRoot);
    // 评审 #2：反馈旧包接管的 cv26 完整校验与 cv25 历史重放/解释水位。
    testFeedbackAdoptParserContracts();
    testFeedbackReservationAdoptApplyIsolation(pathRoot);
    testCommandVersionLegacyReplayDoesNotHalt(pathRoot);
    testReportRetirementAndReadinessDispatch(pathRoot);
    testUnknownOpFailStop(pathRoot);
    testHighCommandVersionFailStop(pathRoot);
    testNoopExemptFromFailStop(pathRoot);
    testCommitGateRejectsWhenPeerVersionOld(pathRoot);
    testSelectProjectV2AndTrainingFreezeCommitGate(pathRoot);
    testCommitGateQuorumAllowsWithAbsentVoter(pathRoot);
    testCommitGateQuorumBaselineAndMajority(pathRoot);
    testCommandVersionAdmissionRefresh(pathRoot);
    testFailStopSurvivesRestart(pathRoot);
    // 按操作标 cv + 最高 cv 水位键与指标。
    testCommandVersionPerOpMinimumNotGlobal(pathRoot);
    testCommandVersionWatermarkAdvancesMonotonicAndIdempotent(pathRoot);
    testCommandVersionWatermarkSnapshotCarry(pathRoot);
    testCommandsMaxVersionMetricPublished(pathRoot);
    // P2：共享提交预检（在途成员配置先于版本门控）+ predecessor_conf_in_flight。
    testPredecessorConfGatePendingAndVersionOrder(pathRoot);
    // P4 B1.3：首次激活的证明/水位原子持久化（仅测试面，不接入运行时）。
    testFirstActivationProofAndWatermarkPersistence(pathRoot);
    // P4 B2.5：真实进程崩溃于 proof+13 与 lastApplied fsync 之间，重启一次性重放且零写入。
    testActivationRestartCrashExactlyOnceNoRewrite(pathRoot);
    // P4 B3.1：激活成对键的离线分类矩阵 + 真实启动拒绝未来水位（12/13）。
    testActivationPairShapeClassifyOffline();
    testStartupRejectsPersistedFutureWatermarks(pathRoot);
    // P4 B3.2：format2/format3 对 proof/水位的字节携带与整体替换（非 provenance）。
    testSnapshotProofWatermarkCarriageAndReplacement(pathRoot);
    // P4 B3.3：proof/水位 ↔ 保留条目/历史上下文 的绑定判定矩阵（纯离线，非 provenance）。
    testActivationBindingVerifyMatrix(pathRoot);
    // P4 B3.4b：MetaState::readActivationPairEvidence 只读成对读取（状态/字节/上限）。
    testReadActivationPairEvidenceStates(pathRoot);
    // P4 B3.5：跨库（MetaState 成对 + 封存 RaftLog）绑定观测折算（仅测试辅助）。
    testCrossStoreBindingObservation(pathRoot);
    // P4 B3.6：运行期节点上的非阻塞证据观测（两把锁试探 + 发布检查点；仅测试）。
    testRunningEvidenceHarnessLocksAndCheckpoint(pathRoot);
    // P4 完成阶段 1c：真实引擎启动重放已提交 cv13 激活、失败矩阵与硬退出重放（仅测试）。
    testCommittedActivationApplyRealStartupAndCrash(pathRoot);
    // P4 完成阶段 2A：私有 retained-only 真实启动（正向到达/落后 + 不受支持现场拒绝）。
    testRetainedOnlyStartupOptIn(pathRoot);
    // P4 阶段 2B1a：本地激活快照见证的绑定、拒绝与清除（仅 RaftLog 测试面）。
    testActivationSnapshotWitnessLocalBinding(pathRoot);
    // cv49 复采严格结项/取消恢复：历史 cv17 重放语义保留、cv49 拦截与混跑门控。
    testRecollectionStrictCloseCv49ReplayAndGate(pathRoot);
    std::cout << (g_nEngineFailures == 0 ? "引擎全部通过" : "引擎存在失败") << ": "
              << g_nEngineChecks << " 项检查，失败 " << g_nEngineFailures << " 项\n";
    return g_nEngineFailures;
}

int main(int nArgc, char **ppszArgv) {
#if defined(__linux__)
    // 激活重启崩溃子进程：以本二进制重入，命中即只跑该路径。
    if (nArgc == 3 && std::string(ppszArgv[1]) == "--activation-restart-crash-child") {
        return runActivationRestartCrashChild(std::filesystem::path(ppszArgv[2]));
    }
    // P4 完成阶段 1c：真实引擎在 proof+13 之后、lastApplied fsync 之前硬退出。
    if (nArgc == 3 && std::string(ppszArgv[1]) == "--committed-activation-crash-child") {
        return runCommittedActivationCrashChild(std::filesystem::path(ppszArgv[2]));
    }
#else
    (void)nArgc;
    (void)ppszArgv;
#endif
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
    return runEngineCommandVersionUnitTests(pathRoot) == 0 ? 0 : 1;
}
