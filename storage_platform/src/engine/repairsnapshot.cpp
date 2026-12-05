/**
 * @file repairsnapshot.cpp
 * @brief 离线修复被 U+FFFD 污染的旧格式快照：用记录正文重建键，改写为 format:2。
 *
 * 约束：
 *   - 只处理旧格式（无 format 字段或 format:0）正文；format:2 与 format:3 文件快照不受影响。
 *   - 只读阶段读 Raft 边界、快照正文与日志连续性；实例锁在存在性检查之后、任何写入之前
 *     获取，服务运行期间拿不到即拒绝。
 *   - 拒绝优先：工具级问题、阻塞冲突、复验失败都不写回；写入前还要复核现场边界未变。
 *   - 只重建键，不重放日志、不回滚、不还原已被替换的字节。
 *   - 退出码：0 健康，1 未完成，2 完成但异常（含 dry-run 检出损坏）。
 */
#include "engine/repairsnapshot.h"

#include <algorithm>
#include <array>
#include <cstdint>
#include <filesystem>
#include <map>
#include <memory>
#include <optional>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include "common/crypto.h"
#include "common/fsutil.h"
#include "engine/keycodec.h"
#include "engine/metastate.h"
#include "engine/raftlog.h"
#include "engine/snapshotfile.h"

namespace sp {
namespace engine {
namespace {

namespace fs = std::filesystem;

// 四个受影响的数值键族，全部在 meta CF。
//
// - 名字与 MetaState::inspectStateReport 的 meta_keys 字段一一对应。
// - 顺序固定：报表与只读检测、rebuild-snapshot 逐项对照靠它。
constexpr size_t kKeyFamilies = 4;
const char *const kArrKeyFamilyNames[kKeyFamilies] = {
    "object_chunk_ref", "package_version", "annotation_episode", "annotation_review"};

// U+FFFD 的 UTF-8 编码（EF BF BD）。
//
// - 只作信号与对照，不作损坏判定：合法的大端整数本身也可能含这三个字节。
// - 损坏的判据是尾部整数不再是协议规定的 4/8 字节，落进 checkKeyLayout 的 *Bad 分支。
constexpr char kArrUfffd[] = "\xEF\xBF\xBD";
constexpr size_t kUfffdBytes = 3;

constexpr size_t kMaxSamples = 16;
constexpr size_t kMaxKeyHexChars = 256;

size_t verdictFamilyIndex(KeyLayoutVerdict eVerdict) {
    switch (eVerdict) {
        case KeyLayoutVerdict::kObjectChunkOk:
        case KeyLayoutVerdict::kObjectChunkBad:
            return 0;
        case KeyLayoutVerdict::kPackageVersionOk:
        case KeyLayoutVerdict::kPackageVersionBad:
            return 1;
        case KeyLayoutVerdict::kAnnotationEpisodeOk:
        case KeyLayoutVerdict::kAnnotationEpisodeBad:
            return 2;
        case KeyLayoutVerdict::kAnnotationReviewOk:
        case KeyLayoutVerdict::kAnnotationReviewBad:
            return 3;
        default:
            return kKeyFamilies;
    }
}

bool verdictIsBad(KeyLayoutVerdict eVerdict) {
    switch (eVerdict) {
        case KeyLayoutVerdict::kObjectChunkBad:
        case KeyLayoutVerdict::kPackageVersionBad:
        case KeyLayoutVerdict::kAnnotationEpisodeBad:
        case KeyLayoutVerdict::kAnnotationReviewBad:
            return true;
        default:
            return false;
    }
}

bool containsUfffd(std::string_view vText) {
    return vText.find(std::string_view(kArrUfffd, kUfffdBytes)) != std::string_view::npos;
}

// 键的十六进制（上限 kMaxKeyHexChars 字符）：报告里定位记录用，不含业务值。
std::string keyHexBounded(std::string_view vKey) {
    std::string strHex = sp::hexEncode(reinterpret_cast<const unsigned char *>(vKey.data()),
                                       vKey.size());
    if (strHex.size() > kMaxKeyHexChars) {
        strHex.resize(kMaxKeyHexChars);
    }
    return strHex;
}

std::string keyDigest(std::string_view vKey) { return sha256Hex(vKey).substr(0, 16); }

std::string familyNameOf(size_t nFamily) {
    return nFamily < kKeyFamilies ? std::string(kArrKeyFamilyNames[nFamily]) : std::string("-");
}

// ---- 旧格式快照正文的容忍解析（SAX）----
struct LegacyEntry {
    std::string m_strKey;
    std::string m_strValue;
    bool m_bValueIsString = false;
};

struct LegacyCf {
    std::string m_strName;
    bool m_bObject = false;  // 旧格式的 CF 值必须是对象 {"<原始键>":"<原始值>"}
    std::vector<LegacyEntry> m_vEntries;
};

struct LegacyBody {
    bool m_bHasData = false;
    bool m_bHasFormat = false;
    uint64_t m_u64Format = 0;
    bool m_bHasCommitIndex = false;
    uint64_t m_u64CommitIndex = 0;
    bool m_bHasTerm = false;
    uint64_t m_u64Term = 0;
    bool m_bSawUnexpectedTopLevel = false;
    std::vector<LegacyCf> m_vCfs;
};

// 旧格式快照正文的容忍解析。
//
// 不用 parseJsonStrict：它显式拒绝重复键，而损坏快照的撞键正表现为同一被污染的键名
// 出现多次。
//
// - nlohmann 的常规解析会把重复键折叠成一条，静默丢掉一半条目。
// - SAX 回调不去重，键值按出现顺序原样收集。
class LegacySnapshotSax final : public Json::json_sax_t {
public:
    explicit LegacySnapshotSax(LegacyBody *pOut) : m_pOut(pOut) {}

