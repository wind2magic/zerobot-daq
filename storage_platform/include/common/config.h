#pragma once

/**
 * @file config.h
 * @brief 运行期配置：全部来自环境变量。
 *
 * 约束：
 *   - 默认值取自设计文档 §9.1 与 §6.1。
 *   - 涉及上限的配置在启动时校验，配置不得破坏正确性要求。
 *   - 存储后端只有 Raft + RocksDB + 三副本 ChunkStore 的分布式实现
 *     （见 docs/store-architecture.md），无后端开关，也不使用外部数据库。
 */

#include <cstdint>
#include <filesystem>
#include <functional>
#include <string>
#include <utility>
#include <vector>

namespace sp {
namespace fs = std::filesystem;

/**
 * @brief 旧项目 Token 兼容模式（AUTH_LEGACY_TOKEN_MODE，§2）。
 *
 * - kShadow：仅用于切换窗口，旧 Token 仍可认证，但响应附 Deprecation/Sunset。
 * - kReject：最终值，旧 Token 一律 401 legacy_token_disabled。
 *
 * @note 定义见 docs/ui-username-password-auth-design.md §2。
 */
enum class LegacyTokenMode { kReject, kShadow };

/**
 * @brief 副本落盘结果。
 *
 * 容量不足必须可与"不可达/其它失败"区分，才能让最终 HTTP 把"不足"报成 507、把
 * "纯不可达"报成 503。旧节点与未知失败保守按 kUnavailable 处理，不把容量不足误报为
 * 已 durable。放在 common 是因为写回调由 Config 注入，Config 不应依赖引擎层类型。
 */
enum class ReplicaWriteStatus {
    kDurable,               // 已 fsync 且原子改名完成
    kInsufficientStorage,   // 目标节点容量不足（MIN_FREE_RATIO 或可用空间不够）
    kUnavailable,           // 不可达、鉴权失败、IO 失败或其它的保守归类
};

/**
 * @brief Raft 初始设种策略（RAFT_SEED_MODE）。
 *
 * 这是一条**外部显式声明的策略**，仅由 `Config::fromEnv()` 依据环境变量给出；进程内
 * 直接构造 `Config` 的调用方（嵌入式/测试）保持 `kLegacyEmbedded`，不存在借环境变量
 * 打开旧嵌入式路径的通道。
 *
 * - `kLegacyEmbedded`：既有行为（默认）。进程内配置与旧调用方路径，不从环境推断。
 * - `kAutomatic`：环境变量 `RAFT_SEED_MODE` 未设置或为空时的外部默认。成员集合仍取
 *   `CLUSTER_NODES`；已播种的 Raft 采纳持久化的成员配置，不据环境重新播种。
 * - `kBootstrap`：`RAFT_SEED_MODE=bootstrap`。按 `CLUSTER_NODES` 播种集群（多节点
 *   必须显式选择本模式或 `join-learner`，不靠空白推断）。
 * - `kJoinLearner`：`RAFT_SEED_MODE=join-learner`。本节点以唯一 learner 加入，其余
 *   `CLUSTER_NODES` 成员作为投票者；要求 `NODE_ID` 在 `CLUSTER_NODES` 内且至少还有一个
 *   不同的其他节点。
 *
 * 所有模式都只在**尚未播种**时生效：`RaftLog::seedConfState` 对已播种的库是空操作，
 * 因此重启节点沿用磁盘上的成员配置，不因环境变化而改写集群；本层也不做任何把自身
 * 提升为投票者的隐式操作（`join-learner` 下自身始终只是 learner）。
 *
 * @note `CLUSTER_NODES` 是成员 ID 的**唯一**来源（逗号分隔、含自身，排序去重）；空白
 *       多节点配置会被拒绝，必须用 `RAFT_SEED_MODE` 显式说明意图。
 * @note 本枚举只描述设种策略，不检查磁盘、不连接 Raft、不改命令版本与协议。
 */
enum class RaftSeedMode {
    kLegacyEmbedded,  ///< 既有嵌入式行为（进程内默认）
    kAutomatic,       ///< 外部默认（环境未指定）
    kBootstrap,       ///< 按 CLUSTER_NODES 显式播种
    kJoinLearner,     ///< 自身为唯一 learner，其余 CLUSTER_NODES 为投票者
};

/**
 * @brief 运行期配置。
 * @note 全部来自环境变量；默认值取自设计文档 §9.1 与 §6.1。
 */
struct Config {
    fs::path m_pathRoot;                   // STORAGE_ROOT
    std::string m_strListenAddress = "127.0.0.1";
    int m_nPort = 8080;
    std::string m_strTlsCert;              // TLS_CERT
    std::string m_strTlsKey;               // TLS_KEY
    std::string m_strMetricsToken;         // METRICS_TOKEN，可选；未设置时 /metrics 仅回环可用
    // CORS_ALLOWED_ORIGIN：允许跨域访问的 Web UI 来源（逗号分隔，精确匹配）。
    // 空 = 仅同源反代部署，不返回 CORS 头（默认）。
    std::string m_strCorsAllowedOrigin;

