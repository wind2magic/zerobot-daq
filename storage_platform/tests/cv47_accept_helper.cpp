/**
 * @file cv47_accept_helper.cpp
 * @brief CV47 acceptance 的停机取证 helper（只用于测试，不进入生产 API）。
 *
 * 只走现有 bootstrap 入队和停机只读检测，不新增生产路由、不手改 RocksDB 键：
 *
 * 1. `enable-gc-v2 <root>`：在一个**已停止**节点的现有 Raft 库里，用与
 *    `src/engine/bootstrap.cpp:84-109` 完全相同的 `nextAdminQueueSeq()` /
 *    `putAdminQueueEntry()` 路径入队 `cmd::encodeEnableChunkGcV2()`。节点重启后由正常的
 *    admin queue 消费器经 Raft 提交，不由本工具直接写 marker。
 * 2. `report-quota <root> <project_id>`：对一个**已停止且已追平**的节点做只读
 *    `MetaState` 打开，按 canonical `lineage/quota/<seg(project)>` 读取 reports 计数。
 *    不创建/修复数据库，不写任何键。
 * 3. `gc-v2-status <root>`：同一只读路径读取 `chunkGcV2Enabled()`，供“停机、已追平
 *    voter”上确认 marker，而不是依赖只读 HTTP 能力面。
 * 4. `chunk-record <root> <chunk_id>`：同一只读路径读取 `MetaState::getChunk()`，输出
 *    权威 `replicas/generation/length/state`，供 quorum/507 用例核对“记录副本集 ==
 *    实际文件持有者”，而不是只凭本机文件猜测。
 * 5. `hold-targets <root> <blob_id>`：同一只读路径读取 `keyObjectChunk(blob,0)` 的
 *    hold 值，输出 `target_replicas`，供判断 2 副本报告是否缺第三目标的 fresh proof。
 * 6. `retire-status <root> <blob_id>`：同一只读路径核对 owner、退役记录和该代 GC 待办。
 *
 * 失败时输出 `{"ok":false,...}` 并返回 1；参数错误返回 2。节点未停止时 RocksDB 锁会让
 * 打开失败，调用方必须把该节点停机后再调用。
 *
 * 构建：由 BUILD_TESTING 下的 `cv47_accept_helper` 目标构建（链接 `sp_core`，沿用仓库
 * 警告 flags）。共享 CMake 不在本 lane 修改；目标定义见 scratch patch
 * `/tmp/opencode/cv47-helper-build/cv47_cmake.patch`：
 *
 *   cmake -S . -B build -DBUILD_TESTING=ON
 *   cmake --build build --target cv47_accept_helper
 *
 * 产物通常在 `build/cv47_accept_helper`；用 `SP_TEST_CV47_HELPER_BIN` 指向它。
 */

#include <cstdint>
#include <exception>
#include <iostream>
#include <optional>
#include <string>

#include "common/config.h"
#include "common/jsonutil.h"
#include "engine/command.h"
#include "engine/keycodec.h"
#include "engine/lineage_report_ownership.h"
#include "engine/lineage_report_retire.h"
#include "engine/metastate.h"
#include "engine/raftlog.h"
#include "engine/types.h"

namespace {

namespace ownership = sp::engine::lineage_report_ownership;
namespace retire = sp::engine::lineage_report_retire;

sp::Config helperConfig(const std::string &strRoot) {
    sp::Config config;
    config.m_pathRoot = strRoot;
    return config;
}

void printJson(const sp::Json &js) {
    std::cout << sp::dumpJson(js) << "\n";
}

int usage() {
    std::cerr << "usage:\n"
              << "  cv47_accept_helper enable-gc-v2 <root>\n"
              << "  cv47_accept_helper gc-v2-status <root>\n"
              << "  cv47_accept_helper report-quota <root> <project_id>\n"
              << "  cv47_accept_helper chunk-record <root> <chunk_id>\n"
              << "  cv47_accept_helper hold-targets <root> <blob_id>\n"
              << "  cv47_accept_helper retire-status <root> <blob_id>\n";
    return 2;
}

}  // namespace