    bool null() override { return consumeOther(); }
    bool boolean(bool /*bValue*/) override { return consumeOther(); }
    bool number_integer(number_integer_t nValue) override {
        return consumeTopLevelNumber(nValue < 0 ? 0ULL : static_cast<uint64_t>(nValue), nValue < 0);
    }
    bool number_unsigned(number_unsigned_t uValue) override {
        return consumeTopLevelNumber(uValue, false);
    }
    bool number_float(number_float_t /*dValue*/, const string_t & /*strRaw*/) override {
        return consumeOther();
    }
    bool binary(binary_t & /*vValue*/) override {
        return fail("快照正文含二进制值（不是旧格式 JSON 文本）");
    }
    bool string(string_t &strValue) override {
        // 只有 data.<cf> 对象里的成员才是"键→值"对；顶层字符串字段不影响重建。
        if (!m_vRoles.empty() && m_vRoles.back() == SaxRole::kCf) {
            LegacyEntry entry;
            entry.m_strKey = m_strPendingKey;
            entry.m_strValue = strValue;
            entry.m_bValueIsString = true;
            m_pOut->m_vCfs.back().m_vEntries.push_back(std::move(entry));
        }
        m_strPendingKey.clear();
        return true;
    }
    bool start_object(std::size_t /*nElements*/) override { return beginContainer(true); }
    bool start_array(std::size_t /*nElements*/) override { return beginContainer(false); }
    bool key(string_t &strKey) override {
        m_strPendingKey = strKey;
        return true;
    }
    bool end_object() override { return endContainer(); }
    bool end_array() override { return endContainer(); }
    bool parse_error(std::size_t /*nPosition*/, const std::string & /*strToken*/,
                     const Json::exception &exException) override {
        return fail(std::string("快照正文不是合法 JSON: ") + exException.what());
    }

private:
    // 容器栈：kTop = 顶层对象，kData = data 对象，kCf = 某个 CF 的对象，kOther = 其它。
    enum class SaxRole { kTop, kData, kCf, kOther };

    bool beginContainer(bool bObject) {
        if (m_vRoles.empty()) {
            m_vRoles.push_back(SaxRole::kTop);
        } else if (m_vRoles.back() == SaxRole::kTop && m_strPendingKey == "data") {
            m_pOut->m_bHasData = true;
            m_vRoles.push_back(SaxRole::kData);
        } else if (m_vRoles.back() == SaxRole::kData) {
            LegacyCf cf;
            cf.m_strName = m_strPendingKey;
            cf.m_bObject = bObject;
            m_pOut->m_vCfs.push_back(std::move(cf));
            m_vRoles.push_back(SaxRole::kCf);
        } else {
            m_vRoles.push_back(SaxRole::kOther);
        }
        m_strPendingKey.clear();
        return true;
    }

    bool endContainer() {
        if (m_vRoles.empty()) {
            return fail("快照正文的 JSON 结构不平衡");
        }
        m_vRoles.pop_back();
        return true;
    }

    bool consumeTopLevelNumber(uint64_t u64Value, bool bNegative) {
        if (!m_vRoles.empty() && m_vRoles.back() == SaxRole::kTop && !bNegative) {
            if (m_strPendingKey == "commit_index") {
                m_pOut->m_bHasCommitIndex = true;
                m_pOut->m_u64CommitIndex = u64Value;
            } else if (m_strPendingKey == "term") {
                m_pOut->m_bHasTerm = true;
                m_pOut->m_u64Term = u64Value;
            } else if (m_strPendingKey == "format") {
                m_pOut->m_bHasFormat = true;
                m_pOut->m_u64Format = u64Value;
            }
        }
        m_strPendingKey.clear();
        return true;
    }

    bool consumeOther() {
        m_strPendingKey.clear();
        return true;
    }

