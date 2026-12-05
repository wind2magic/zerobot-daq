#pragma once

/**
 * @file keycodec.h
 * @brief RocksDB 键的编码、解码与键族前缀。
 *
 * 键布局见 `docs/store-design.md` §2；主要键族：
 *
 *   node/<node_id>                      -> NodeRecord
 *   pg/<pg_id>                          -> PlacementGroup
 *   object/<object_id>                  -> ObjectRecord
 *   object/<object_id>/chunk/<index>    -> ChunkRef
 *   chunk/<chunk_id>                    -> ChunkRecord
 *   package/<package_id>/version/<ver>  -> VersionRecord
 *   project/<project_id>                -> ProjectRecord
 *   token/<digest>                      -> TokenRecord
 *   idempotency/<tenant>/<key>          -> ResultRecord
 *   task/<task_id>                      -> TaskRecord
 *
 * 约束：
 *   - 变长段（ID、租户、幂等键）用"十进制长度:字节"编码。幂等键允许 1 到 128 个可打印
 *     ASCII（含 '/'），不转义会与分隔符冲突，造成跨命名空间的键碰撞。
 *   - 定长数值段（PG ID、块序号、版本号）用大端定长编码，保证字典序等于数值序，前缀扫描
 *     （如某对象的全部块）按序号顺序返回。
 */

#include <cstdint>
#include <optional>
#include <string>
#include <string_view>