    // ---- 分布式引擎集群 ----
    // CLUSTER_ID：集群标识；节点 RPC 与证书绑定校验用（store-design §5）。
    std::string m_strClusterId;
    // NODE_ID：本节点标识；写入物化视图与 RPC 请求头。
    // 程序化构造默认 node-1，与 Config::fromEnv() 的 NODE_ID 缺省值一致；
    // 避免测试/嵌入式配置在空表播种时产生空投票者。
    std::string m_strNodeId = "node-1";
    // CLUSTER_NODES：集群全部节点 ID（逗号分隔，含自身）。
    std::vector<std::string> m_vClusterNodes;
    /**
     * RAFT_SEED_MODE：Raft 初始设种策略（见 `RaftSeedMode`）。
     *
     * - 默认 `kLegacyEmbedded`：保持既有嵌入式/程序化构造行为，不从环境推断。
     * - `Config::fromEnv()` 在环境变量缺省或为空时置 `kAutomatic`。
     * - 空白的多节点 `CLUSTER_NODES` 必须用显式模式说明意图；已播种的 Raft 采纳持久化
     *   成员配置，任何模式都不会在 `join-learner` 下把自身隐式提升为投票者。
     */
    RaftSeedMode m_eRaftSeedMode = RaftSeedMode::kLegacyEmbedded;
    // NODE_RPC_ADDRESS / NODE_RPC_PORT：本节点 RPC 监听。
    std::string m_strNodeRpcAddress = "127.0.0.1";
    int m_nNodeRpcPort = 9090;
    // CLUSTER_NODE_ENDPOINTS：节点 ID=host:port 列表（逗号分隔），用于节点间长连接。
    std::vector<std::pair<std::string, std::string>> m_vNodeEndpoints;
    // 节点证书双向 TLS（§5）：CA 证书、本节点证书与私钥。
    std::string m_strClusterCaCert;
    std::string m_strNodeCert;
    std::string m_strNodeKey;
    // 后台带宽限速（§6/§9）：修复与迁移复制的字节/秒上限；0 表示不限速。
    uint64_t m_u64RepairBandwidthBytesPerSec = 0;
    /**
     * PLACEMENT_BANDWIDTH_BUDGET_BYTES_PER_SEC：自动 Placement 的总预算。
     *
     * - 0（默认）= 自动放置关闭；手动迁移与既有 REPAIR_BANDWIDTH 行为完全不变。
     * - 开启后生效带宽 = floor(预算 * 30 / 100)，且仅当 REPAIR_BANDWIDTH_BYTES_PER_SEC > 0
     *   时再与修复上限取较小值；修复上限为 0 表示不额外限速（不是更严格的 cap）。
     * - 自动放置复用既有迁移/退休 worker，但使用独立的限速器；手动迁移继续使用修复限速器。
     */
    uint64_t m_u64PlacementBandwidthBudgetBytesPerSec = 0;
    /**
     * SCRUB_BANDWIDTH_BYTES_PER_SEC：周期巡检 scrub 的读取限速。
     *
     * - 与修复带宽相互独立；默认 16 MiB/s，范围 1–2^50。
     * - 不提供"不限速"：保证巡检始终不挤占前台 IO。
     * - 巡检一次只校验一块，按分段取用令牌。
     */
    uint64_t m_u64ScrubBandwidthBytesPerSec = 16ULL << 20;
    /**
     * CHUNK_VERIFY_CACHE_TTL_SECONDS / CHUNK_VERIFY_CACHE_ENTRIES：
     * 进程级有界"已校验缓存"的存活期与条目上限。
     *
     * - 命中即可跳过整块 SHA，小 Range 不再放大成整块读 + 哈希。
     * - 条目身份（dev/ino/size/mtime/ctime）变化、过期或写删隔离都会失效，因此不会把
     *   被替换的文件当成已验证。
     * - 条目上限有界，避免无界内存。
     */
    int m_nChunkVerifyCacheTtlSeconds = 300;
    size_t m_nChunkVerifyCacheEntries = 4096;
    /**
     * 从副本写入回调（节点 RPC），由 RPC 层注入；空表示单节点，跳过复制。
     *
     * - u64Generation 是写文件之前由 Raft 分配的代际（store-design §11）：副本必须把它
     *   与实际文件绑定，删除时据此拒绝旧代际请求误删新副本。
     * - 返回 ReplicaWriteStatus：kDurable 计入写确认；kInsufficientStorage 让最终 HTTP
     *   在有不可达副本时区分为"容量不足"。
     */
    std::function<ReplicaWriteStatus(const std::string &strNodeId,
                                     const std::string &strChunkId, uint64_t u64Generation,
                                     const char *pData, uint64_t u64Length)>
        m_pWriteChunk;

