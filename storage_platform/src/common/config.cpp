/**
 * @file config.cpp
 * @brief 从环境变量构建 Config，并在启动期拒绝不安全或互相矛盾的取值。
 *
 * 约束：
 *   - 校验失败抛 Error(0, "config")；状态 0 表示不映射为 HTTP 响应。
 *   - 非回环监听必须配 TLS_CERT/TLS_KEY；非回环节点 RPC 必须有双向 TLS 证书。
 *   - 比例取值落在 [0,1)，且 MIN_FREE_RATIO 不得大于 WARN_FREE_RATIO。
 *   - 只读环境变量，不读配置文件，不写任何运行状态。
 */

#include "common/config.h"

#include <algorithm>
#include <cstdlib>
#include <stdexcept>
#include <vector>

#include "common/annotation.h"
#include "common/error.h"
#include "common/netaddr.h"
#include "common/pathcheck.h"
#include "common/timeutil.h"

namespace sp {
namespace {

// 配置错误不是 HTTP 响应：状态 0 表示仅用于启动失败与日志定位。
Error configError(const std::string &strMessage) {
    return Error(0, "config", strMessage);
}

// 回环地址判定：仅回环允许明文节点 RPC（单机/测试）。
bool isLoopbackHost(const std::string &strHost) {
    return strHost == "127.0.0.1" || strHost == "::1" || strHost == "localhost";
}

// 判断 TRUSTED_PROXIES 的项是否等于"信任任意对端"。
//
// - /0 覆盖该族全部地址；0.0.0.0 与 :: 这类未指定地址作为可信对端同样无意义。
// - 两者都等于信任任意对端：客户端可伪造 X-Forwarded-For，绕过 IP 限流并污染审计来源。
// - 单地址按 canonicalizeIp 后的文本比较，0:0:0:0:0:0:0:0 之类的写法绕不过去。
bool isTrustAnyProxy(const std::string &strProxy) {
    const size_t nSlash = strProxy.find('/');
    if (nSlash == std::string::npos) {
        const std::string strCanonical = canonicalizeIp(strProxy);
        return strCanonical == "0.0.0.0" || strCanonical == "::";
    }
    // 前缀位数：项已通过 isIpCidr 校验，这里只需识别数值 0（兼容 "0"、"00"、"000"）。
    int nBits = 0;
    for (size_t nIndex = nSlash + 1; nIndex < strProxy.size(); ++nIndex) {
        const char ch = strProxy[nIndex];
        if (ch < '0' || ch > '9') {
            return false;
        }
        nBits = nBits * 10 + (ch - '0');
        if (nBits > 128) {
            return false;
        }
    }
    return nBits == 0;
}

// 读取环境变量；未设置或为空串时返回回退值。
std::string envRaw(const char *szKey, const std::string &strFallback) {
    const char *szValue = std::getenv(szKey);
    if (szValue == nullptr || *szValue == '\0') {
        return strFallback;
    }
    return szValue;
}

// 读取整数配置并校验闭区间 [nLow, nHigh]，越界抛 configError。
int envInt(const char *szKey, int nFallback, int nLow, int nHigh) {
    const std::string strRaw = envRaw(szKey, std::to_string(nFallback));
    const uint64_t u64Value = parseUint64(strRaw, szKey);
    if (u64Value < static_cast<uint64_t>(nLow) || u64Value > static_cast<uint64_t>(nHigh)) {
        throw configError(std::string(szKey) + " 超出允许范围 [" + std::to_string(nLow) + ", " +
                          std::to_string(nHigh) + "]");
    }
    return static_cast<int>(u64Value);
}

// 读取 64 位无符号整数配置并校验闭区间，越界抛 configError。
uint64_t envUint64(const char *szKey, uint64_t u64Fallback, uint64_t u64Low, uint64_t u64High) {
    const std::string strRaw = envRaw(szKey, std::to_string(u64Fallback));
    const uint64_t u64Value = parseUint64(strRaw, szKey);
    if (u64Value < u64Low || u64Value > u64High) {
        throw configError(std::string(szKey) + " 超出允许范围");
    }
    return u64Value;
}

// 把逗号分隔的配置项拆成列表。
//
// - 去首尾空白、忽略空项，超过 nMaxItems 直接报错。
// - 排序后去重：节点顺序稳定，放置与 Raft 成员判定不受输入顺序影响。
std::vector<std::string> splitCsv(const std::string &strRaw, size_t nMaxItems) {
    std::vector<std::string> vOut;
    size_t nStart = 0;
    while (nStart <= strRaw.size()) {
        const size_t nEnd = strRaw.find(',', nStart);
        const size_t nStop = nEnd == std::string::npos ? strRaw.size() : nEnd;
        const size_t nFirst = strRaw.find_first_not_of(" \t", nStart);
        if (nFirst != std::string::npos && nFirst < nStop) {
            const size_t nLast = strRaw.find_last_not_of(" \t", nStop - 1);
            vOut.push_back(strRaw.substr(nFirst, nLast - nFirst + 1));
        }
        if (nEnd == std::string::npos) {
            break;
        }
        nStart = nEnd + 1;
    }
    if (vOut.size() > nMaxItems) {
        throw configError("列表项过多（上限 " + std::to_string(nMaxItems) + "）");
    }
    std::sort(vOut.begin(), vOut.end());
    vOut.erase(std::unique(vOut.begin(), vOut.end()), vOut.end());
    return vOut;
}

// 解析 "node-1=host:port,node-2=host:port" 为 (节点 ID, 端点) 列表，格式不符即报错。
std::vector<std::pair<std::string, std::string>> parseNodeEndpoints(const std::string &strRaw) {
    std::vector<std::pair<std::string, std::string>> vOut;
    for (const std::string &strItem : splitCsv(strRaw, 256)) {
        const size_t nEq = strItem.find('=');
        if (nEq == std::string::npos || nEq == 0 || nEq + 1 >= strItem.size()) {
            throw configError("CLUSTER_NODE_ENDPOINTS 项格式应为 node_id=host:port: " + strItem);
        }
        vOut.emplace_back(strItem.substr(0, nEq), strItem.substr(nEq + 1));
    }
    return vOut;
}

// 读取比例配置，要求落在 [0,1)；解析失败或越界即抛 configError。
double envRatio(const char *szKey, double dFallback) {
    const std::string strRaw = envRaw(szKey, std::to_string(dFallback));
    double dValue = 0.0;
    try {
        dValue = std::stod(strRaw);
    } catch (const std::exception &) {
        throw configError(std::string(szKey) + " 不是合法比例");
    }
    if (dValue < 0.0 || dValue >= 1.0) {
        throw configError("比例必须在 [0, 1) 内");
    }
    return dValue;
}

}  // namespace

bool Config::loopbackOnly() const {
    // 只有两个字面量算回环：localhost 之类的名称在配置阶段已被 LISTEN_ADDRESS 校验挡掉。
    return m_strListenAddress == "127.0.0.1" || m_strListenAddress == "::1";
}

Config Config::fromEnv() {
    Config config;
    config.m_pathRoot = envRaw("STORAGE_ROOT", "/var/lib/storage-platform");
    // 分布式引擎集群（唯一的存储后端）。
    config.m_strClusterId = envRaw("CLUSTER_ID", "sp-cluster");
    config.m_strNodeId = envRaw("NODE_ID", "node-1");
    // RAFT_SEED_MODE：显式外部策略。未设置或空白 -> kAutomatic；只认识 bootstrap 与
    // join-learner 两个精确取值，其它非空值一律启动期拒绝（不静默降级成默认行为）。
    // 采用本文件的通行环境变量风格：未设置/空串按缺省处理，空白按 trim 后判定。
    {
        const std::string strModeRaw = envRaw("RAFT_SEED_MODE", "");
        const size_t nModeFirst = strModeRaw.find_first_not_of(" \t");
        const size_t nModeLast = strModeRaw.find_last_not_of(" \t");
        const std::string strMode =
            nModeFirst == std::string::npos
                ? std::string()
                : strModeRaw.substr(nModeFirst, nModeLast - nModeFirst + 1);
        if (strMode.empty()) {
            config.m_eRaftSeedMode = RaftSeedMode::kAutomatic;
        } else if (strMode == "bootstrap") {
            config.m_eRaftSeedMode = RaftSeedMode::kBootstrap;
        } else if (strMode == "join-learner") {
            config.m_eRaftSeedMode = RaftSeedMode::kJoinLearner;
        } else {
            throw configError("RAFT_SEED_MODE 只能是 bootstrap 或 join-learner: " + strMode);
        }
    }
    config.m_vClusterNodes = splitCsv(envRaw("CLUSTER_NODES", config.m_strNodeId.c_str()), 256);
    if (config.m_vClusterNodes.empty()) {
        config.m_vClusterNodes.push_back(config.m_strNodeId);
    }
    // 本节点必须在集群节点列表中：否则副本放置会漏掉自身。
    if (std::find(config.m_vClusterNodes.begin(), config.m_vClusterNodes.end(),
                   config.m_strNodeId) == config.m_vClusterNodes.end()) {
        throw configError("NODE_ID 必须包含在 CLUSTER_NODES 中");
    }
    if (config.m_eRaftSeedMode == RaftSeedMode::kJoinLearner) {
        // join-learner 需要 Raft 能把**其它** ID 播成投票者、把自身播成唯一 learner。
        // - CLUSTER_NODES 必须**显式**配置：空值会回退成"只有 NODE_ID"，没有可用投票者。
        // - 上面的包含校验已保证自身在列（当前放置逻辑始终要求 NODE_ID 在 CLUSTER_NODES）。
        // - 必须至少有一个不同于自身的 ID：否则播种出的配置没有任何投票者。
        // - splitCsv 已排序去重并丢弃空项，因此"仅自身/重复/空白"都会在这里被拒绝。
        // - 不在本层做任何把自身提升为投票者的动作：join-learner 下自身始终是 learner。
        const char *szClusterNodesRaw = std::getenv("CLUSTER_NODES");
        const bool bClusterNodesGiven =
            szClusterNodesRaw != nullptr && *szClusterNodesRaw != '\0';
        const bool bHasOtherNode =
            std::any_of(config.m_vClusterNodes.begin(), config.m_vClusterNodes.end(),
                        [&config](const std::string &strPeer) {
                            return strPeer != config.m_strNodeId;
                        });
        if (!bClusterNodesGiven || !bHasOtherNode) {
            throw configError(
                "RAFT_SEED_MODE=join-learner 要求显式配置 CLUSTER_NODES，且除本节点外至少有"
                "一个其他节点（其余作为投票者）");
        }
    }
    config.m_strNodeRpcAddress = envRaw("NODE_RPC_ADDRESS", "127.0.0.1");
    config.m_nNodeRpcPort = envInt("NODE_RPC_PORT", 9090, 1, 65535);
    config.m_vNodeEndpoints = parseNodeEndpoints(envRaw("CLUSTER_NODE_ENDPOINTS", ""));
    for (const std::string &strNode : config.m_vClusterNodes) {
        // 每个节点都必须有 RPC 端点：否则复制无法建立长连接。
        if (std::find_if(config.m_vNodeEndpoints.begin(), config.m_vNodeEndpoints.end(),
                          [&strNode](const auto &pairEntry) {
                              return pairEntry.first == strNode;
                          }) == config.m_vNodeEndpoints.end() &&
            strNode != config.m_strNodeId) {
            throw configError("CLUSTER_NODE_ENDPOINTS 缺少节点端点: " + strNode);
        }
    }
    config.m_strClusterCaCert = envRaw("CLUSTER_CA_CERT", "");
    config.m_strNodeCert = envRaw("NODE_CERT", "");
    config.m_strNodeKey = envRaw("NODE_KEY", "");
    if (config.m_strNodeCert.empty() != config.m_strNodeKey.empty()) {
        throw configError("NODE_CERT 与 NODE_KEY 必须同时配置");
    }
    // 非回环节点 RPC 监听必须启用节点双向 TLS（§5）。
    if (!config.m_strNodeCert.empty() && config.m_strClusterCaCert.empty()) {
        throw configError("配置节点证书时必须同时提供 CLUSTER_CA_CERT");
    }
    // 非回环的节点 RPC 监听必须启用节点双向 TLS：否则节点间复制与日志传输
    // 明文可被窃听或篡改，攻击者能伪造副本 durable 应答。
    if (!isLoopbackHost(config.m_strNodeRpcAddress) && config.m_strNodeCert.empty()) {
        throw configError("非回环 NODE_RPC_ADDRESS 必须配置 NODE_CERT/NODE_KEY 与 CLUSTER_CA_CERT");
    }
    config.m_u64RepairBandwidthBytesPerSec =
        envUint64("REPAIR_BANDWIDTH_BYTES_PER_SEC", 0, 0, 1ULL << 50);
    // 自动 Placement 总预算：0（默认）关闭自动放置；开启后生效带宽由运行期按
    // floor(预算*30/100) 计算，并仅在修复上限 >0 时取较小值。
    config.m_u64PlacementBandwidthBudgetBytesPerSec =
        envUint64("PLACEMENT_BANDWIDTH_BUDGET_BYTES_PER_SEC", 0, 0, 1ULL << 50);
    // 周期 scrub 的读取带宽：与修复带宽独立。范围 1–2^50（不提供不限速，
    // 保证巡检始终不挤占前台 IO），默认 16 MiB/s。
    config.m_u64ScrubBandwidthBytesPerSec =
        envUint64("SCRUB_BANDWIDTH_BYTES_PER_SEC", 16ULL << 20, 1, 1ULL << 50);
    // 已校验缓存：存活期与条目上限，均有界。
    config.m_nChunkVerifyCacheTtlSeconds =
        envInt("CHUNK_VERIFY_CACHE_TTL_SECONDS", 300, 1, 86400);
    config.m_nChunkVerifyCacheEntries =
        static_cast<size_t>(envUint64("CHUNK_VERIFY_CACHE_ENTRIES", 4096, 1, 1048576));
    config.m_strListenAddress = envRaw("LISTEN_ADDRESS", "127.0.0.1");
    // 监听器只接受 IP 字面量；server::start() 使用 inet_pton，不会解析主机名。
    // 在配置阶段拒绝 localhost/任意 DNS 名称，避免配置已通过但服务启动到 bind
    // 才失败，且避免不同节点对同一名称解析出不同地址。
    if (!isIpLiteral(config.m_strListenAddress)) {
        throw configError("LISTEN_ADDRESS 必须是 IPv4/IPv6 字面量: " +
                          config.m_strListenAddress);
    }
    config.m_nPort = envInt("PORT", 8080, 1, 65535);
    config.m_strTlsCert = envRaw("TLS_CERT", "");
    config.m_strTlsKey = envRaw("TLS_KEY", "");
    config.m_strMetricsToken = envRaw("METRICS_TOKEN", "");
    // 样例占位值是公开字符串，原样带入生产等于 /metrics 无鉴权；在启动期拒绝，
    // 而不是等到部署后才发现。
    if (config.m_strMetricsToken == "CHANGE_ME_metrics_token") {
        throw configError(
            "METRICS_TOKEN 不得使用样例占位值 'CHANGE_ME_metrics_token'，"
            "请替换为随机生成的强令牌（openssl rand -hex 32）");
    }
    config.m_strCorsAllowedOrigin = envRaw("CORS_ALLOWED_ORIGIN", "");

    config.m_nConnectionLimit = envInt("CONNECTION_LIMIT", 64, 1, 4096);
    // 0 表示不限（排查用）；默认低于 CONNECTION_LIMIT，单个来源无法占满线程池，
    // 又高于正常客户端的并发连接峰值（避免误拒合法连接）。
    config.m_nMaxConnectionsPerIp = envInt("MAX_CONNECTIONS_PER_IP", 48, 0, 4096);
    config.m_nFileWorkers = envInt("WORKERS", 8, 1, 256);
    config.m_nFileQueue = envInt("QUEUE_SIZE", 64, 1, 65536);
    config.m_nUploadConcurrency = envInt("UPLOAD_CONCURRENCY", 4, 1, 1024);
config.m_nDownloadConcurrency = envInt("DOWNLOAD_CONCURRENCY", 16, 1, 4096);
    // §8.4：登录约占 64 MiB，必须能配上限，否则并发登录可打满内存。
    config.m_nLoginConcurrency = envInt("WEB_LOGIN_CONCURRENCY", 8, 1, 256);

    config.m_u64PartSize = envUint64("PART_SIZE", 64ULL << 20, 1ULL << 20, 1ULL << 30);
    config.m_u64MaxFileSize = envUint64("MAX_FILE_SIZE", 1ULL << 40, 1ULL, 1ULL << 50);
    config.m_u64MaxParts = envUint64("MAX_PARTS", 16384, 1, 1U << 24);
    config.m_nMaxManifestEntries =
        static_cast<size_t>(envUint64("MAX_MANIFEST_ENTRIES", 10000, 1, 1000000));
    config.m_nMaxJsonBytes =
        static_cast<size_t>(envUint64("MAX_JSON_BYTES", 8ULL << 20, 4096, 1ULL << 30));
    config.m_nBodyMemoryLimit =
        static_cast<size_t>(envUint64("BODY_MEMORY_LIMIT", 1ULL << 20, 4096, 1ULL << 30));

    config.m_dWarnFreeRatio = envRatio("WARN_FREE_RATIO", 0.15);
    config.m_dMinFreeRatio = envRatio("MIN_FREE_RATIO", 0.10);
    if (config.m_dMinFreeRatio > config.m_dWarnFreeRatio) {
        throw std::runtime_error("MIN_FREE_RATIO 不能大于 WARN_FREE_RATIO");
    }

    config.m_nIdleTimeoutSeconds = envInt("IDLE_TIMEOUT_SECONDS", 60, 1, 86400);
    config.m_nHeaderTimeoutSeconds = envInt("HEADER_TIMEOUT_SECONDS", 10, 1, 86400);
    config.m_nHandshakeTimeoutSeconds = envInt("HANDSHAKE_TIMEOUT_SECONDS", 10, 1, 300);
    config.m_nReceiveTimeoutSeconds = envInt("RECEIVE_TIMEOUT_SECONDS", 900, 1, 86400);
    config.m_nResponseTimeoutSeconds = envInt("RESPONSE_TIMEOUT_SECONDS", 900, 1, 86400);
    config.m_nShutdownGraceSeconds = envInt("SHUTDOWN_GRACE_SECONDS", 10, 0, 3600);

    config.m_nUploadTtlDays = envInt("UPLOAD_TTL_DAYS", 7, 1, 3650);
    config.m_nUploadTtlSeconds = envInt("UPLOAD_TTL_SECONDS", 0, 0, 315360000);
    config.m_nVersionRetentionDays = envInt("VERSION_RETENTION_DAYS", 7, 0, 3650);
config.m_nVersionRetentionSeconds = envInt("VERSION_RETENTION_SECONDS", 0, 0, 315360000);
    config.m_nIdempotencyTtlSeconds = envInt("IDEMPOTENCY_TTL_SECONDS", 604800, 1, 315360000);
    // 0 是默认值且表示"不回收"，因此下界必须是 0 而不是 1。
    config.m_nAdminAuditRetentionDays = envInt("ADMIN_AUDIT_RETENTION_DAYS", 0, 0, 3650);
    config.m_nExpireSweepSeconds = envInt("EXPIRE_SWEEP_SECONDS", 300, 1, 86400);
    config.m_nMetricsRefreshSeconds = envInt("METRICS_REFRESH_SECONDS", 5, 1, 300);
    config.m_nAssemblingTtlSeconds = envInt("ASSEMBLING_TTL_SECONDS", 3600, 1, 315360000);
    config.m_nAssemblyLeaseSeconds = envInt("UPLOAD_ASSEMBLY_LEASE_SECONDS", 30, 1, 3600);
    // 续期节奏必须早于租约到期：取 min(配置值, lease/3) 且至少 1 秒，保证"租约失效前
    // 至少还有两次续期机会"。否则正常装配会被自己的租约判成失效，接管时把活干两遍。
    config.m_nAssemblyRenewSeconds =
        std::min(envInt("UPLOAD_ASSEMBLY_RENEW_SECONDS", 10, 1, 3600),
                 std::max(1, config.m_nAssemblyLeaseSeconds / 3));
    config.m_nGcGraceSeconds = envInt("GC_GRACE_SECONDS", 3600, 1, 86400);
    config.m_u64SnapshotThreshold =
        envUint64("SNAPSHOT_THRESHOLD", 10000, 100, 10000000);
    config.m_u64SnapshotMinIntervalMs =
        envUint64("SNAPSHOT_MIN_INTERVAL_MS", 60000, 1000, 3600000);
    // 分块快照块大小：64 KiB–2 MiB，默认 2 MiB。范围与设计裁决一致，
    // 超出范围直接配置失败（避免把 gRPC 消息上限打穿或产出病态小包）。
    config.m_u64SnapshotChunkBytes =
        envUint64("SNAPSHOT_CHUNK_BYTES", 2ULL << 20, 64ULL << 10, 2ULL << 20);
    // 发送侧快照格式门控：默认 2（旧方法），只允许 2 或 3。
    // 接收侧不受此开关影响：它必须无开关地兼容旧 InstallSnapshot 与新的分块方法。
    config.m_u32SnapshotSendFormat =
        static_cast<uint32_t>(envUint64("SNAPSHOT_SEND_FORMAT", 2, 2, 3));
    config.m_nConversionLeaseSeconds = envInt("CONVERSION_LEASE_SECONDS", 600, 5, 86400);
    config.m_nConversionMaxAttempts = envInt("CONVERSION_MAX_ATTEMPTS", 3, 1, 100);

    // ---- 时间标注（docs/lerobot-annotation-design.md §4/§5）----
    config.m_nAnnotationLeaseSeconds = envInt("ANNOTATION_LEASE_SECONDS", 90, 30, 3600);
    config.m_nAnnotationMaxLabels = envInt("ANNOTATION_MAX_LABELS", 64, 1, 1024);
    config.m_nAnnotationMaxEvents = envInt("ANNOTATION_MAX_EVENTS_PER_EPISODE", 500, 1, 10000);
    config.m_nAnnotationMaxNoteBytes = envInt("ANNOTATION_MAX_NOTE_BYTES", 512, 1, 65536);
    config.m_nAnnotationMaxDraftBytes = static_cast<size_t>(
        envUint64("ANNOTATION_MAX_DRAFT_BYTES", 1ULL << 20, 4096, 32ULL << 20));
    config.m_nAnnotationMaxEpisodes = envInt("ANNOTATION_MAX_EPISODES", 1000, 1, 100000);
    config.m_u64AnnotationMediaMaxRangeBytes =
        envUint64("ANNOTATION_MEDIA_MAX_RANGE_BYTES", 8ULL << 20, 64ULL << 10, 256ULL << 20);
    config.m_u64AnnotationPreviewIndexMaxBytes =
        envUint64("ANNOTATION_PREVIEW_INDEX_MAX_BYTES", 8ULL << 20, 64ULL << 10, 256ULL << 20);
    // 标注 JSONL 在源包中的命名空间前缀（§4.3）：必须是相对前缀、以 '/' 结尾，
    // 不含 ".." 与反斜杠，避免越出包内命名空间。
    config.m_strAnnotationPathPrefix =
        envRaw("ANNOTATION_PATH_PREFIX", "annotations/lerobot_events/v1/");
    if (config.m_strAnnotationPathPrefix.empty() ||
        config.m_strAnnotationPathPrefix.front() == '/' ||
        config.m_strAnnotationPathPrefix.back() != '/' ||
        config.m_strAnnotationPathPrefix.find("..") != std::string::npos ||
        config.m_strAnnotationPathPrefix.find('\\') != std::string::npos) {
        throw configError(
            "ANNOTATION_PATH_PREFIX 必须是以 / 结尾的相对前缀，且不含 .. 或反斜杠");
    }
    // v2 命名空间（标注设计 §4.2"需支持 v1/v2 双路径"；方案 §11.8）：缺省由 v1 前缀推导，
    // ANNOTATION_PATH_PREFIX_V2 可单独覆盖；校验口径与 v1 完全一致，非法同样启动期拒绝。
    config.m_strAnnotationPathPrefixV2 =
        envRaw("ANNOTATION_PATH_PREFIX_V2",
               annotationPathPrefixV2(config.m_strAnnotationPathPrefix));
    if (config.m_strAnnotationPathPrefixV2.empty() ||
        config.m_strAnnotationPathPrefixV2.front() == '/' ||
        config.m_strAnnotationPathPrefixV2.back() != '/' ||
        config.m_strAnnotationPathPrefixV2.find("..") != std::string::npos ||
        config.m_strAnnotationPathPrefixV2.find('\\') != std::string::npos) {
        throw configError(
            "ANNOTATION_PATH_PREFIX_V2 必须是以 / 结尾的相对前缀，且不含 .. 或反斜杠");
    }

    config.m_strLogPath = envRaw("LOG_PATH", "");
    config.m_strAuditLogPath = envRaw("AUDIT_LOG_PATH", "");

    // ---- Web 用户会话与账号登录（docs/ui-username-password-auth-design.md §3.4）----
config.m_nWebSessionIdleSeconds = envInt("WEB_SESSION_IDLE_SECONDS", 1800, 300, 86400);
    // §8：会话过期/撤销后的回收宽限期（0 表示下次扫描即回收）。
    config.m_nWebSessionGcGraceSeconds =
        envInt("WEB_SESSION_GC_GRACE_SECONDS", 3600, 0, 86400);
    config.m_nWebSessionAbsoluteSeconds =
        envInt("WEB_SESSION_ABSOLUTE_SECONDS", 28800, 3600, 86400);
    config.m_nWebProgramSessionSeconds = envInt("WEB_PROGRAM_SESSION_SECONDS", 3600, 900, 28800);
    config.m_nWebLoginMaxFailures = envInt("WEB_LOGIN_MAX_FAILURES", 5, 1, 20);
    config.m_nWebLoginLockSeconds = envInt("WEB_LOGIN_LOCK_SECONDS", 900, 60, 86400);
    // WEB_LOGIN_RATE_LIMIT 形式为 "<count>/min"（如 10/min）。
    {
        const std::string strRaw = envRaw("WEB_LOGIN_RATE_LIMIT", "10/min");
        const size_t nSlash = strRaw.find('/');
        if (nSlash == std::string::npos || strRaw.substr(nSlash + 1) != "min") {
            throw configError("WEB_LOGIN_RATE_LIMIT 格式应为 <count>/min");
        }
        config.m_nWebLoginRateLimit =
            envInt("WEB_LOGIN_RATE_LIMIT_COUNT", std::stoi(strRaw.substr(0, nSlash)), 1, 1000);
    }
    config.m_strWebAuthCookieName = envRaw("WEB_AUTH_COOKIE_NAME", "sp_web_session");
    {
        // §3.4：默认名之外支持显式 opt-in 的 __Host- 前缀，子域无法设置或覆盖该前缀
        // 的 Cookie，可挡同站子域种同名 Cookie 的会话固定变体。
        // - 后缀与默认名同一字符集与长度上限（32）。
        // - 改名后旧名立即失效：必须重新登录，两个名字并存等于绕过 __Host 边界。
        std::string strSuffix = config.m_strWebAuthCookieName;
        if (strSuffix.starts_with("__Host-")) {
            strSuffix.erase(0, 7);
        }
        const bool bValidChars =
            !strSuffix.empty() && strSuffix.size() <= 32 &&
            std::all_of(strSuffix.begin(), strSuffix.end(), [](char cChar) {
                return (cChar >= 'A' && cChar <= 'Z') || (cChar >= 'a' && cChar <= 'z') ||
                       (cChar >= '0' && cChar <= '9') || cChar == '_';
            });
        if (!bValidChars) {
            throw configError(
                "WEB_AUTH_COOKIE_NAME 只能是 [A-Za-z0-9_]{1,32}，或 __Host- 加该后缀");
        }
    }
    // TRUSTED_PROXIES（§8.3）：反代后按 X-Forwarded-For 取真实来源。
    // 每一项必须是 IP 或 CIDR。写错就等于限流键失真，因此在启动期拒绝，不静默跳过。
    config.m_vTrustedProxies = splitCsv(envRaw("TRUSTED_PROXIES", ""), 64);
    for (const std::string &strProxy : config.m_vTrustedProxies) {
        if (!sp::isIpCidr(strProxy)) {
            throw configError("TRUSTED_PROXIES 项必须是 IP 或 CIDR: " + strProxy);
        }
        if (isTrustAnyProxy(strProxy)) {
            throw configError("TRUSTED_PROXIES 不得使用 0.0.0.0/0、::/0 或未指定地址");
        }
    }
    {
        const std::string strMode = envRaw("AUTH_LEGACY_TOKEN_MODE", "reject");
        if (strMode == "reject") {
            config.m_eLegacyTokenMode = LegacyTokenMode::kReject;
        } else if (strMode == "shadow") {
            config.m_eLegacyTokenMode = LegacyTokenMode::kShadow;
        } else {
            throw configError("AUTH_LEGACY_TOKEN_MODE 只能是 reject 或 shadow: " + strMode);
        }
    }
    // §9：shadow 窗口回给旧客户端的 Sunset 头可由运维配置（须是未来的 IMF-fixdate），
    // 避免硬编码日期过期后仍对外宣称"即将下线"。
    config.m_strLegacySunset = envRaw("AUTH_LEGACY_SUNSET", "Wed, 30 Jun 2027 23:59:59 GMT");
    const auto optLegacySunset = parseImfFixdate(config.m_strLegacySunset);
    if (!optLegacySunset.has_value() || *optLegacySunset <= nowUtc()) {
        throw configError("AUTH_LEGACY_SUNSET 必须是 IMF-fixdate 且以 GMT 结尾: " +
                          config.m_strLegacySunset);
    }

    // 正确性相关校验：分片数量上限必须能覆盖最大文件（零字节文件不含分片）。
    const uint64_t u64RequiredParts =
        (config.m_u64MaxFileSize + config.m_u64PartSize - 1) / config.m_u64PartSize;
    if (u64RequiredParts > config.m_u64MaxParts) {
        throw configError(
            "PART_SIZE 与 MAX_PARTS 不匹配：当前组合无法覆盖 MAX_FILE_SIZE");
    }
    if (config.m_strTlsCert.empty() != config.m_strTlsKey.empty()) {
        throw configError("TLS_CERT 与 TLS_KEY 必须同时配置");
    }
    if (config.m_strTlsCert.empty() && !config.loopbackOnly()) {
        throw configError("非回环监听必须配置 TLS_CERT 与 TLS_KEY");
    }
    if (config.m_nBodyMemoryLimit > config.m_nMaxJsonBytes) {
        throw configError("BODY_MEMORY_LIMIT 不能大于 MAX_JSON_BYTES");
    }
    return config;
}

}  // namespace sp