    bool fail(const std::string &strError) {
        if (m_strError.empty()) {
            m_strError = strError;
        }
        return false;
    }

public:
    std::string error() const { return m_strError; }

private:
    LegacyBody *m_pOut;
    std::vector<SaxRole> m_vRoles;
    std::string m_strPendingKey;
    std::string m_strError;
};

// 污染键与重建键的逐字节对照。
//
// - 污染文本里每段 U+FFFD 恰好对应原键中一个 >=0x80 的字节，其余字节必须逐字节相同，
//   长度也必须对上。
// - 这同时校验值重建出的整数与键里幸存的字节一致。去掉这一步，值被写错的条目会被静默
//   接受成另一个键。
bool pollutedMatchesCanonical(std::string_view vPolluted, std::string_view vCanonical) {
    const std::string_view vUfffd(kArrUfffd, kUfffdBytes);
    size_t nAtCanonical = 0;
    size_t nAtPolluted = 0;
    size_t nWildcards = 0;
    while (nAtPolluted < vPolluted.size()) {
        if (vPolluted.substr(nAtPolluted, kUfffdBytes) == vUfffd) {
            if (nAtCanonical >= vCanonical.size() ||
                static_cast<unsigned char>(vCanonical[nAtCanonical]) < 0x80U) {
                return false;
            }
            ++nAtCanonical;
            nAtPolluted += kUfffdBytes;
            ++nWildcards;
            continue;
        }
        if (nAtCanonical >= vCanonical.size() ||
            vPolluted[nAtPolluted] != vCanonical[nAtCanonical]) {
            return false;
        }
        ++nAtPolluted;
        ++nAtCanonical;
    }
    return nAtCanonical == vCanonical.size() && nWildcards > 0;
}

// 用值重建原键。
//
// - 尾部大端整数已被替换破坏，只能从记录正文取回（docs/store-design.md §2）。
// - 键的 ASCII 前缀（对象、包、项目标识）必须与值里的字段一致，否则拒绝。
bool rebuildKeyFromValue(const LegacyEntry &entry, std::string *pstrKey, std::string *pstrWhy) {
    NumericKeyPrefix prefix;
    if (!decodeNumericKeyFamilyPrefix(entry.m_strKey, &prefix)) {
        *pstrWhy = "键的 ASCII 前缀不符合四个数值键族的协议（无法归族）";
        return false;
    }
    Json jsValue;
    try {
        jsValue = parseJsonStrict(entry.m_strValue, "legacy_snapshot_value");
    } catch (const std::exception &) {
        *pstrWhy = "值不是合法 JSON（取不回整数段）";
        return false;
    }
    if (!jsValue.is_object()) {
        *pstrWhy = "值不是 JSON 对象";
        return false;
    }
    const auto strFieldMatches = [&jsValue](const char *szField,
                                            const std::string &strExpect) {
        return jsValue.contains(szField) && jsValue[szField].is_string() &&
               jsValue[szField].get<std::string>() == strExpect;
    };
    switch (prefix.m_eFamily) {
        case NumericKeyFamily::kObjectChunk: {
            // ChunkRef 记录 {"index","chunk_id","length"}：对象 ID 只在键的 ASCII 前缀里。
            if (!jsValue.contains("index") || !jsValue["index"].is_number_unsigned()) {
                *pstrWhy = "值缺少块序号 index";
                return false;
            }
            const uint64_t u64Index = jsValue["index"].get<uint64_t>();
            if (u64Index > 0xFFFFFFFFULL) {
                *pstrWhy = "值里的块序号超出 be32 范围";
                return false;
            }
            *pstrKey = keyObjectChunk(prefix.m_strFirst, static_cast<uint32_t>(u64Index));
            return true;
        }
        case NumericKeyFamily::kPackageVersion: {
            if (!strFieldMatches("package_id", prefix.m_strFirst)) {
                *pstrWhy = "值里的 package_id 与键前缀不一致";
                return false;
            }
            if (!jsValue.contains("version") || !jsValue["version"].is_number_unsigned()) {
                *pstrWhy = "值缺少版本号 version";
                return false;
            }
            *pstrKey = keyPackageVersion(prefix.m_strFirst, jsValue["version"].get<uint64_t>());
            return true;
        }
        case NumericKeyFamily::kAnnotationEpisode: {
            if (!strFieldMatches("project_id", prefix.m_strFirst) ||
                !strFieldMatches("package_id", prefix.m_strSecond)) {
                *pstrWhy = "值里的 project_id/package_id 与键前缀不一致";
                return false;
            }
            if (!jsValue.contains("episode_index") || !jsValue["episode_index"].is_number_unsigned()) {
                *pstrWhy = "值缺少 episode_index";
                return false;
            }
            *pstrKey = keyAnnotationEpisode(prefix.m_strFirst, prefix.m_strSecond,
                                            jsValue["episode_index"].get<uint64_t>());
            return true;
        }
        case NumericKeyFamily::kAnnotationReview: {
            if (!strFieldMatches("project_id", prefix.m_strFirst) ||
                !strFieldMatches("package_id", prefix.m_strSecond)) {
                *pstrWhy = "值里的 project_id/package_id 与键前缀不一致";
                return false;
            }
            if (!jsValue.contains("episode_index") || !jsValue["episode_index"].is_number_unsigned() ||
                !jsValue.contains("review_seq") || !jsValue["review_seq"].is_number_unsigned()) {
                *pstrWhy = "值缺少 episode_index/review_seq";
                return false;
            }
            *pstrKey = keyAnnotationReview(prefix.m_strFirst, prefix.m_strSecond,
                                           jsValue["episode_index"].get<uint64_t>(),
                                           jsValue["review_seq"].get<uint64_t>());
            return true;
        }
    }
    *pstrWhy = "未知键族";
    return false;
}

// ---- 报告汇总 ----
struct FamilyStat {
    uint64_t m_u64Intact = 0;
    uint64_t m_u64Damaged = 0;
    uint64_t m_u64Rebuilt = 0;
    uint64_t m_u64Unrebuildable = 0;
    Json m_jsSamples = Json::array();

    void addSample(const std::string &strKey, const std::string &strReason) {
        if (m_jsSamples.size() >= kMaxSamples) {
            return;
        }
        m_jsSamples.push_back({{"reason", strReason},
                               {"key_sha256", keyDigest(strKey)},
                               {"key_hex", keyHexBounded(strKey)}});
    }
};

struct ConflictRecord {
    std::string m_strForm;
    std::string m_strFamily;
    std::string m_strKey;
    bool m_bBlocking = false;
};

struct PlannedCf {
    std::string m_strName;
    uint8_t m_u8CfId = 0;
    std::vector<std::pair<std::string, std::string>> m_vKeyValues;
    uint64_t m_u64Entries = 0;
};

struct RepairRun {
    Json m_jsLegacy = Json::object();
    Json m_jsRaft = Json::object();
    Json m_jsAfter = Json::object();
    std::vector<FamilyStat> m_vFamilies = std::vector<FamilyStat>(kKeyFamilies);
    std::vector<ConflictRecord> m_vConflicts;
    std::vector<std::string> m_vProblems;
    std::string m_strIncomplete;
    std::string m_strAction = "none";
    bool m_bNeedsRepair = false;
    bool m_bApplied = false;
    uint64_t m_u64DuplicateKeyTexts = 0;
    uint64_t m_u64PollutedEntries = 0;
    uint64_t m_u64ValuesWithUfffd = 0;
    uint64_t m_u64OtherEntries = 0;

    // 条目级拒绝优先判据：重建后键冲突、损坏键不属于四个数值键族、值无法重建键、值与键里
    // 幸存字节不一致，都中止且不写。
    //
    // - 与工具级问题（m_vProblems）一样必须挡住写回。
    // - 只报异常却把结果写进现场，等于把可疑键固化成权威快照。
    bool hasBlockingConflict() const {
        for (const ConflictRecord &conflict : m_vConflicts) {
            if (conflict.m_bBlocking) {
                return true;
            }
        }
        return false;
    }

    Json buildFamiliesJson() const {
        Json jsFamilies = Json::object();
        for (size_t nFamily = 0; nFamily < kKeyFamilies; ++nFamily) {
            const FamilyStat &stat = m_vFamilies[nFamily];
            Json jsFamily = {{"entries", stat.m_u64Intact + stat.m_u64Damaged},
                             {"intact", stat.m_u64Intact},
                             {"damaged", stat.m_u64Damaged},
                             {"rebuilt", stat.m_u64Rebuilt},
                             {"unrebuildable", stat.m_u64Unrebuildable}};
            if (!stat.m_jsSamples.empty()) {
                jsFamily["rebuilt_key_samples"] = stat.m_jsSamples;
            }
            jsFamilies[kArrKeyFamilyNames[nFamily]] = std::move(jsFamily);
        }
        return jsFamilies;
    }