    int m_nConnectionLimit = 64;           // CONNECTION_LIMIT，接入层并发连接上限
    /**
     * MAX_CONNECTIONS_PER_IP：单个来源 IP 的并发连接上限（默认 48，0 表示不限）。
     *
     * - 连接线程是固定池（CONNECTION_LIMIT），一个未认证来源开满连接即可占满全部线程；
     *   按来源限流让攻击者必须持有多个源地址才能全部占用。
     * - 必须小于 CONNECTION_LIMIT 才有意义。
     * - 取值需高于正常客户端（含同机反向代理）的并发连接数：实测回归环境单机客户端峰值
     *   约 38，故默认 48。0 只用于排查问题。
     */
    int m_nMaxConnectionsPerIp = 48;       // MAX_CONNECTIONS_PER_IP
    int m_nFileWorkers = 8;                // WORKERS，文件工作线程
    int m_nFileQueue = 64;                 // QUEUE_SIZE，文件任务队列
    int m_nUploadConcurrency = 4;          // UPLOAD_CONCURRENCY
    int m_nDownloadConcurrency = 16;       // DOWNLOAD_CONCURRENCY
    int m_nLoginConcurrency = 8;           // WEB_LOGIN_CONCURRENCY（登录并发上限）

    uint64_t m_u64PartSize = 64ULL << 20;  // PART_SIZE
    uint64_t m_u64MaxFileSize = 1ULL << 40;  // MAX_FILE_SIZE，1 TiB
    uint64_t m_u64MaxParts = 16384;        // MAX_PARTS
    size_t m_nMaxManifestEntries = 10000;  // MAX_MANIFEST_ENTRIES
    size_t m_nMaxJsonBytes = 8ULL << 20;   // MAX_JSON_BYTES
    size_t m_nBodyMemoryLimit = 1ULL << 20;  // BODY_MEMORY_LIMIT，每连接请求体内存缓存

    double m_dWarnFreeRatio = 0.15;        // WARN_FREE_RATIO
    double m_dMinFreeRatio = 0.10;         // MIN_FREE_RATIO