int main(int argc, char **argv) {
    if (argc < 3) {
        return usage();
    }
    const std::string strMode = argv[1];
    const std::string strRoot = argv[2];
    try {
        if (strMode == "enable-gc-v2") {
            // 与 bootstrap.cpp 的 enqueueAdminCommand 同形：只入队，不直写 MetaState。
            sp::engine::RaftLog raftLog(helperConfig(strRoot), "cv47-accept-helper");
            raftLog.open();
            const uint64_t u64Seq = raftLog.nextAdminQueueSeq();
            const std::string strCommand = sp::engine::cmd::encodeEnableChunkGcV2();
            if (!raftLog.putAdminQueueEntry(u64Seq, strCommand)) {
                raftLog.close();
                printJson({{"ok", false}, {"error", "put_admin_queue_entry_failed"}});
                return 1;
            }
            raftLog.close();
            printJson({{"ok", true},
                       {"op", sp::engine::cmd::kEnableChunkGcV2},
                       {"seq", u64Seq}});
            return 0;
        }
        if (strMode == "gc-v2-status") {
            sp::engine::MetaState meta(helperConfig(strRoot), "cv47-accept-helper");
            meta.openReadOnly();
            const bool bEnabled = meta.chunkGcV2Enabled();
            meta.close();
            printJson({{"ok", true}, {"chunk_gc_v2_enabled", bEnabled}});
            return 0;
        }
        if (strMode == "chunk-record") {
            if (argc < 4) {
                return usage();
            }
            const std::string strChunkId = argv[3];
            sp::engine::MetaState meta(helperConfig(strRoot), "cv47-accept-helper");
            meta.openReadOnly();
            const std::optional<sp::engine::ChunkRecord> optChunk =
                meta.getChunk(strChunkId);
            meta.close();
            if (!optChunk.has_value()) {
                printJson({{"ok", false}, {"error", "chunk_missing"}});
                return 1;
            }
            sp::Json jsReplicas = sp::Json::array();
            for (const std::string &strReplica : optChunk->m_vReplicaNodes) {
                jsReplicas.push_back(strReplica);
            }
            printJson({{"ok", true},
                       {"chunk_id", optChunk->m_strChunkId},
                       {"sha256", optChunk->m_strSha256},
                       {"replicas", jsReplicas},
                       {"generation", optChunk->m_u64Generation},
                       {"length", optChunk->m_u64Length},
                       {"state", sp::engine::chunkStateName(optChunk->m_eState)}});
            return 0;
        }
        if (strMode == "hold-targets") {
            if (argc < 4) {
                return usage();
            }
            const std::string strBlobId = argv[3];
            sp::engine::MetaState meta(helperConfig(strRoot), "cv47-accept-helper");
            meta.openReadOnly();
            const std::optional<std::string> optHold = meta.getGeneric(
                sp::engine::MetaState::cfMeta(),
                sp::engine::keyObjectChunk(strBlobId, 0));
            meta.close();
            if (!optHold.has_value()) {
                printJson({{"ok", false}, {"error", "hold_missing"}});
                return 1;
            }
            const sp::Json jsHold = sp::parseJsonStrict(*optHold, "object hold");
            printJson({{"ok", true},
                       {"target_replicas", jsHold.value("target_replicas", sp::Json::array())},
                       {"chunk_id", jsHold.value("chunk_id", std::string())},
                       {"generation", jsHold.value("generation", 0ULL)}});
            return 0;
        }
        if (strMode == "retire-status") {
            if (argc != 4) {
                return usage();
            }
            const std::string strBlobId = argv[3];
            sp::engine::MetaState meta(helperConfig(strRoot), "cv47-accept-helper");
            meta.openReadOnly();
            const auto optOwnerRaw = meta.getGeneric(
                sp::engine::MetaState::cfMeta(), ownership::ownerKey(strBlobId));
            const auto optRetireRaw = meta.getGeneric(
                sp::engine::MetaState::cfMeta(), retire::retireKey(strBlobId));
            const auto optOwner = optOwnerRaw ? ownership::decodeOwnerRecord(*optOwnerRaw)
                                             : std::nullopt;
            const auto optRetire = optRetireRaw ? retire::decodeRetireRecord(*optRetireRaw)
                                               : std::nullopt;
            if (!optOwner || !optRetire || optOwner->m_strBlobId != strBlobId ||
                optRetire->m_strBlobId != strBlobId ||
                optOwner->m_strProjectId != optRetire->m_strProjectId ||
                optOwner->m_strOwnerId != optRetire->m_strQueryId ||
                optOwner->m_u64Generation != optRetire->m_u64OwnerGeneration) {
                printJson({{"ok", false}, {"error", "retire_identity_missing_or_mismatched"}});
                return 1;
            }
            const bool bPending = meta.getGeneric(
                sp::engine::MetaState::cfChunks(), sp::engine::keyChunkGcPending(
                    optRetire->m_strChunkId, optRetire->m_u64ChunkGeneration)).has_value();
            meta.close();
            printJson({{"ok", true},
                       {"query_id", optRetire->m_strQueryId},
                       {"chunk_id", optRetire->m_strChunkId},
                       {"generation", optRetire->m_u64ChunkGeneration},
                       {"targets", optRetire->m_vTargetReplicas},
                       {"owner_state", optOwner->m_strState},
                       {"retire_state", optRetire->m_strState},
                       {"pending", bPending}});
            return 0;
        }
        if (strMode == "report-quota") {
            if (argc < 4) {
                return usage();
            }
            const std::string strProject = argv[3];
            sp::engine::MetaState meta(helperConfig(strRoot), "cv47-accept-helper");
            meta.openReadOnly();
            const std::string strKey =
                "lineage/quota/" + sp::engine::encodeSegment(strProject);
            const std::optional<std::string> optRaw =
                meta.getGeneric(sp::engine::MetaState::cfMeta(), strKey);
            meta.close();
            if (!optRaw.has_value()) {
                printJson({{"ok", true},
                           {"present", false},
                           {"reports", 0},
                           {"active_imports", 0}});
                return 0;
            }
            const sp::Json jsQuota = sp::parseJsonStrict(*optRaw, "lineage quota");
            if (!jsQuota.is_object()) {
                printJson({{"ok", false}, {"error", "quota_not_object"}});
                return 1;
            }
            printJson({{"ok", true},
                       {"present", true},
                       {"reports", jsQuota.value("reports", 0ULL)},
                       {"active_imports", jsQuota.value("active_imports", 0ULL)}});
            return 0;
        }
        return usage();
    } catch (const std::exception &errorException) {
        printJson({{"ok", false}, {"error", errorException.what()}});
        return 1;
    }
}