    Json buildConflictsJson() const {
        Json jsForms = Json::object();
        Json jsItems = Json::array();
        uint64_t u64Blocking = 0;
        for (const ConflictRecord &conflict : m_vConflicts) {
            const uint64_t u64Count = jsForms.contains(conflict.m_strForm)
                                          ? jsForms[conflict.m_strForm].get<uint64_t>()
                                          : 0ULL;
            jsForms[conflict.m_strForm] = u64Count + 1ULL;
            if (conflict.m_bBlocking) {
                ++u64Blocking;
            }
            if (jsItems.size() < kMaxSamples) {
                jsItems.push_back({{"form", conflict.m_strForm},
                                   {"family", conflict.m_strFamily},
                                   {"key_sha256", keyDigest(conflict.m_strKey)},
                                   {"key_hex", keyHexBounded(conflict.m_strKey)}});
            }
        }
        return {{"total", static_cast<uint64_t>(m_vConflicts.size())},
                {"blocking", u64Blocking},
                {"by_form", jsForms},
                {"items", jsItems},
                {"items_truncated", m_vConflicts.size() > jsItems.size()}};
    }

    OfflineSnapshotRepair finish() const {
        OfflineSnapshotRepair result;
        std::vector<std::string> vProblems = m_vProblems;
        uint64_t u64Blocking = 0;
        for (const ConflictRecord &conflict : m_vConflicts) {
            if (conflict.m_bBlocking) {
                ++u64Blocking;
            }
        }
        std::string strStatus;
        if (!m_strIncomplete.empty()) {
            result.m_bComplete = false;
            result.m_nExitCode = 1;
            result.m_strError = m_strIncomplete;
            strStatus = "incomplete";
        } else {
            result.m_bComplete = true;
            if (!vProblems.empty() || u64Blocking > 0U) {
                result.m_nExitCode = 2;
                strStatus = "abnormal";
            } else if (!m_bApplied && m_bNeedsRepair) {
                // dry-run 的"完成但异常"：现场确有损坏，但本工具按约定没有写任何文件。
                vProblems.push_back(
                    "dry-run：检测到需要重建的键，未写回任何文件（加 --apply 才写回 v2 快照）");
                result.m_nExitCode = 2;
                strStatus = "abnormal";
            } else {
                result.m_bHealthy = true;
                result.m_nExitCode = 0;
                strStatus = "healthy";
            }
        }
        Json jsOverall = {{"status", strStatus},
                          {"exit_code", result.m_nExitCode},
                          {"action", m_strAction},
                          {"needs_repair", m_bNeedsRepair},
                          {"applied", m_bApplied},
                          {"polluted_entries", m_u64PollutedEntries},
                          {"duplicate_key_texts", m_u64DuplicateKeyTexts},
                          {"values_with_ufffd", m_u64ValuesWithUfffd},
                          {"problems", vProblems}};
        if (result.m_nExitCode == 1) {
            jsOverall["reason"] = m_strIncomplete;
        }
        // 残余风险必须出现在报告里，并标注需业务方确认。
        //
        // - 污染发生到该快照之间的删除与更新可能丢失，已删除的记录可能复活。
        // - 本工具只重建键、只把解析到的字节原样写成 v2，不重放或回滚日志，也不还原已被
        //   替换的字节。这部分风险无法由本工具消除。
        const Json jsResidualRisk = {
            {"requires_business_confirmation", true},
            {"deleted_records_may_resurrect", true},
            {"updates_since_pollution_may_be_lost", true},
            {"keys_only", true},
            {"note", "污染发生到该快照之间，针对这些记录的删除与更新可能丢失、已删除的记录"
                     "可能复活；本工具只重建键、只把解析到的字节原样写成 v2，不重放/不回滚"
                     "日志，也不还原已被替换的字节——启用（--apply 后启动服务）前必须人工"
                     "核对本报告并由业务方确认"}};
        result.m_jsReport = {{"legacy_snapshot", m_jsLegacy},
                             {"raft_log", m_jsRaft},
                             {"key_families", buildFamiliesJson()},
                             {"conflicts", buildConflictsJson()},
                             {"residual_risk", jsResidualRisk},
                             {"snapshot_after", m_jsAfter},
                             {"overall", jsOverall}};
        return result;
    }
};

// 复验新正文与修复计划一致。
//
// - 新正文必须能被严格解析（v2 无重复键、合法 UTF-8），每个键值都能 base64 解码。
// - 四个数值键族的键布局全部合法，四族计数与修复计划逐项一致。
// - 能构造出来不算证据：计数对不上说明条目被静默丢弃或写进了错键。
//   （见 tests/engine_repair_unit.cpp）
bool verifyV2Body(const std::string &strV2, const std::array<uint64_t, kKeyFamilies> &arrExpect,
                  Json *pjsAfter, std::vector<std::string> *pvProblems) {
    Json js;
    try {
        js = parseJsonStrict(strV2, "v2_snapshot");
    } catch (const std::exception &exException) {
        pvProblems->push_back(std::string("v2 正文不是合法 JSON（含重复键或非法 UTF-8）: ") +
                              exException.what());
        return false;
    }
    if (js.value("format", 0ULL) != 2ULL || !js.contains("data") || !js["data"].is_object()) {
        pvProblems->push_back("v2 正文缺少 format:2 或 data 对象");
        return false;
    }
    std::array<uint64_t, kKeyFamilies> arrCounts{};
    uint64_t u64Records = 0;
    uint64_t u64BadKeys = 0;
    uint64_t u64OtherKeys = 0;
    for (const auto &[strCf, jsCf] : js["data"].items()) {
        if (snapshotCfIdForName(strCf) == 0) {
            pvProblems->push_back("v2 正文含未知 CF 名: " + strCf);
            return false;
        }
        if (!jsCf.is_array()) {
            pvProblems->push_back("v2 正文的 CF 值不是数组: " + strCf);
            return false;
        }
        std::string strPrevKey;
        bool bHasPrev = false;
        for (const auto &jsEntry : jsCf) {
            if (!jsEntry.is_object() || !jsEntry.contains("k") || !jsEntry.contains("v")) {
                pvProblems->push_back("v2 正文条目形状非法");
                return false;
            }
            std::string strKey;
            std::string strValue;
            if (!base64UrlDecode(jsEntry["k"].get<std::string>(), strKey) ||
                !base64UrlDecode(jsEntry["v"].get<std::string>(), strValue)) {
                pvProblems->push_back("v2 正文条目 base64 解码失败");
                return false;
            }
            ++u64Records;
            if (bHasPrev && !(strPrevKey < strKey)) {
                pvProblems->push_back("v2 正文同 CF 键非严格递增（重复键或乱序）: " + strCf);
                return false;
            }
            strPrevKey = strKey;
            bHasPrev = true;
            if (strCf != MetaState::cfMeta()) {
                continue;
            }
            const KeyLayoutVerdict eVerdict = checkKeyLayout(strKey);
            const size_t nFamily = verdictFamilyIndex(eVerdict);
            if (verdictIsBad(eVerdict)) {
                ++u64BadKeys;
            } else if (nFamily < kKeyFamilies) {
                ++arrCounts[nFamily];
            } else {
                ++u64OtherKeys;
            }
        }
    }
    if (u64BadKeys != 0) {
        pvProblems->push_back("v2 正文含布局不合协议的 meta 键");
    }
    for (size_t nFamily = 0; nFamily < kKeyFamilies; ++nFamily) {
        if (arrCounts[nFamily] != arrExpect[nFamily]) {
            pvProblems->push_back(std::string("v2 正文键族计数与修复计划不一致: ") +
                                  kArrKeyFamilyNames[nFamily]);
        }
    }
    if (!pvProblems->empty()) {
        return false;
    }
    *pjsAfter = {{"format", 2},
                 {"records", u64Records},
                 {"bad_keys", u64BadKeys},
                 {"other_meta_keys", u64OtherKeys},
                 {"key_families", Json::object()}};
    for (size_t nFamily = 0; nFamily < kKeyFamilies; ++nFamily) {
        (*pjsAfter)["key_families"][kArrKeyFamilyNames[nFamily]] = arrCounts[nFamily];
    }
    return true;
}

}  // namespace

// 离线修复入口：读现场、重建键、复验，按 bApply 决定是否写回。
//
// - bApply 为 false 时只生成报告，不写任何文件。
// - 任何一步无法确定现场状态都返回"未完成"（退出码 1），不猜测结论。
OfflineSnapshotRepair repairOfflineSnapshot(const Config &config, bool bApply) {
    RepairRun run;
    const fs::path pathRoot = config.m_pathRoot;

    // ---- 现场存在性：先于任何写入判定 ----
    // 数据目录、meta、raft 缺失时无从确定现场与边界。
    //
    // - 一律报"未完成"，不先建库再给一份健康报告（与只读检测、rebuild-snapshot 同一约定）。
    // - 这条路径也不留下 instance.lock。
    std::error_code resEc;
    if (!fs::is_directory(pathRoot, resEc)) {
        run.m_strIncomplete = "数据目录不存在（修复不创建）: " + pathRoot.string();
        return run.finish();
    }
    if (!fs::is_directory(pathRoot / "meta", resEc)) {
        run.m_strIncomplete = "元数据库目录不存在（修复不创建）: " + (pathRoot / "meta").string();
        return run.finish();
    }
    if (!fs::is_directory(pathRoot / "raft", resEc)) {
        run.m_strIncomplete = "Raft 库目录不存在（无法确定快照边界）: " +
                              (pathRoot / "raft").string();
        return run.finish();
    }

    // ---- 实例锁：服务运行期间持有同一把 flock ----
    // 拿不到即拒绝。判定在存在性检查之后、任何写入之前，因此"服务在跑"与"现场不完整"
    // 两条失败路径都不改动现场。
    std::unique_ptr<sp::InstanceLock> upLock;
    try {
        upLock = std::make_unique<sp::InstanceLock>(pathRoot / "instance.lock");
    } catch (const std::exception &errorException) {
        run.m_strIncomplete = std::string("取实例锁失败（须先停止服务）: ") + errorException.what();
        return run.finish();
    }

    // ---- 只读阶段：Raft 边界、快照正文与日志体检 ----
    std::string strBody;
    const std::string strMetaCf = MetaState::cfMeta();
    uint64_t u64SnapIndex = 0;
    uint64_t u64SnapTerm = 0;
    uint64_t u64CommitIndex = 0;
    uint64_t u64LastApplied = 0;
    uint64_t u64LastIndex = 0;
    bool bDescriptorPresent = false;
    bool bInstallPending = false;
    std::string strDescriptorPath;
    bool bStaleLegacyBody = false;
    bool bStaleLegacyBodyHasUfffd = false;
    uint64_t u64ReplayTo = 0;
    try {
        RaftLog log(config, config.m_strNodeId);
        log.openReadOnly();
        u64SnapIndex = log.snapshotIndex();
        u64SnapTerm = log.snapshotTerm();
        u64CommitIndex = log.commitIndex();
        u64LastApplied = log.lastApplied();
        u64LastIndex = log.lastIndex();
        const auto optFile = log.loadSnapshotFile();
        const auto optBody = log.loadSnapshot();
        const auto optMarker = log.pendingSnapshotInstall();
        const RaftLog::LogContinuityReport continuity = log.inspectLogContinuity();
        log.close();
        bDescriptorPresent = optFile.has_value();
        if (optFile.has_value()) {
            strDescriptorPath = optFile->m_desc.m_strPath;
        }
        bInstallPending = optMarker.has_value();
        if (bDescriptorPresent && optBody.has_value()) {
            bStaleLegacyBody = true;
            bStaleLegacyBodyHasUfffd = containsUfffd(*optBody);
        }
        u64ReplayTo = std::min(u64CommitIndex, u64LastIndex);
        run.m_jsRaft = {{"snapshot_index", u64SnapIndex},
                        {"snapshot_term", u64SnapTerm},
                        {"last_applied", u64LastApplied},
                        {"commit_index", u64CommitIndex},
                        {"last_index", u64LastIndex},
                        {"entries", continuity.m_u64Entries},
                        {"contiguous", continuity.m_bContiguous},
                        {"bounds_sane", continuity.m_bBoundsSane},
                        {"install_pending", bInstallPending},
                        {"file_descriptor_present", bDescriptorPresent},
                        {"replay_from_index", u64SnapIndex},
                        {"replay_to_index", u64ReplayTo},
                        {"entries_to_replay",
                         u64ReplayTo > u64SnapIndex ? u64ReplayTo - u64SnapIndex : 0ULL}};
        if (!continuity.m_bComplete) {
            run.m_strIncomplete = "Raft 日志检测未完成: " + continuity.m_strError;
            return run.finish();
        }
        if (!continuity.m_bContiguous) {
            run.m_vProblems.push_back("Raft 日志不连续（首个缺失索引 " +
                                      std::to_string(continuity.m_u64MissingIndex) +
                                      "）：拒绝修复");
            return run.finish();
        }
        if (!continuity.m_bBoundsSane) {
            run.m_vProblems.push_back(
                "Raft 边界不自洽（快照 <= 已应用 <= 已提交 <= 末条不成立）：拒绝修复");
            return run.finish();
        }
        if (bInstallPending) {
            run.m_vProblems.push_back(
                "存在未完成的快照安装标记（安装中途的正文不可作为修复源）：拒绝修复");
            return run.finish();
        }
        if (optBody.has_value()) {
            strBody = *optBody;
        }
    } catch (const std::exception &errorException) {
        run.m_strIncomplete =
            std::string("快照读取未完成（节点应处于停机状态）: ") + errorException.what();
        return run.finish();
    }

    // ---- 现场形态判定 ----
    if (bDescriptorPresent) {
        // format:3 是 base64 二进制记录流，不受本缺陷影响；启动按描述符恢复，旧正文不参与。
        run.m_jsLegacy = {{"source", "descriptor"},
                          {"path", strDescriptorPath},
                          {"note", "启动按 format:3 文件快照恢复，旧正文不参与，无需修复"}};
        if (bStaleLegacyBody) {
            run.m_jsLegacy["stale_legacy_body_present"] = true;
            run.m_jsLegacy["stale_legacy_body_has_ufffd"] = bStaleLegacyBodyHasUfffd;
        }
        run.m_jsAfter = {{"written", false}, {"reason", "no_legacy_body_to_repair"}};
        return run.finish();
    }
    if (strBody.empty()) {
        run.m_jsLegacy = {{"source", "none"}};
        run.m_jsAfter = {{"written", false}, {"reason", "no_snapshot_body"}};
        return run.finish();
    }

    // ---- 容忍重复键地解析正文 ----
    LegacyBody body;
    LegacySnapshotSax sax(&body);
    const bool bSaxOk = Json::sax_parse(strBody, &sax);
    run.m_jsLegacy = {{"source", "raft_body"},
                      {"path", ""},
                      {"snapshot_index", u64SnapIndex},
                      {"snapshot_term", u64SnapTerm},
                      {"bytes", static_cast<uint64_t>(strBody.size())},
                      {"sha256", sha256Hex(strBody)},
                      {"has_ufffd", containsUfffd(strBody)},
                      {"duplicate_keys_tolerated", true}};
    if (!bSaxOk) {
        run.m_vProblems.push_back("快照正文无法解析（不能重建）: " +
                                  (sax.error().empty() ? std::string("JSON 结构异常") : sax.error()));
        return run.finish();
    }
    uint64_t u64TotalEntries = 0;
    for (const LegacyCf &cf : body.m_vCfs) {
        u64TotalEntries += static_cast<uint64_t>(cf.m_vEntries.size());
    }
    run.m_jsLegacy["format"] = body.m_bHasFormat ? body.m_u64Format : 0ULL;
    run.m_jsLegacy["records"] = u64TotalEntries;
    run.m_jsLegacy["commit_index"] = body.m_bHasCommitIndex ? body.m_u64CommitIndex : 0ULL;
    run.m_jsLegacy["term"] = body.m_bHasTerm ? body.m_u64Term : 0ULL;
    Json jsCfNames = Json::array();
    for (const LegacyCf &cf : body.m_vCfs) {
        jsCfNames.push_back(cf.m_strName);
    }
    run.m_jsLegacy["data_cfs"] = jsCfNames;
    if (!body.m_bHasData) {
        run.m_vProblems.push_back("快照正文缺少 data 对象：拒绝修复");
        return run.finish();
    }
    if (body.m_bHasFormat && body.m_u64Format != 0ULL && body.m_u64Format != 2ULL) {
        run.m_vProblems.push_back("未知快照格式（既非 0/无 format 也非 2）：拒绝修复");
        return run.finish();
    }
    if (body.m_bHasFormat && body.m_u64Format == 2ULL) {
        // 已是 v2（键值 base64）：损坏形态不可能出现在这里，无需修复。
        run.m_jsAfter = {{"written", false}, {"reason", "already_v2"}};
        return run.finish();
    }
    // 旧格式：正文里的 term 必须与 Raft 库记录的边界任期一致，否则正文与边界不是同一次导出。
    if (!body.m_bHasTerm || body.m_u64Term != u64SnapTerm) {
        run.m_vProblems.push_back(
            "旧格式正文的 term 与 Raft 快照边界不一致（正文与边界不是同一次导出）：拒绝修复");
        return run.finish();
    }
    if (u64SnapIndex == 0) {
        run.m_vProblems.push_back("快照边界为 0（启动路径不会恢复该正文）：拒绝修复");
        return run.finish();
    }
    if (!containsUfffd(strBody)) {
        // 旧格式但无损：当前二进制可正常恢复它，下一次快照自然写成 v2，无需修复。
        run.m_jsAfter = {{"written", false}, {"reason", "legacy_intact"}};
        return run.finish();
    }
    run.m_bNeedsRepair = true;

    // ---- 逐条重建：四个数值键族用值重建原键，其余条目原样保留 ----
    std::vector<PlannedCf> vPlanned;
    std::map<std::string, uint64_t> mapKeyTextCount;
    for (const LegacyCf &cf : body.m_vCfs) {
        PlannedCf planned;
        planned.m_strName = cf.m_strName;
        planned.m_u8CfId = snapshotCfIdForName(cf.m_strName);
        if (planned.m_u8CfId == 0) {
            run.m_vProblems.push_back("快照正文含未知 CF 名: " + cf.m_strName + "：拒绝修复");
            continue;
        }
        if (!cf.m_bObject) {
            run.m_vProblems.push_back("旧格式快照的 CF 值不是对象: " + cf.m_strName + "：拒绝修复");
            continue;
        }
        planned.m_u64Entries = static_cast<uint64_t>(cf.m_vEntries.size());
        const bool bMetaCf = (cf.m_strName == strMetaCf);
        for (const LegacyEntry &entry : cf.m_vEntries) {
            ++mapKeyTextCount[entry.m_strKey];
            const KeyLayoutVerdict eVerdict = checkKeyLayout(entry.m_strKey);
            const size_t nFamily = verdictFamilyIndex(eVerdict);
            const bool bDamagedInFamily = bMetaCf && verdictIsBad(eVerdict) &&
                                          nFamily < kKeyFamilies;
            if (bDamagedInFamily) {
                // 损坏形态：尾部大端整数含 >=0x80 的字节，被替换成 U+FFFD。
                ++run.m_u64PollutedEntries;
                FamilyStat &stat = run.m_vFamilies[nFamily];
                ++stat.m_u64Damaged;
                if (!entry.m_bValueIsString) {
                    ++stat.m_u64Unrebuildable;
                    run.m_vConflicts.push_back({"non_string_value", familyNameOf(nFamily),
                                                entry.m_strKey, true});
                    continue;
                }
                std::string strRebuilt;
                std::string strWhy;
                if (!rebuildKeyFromValue(entry, &strRebuilt, &strWhy)) {
                    ++stat.m_u64Unrebuildable;
                    run.m_vConflicts.push_back({"unrebuildable_damaged_key",
                                                familyNameOf(nFamily), entry.m_strKey, true});
                    stat.addSample(entry.m_strKey, "unrebuildable: " + strWhy);
                    continue;
                }
                if (!pollutedMatchesCanonical(entry.m_strKey, strRebuilt)) {
                    ++stat.m_u64Unrebuildable;
                    run.m_vConflicts.push_back({"key_value_inconsistent",
                                                familyNameOf(nFamily), entry.m_strKey, true});
                    stat.addSample(entry.m_strKey, "key_value_inconsistent");
                    continue;
                }
                ++stat.m_u64Rebuilt;
                stat.addSample(strRebuilt, "rebuilt");
                planned.m_vKeyValues.emplace_back(std::move(strRebuilt), entry.m_strValue);
                continue;
            }
            if (nFamily < kKeyFamilies && !bMetaCf) {
                run.m_vProblems.push_back("数值键族的键出现在非 meta CF（" + cf.m_strName +
                                          "）：拒绝修复");
                continue;
            }
            if (nFamily < kKeyFamilies) {
                ++run.m_vFamilies[nFamily].m_u64Intact;
                planned.m_vKeyValues.emplace_back(entry.m_strKey, entry.m_strValue);
                continue;
            }
            if (containsUfffd(entry.m_strKey)) {
                // 含 U+FFFD 却不属于四个数值键族：无法重建，也无法判定其真实键，拒绝修复。
                // 通用规则是损坏键不属于这四个键族时中止且不写。
                run.m_vConflicts.push_back({"damaged_key_outside_families", "-", entry.m_strKey,
                                            true});
                continue;
            }
            if (!entry.m_bValueIsString) {
                // 旧格式的值必须是字符串；非字符串无法写进 v2（base64 需要字节串）。
                run.m_vConflicts.push_back({"non_string_value", "-", entry.m_strKey, true});
                continue;
            }
            ++run.m_u64OtherEntries;
            planned.m_vKeyValues.emplace_back(entry.m_strKey, entry.m_strValue);
        }
        vPlanned.push_back(std::move(planned));
    }
    for (const auto &[strKey, u64Count] : mapKeyTextCount) {
        if (u64Count < 2U || !containsUfffd(strKey)) {
            continue;
        }
        // 撞键形态：两个不同的原始键被替换成同一段键文本。
        //
        // - 可恢复：由值重建得到不同键，因此只如实报告、不阻塞。
        // - 重建后的键仍要过一遍唯一性检查。
        ++run.m_u64DuplicateKeyTexts;
        run.m_vConflicts.push_back(
            {"duplicate_polluted_key_text", familyNameOf(verdictFamilyIndex(checkKeyLayout(strKey))),
             strKey, false});
    }
    // 值里含 U+FFFD：值里的字节已经被替换掉，不可还原（绝不找回已删除的字节）。
    for (const LegacyCf &cf : body.m_vCfs) {
        for (const LegacyEntry &entry : cf.m_vEntries) {
            if (containsUfffd(entry.m_strValue)) {
                ++run.m_u64ValuesWithUfffd;
            }
        }
    }
    run.m_jsLegacy["polluted_entries"] = run.m_u64PollutedEntries;
    run.m_jsLegacy["duplicate_key_texts"] = run.m_u64DuplicateKeyTexts;
    run.m_jsLegacy["values_with_ufffd"] = run.m_u64ValuesWithUfffd;
    run.m_jsLegacy["other_entries"] = run.m_u64OtherEntries;

    // ---- 重建后的键唯一性：与完好键、与其它重建键都不能撞 ----
    for (PlannedCf &planned : vPlanned) {
        std::sort(planned.m_vKeyValues.begin(), planned.m_vKeyValues.end(),
                  [](const std::pair<std::string, std::string> &tpLeft,
                     const std::pair<std::string, std::string> &tpRight) {
                      return tpLeft.first < tpRight.first;
                  });
        for (size_t nIndex = 1; nIndex < planned.m_vKeyValues.size(); ++nIndex) {
            if (planned.m_vKeyValues[nIndex].first != planned.m_vKeyValues[nIndex - 1].first) {
                continue;
            }
            run.m_vConflicts.push_back({"rebuilt_key_collision",
                                        familyNameOf(verdictFamilyIndex(
                                            checkKeyLayout(planned.m_vKeyValues[nIndex].first))),
                                        planned.m_vKeyValues[nIndex].first, true});
        }
    }
    // 拒绝优先：工具级问题或任何阻塞冲突都不得继续，不把可疑键写成权威快照。
    if (!run.m_vProblems.empty() || run.hasBlockingConflict()) {
        return run.finish();
    }

    // ---- 组装 v2 正文（与 MetaState::snapshotJson 同一格式：{"format":2,
    //   "data":{"<cf>":[…]}}）----
    std::sort(vPlanned.begin(), vPlanned.end(),
              [](const PlannedCf &cfLeft, const PlannedCf &cfRight) {
                  return cfLeft.m_u8CfId < cfRight.m_u8CfId;
              });
    std::array<uint64_t, kKeyFamilies> arrExpect{};
    Json jsData = Json::object();
    uint64_t u64PlannedRecords = 0;
    for (const PlannedCf &planned : vPlanned) {
        Json jsEntries = Json::array();
        for (const auto &[strKey, strValue] : planned.m_vKeyValues) {
            jsEntries.push_back({{"k", base64UrlEncode(strKey)}, {"v", base64UrlEncode(strValue)}});
            ++u64PlannedRecords;
            if (planned.m_strName == strMetaCf) {
                const KeyLayoutVerdict eVerdict = checkKeyLayout(strKey);
                const size_t nFamily = verdictFamilyIndex(eVerdict);
                if (nFamily < kKeyFamilies) {
                    ++arrExpect[nFamily];
                }
            }
        }
        jsData[planned.m_strName] = std::move(jsEntries);
    }
    const uint64_t u64BodyCommitIndex = body.m_bHasCommitIndex ? body.m_u64CommitIndex : 0ULL;
    std::string strV2;
    try {
        // canonicalJson（strict）绝不替换非法字节：写出静默损坏的恢复依据比失败更糟。
        strV2 = canonicalJson({{"commit_index", u64BodyCommitIndex},
                               {"term", body.m_u64Term},
                               {"format", 2},
                               {"data", jsData}});
    } catch (const std::exception &exException) {
        run.m_vProblems.push_back(std::string("v2 正文编码失败: ") + exException.what());
        return run.finish();
    }

    // ---- 发布前复验：新正文必须自洽、四族计数与修复计划逐项一致 ----
    Json jsVerified = Json::object();
    std::vector<std::string> vVerifyProblems;
    const bool bVerified = verifyV2Body(strV2, arrExpect, &jsVerified, &vVerifyProblems);
    if (!bVerified) {
        for (const std::string &strProblem : vVerifyProblems) {
            run.m_vProblems.push_back(strProblem + "：已拒绝写回");
        }
        return run.finish();
    }
    run.m_jsAfter = {{"format", 2},
                     {"snapshot_index", u64SnapIndex},
                     {"snapshot_term", u64SnapTerm},
                     {"commit_index", u64BodyCommitIndex},
                     {"bytes", static_cast<uint64_t>(strV2.size())},
                     {"sha256", sha256Hex(strV2)},
                     {"records", u64PlannedRecords},
                     {"key_families", jsVerified["key_families"]},
                     {"bad_keys", 0},
                     {"verified", true},
                     {"written", false}};
    if (!bApply) {
        // dry-run：到此为止，不写任何文件、不写任何键。
        run.m_jsAfter["reason"] = "dry_run";
        return run.finish();
    }

    // ---- 写回：正文与边界在同一个 sync 批次落盘（在 saveSnapshot 内完成）----
    // 边界不变，快照之后的日志后缀保留；日志重放据此重建 (snapshotIndex, commitIndex]。
    try {
        RaftLog log(config, config.m_strNodeId);
        log.open();
        // 发布前复核：只读检查与实际写入之间不得有第三方改动现场（实例锁已排除服务实例，
        // 这里是自证）。边界不一致时绝不写回。
        if (log.snapshotIndex() != u64SnapIndex || log.snapshotTerm() != u64SnapTerm ||
            log.commitIndex() != u64CommitIndex || log.lastApplied() != u64LastApplied ||
            log.lastIndex() != u64LastIndex || log.loadSnapshotFile().has_value()) {
            run.m_strIncomplete = "发布前复核失败：现场边界在修复期间发生变化（未写回）";
            log.close();
            return run.finish();
        }
        if (!log.saveSnapshot(strV2, u64SnapIndex, u64SnapTerm)) {
            run.m_strIncomplete = "v2 正文写回落盘失败（旧正文未被替换）";
            log.close();
            return run.finish();
        }
        // 落盘确认：重新读回，必须与写出的正文逐字节一致；边界与日志后缀不得被动过。
        const auto optAfter = log.loadSnapshot();
        const uint64_t u64LastIndexAfter = log.lastIndex();
        const uint64_t u64CommitAfter = log.commitIndex();
        const uint64_t u64LastAppliedAfter = log.lastApplied();
        log.close();
        if (!optAfter.has_value() || *optAfter != strV2) {
            run.m_strIncomplete = "落盘确认失败：读回的正文与写出的不一致";
            return run.finish();
        }
        if (u64LastIndexAfter != u64LastIndex || u64CommitAfter != u64CommitIndex ||
            u64LastAppliedAfter != u64LastApplied) {
            run.m_strIncomplete = "落盘确认失败：Raft 边界在写回后发生变化";
            return run.finish();
        }
    } catch (const std::exception &errorException) {
        run.m_strIncomplete =
            std::string("写回未完成（节点应处于停机状态）: ") + errorException.what();
        return run.finish();
    }
    run.m_bApplied = true;
    run.m_strAction = run.m_u64PollutedEntries > 0U ? "repaired" : "converted";
    run.m_jsAfter["written"] = true;
    run.m_jsAfter["reason"] = "applied";
    return run.finish();
}

}  // namespace engine
}  // namespace sp