    int m_nIdleTimeoutSeconds = 60;        // IDLE_TIMEOUT_SECONDS
    /**
     * HEADER_TIMEOUT_SECONDS：请求头阶段的总截止时间（秒）。
     *
     * - 与单请求总时限（RECEIVE_TIMEOUT_SECONDS）分别计算：只发送少量字节的慢速客户端
     *   在头阶段无法靠"每次读取之间的空闲超时"续期，头未读完即被断开，连接线程不被
     *   长期占用。
     * - 头读完后，请求体阶段仍用 RECEIVE_TIMEOUT_SECONDS。
     * - keep-alive 上等待下一轮请求头的空闲等待同样受它约束；不短于
     *   IDLE_TIMEOUT_SECONDS 时不生效。
     */
    int m_nHeaderTimeoutSeconds = 10;      // HEADER_TIMEOUT_SECONDS
    int m_nHandshakeTimeoutSeconds = 10;   // HANDSHAKE_TIMEOUT_SECONDS，TLS 握手总时长上限
    int m_nReceiveTimeoutSeconds = 900;    // RECEIVE_TIMEOUT_SECONDS，单请求总时长上限
    /**
     * RESPONSE_TIMEOUT_SECONDS：最终响应发送的绝对截止（秒，1–86400）。
     *
     * - 涵盖响应头与全部正文；从开始发送最终响应前用 steady_clock 取一次，部分进展不
     *   重置，正文生产回调的耗时也计入。
     * - 与握手/接收/空闲超时相互独立，不把认证或请求正文接收计入。
     * - 正常大文件下载可通过调大此值放宽，不提供无限时间选项。
     */
    int m_nResponseTimeoutSeconds = 900;   // RESPONSE_TIMEOUT_SECONDS（1–86400）
    int m_nShutdownGraceSeconds = 10;      // SHUTDOWN_GRACE_SECONDS