namespace sp {
namespace engine {

// 各命名空间前缀（字典序无重叠）。
inline constexpr char kPrefixNode[] = "node/";
inline constexpr char kPrefixPg[] = "pg/";
inline constexpr char kPrefixObject[] = "object/";
inline constexpr char kPrefixChunk[] = "chunk/";
// chunkgc/<chunk_id> -> 待回收意图（GC 墓碑）：{chunk_id, generation, replica_nodes,
// deleted_at_ms}。必须与 chunk/ 分开：reclaimOrphans 会把 chunk/ 前缀下的所有值当
// ChunkRecord 解析，墓碑混进去会被误当成块记录。
inline constexpr char kPrefixChunkGc[] = "chunkgc/";
// chunkgc_pending/<chunk_id>/<be64 generation> -> 跨节点 GC 的逐代清理任务。
// 值为确定性 canonical JSON（见 engine/chunkgctask.h）。
//
// - 一个代际一个不可变任务，同块多个代际可同时待清理。
// - 与墓碑（chunkgc/）同属 chunks CF：不新增 CF、不升快照格式号，任务随既有全量快照
//   携带。
// - 代际用大端定长编码，字典序等于数值序；十进制串会让 "10" 排在 "9" 前面，回填游标与
//   多代处理顺序随之错乱。chunk_id 是 64 位十六进制、不含斜杠，因此只接一个裸段（与
//   chunkgc/<id> 一致），不用长度前缀。
// - 与 chunkgc/ 在第 7 字节分叉（斜杠 vs 下划线），前缀扫描互不命中：旧路径扫墓碑时不会
//   把任务值当墓碑解析，新路径按任务前缀扫描也不会读到墓碑。
inline constexpr char kPrefixChunkGcPending[] = "chunkgc_pending/";
// chunkgc_disposed/<chunk_id> -> 不可规范化墓碑的处置记录（meta CF）。
// 值为确定性 canonical JSON：{"action":"delete|quarantine",...,"schema":1}。
//
// - 只读记录，不是清理授权：回填、完成与旧 purge 都不认领这个键族。
// - GC 只消费 chunkgc_pending/，完成命令只按 pending 键删除，旧 purge 只看 chunkgc/。
// - 放在 meta CF、与墓碑和任务分 CF，前缀互不命中，因此"处置过"不会被误读成"这一代
//   还能清"。
inline constexpr char kPrefixChunkGcDisposed[] = "chunkgc_disposed/";
// chunkgen/<chunk_id> -> 逐块代际水位 {generation}。
//
// - 按 CF 全量快照，因此随快照一起迁移。
// - 不得随块记录删除：否则回收后重新上传会复用已用过的代际，迟到的旧代际副本删除就能
//   删掉新副本。
// - 与 chunk/ 分开的理由同 chunkgc/。
inline constexpr char kPrefixChunkGen[] = "chunkgen/";
// chunkref/<chunk_id>/<owner_kind>/<seg(owner_id)>/<be32 index?> -> 反向索引。
//
// - 独立 chunkrefs CF（不再是 chunks CF）：目标规模约 4×10⁸ 条引用，独立 CF 可单独配置
//   compaction，避免索引写入与全量审计干扰块元数据。
// - 记录键集合而非计数：删除判定（delete_chunks 的 apply 点查）、审计与 purge 都需要
//   owner 身份，计数回答不了"谁在引用"；且计数增减在 apply 重放时不幂等，键集合的插入与
//   删除天然幂等。
// - 前缀 "chunkref/" 与 "chunk/" 在第 6 字节分叉（'r' vs '/'），二者已在不同 CF，分叉
//   只作为断言与防御性说明保留。
inline constexpr char kPrefixChunkRef[] = "chunkref/";
// 反向索引的 owner 类型：o = 对象（ObjectRecord 内嵌引用与装配 ChunkRef 统一按 owner=
// object 记），s = 上传会话分片。
inline constexpr char kChunkRefOwnerObject[] = "o";
inline constexpr char kChunkRefOwnerSession[] = "s";
// 状态机功能标记键命名空间：feature/<name>。标记存放在 meta CF，值随快照
// 一起迁移，由此"索引未就绪"可作为快照的纯函数恢复出来（旧 v2 快照没有 chunkrefs CF、
// 也没有该标记，恢复后索引自然回到未启用/未就绪）。与既有键族在第 1 字节分叉。
inline constexpr char kPrefixFeature[] = "feature/";
/**
 * @brief 索引维护功能标记键：feature/chunkref_index，值
 *        {"enabled":bool,"backfill_complete":bool}。
 *
 * 未提交该标记前所有版本的 apply 都不写索引键。
 *
 * - backfill_complete 是 v1 兼容字段：由"每轮从头全量扫描"的旧审计置位，既可能漏掉独立
 *   引用、墓碑与会话来源，也无法证明扫描覆盖过全部键，因此不是索引完整性的证据。
 * - 块层点查只认 chunkref_index_v2（当前代次 + 完成）；v1 只保留给旧命令与报表。
 */
std::string keyChunkRefIndexFeature();
/**
 * @brief 新索引 schema 与回填代次标记键（§4.1）：feature/chunkref_index_v2，值
 *        {"enabled":bool,"generation":N,"backfill_complete":bool}。
 *
 * - 与 v1 标记分开存放：完成只在"启用边界之后扫完全部权威来源、所有补偿成功 apply、且
 *   携带预期代次"时才置位。
 * - 键缺失 = 未启用（保守方向：点查不得启用）。随 v2/v3 快照原样迁移。
 */
std::string keyChunkRefIndexV2Feature();
// 上传会话键前缀（meta CF）：upload-session/<seg(project)>/<seg(upload)>。会话分片是权威
// 块引用来源之一，审计按该前缀做真分页扫描（与 metastate 的拼装集中一处）。
inline constexpr char kPrefixUploadSession[] = "upload-session/";
/**
 * @brief safe_blob_gc 复制功能标记键（§3.1 第 3 条），值 {"enabled":bool}。
 *
 * - meta CF、feature/ 前缀；键缺失 = 未启用；随 v2/v3 快照原样迁移（不新增 CF、不改快照
 *   格式）。
 * - 启用后迟到的旧 delete_object / purge_object 保守跳过，Manifest 与发布复核生效；启用前
 *   重放旧日志维持历史语义。
 */
std::string keySafeBlobGcFeature();
/**
 * @brief conversion_cancel_resolution 复制功能标记键（§3.1 第 3 条 / §9）。
 *
 * - 与 safe_blob_gc 同族同 CF（meta CF、feature/ 前缀）；键缺失 = 未启用，旧 v2 快照与
 *   全新库都落到这一保守方向，启用边界之前的日志按旧语义重放。
 * - 启用后，转换任务的失败终态与租约回收由当前记录的 cancel_requested 裁决。
 */
std::string keyConversionCancelResolutionFeature();
/**
 * @brief admin_result_v1 复制功能标记键（§9 第 8 条）。
 *
 * 值：{"enabled":bool,"activated_at_ms":N,"prior_failures_recorded":bool}。
 *
 * - 同族同 CF（meta CF、feature/ 前缀）；键缺失 = 未启用（旧 v2/v3 快照与全新库都落到
 *   保守方向的历史行为：确定性失败不落盘首结果与审计）。
 * - 启用即复制边界：边界之后 apply 才把确定性失败的首结果与审计并入同一 WriteBatch。
 * - activated_at_ms 是边界时刻（命令携带的 now_ms，apply 不读时钟）：重复启用不移动它，
 *   否则会假装边界之前的失败键也享有首结果保证，而那些失败与审计从未落盘、无法补造。
 */
std::string keyAdminResultFeature();
/**
 * @brief 跨节点 GC 协议的复制功能标记键（chunkgc_pending 与四条 cv=3 命令）。
 *
 * - feature/chunk_gc_v2，值 {"enabled":bool}；meta CF、feature/ 前缀。
 * - 键缺失 = 未启用（旧 v2/v3 快照与全新库都落到历史语义）；随快照原样迁移，不新增 CF、
 *   不改格式号。
 * - 标记为 true 后，所有会删除或覆盖旧墓碑的 apply 路径都必须先在同一批保留 pending 任务。
 */
std::string keyChunkGcV2Feature();
/**
 * @brief resumable_upload_assembly 复制功能标记键（§6.1 到 §6.3），值 {"enabled":bool}。
 *
 * - 同族同 CF（meta CF、feature/ 前缀）；键缺失 = 未启用。
 * - 启用即复制边界：装配所有权（epoch、租约、总期限）只由专用命令推进。边界之前的日志按
 *   旧语义重放（begin_assemble 无代次），边界之后无代次的装配命令被 apply 拒绝。
 */
std::string keyResumableUploadAssemblyFeature();
inline constexpr char kPrefixPackage[] = "package/";
// project/<seg(project_id)> -> ProjectRecord。项目记录必须与数据包记录分开。
//
// - 两者曾共用 package/<id>/meta，包写路径（packageToJson）会覆盖项目记录、丢掉项目名。
// - 单段 encodeSegment 键，与 package/ 在第 3 字节分叉，字典序无重叠。
inline constexpr char kPrefixProject[] = "project/";
inline constexpr char kPrefixToken[] = "token/";
inline constexpr char kPrefixIdempotency[] = "idempotency/";
inline constexpr char kPrefixTask[] = "task/";
// 二级索引：纯附加、可降级。值为空串，索引只是"存在性 + 顺序"载体：键序即
// (project, package) 或 (project, task) 字典序，正文永远点查主记录。
//
//   pkgidx/<seg(project_id)>/<seg(package_id)>  -> 空值
//   convidx/<seg(project_id)>/<seg(task_id)>     -> 空值
//
// 与既有前缀在第 3 字节分叉（"pkg/…" 与 "proj…" 不同），字典序无重叠。
inline constexpr char kPrefixPkgIdx[] = "pkgidx/";
inline constexpr char kPrefixConvIdx[] = "convidx/";
// 状态机级水位：state/max_command_version -> {"max_command_version":N}（§5.8.5/§5.9.2）。
//
// - 记录已应用（apply 接受）的最高命令版本，随每条命令与业务写入同批推进（取 max，
//   单调、重放幂等）。
// - 运维回滚 checklist 的"确认状态机持久化的最高 cv ≤ 回滚目标版本"只认这个键。
// - 旧 v2 快照缺该键时按基线 cv=1 处理：不能把二进制当前支持版本当成快照已应用版本。
// - 与既有任何前缀首字节即分叉，且不落在 inspect 的 object/package/anno 键族内。
inline constexpr char kPrefixState[] = "state/";
// 账号与会话（docs/ui-username-password-auth-design.md §3.1）。
inline constexpr char kPrefixUser[] = "user/";
inline constexpr char kPrefixWebSession[] = "web-session/";
inline constexpr char kPrefixLoginAttempt[] = "login-attempt/";
// 时间标注（docs/lerobot-annotation-design.md §4.4）。
inline constexpr char kPrefixAnnotationWorkspace[] = "annotation/workspace/";
inline constexpr char kPrefixAnnotationLabels[] = "annotation/labels/";
inline constexpr char kPrefixAnnotationEpisode[] = "annotation/episode/";
inline constexpr char kPrefixAnnotationReview[] = "annotation/review/";

/** @brief 变长段的长度前缀编码：`<len>:<bytes>`。 */
std::string encodeSegment(const std::string &strValue);
/**
 * @brief 长度前缀解码。
 * @return 段内容；输入必须是完整的单个段 `<len>:<bytes>` 且 len 与字节数一致，否则返回
 *         nullopt（来自磁盘的键必须校验，形状不符不猜）。
 */
std::optional<std::string> decodeSegment(const std::string &strSegment);

// ---- 按偏移的键解码 ----
// 三个受影响的键族（meta CF）键尾是定长大端整数，下面的函数按协议逐段解析。
//
// - 变长段按长度前缀声明的字节数读取，随后固定读 be32 / be64，只在协议规定的位置检查
//   字面量分隔符，最后要求恰好到达键尾（多余后缀即坏键）。
// - 不使用 rfind('/') 或把原始键按 '/' 任意切分：那会把长度前缀里的 '/' 误当分隔符，
//   也会让损坏键蒙混过关。
// - 返回 true 表示布局完全匹配并填出字段；false 表示布局不合协议（截断、多余后缀、长度
//   前缀与字节数不符、整数长度不是 8 或 4、分隔符错位等）。值为空串的段合法
//   （encodeSegment("") == "0:"）。
inline constexpr char kSepChunk[] = "/chunk/";
inline constexpr char kSepVersion[] = "/version/";
inline constexpr char kSepPackageMeta[] = "/meta";
/** @brief 只读解码 object/<seg(object_id)>/chunk/<be32 index>。 */
bool decodeObjectChunkKey(std::string_view vKey, std::string &strObjectId, uint32_t &u32Index);
/** @brief 只读解码 package/<seg(package_id)>/version/<be64 version>。 */
bool decodePackageVersionKey(std::string_view vKey, std::string &strPackageId, uint64_t &u64Version);
/** @brief 只读解码 annotation/episode/<seg(project)>/<seg(package)>/<be64 episode_index>。 */
bool decodeAnnotationEpisodeKey(std::string_view vKey, std::string &strProjectId,
                                std::string &strPackageId, uint64_t &u64EpisodeIndex);
/**
 * @brief 只读解码 annotation/review/<seg(project)>/<seg(package)>/<be64 episode>/<be64 seq>。
 *
 * review 的两段整数各占 8 字节，不以"后缀可整除 8"判定合法。
 */
bool decodeAnnotationReviewKey(std::string_view vKey, std::string &strProjectId,
                               std::string &strPackageId, uint64_t &u64EpisodeIndex,
                               uint64_t &u64ReviewSeq);
/** @brief 只读解码 object/<seg(object_id>)（普通对象记录键，非块引用键）。 */
bool decodeObjectKey(std::string_view vKey, std::string &strObjectId);
/** @brief 只读解码 package/<seg(package_id)>/meta（包元数据键，非版本键）。 */
bool decodePackageMetaKey(std::string_view vKey, std::string &strPackageId);

/**
 * @brief 族判定（不含整数段校验）：供只读检测在同前缀下区分数值后缀键与普通记录键。
 *
 * - isObjectChunkKeyFamily：键以 object/<seg(object_id)>/chunk/ 开头；普通对象记录
 *   keyObject() 在段后即结束，不匹配。
 * - isPackageVersionKeyFamily：键以 package/<seg(package_id)>/version/ 开头；包元数据
 *   keyPackageMeta() 的 "/meta" 不匹配。
 */
bool isObjectChunkKeyFamily(std::string_view vKey);
bool isPackageVersionKeyFamily(std::string_view vKey);
// 单个键的布局判定。只读检测的两个现场（MetaState 键空间与快照文件内容）共用这一个判定，
// 避免两处各写一套得出不同结论。
//
// - *Ok：按协议逐段解析成功，且与由解析字段重建的规范编码逐字节一致。
// - *Bad：声明属于该数值键族（据固定族标记或前缀）但布局不合协议（截断、多余后缀、长度
//   前缀与字节数不符、分隔符错位、非规范长度前缀）。
// - kPlainRecord：同前缀下的已知普通记录键（object/<seg>、package/<seg>/meta）。
// - kOther：不属于任何已知布局，无法判定；不得当成损坏，也不得当成长。
enum class KeyLayoutVerdict {
    kObjectChunkOk,
    kObjectChunkBad,
    kPackageVersionOk,
    kPackageVersionBad,
    kAnnotationEpisodeOk,
    kAnnotationEpisodeBad,
    kAnnotationReviewOk,
    kAnnotationReviewBad,
    kPlainRecord,
    kOther,
};
KeyLayoutVerdict checkKeyLayout(std::string_view vKey);

// ---- 数值键族的 ASCII 前缀解码（存量数据处置情况 D）----
// 四个键族的键尾是定长大端整数。旧格式快照把键当成 JSON 对象的键时，>=0x80 的字节被替换
// 成 U+FFFD，尾部整数因此不可解码（两个键还可能撞成同一段文本）。
//
// 前缀段（变长段 + 固定分隔符）只含 ASCII，污染后仍完好：修复工具据此归族并取回对象、
// 包或项目标识，再用值里的字段重建原键。前缀不匹配任一数值键族返回 false。
enum class NumericKeyFamily {
    kObjectChunk,        // object/<seg(object_id)>/chunk/<be32 index>
    kPackageVersion,     // package/<seg(package_id)>/version/<be64 version>
    kAnnotationEpisode,  // annotation/episode/<seg(project)>/<seg(package)>/<be64 index>
    kAnnotationReview,   // annotation/review/<seg(project)>/<seg(package)>/<be64 ep>/<be64 seq>
};

struct NumericKeyPrefix {
    NumericKeyFamily m_eFamily = NumericKeyFamily::kObjectChunk;
    std::string m_strFirst;   // object_id / package_id / project_id
    std::string m_strSecond;  // 标注族的 package_id（其余族为空）
};

/**
 * @brief 只读解码前缀（不含尾部整数）。
 *
 * 段解析与 checkKeyLayout 同一套（长度前缀必须规范，分隔符只在协议规定的位置匹配），不按
 * 子串猜形状。前缀不匹配任一数值键族返回 false。
 */
bool decodeNumericKeyFamilyPrefix(std::string_view vKey, NumericKeyPrefix *pPrefix);

/** @brief 大端定长编码（字典序等于数值序）。 */
std::string encodeUint32(uint32_t u32Value);
std::string encodeUint64(uint64_t u64Value);
/** @brief 大端定长解码：输入不足 4 或 8 字节返回 nullopt（来自磁盘的键必须校验）。 */
std::optional<uint32_t> decodeUint32(const std::string &strValue);
std::optional<uint64_t> decodeUint64(const std::string &strValue);

std::string keyNode(const std::string &strNodeId);
std::string keyPlacementGroup(uint32_t u32PgId);
std::string keyObject(const std::string &strObjectId);
std::string keyObjectChunk(const std::string &strObjectId, uint32_t u32Index);
/** @brief 前缀：扫描某对象的全部块，结果按块序号升序。 */
std::string keyObjectChunkPrefix(const std::string &strObjectId);
/**
 * @brief 跨节点 GC 的逐代任务键（chunks CF）：chunkgc_pending/<chunk_id>/<be64 generation>。
 *
 * 代际用大端定长编码（字典序等于数值序），按块前缀扫描即按代际升序，回填游标可直接用
 * "下一页起点 = 本页最后一条键"推进；十进制串会让 10 排在 9 前面。
 */
std::string keyChunkGcPending(const std::string &strChunkId, uint64_t u64Generation);
/**
 * @brief 只读解码墓碑键（chunks CF）：chunkgc/<chunk_id>。
 * @return 布局、64 位十六进制与规范重编码一致时返回 true；否则 false（回填与核对不得按
 *         "猜一个块 id"给坏键写任务）。
 */
bool decodeChunkGcTombstoneKey(std::string_view vKey, std::string &strChunkId);
/** @brief 不可规范化墓碑的处置记录键（meta CF）；只读记录，不参与任何清理判定。 */
std::string keyChunkGcDisposed(const std::string &strChunkId);
/**
 * @brief 只读解码处置记录键。
 * @return 布局、64 位十六进制 chunk_id 与规范重编码一致时返回 true。
 */
bool decodeChunkGcDisposedKey(std::string_view vKey, std::string &strChunkId);
/** @brief 前缀：扫描某块的全部代际任务（键尾 be64，结果按代际升序）。 */
std::string keyChunkGcPendingPrefix(const std::string &strChunkId);
/**
 * @brief 只读解码逐代任务键。
 * @return 布局、chunk_id 形状（64 位十六进制）与规范重编码逐字节一致时返回 true；截断、
 *         多余后缀或非大端数字一律视为坏键，调用方不得猜测代际。
 */
bool decodeChunkGcPendingKey(std::string_view vKey, std::string &strChunkId,
                             uint64_t &u64Generation);
std::string keyChunk(const std::string &strChunkId);
/**
 * @brief 对象型反向索引键（独立 chunkrefs CF）。
 *
 * 布局：chunkref/<seg(chunk_id)>/<owner_kind>/<seg(owner_id)>/<be32 index>。
 * owner_kind 为单字符 'o'（对象）或 's'（上传会话分片，owner_id =
 * <seg(project)>/<seg(upload)>，带 project 维度以免跨项目同名 upload_id 撞键）。
 */
std::string keyChunkRefObject(const std::string &strChunkId, const std::string &strObjectId,
                              uint32_t u32Index);
/** @brief 会话分片型反向索引键：owner_id 键带 project 维度（双段，与 keyUploadSession 一致）。 */
std::string keyChunkRefSession(const std::string &strChunkId, const std::string &strProjectId,
                               const std::string &strUploadId, uint32_t u32Index);
/**
 * @brief 前缀：扫描某块的全部引用（判定"是否有引用"只需 Seek 一次加至多几次 Next）。
 *
 * 前缀结尾带 '/'，因此 chunkref/<id>/ 不会误配到"以该 id 为前缀的更长 chunk_id"。
 */
std::string keyChunkRefPrefix(const std::string &strChunkId);
/** @brief 前缀：扫描某块某对象 owner 的全部引用（删除对象与审计补写用）。 */
std::string keyChunkRefObjectOwnerPrefix(const std::string &strChunkId,
                                         const std::string &strObjectId);
/** @brief 前缀：扫描某块某会话 owner 的全部引用（会话分片审计用）。 */
std::string keyChunkRefSessionPrefix(const std::string &strChunkId, const std::string &strProjectId,
                                     const std::string &strUploadId);
/**
 * @brief 反向索引键的结构化解码，供索引核对阶段按 owner 反查权威来源。
 *
 * 形状（§4.1）：
 *   - kind='o'：chunkref/<seg(chunk)>/<kind>/<seg(owner)>/<be32 index>
 *   - kind='s'：chunkref/<seg(chunk)>/<kind>/<seg(project)>/<seg(upload)>/<be32 index>
 *
 * 解析按协议逐段进行，并要求由字段重建的规范编码与输入逐字节一致；否则返回 false
 * （截断、多余后缀、非规范长度前缀一律视为坏键，调用方必须保留并诊断，不得当成"无引用"）。
 */
struct ChunkRefKeyParts {
    std::string m_strChunkId;
    std::string m_strOwnerKind;  // 'o'（对象）/ 's'（上传会话分片）
    std::string m_strObjectId;   // kind='o'
    std::string m_strProjectId;  // kind='s'
    std::string m_strUploadId;   // kind='s'
    uint32_t m_u32Index = 0;
};
bool decodeChunkRefKey(std::string_view vKey, ChunkRefKeyParts &parts);
std::string keyPackageVersion(const std::string &strPackageId, uint64_t u64Version);
/** @brief 前缀：扫描某数据包的全部版本，结果按版本号升序。 */
std::string keyPackageVersionPrefix(const std::string &strPackageId);
/** @brief 包元数据键：package/<len:id>/meta；与 metastate.cpp 的拼装集中在 `keyPackageMeta`。 */
std::string keyPackageMeta(const std::string &strPackageId);
/** @brief 项目记录键：project/<len:project_id>（与 package/ 键空间分离）。 */
std::string keyProject(const std::string &strProjectId);
/**
 * @brief 转换任务键：task/conv/<len:id>；与 metastate.cpp 的拼装集中在 `keyConversion`。
 *
 * 前缀单独给出：离线诊断需要整体枚举转换任务主记录。`task/conv/` 之后是长度前缀段，
 * 前缀本身以 '/' 结尾，不会误命中其它键族。
 */
std::string keyConversionPrefix();
std::string keyConversion(const std::string &strTaskId);
std::string keyToken(const std::string &strDigest);
/**
 * @brief 用户账号键（docs/ui-username-password-auth-design.md §3.1）。
 *
 * - `user/id/<user_id>` 与 `user/name/<normalized>` 指向同一 UserRecord，长度前缀编码。
 * - 前者按 ID 定位，后者供登录按规范化用户名查找。
 */
std::string keyUser(const std::string &strUserId);
std::string keyUserName(const std::string &strUsernameNormalized);
std::string keyUserProject(const std::string &strUserId, const std::string &strProjectId);
std::string keyUserProjectPrefix(const std::string &strUserId);
std::string keyWebSession(const std::string &strDigest);
std::string keyLoginAttempt(const std::string &strDimension, const std::string &strSubject);
/**
 * @brief 时间标注键（docs/lerobot-annotation-design.md §4.4）。
 *
 *   - annotation/workspace/<project>/<package>
 *   - annotation/labels/<project>
 *   - annotation/episode/<project>/<package>/<episode_index>
 */
std::string keyAnnotationWorkspace(const std::string &strProjectId,
                                   const std::string &strPackageId);
std::string keyAnnotationLabels(const std::string &strProjectId);
std::string keyAnnotationEpisode(const std::string &strProjectId,
                                 const std::string &strPackageId, uint64_t u64EpisodeIndex);
/**
 * @brief 审核记录键：annotation/review/<project>/<package>/<episode_index>/<review_seq>。
 *
 * review_seq 用大端编码，前缀扫描即按序号升序（GET …/reviews 的要求）。
 */
std::string keyAnnotationReviewPrefix(const std::string &strProjectId,
                                      const std::string &strPackageId, uint64_t u64EpisodeIndex);
std::string keyAnnotationReview(const std::string &strProjectId, const std::string &strPackageId,
                                uint64_t u64EpisodeIndex, uint64_t u64ReviewSeq);
/** @brief 前缀：扫描某项目下的全部标注 episode（项目隔离，不跨项目）。 */
std::string keyAnnotationEpisodePrefix(const std::string &strProjectId);
/** @brief 前缀：扫描某项目某数据包下的全部标注 episode。 */
std::string keyAnnotationEpisodePackagePrefix(const std::string &strProjectId,
                                              const std::string &strPackageId);
std::string keyIdempotency(const std::string &strTenant, const std::string &strKey);
/** @brief 前缀：扫描某租户的全部幂等记录。 */
std::string keyIdempotencyPrefix(const std::string &strTenant);
std::string keyTask(const std::string &strTaskId);

/**
 * @brief 二级索引键：值为空串，键序即包 ID 或任务 ID 升序。
 *
 * 段编码沿用 encodeSegment，保证段内的 '/' 不被误当分隔符。
 */
std::string keyPkgIndex(const std::string &strProjectId, const std::string &strPackageId);
std::string keyConvIndex(const std::string &strProjectId, const std::string &strTaskId);

/** @brief 状态机水位键：state/max_command_version。单键，无变长段。 */
std::string keyMaxCommandVersion();

// ---- 管理命令层键族 ----
// 全部落在 meta CF、随快照一起迁移；前缀与既有族首字节即分叉。
//
//   adminop/<seg(admin_op_id)>             -> 管理操作去重记录（指纹 + 缓存结果）
//   admin_audit/<seg(admin_op_id)>         -> 管理审计（操作者/来源/动作/目标/时间/结果码）
//   admin_reclaim/<kind>/<20 位十进制索引>  -> 保留期回收留痕（kind = adminop / admin_audit）
//   token-revoke-water/<seg(project)>      -> 项目级令牌撤销水位
//                                             {revoked_at_ms, revoked_through_index?}
//   user-session-revoke-water/<seg(user)>  -> 用户会话撤销水位
//                                             {revoked_at_ms, revoked_through_index?}
//
// admin_reclaim/ 是独立族：回收动作自己的留痕若写进被回收的族，会形成"回收产生待回收
// 记录"的递归（永远删不完，指标也失去意义）。键里的索引是执行该回收命令的 Raft 索引，
// 同一日志条目在多节点与重放时落在同一键上、覆盖而非累加，因此 apply 幂等。
//
// 撤销水位用一条有界命令失效整族凭据，避免扫描或重写无界的令牌/会话集：鉴权点读水位与
// 凭据的位置比较，两者都单调不减。
//
// 两个字段职责不同（§7.1/§7.2）：
//   - revoked_at_ms（旧墙钟水位）：只在 feature/credential_order_v1 未启用时作为撤销判据
//     （issued_at/created_at <= 水位即失效），并保留用于辨认 legacy 范围：激活后它仍标记
//     该范围里的无索引凭据必须重新签发。它不参与新凭据的因果排序。
//   - revoked_through_index（Raft 顺序水位）：激活后写入，等于撤销命令 apply 的 u64Index，
//     按 max 单调推进。凭据记录里的 issued_index / created_index 不大于该非零水位即拒绝。
//     无索引的存量凭据按 legacy 索引 0 处理：任何非零水位（旧的或新的）都使它失效。
inline constexpr char kPrefixAdminOp[] = "adminop/";
inline constexpr char kPrefixAdminAudit[] = "admin_audit/";
// 幂等冲突审计独立成族：不能复用 admin_audit/<admin_op_id>，否则会覆盖首次结果。
inline constexpr char kPrefixAdminAuditConflict[] = "admin_audit_conflict/";
inline constexpr char kPrefixAdminReclaim[] = "admin_reclaim/";
inline constexpr char kPrefixTokenRevokeWater[] = "token-revoke-water/";
inline constexpr char kPrefixUserSessionRevokeWater[] = "user-session-revoke-water/";
std::string keyAdminOp(const std::string &strAdminOpId);
std::string keyAdminAudit(const std::string &strAdminOpId);
std::string keyAdminAuditConflict(const std::string &strAdminOpId,
                                  const std::string &strFingerprint);
/**
 * @brief 保留期回收留痕键。
 * @param strKind 只接受 "adminop" 或 "admin_audit"；其它取值在调用侧即拒绝，避免留痕族
 *                被任意前缀污染。
 * @note 索引定宽 20 位十进制，键序即索引升序。
 */
std::string keyAdminReclaimSummary(const std::string &strKind, uint64_t u64ApplyIndex);
std::string keyTokenRevokeWater(const std::string &strProjectId);
std::string keyUserSessionRevokeWater(const std::string &strUserId);
/**
 * @brief 凭据顺序撤销的复制功能标记键：feature/credential_order_v1，值 {"enabled":bool}。
 *
 * - 同族同 CF（meta CF、feature/ 前缀）；键缺失 = 未启用（旧 v2/v3 快照与全新库都落到
 *   "按墙钟水位比较"的旧语义）。
 * - 启用即复制边界：边界之后 apply 在所有令牌与会话创建路径补齐 issued_index /
 *   created_index，撤销写 revoked_through_index，所有鉴权入口改用顺序判定；边界之前的
 *   日志按旧语义重放。
 * - 标记随快照原样迁移（不新增 CF、不改格式号），因此"是否已建立顺序语义"是快照的纯函数。
 */
std::string keyCredentialOrderFeature();
/** @brief 前缀：扫描某项目下的全部包与任务索引（项目隔离，不跨项目）。 */
std::string keyPkgIndexPrefix(const std::string &strProjectId);
std::string keyConvIndexPrefix(const std::string &strProjectId);

}  // namespace engine
}  // namespace sp