    int m_nUploadTtlDays = 7;              // UPLOAD_TTL_DAYS
    /**
     * UPLOAD_TTL_SECONDS：上传会话存活秒数；0 表示改用 UPLOAD_TTL_DAYS。
     * @note 提供秒级覆盖是为了可运维（下沉到分钟级 TTL）与测试过期回收。
     */
    int m_nUploadTtlSeconds = 0;
    int m_nVersionRetentionDays = 7;       // VERSION_RETENTION_DAYS
    /**
     * VERSION_RETENTION_SECONDS：墓碑版本保留期覆盖，>0 时优先于天数。
     * @note 与 UPLOAD_TTL_SECONDS 同一理由：保留期必须能在测试与紧急运维下调到秒级。
     */
int m_nVersionRetentionSeconds = 0;
    /**
     * IDEMPOTENCY_TTL_SECONDS：幂等记录的保留期（秒）。
     *
     * - 到期后由维护循环经 Raft 回收。
     * - 记录存在期间重放始终返回原结果：过期只影响存储，不改幂等语义（api.md 幂等约定）。
     */
    int m_nIdempotencyTtlSeconds = 604800;
    /**
     * ADMIN_AUDIT_RETENTION_DAYS：admin_audit/ 管理审计的保留期（天）。
     *
     * - 0 表示不回收（默认）：审计有留存价值，回收必须由运维显式打开窗口。
     * - 审计保留期与 adminop/ 去重期分别决策（§5.9.4）：审计过期不等于允许重复执行，
     *   去重记录只按 Raft 日志压缩边界回收，两者互不替代。
     */
    int m_nAdminAuditRetentionDays = 0;
    int m_nExpireSweepSeconds = 300;       // EXPIRE_SWEEP_SECONDS，后台过期扫描间隔
    /**
     * METRICS_REFRESH_SECONDS：运行时指标（term/commit/applied/apply_lag/role/staging）的
     * 独立刷新间隔。
     *
     * - 与 300s 的维护周期解耦：apply_lag 这类 gauge 必须高频刷新，否则 Prometheus 的
     *   for: 窗口没有意义。
     * - 只读、幂等；下界 1s 防止空转。
     */
    int m_nMetricsRefreshSeconds = 5;
    /**
     * ASSEMBLING_TTL_SECONDS：上传会话进入装配阶段（ASSEMBLING）后的总存活秒数。
     *
     * - 装配开始后经 Raft 记 assembling_started_ms 与 assembly_deadline_ms（首次装配
     *   起点 + 本时长）；超过它仍未 complete 则由 claim / expire_upload 的 apply 置
     *   EXPIRED。
     * - 接管重新装配不重置该起点与期限：它是总期限，不是每次尝试的期限。
     */
    int m_nAssemblingTtlSeconds = 3600;
    /**
     * UPLOAD_ASSEMBLY_LEASE_SECONDS：装配所有权租约（默认 30 秒）。
     *
     * - 只在 Leader 侧取值写入 claim / renew 命令；apply 以命令携带的 now_ms 与
     *   lease_duration_ms 裁决，绝不读本配置（确定性）。
     * - 租约失效后 Leader 才能以 expected_epoch CAS 接管。
     */
    int m_nAssemblyLeaseSeconds = 30;
    /**
     * UPLOAD_ASSEMBLY_RENEW_SECONDS：装配期间的续期节奏（默认 10 秒）。
     *
     * - 续期失败即停止当前装配者（返回 503），由下一代 epoch 接管。
     * - 续期不得晚于租约到期。
     */
    int m_nAssemblyRenewSeconds = 10;
    /**
     * GC_GRACE_SECONDS：孤儿块回收的宽限（秒，默认 3600，即 1 小时）。
     *
     * - 装配中的对象在"块已写、对象尚未提交"窗口内无引用，过早回收会误删；宽限同时给
     *   复制留出完成时间。
     * - 单个对象的装配时长（从第一个 put_chunk 到 put_object 完成）不得超过该宽限，
     *   超过则装配可能因块被回收而失败。
     * - ASSEMBLING 状态机化（begin_assemble）后，装配块的引用来源已独立于本宽限；宽限
     *   只兜底非 ASSEMBLING 路径（如旧 Open 会话的推进窗口）。
     */
    int m_nGcGraceSeconds = 3600;
    uint64_t m_u64SnapshotThreshold = 10000;  // SNAPSHOT_THRESHOLD，已应用条数超快照后重做快照
    uint64_t m_u64SnapshotMinIntervalMs = 60000;  // SNAPSHOT_MIN_INTERVAL_MS，快照最小间隔
    /**
     * SNAPSHOT_CHUNK_BYTES：分块快照传输的块大小。
     *
     * - 默认 2 MiB，允许 64 KiB–2 MiB，给 gRPC 默认 4 MiB 消息上限留出封装余量。
     * - 仅发送侧使用；接收侧校验块大小不超过 kSnapshotChunkBytesMax，不信任对端配置。
     */
    uint64_t m_u64SnapshotChunkBytes = 2ULL << 20;
    /**
     * SNAPSHOT_SEND_FORMAT：发送侧门控开关。
     *
     * - 2 = 旧格式（v2 JSON）与旧 InstallSnapshot，默认值；全集群升级完成且回填审计通过
     *   前保持。
     * - 3 = format:3 文件式快照 + 独立 InstallSnapshotChunked。
     * - 接收侧无开关，两种请求形状都必须兼容。
     * - 该值只是"允许切 v3"的上限开关，真正生效还需全体成员能力协商通过（见 RaftNode）。
     */
    uint32_t m_u32SnapshotSendFormat = 2;
    int m_nConversionLeaseSeconds = 600;   // CONVERSION_LEASE_SECONDS，转换任务租约时长
    int m_nConversionMaxAttempts = 3;      // CONVERSION_MAX_ATTEMPTS，租约到期重排上限

    // ---- 时间标注（docs/lerobot-annotation-design.md §4/§5）----
    // 领取租约 90 秒、前端每 30 秒续租；服务端使用自身时钟判定过期（§4.2）。
    int m_nAnnotationLeaseSeconds = 90;        // ANNOTATION_LEASE_SECONDS（30–3600）
    int m_nAnnotationMaxLabels = 64;           // ANNOTATION_MAX_LABELS（1–1024，§4.1）
    int m_nAnnotationMaxEvents = 500;          // ANNOTATION_MAX_EVENTS_PER_EPISODE（§4.2）
    int m_nAnnotationMaxNoteBytes = 512;       // ANNOTATION_MAX_NOTE_BYTES（§4.2）
    size_t m_nAnnotationMaxDraftBytes = 1ULL << 20;  // ANNOTATION_MAX_DRAFT_BYTES，单次草稿正文
    int m_nAnnotationMaxEpisodes = 1000;       // ANNOTATION_MAX_EPISODES，首期规模上限（§1）
    /**
     * ANNOTATION_MEDIA_MAX_RANGE_BYTES：媒体接口单次响应的字节上限。
     * @note distributed 按块读取会把请求范围放入内存，因此对 Range 长度设硬上限并截断
     *       （§5 要求有界内存读取）。
     */
    uint64_t m_u64AnnotationMediaMaxRangeBytes = 8ULL << 20;  // ANNOTATION_MEDIA_MAX_RANGE_BYTES
    /**
     * ANNOTATION_PREVIEW_INDEX_MAX_BYTES：预览索引（previews/index.json）单次读取上限。
     * @note 索引位于能力查询/草稿/媒体等热路径且必须整读整解析，读取前先比大小，避免
     *       一次整读把内存/带宽打满。
     */
    uint64_t m_u64AnnotationPreviewIndexMaxBytes = 8ULL << 20;  // ANNOTATION_PREVIEW_INDEX_MAX_BYTES
    /** @brief 标注 JSONL 在源包中的固定命名空间（§4.3）。 */
    std::string m_strAnnotationPathPrefix = "annotations/lerobot_events/v1/";  // ANNOTATION_PATH_PREFIX
    /**
     * ANNOTATION_PATH_PREFIX_V2：标注 JSONL 的 v2 命名空间（标注设计 §4.2：v1/v2 双路径）。
     * @note 缺省由 v1 前缀推导，可用 ANNOTATION_PATH_PREFIX_V2 单独覆盖；迁移期把两个
     *       命名空间指向不同位置。
     */
    std::string m_strAnnotationPathPrefixV2 =
        "annotations/lerobot_events/v2/";  // ANNOTATION_PATH_PREFIX_V2

    std::string m_strLogPath;              // LOG_PATH，空表示 stderr
    std::string m_strAuditLogPath;         // AUDIT_LOG_PATH，空表示与访问日志同流

    // ---- Web 用户会话与账号登录（docs/ui-username-password-auth-design.md §3.4）----
    int m_nWebSessionIdleSeconds = 1800;       // WEB_SESSION_IDLE_SECONDS（300–86400）
    int m_nWebSessionAbsoluteSeconds = 28800;  // WEB_SESSION_ABSOLUTE_SECONDS（3600–86400）
    /** @brief WEB_SESSION_GC_GRACE_SECONDS（0–86400）：会话过期后再保留多久才回收。 */
    int m_nWebSessionGcGraceSeconds = 3600;
    int m_nWebProgramSessionSeconds = 3600;    // WEB_PROGRAM_SESSION_SECONDS（900–28800）
    int m_nWebLoginMaxFailures = 5;            // WEB_LOGIN_MAX_FAILURES（1–20）
    int m_nWebLoginLockSeconds = 900;          // WEB_LOGIN_LOCK_SECONDS（60–86400）
    /** @brief WEB_LOGIN_RATE_LIMIT：每分钟每维度允许的登录尝试数，IP 与规范化用户名各自计数。 */
    int m_nWebLoginRateLimit = 10;
    /**
     * TRUSTED_PROXIES：可信反向代理的 IP/CIDR 列表（逗号分隔；空表示不信任任何代理）。
     *
     * - 对端落在列表内时才按 X-Forwarded-For 解析客户端来源（登录限流的 IP 维度与审计
     *   字段），否则一律用对端地址。
     * - 防止客户端伪造 XFF 绕过限流或共用限流桶。
     */
    std::vector<std::string> m_vTrustedProxies;
    std::string m_strWebAuthCookieName = "sp_web_session";  // WEB_AUTH_COOKIE_NAME
    /** @brief AUTH_LEGACY_TOKEN_MODE：reject（默认，最终值）/ shadow（仅切换窗口）。 */
    LegacyTokenMode m_eLegacyTokenMode = LegacyTokenMode::kReject;
    /**
     * @brief AUTH_LEGACY_SUNSET：shadow 窗口回给旧客户端的 Sunset 头。
     * @note IMF-fixdate 格式，必须是未来时间。
     */
    std::string m_strLegacySunset = "Wed, 30 Jun 2027 23:59:59 GMT";

    /**
     * @brief 是否只监听回环地址。
     * @note 非回环监听必须配置 TLS。
     */
    bool loopbackOnly() const;
    /** @brief 从环境变量装配配置。 */
    static Config fromEnv();
};

}  // namespace sp
