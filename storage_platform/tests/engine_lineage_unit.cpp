/**
 * @file engine_lineage_unit.cpp
 * @brief 血缘身份、关系注册、native@1 规范化与分片的确定性单测。
 *
 * 约束：
 *   - 规范向量来自 docs/examples/lineage-v1（只读），用于证明实现与契约摘要一致。
 *   - 不使用时钟、网络或真实平台数据；所有断言只依赖输入字节。
 */

#include <algorithm>
#include <chrono>
#include <thread>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <limits>
#include <memory>
#include <optional>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include "engine/command.h"
#include "engine/engine_internal.h"
#include "engine/lineage.h"
#include "engine/lineage_auth.h"
#include "engine/lineage_adapters.h"
#include "engine/lineage_cv13.h"
#include "engine/lineage_activation_probe.h"
#include "engine/lineage_store.h"
#include "engine/metastate.h"
#include "engine/keycodec.h"
#include "engine/webrecord.h"
#include "common/jsonutil.h"
#include "support/engine_unit_fixtures.h"

#ifdef SP_HAVE_NODE_RPC
#include "support/lineage_probe_loopback.h"
#include "support/lineage_probe_test_certs.h"
#endif

#ifndef SP_REPO_ROOT
#define SP_REPO_ROOT "."
#endif

bool seedLineageAdminSessionForTest(DistributedEngine &engine, const std::string &strProjectId,
                                    const std::string &strUserId,
                                    const std::string &strSessionDigest);

namespace {

namespace fs = std::filesystem;
using sp::Json;

Json loadVector(const std::string &strRelativePath) {
    const fs::path pathFile = fs::path(SP_REPO_ROOT) / strRelativePath;
    std::ifstream stream(pathFile, std::ios::binary);
    check(stream.good(), "读取规范向量：" + pathFile.string());
    const std::string strBody((std::istreambuf_iterator<char>(stream)),
                              std::istreambuf_iterator<char>());
    return sp::parseJsonStrict(strBody, pathFile.string());
}

bool isLowerHex32(const std::string &strValue) {
    if (strValue.size() != 32) {
        return false;
    }
    for (const char cChar : strValue) {
        if (!((cChar >= '0' && cChar <= '9') || (cChar >= 'a' && cChar <= 'f'))) {
            return false;
        }
    }
    return true;
}

Json namedRef(const std::string &strKind, const std::string &strId) {
    return Json{{"kind", strKind}, {"id", strId}};
}

Json packageRef(const std::string &strId, uint64_t u64Version) {
    return Json{{"kind", "package"}, {"id", strId}, {"version", u64Version}};
}

Json annotationRef(const std::string &strId, const std::string &strDigest) {
    return Json{{"kind", "annotation"}, {"id", strId}, {"version", 3}, {"episode_index", 7},
                {"digest", strDigest}};
}

std::string sha(char cChar) { return std::string(64, cChar); }

void testEntityIdentityAndNodeId() {
    using namespace sp::engine::lineage;
    const std::string strProject = "11111111111111111111111111111111";

    std::string strError;
    const Json jsEpisode = namedRef("episode", "robot-007/batch/attempt-001");
    check(validateEntityRef(jsEpisode, strError), "episode 引用合法：" + strError);
    const std::string strEpisodeNode = nodeId(strProject, jsEpisode);
    check(isLowerHex32(strEpisodeNode), "node_id 是 32 位小写十六进制");

    Json jsEpisodeWithDigest = jsEpisode;
    jsEpisodeWithDigest["digest"] = sha('a');
    check(validateEntityRef(jsEpisodeWithDigest, strError), "named_ref 可带断言摘要");
    check(nodeId(strProject, jsEpisodeWithDigest) == strEpisodeNode,
          "named_ref 的可选摘要不参与 node_id");

    const Json jsPackage = packageRef(sha('b').substr(0, 32), 1);
    check(validateEntityRef(jsPackage, strError), "package 引用合法：" + strError);
    Json jsPackageWithDigest = jsPackage;
    jsPackageWithDigest["digest"] = sha('c');
    check(nodeId(strProject, jsPackageWithDigest) == nodeId(strProject, jsPackage),
          "package 的可选摘要不参与 node_id");

    const Json jsAnnotation = annotationRef(sha('d').substr(0, 32), sha('e'));
    check(validateEntityRef(jsAnnotation, strError), "annotation 引用合法：" + strError);
    Json jsAnnotationOther = jsAnnotation;
    jsAnnotationOther["digest"] = sha('f');
    check(nodeId(strProject, jsAnnotationOther) != nodeId(strProject, jsAnnotation),
          "annotation 的摘要参与 node_id");

    Json jsBadKind = namedRef("latest", "x");
    check(!validateEntityRef(jsBadKind, strError), "拒绝未注册的实体类型");
    Json jsMissing = Json{{"kind", "package"}, {"id", sha('a').substr(0, 32)}};
    check(!validateEntityRef(jsMissing, strError), "package 缺 version 被拒绝");
    Json jsExtra = namedRef("episode", "x");
    jsExtra["name"] = "展示名";
    check(!validateEntityRef(jsExtra, strError), "实体引用拒绝展示字段");
    Json jsBadDigest = annotationRef(sha('a').substr(0, 32), "XYZ");
    check(!validateEntityRef(jsBadDigest, strError), "摘要格式错误被拒绝");
}

void testRelationRegistry() {
    using namespace sp::engine::lineage;
    const auto &vRelations = relationRegistry();
    check(vRelations.size() == 28, "关系注册表共 28 项");
    for (size_t nIndex = 1; nIndex < vRelations.size(); ++nIndex) {
        check(vRelations[nIndex - 1].m_strType < vRelations[nIndex].m_strType,
              "注册表按类型名字节序排列");
    }
    check(findRelation("stored_as") != nullptr, "已注册 stored_as");
    check(findRelation("not_a_relation") == nullptr, "未注册类型查找为空");

    std::string strError;
    const Json jsStoredAs = {
        {"type", "stored_as"},
        {"from", namedRef("episode", "episode-1")},
        {"to", packageRef(sha('a').substr(0, 32), 1)},
        {"scope", "RECORD"},
        {"input_roles", Json::array()},
    };
    check(validateRelationAssertion(jsStoredAs, strError), "stored_as 合法：" + strError);

    Json jsWrongScope = jsStoredAs;
    jsWrongScope["scope"] = "RUN";
    check(!validateRelationAssertion(jsWrongScope, strError), "stored_as 拒绝 RUN scope");

    Json jsWrongKinds = jsStoredAs;
    jsWrongKinds["from"] = packageRef(sha('b').substr(0, 32), 1);
    check(!validateRelationAssertion(jsWrongKinds, strError), "stored_as 拒绝错误端点类型");

    Json jsNoRole = {
        {"type", "consumed_by_run"},
        {"from", Json{{"kind", "derived_episode"}, {"id", sha('c').substr(0, 32)}, {"version", 1},
                      {"episode_index", 0}}},
        {"to", namedRef("run", "run-1")},
        {"scope", "RUN"},
        {"input_roles", Json::array()},
    };
    check(!validateRelationAssertion(jsNoRole, strError), "consumed_by_run 至少一个使用角色");
    Json jsUnknownRole = jsNoRole;
    jsUnknownRole["input_roles"] = Json::array({"UNKNOWN"});
    check(validateRelationAssertion(jsUnknownRole, strError),
          "consumed_by_run 接受 UNKNOWN 角色：" + strError);
    Json jsAdmissionRole = jsNoRole;
    jsAdmissionRole["input_roles"] = Json::array({"ADMISSION"});
    check(!validateRelationAssertion(jsAdmissionRole, strError),
          "使用关系拒绝 ADMISSION 角色");

    Json jsEvidence = {
        {"type", "snapshot_uses_evidence"},
        {"from", namedRef("snapshot", "snapshot-1")},
        {"to", annotationRef(sha('d').substr(0, 32), sha('e'))},
        {"scope", "RECORD"},
        {"input_roles", Json::array({"ADMISSION"})},
    };
    check(validateRelationAssertion(jsEvidence, strError), "snapshot_uses_evidence 接受 ADMISSION");
    jsEvidence["input_roles"] = Json::array({"UNKNOWN"});
    check(!validateRelationAssertion(jsEvidence, strError),
          "snapshot_uses_evidence 只接受 ADMISSION");
}

void testNormalizationVectors() {
    using namespace sp::engine::lineage;
    const Json jsCanonical =
        loadVector("docs/examples/lineage-v1/native-adapters/platform_conversion.json");
    std::string strError;
    check(validateNativeFact(jsCanonical, strError), "规范转换事实通过校验：" + strError);
    check(recordSha256(jsCanonical) ==
              "8dc0d64d9c6406c38644703a80ae81fdf5b3534c44b8564d2d115503d5353c13",
          "转换事实摘要与规范向量一致");

    Json jsPermuted =
        loadVector("docs/examples/lineage-v1/native-adapters/platform_conversion-permuted.json");
    check(normalizeNativeFact(jsPermuted, strError), "置换输入可规范化：" + strError);
    check(sp::canonicalJson(jsPermuted) == sp::canonicalJson(jsCanonical),
          "置换输入规范化后与规范对象逐字节一致");
    check(recordSha256(jsPermuted) == recordSha256(jsCanonical),
          "置换输入与规范对象得到同一 record_sha256");

    Json jsTwice = jsPermuted;
    check(normalizeNativeFact(jsTwice, strError), "规范化幂等");
    check(sp::canonicalJson(jsTwice) == sp::canonicalJson(jsPermuted), "第二次规范化不改变字节");

    const Json jsSnapshot =
        loadVector("docs/examples/lineage-v1/native-adapters/platform_snapshot.json");
    check(validateNativeFact(jsSnapshot, strError), "规范快照事实通过校验：" + strError);
    check(recordSha256(jsSnapshot) ==
              "175d76316d2b16c39415fa4a58cd7c000cecfea99cfe83af12ebfd79714bbff4",
          "快照事实摘要与规范向量一致");

    Json jsUnsorted = jsCanonical;
    jsUnsorted["links"] = Json::array();
    const Json jsLinks = jsCanonical["links"];
    for (auto iter = jsLinks.rbegin(); iter != jsLinks.rend(); ++iter) {
        jsUnsorted["links"].push_back(*iter);
    }
    check(!validateNativeFact(jsUnsorted, strError), "未排序的 links 被 apply 校验拒绝");

    const Json jsBadGap = loadVector("docs/examples/lineage-v1/invalid-native-gap-order.json");
    check(!validateNativeFact(jsBadGap, strError), "乱序 gaps 向量被拒绝");
}

// P4 Stage A：cv13 激活载荷的纯离线编解码（无消费者，不登记/不接入 Raft）。
//
// 只测 include/engine/lineage_cv13.h 的 encode/decode 契约：pinned 规范字节、roundtrip、
// 编码器对未排序模型的排序（不改调用方）、解码器对无关空白/对象顺序的容忍但对未排序数组的拒绝，
// 以及 cv/schema/op/domain 固定、封闭键、重复键、非法 UTF-8、尾部内容、数值类型、request_id
// 字母表、96KiB/512 成员/128 字节 ID 上限等负例。通过只代表 Stage A 编解码层面成立。
static_assert(sp::engine::cmd::kCurrentCommandVersion >= 16,
              "P4 Stage A 的离线编解码不需要降低节点最高支持版本");
static_assert(sp::engine::cmd::kLineageCommandVersion == 11,
              "P4 Stage A 不得抬高血缘命令版本（仍为 11）");

void testCv13ActivationCodec() {
    namespace cv13 = sp::engine::lineage_cv13;
    using cv13::ActivationPayload;

    // 规范 fixture：紧凑、键字典序、voters/learners 已排序。
    const std::string strPinned =
        "{\"configuration\":{\"conf_index\":0,\"learners\":[\"node-3\"],"
        "\"voters\":[\"node-1\",\"node-2\"]},"
        "\"cv\":13,\"domain\":\"lineage_write_v2\",\"op\":\"lineage_activate_write_v2\","
        "\"request_id\":\"req-1\",\"schema_version\":1}";

    auto payloadOf = [](std::string strReq, std::uint64_t u64Conf,
                        std::vector<std::string> vVoters, std::vector<std::string> vLearners) {
        ActivationPayload payload;
        payload.m_strRequestId = std::move(strReq);
        payload.m_u64ConfIndex = u64Conf;
        payload.m_vVoters = std::move(vVoters);
        payload.m_vLearners = std::move(vLearners);
        return payload;
    };

    // ---- 正向：pinned 字节 + roundtrip ----
    {
        const ActivationPayload payload =
            payloadOf("req-1", 0, {"node-1", "node-2"}, {"node-3"});
        const auto optEncoded = cv13::encodeActivationPayload(payload);
        check(optEncoded.has_value(), "cv13 编码：合法载荷可编码");
        if (optEncoded.has_value()) {
            check(*optEncoded == strPinned, "cv13 编码：输出与 pinned 规范字节逐字节一致");
            const auto optDecoded = cv13::decodeActivationPayload(*optEncoded);
            check(optDecoded.has_value(), "cv13 解码：规范字节可解码");
            if (optDecoded.has_value()) {
                check(optDecoded->m_strRequestId == "req-1", "cv13 roundtrip：request_id");
                check(optDecoded->m_u64ConfIndex == 0, "cv13 roundtrip：conf_index");
                check(optDecoded->m_vVoters == std::vector<std::string>({"node-1", "node-2"}),
                      "cv13 roundtrip：voters");
                check(optDecoded->m_vLearners == std::vector<std::string>({"node-3"}),
                      "cv13 roundtrip：learners");
                const auto optReencoded = cv13::encodeActivationPayload(*optDecoded);
                check(optReencoded.has_value() && *optReencoded == strPinned,
                      "cv13 roundtrip：解码再编码仍为 pinned 字节");
            }
        }
    }

    // ---- 正向：uint64 边界（0 与 UINT64_MAX）与非 ASCII（UTF-8）节点 ID ----
    // request_id 只允许 ASCII 字母表；UTF-8 往返用允许非 ASCII 的节点 ID 表达。
    for (const std::uint64_t u64Conf :
         {std::uint64_t{0}, std::numeric_limits<std::uint64_t>::max()}) {
        const std::string strUtf8Id = "节点-α";
        const ActivationPayload payload =
            payloadOf("req-utf8", u64Conf, {strUtf8Id}, {});
        const auto optEncoded = cv13::encodeActivationPayload(payload);
        check(optEncoded.has_value(), "cv13 编码：uint64 边界与 UTF-8 节点 ID 可编码");
        if (optEncoded.has_value()) {
            const auto optDecoded = cv13::decodeActivationPayload(*optEncoded);
            check(optDecoded.has_value() && optDecoded->m_u64ConfIndex == u64Conf,
                  "cv13 roundtrip：conf_index 边界值保持不变");
            check(optDecoded.has_value() && optDecoded->m_vVoters ==
                                                std::vector<std::string>({strUtf8Id}),
                  "cv13 roundtrip：UTF-8 节点 ID 保持不变");
        }
    }

    // ---- 正向：ID 含引号/方括号/反斜杠（UTF-8）——有界扫描必须忽略字符串内部与转义 ----
    {
        // 这些字节在 JSON 里会被转义，扫描边界/键时不得把字符串内的 { } [ ] " \ 当成结构。
        const std::string strTrickyId = "节点\"[]\\{}";
        const ActivationPayload payload = payloadOf("req-tricky", 3, {strTrickyId}, {});
        const auto optEncoded = cv13::encodeActivationPayload(payload);
        check(optEncoded.has_value(), "cv13 编码：含引号/括号/反斜杠的 UTF-8 ID 可编码");
        if (optEncoded.has_value()) {
            const auto optDecoded = cv13::decodeActivationPayload(*optEncoded);
            check(optDecoded.has_value(), "cv13 解码：含转义字符的编码可解码且不误判结构");
            check(optDecoded.has_value() &&
                      optDecoded->m_vVoters == std::vector<std::string>({strTrickyId}),
                  "cv13 roundtrip：含引号/括号/反斜杠的 UTF-8 ID 保持不变");
        }
    }

    // ---- 编码器：未排序模型被排序且不改调用方 ----
    {
        ActivationPayload payload =
            payloadOf("req-sort", 5, {"node-9", "node-1", "node-5"}, {"node-7", "node-2"});
        const auto optEncoded = cv13::encodeActivationPayload(payload);
        check(optEncoded.has_value(), "cv13 编码：未排序模型可编码");
        check(payload.m_vVoters == std::vector<std::string>({"node-9", "node-1", "node-5"}),
              "cv13 编码：不修改调用方的 voters");
        check(payload.m_vLearners == std::vector<std::string>({"node-7", "node-2"}),
              "cv13 编码：不修改调用方的 learners");
        if (optEncoded.has_value()) {
            const auto optDecoded = cv13::decodeActivationPayload(*optEncoded);
            check(optDecoded.has_value(), "cv13 编码：排序后字节可解码");
            if (optDecoded.has_value()) {
                check(optDecoded->m_vVoters == std::vector<std::string>({"node-1", "node-5", "node-9"}),
                      "cv13 编码：输出 voters 已字典序");
                check(optDecoded->m_vLearners == std::vector<std::string>({"node-2", "node-7"}),
                      "cv13 编码：输出 learners 已字典序");
            }
        }
    }

    // ---- 解码器：容忍无关空白与对象键顺序 ----
    {
        const std::string strWhitespaceAndReorder =
            "{ \"schema_version\" : 1,\n"
            "  \"request_id\" : \"req-1\",\n"
            "  \"op\" : \"lineage_activate_write_v2\",\n"
            "  \"domain\" : \"lineage_write_v2\",\n"
            "  \"cv\" : 13,\n"
            "  \"configuration\" : { \"voters\" : [\"node-1\",\"node-2\"],\n"
            "      \"learners\" : [\"node-3\"], \"conf_index\" : 0 } }\n";
        const auto optDecoded = cv13::decodeActivationPayload(strWhitespaceAndReorder);
        check(optDecoded.has_value(),
              "cv13 解码：接受无关空白与对象键顺序（数组仍有序）");
        if (optDecoded.has_value()) {
            check(optDecoded->m_vVoters == std::vector<std::string>({"node-1", "node-2"}),
                  "cv13 解码：重排对象键不改变 voters 语义");
        }
    }

    // ---- 解码器：未排序数组必须拒绝（decoder 不替调用方排序） ----
    {
        const std::string strUnsortedVoters =
            "{\"configuration\":{\"conf_index\":0,\"learners\":[],"
            "\"voters\":[\"node-2\",\"node-1\"]},"
            "\"cv\":13,\"domain\":\"lineage_write_v2\",\"op\":\"lineage_activate_write_v2\","
            "\"request_id\":\"req-1\",\"schema_version\":1}";
        check(!cv13::decodeActivationPayload(strUnsortedVoters).has_value(),
              "cv13 解码：未排序的 voters 被拒绝");
    }

    // ---- 参数化负例：cv/schema/op/domain/键/类型/字母表/数值 ----
    struct BadCase {
        std::string m_strName;
        std::string m_strBody;
    };
    // 以 pinned 为基线的字符串替换构造各负例（保持其余字段合法）。
    const std::string strBase = strPinned;
    auto replaceOnce = [](std::string strHay, const std::string &strFrom,
                          const std::string &strTo) {
        const std::size_t nPos = strHay.find(strFrom);
        if (nPos != std::string::npos) {
            strHay.replace(nPos, strFrom.size(), strTo);
        }
        return strHay;
    };
    const std::vector<BadCase> vBad = {
        {"cv 为字符串", replaceOnce(strBase, "\"cv\":13", "\"cv\":\"13\"")},
        {"cv 为浮点", replaceOnce(strBase, "\"cv\":13", "\"cv\":13.0")},
        {"cv 为负数", replaceOnce(strBase, "\"cv\":13", "\"cv\":-13")},
        {"cv 为 12", replaceOnce(strBase, "\"cv\":13", "\"cv\":12")},
        {"cv 溢出 uint64", replaceOnce(strBase, "\"cv\":13", "\"cv\":18446744073709551616")},
        {"schema_version 为 2", replaceOnce(strBase, "\"schema_version\":1", "\"schema_version\":2")},
        {"schema_version 为字符串", replaceOnce(strBase, "\"schema_version\":1", "\"schema_version\":\"1\"")},
        {"op 不符", replaceOnce(strBase, "\"op\":\"lineage_activate_write_v2\"",
                                "\"op\":\"lineage_activate_write_v3\"")},
        {"domain 不符", replaceOnce(strBase, "\"domain\":\"lineage_write_v2\"",
                                    "\"domain\":\"lineage_write_v3\"")},
        {"request_id 含空格", replaceOnce(strBase, "\"request_id\":\"req-1\"", "\"request_id\":\"req 1\"")},
        {"request_id 含斜杠", replaceOnce(strBase, "\"request_id\":\"req-1\"", "\"request_id\":\"req/1\"")},
        {"request_id 为空", replaceOnce(strBase, "\"request_id\":\"req-1\"", "\"request_id\":\"\"")},
        {"顶层缺失 domain", replaceOnce(strBase, "\"domain\":\"lineage_write_v2\",", "")},
        {"顶层多余键", replaceOnce(strBase, "\"schema_version\":1", "\"schema_version\":1,\"extra\":0")},
        {"configuration 缺失", replaceOnce(strBase,
                                          "\"configuration\":{\"conf_index\":0,\"learners\":[\"node-3\"],"
                                          "\"voters\":[\"node-1\",\"node-2\"]},", "")},
        {"configuration 多余键", replaceOnce(strBase, "\"conf_index\":0",
                                            "\"conf_index\":0,\"extra\":0")},
        {"configuration 缺失 conf_index", replaceOnce(strBase, "\"conf_index\":0,", "")},
        {"conf_index 为字符串", replaceOnce(strBase, "\"conf_index\":0", "\"conf_index\":\"0\"")},
        {"conf_index 为浮点", replaceOnce(strBase, "\"conf_index\":0", "\"conf_index\":0.5")},
        {"conf_index 为负数", replaceOnce(strBase, "\"conf_index\":0", "\"conf_index\":-1")},
        {"conf_index 为负零", replaceOnce(strBase, "\"conf_index\":0", "\"conf_index\":-0")},
        {"conf_index 为布尔", replaceOnce(strBase, "\"conf_index\":0", "\"conf_index\":true")},
        {"conf_index 溢出", replaceOnce(strBase, "\"conf_index\":0",
                                        "\"conf_index\":18446744073709551616")},
        {"request_id 129 字节", replaceOnce(strBase, "\"request_id\":\"req-1\"",
                                            "\"request_id\":\"" + std::string(129, 'a') + "\"")},
        {"voters 为空", replaceOnce(strBase, "\"voters\":[\"node-1\",\"node-2\"]",
                                    "\"voters\":[]")},
        {"voter 为空串", replaceOnce(strBase, "\"voters\":[\"node-1\",\"node-2\"]",
                                     "\"voters\":[\"\",\"node-2\"]")},
        {"voter 含逗号", replaceOnce(strBase, "\"voters\":[\"node-1\",\"node-2\"]",
                                     "\"voters\":[\"node-1,node-2\",\"node-3\"]")},
        {"voter 含首尾空白", replaceOnce(strBase, "\"voters\":[\"node-1\",\"node-2\"]",
                                        "\"voters\":[\" node-1\",\"node-2\"]")},
        // 原始 UTF-8 全角空格 U+3000（E3 80 80）与不换行空格 U+00A0（C2 A0）各在一侧：
        // ID 的首尾空白边（含非 ASCII 空白）必须拒绝，不得被裁剪后当作合法。
        {"voter 前导 U+3000", replaceOnce(strBase, "\"voters\":[\"node-1\",\"node-2\"]",
                                         "\"voters\":[\"\xE3\x80\x80node-1\",\"node-2\"]")},
        {"voter 尾随 U+00A0", replaceOnce(strBase, "\"voters\":[\"node-1\",\"node-2\"]",
                                         "\"voters\":[\"node-1\xC2\xA0\",\"node-2\"]")},
        {"voter/learner 交叠", replaceOnce(strBase, "\"learners\":[\"node-3\"]",
                                           "\"learners\":[\"node-2\"]")},
        {"voters 重复", replaceOnce(strBase, "\"voters\":[\"node-1\",\"node-2\"]",
                                    "\"voters\":[\"node-1\",\"node-1\"]")},
        {"learners 重复", replaceOnce(strBase, "\"learners\":[\"node-3\"]",
                                      "\"learners\":[\"node-3\",\"node-3\"]")},
        {"voters 未排序", replaceOnce(strBase, "\"voters\":[\"node-1\",\"node-2\"]",
                                      "\"voters\":[\"node-2\",\"node-1\"]")},
        {"ID 129 字节", replaceOnce(strBase, "\"voters\":[\"node-1\",\"node-2\"]",
                                    "\"voters\":[\"" + std::string(129, 'a') + "\"]")},
        {"顶层重复键（原样）", replaceOnce(strBase, "\"request_id\":\"req-1\"",
                                          "\"request_id\":\"req-1\",\"request_id\":\"req-1\"")},
        {"顶层重复键（转义等价值）", replaceOnce(
             strBase, "\"domain\":\"lineage_write_v2\"",
             "\"domain\":\"lineage_write_v2\",\"\\u0064omain\":\"lineage_write_v2\"")},
        {"configuration 重复键（转义等价值）", replaceOnce(
             strBase, "\"conf_index\":0", "\"conf_index\":0,\"\\u0063onf_index\":0")},
        // 同一字段、键用转义拼写 \u0063onf_index，值 -0：手写键扫描不能绕过严格的
        // “uint64 无符号十进制”策略，必须按 conf_index 解析并拒绝负零。
        {"conf_index 转义键且值为负零", replaceOnce(
             strBase, "\"conf_index\":0", "\"\\u0063onf_index\":-0")},
        {"尾部多余内容", strBase + "x"},
        // 嵌入原始 NUL 再附加后缀：以 std::string(1,'\0') 构造，长度精确传入解码器。
        {"内嵌 NUL 加后缀", strBase + std::string(1, '\0') + "x"},
        {"非法 UTF-8", replaceOnce(strBase, "\"request_id\":\"req-1\"",
                                   std::string("\"request_id\":\"re") + "\xFF\xFE" + "\"")},
        {"深度嵌套", replaceOnce(strBase, "\"conf_index\":0",
                                 "\"conf_index\":" + std::string(512, '[') + "0" +
                                     std::string(512, ']'))},
    };
    for (const BadCase &entry : vBad) {
        check(!cv13::decodeActivationPayload(entry.m_strBody).has_value(),
              "cv13 解码拒绝负例：" + entry.m_strName);
    }

    // ---- 编码器负例：模型层不合法 ----
    {
        check(!cv13::encodeActivationPayload(payloadOf("", 0, {"node-1"}, {})).has_value(),
              "cv13 编码拒绝：空 request_id");
        check(!cv13::encodeActivationPayload(payloadOf("req 1", 0, {"node-1"}, {})).has_value(),
              "cv13 编码拒绝：request_id 含空格（非法字母表）");
        check(!cv13::encodeActivationPayload(payloadOf("req-1", 0, {}, {})).has_value(),
              "cv13 编码拒绝：无 voter");
        check(!cv13::encodeActivationPayload(payloadOf("req-1", 0, {"node-1"}, {"node-1"}))
                   .has_value(),
              "cv13 编码拒绝：voter/learner 交叠");
        check(!cv13::encodeActivationPayload(payloadOf("req-1", 0, {"node-1", "node-1"}, {}))
                   .has_value(),
              "cv13 编码拒绝：voter 重复");
        check(!cv13::encodeActivationPayload(payloadOf("req-1", 0, {"node-1,"}, {})).has_value(),
              "cv13 编码拒绝：ID 含逗号");
        check(!cv13::encodeActivationPayload(
                   payloadOf("req-1", 0, {" node-1"}, {})).has_value(),
              "cv13 编码拒绝：ID 含首尾空白");
        // ID 128 字节合法、129 字节拒绝。
        check(cv13::encodeActivationPayload(
                   payloadOf("req-1", 0, {std::string(128, 'a')}, {})).has_value(),
              "cv13 编码接受：ID 恰为 128 字节");
        check(!cv13::encodeActivationPayload(
                   payloadOf("req-1", 0, {std::string(129, 'a')}, {})).has_value(),
              "cv13 编码拒绝：ID 129 字节");
        check(!cv13::encodeActivationPayload(
                   payloadOf(std::string(129, 'a'), 0, {"node-1"}, {})).has_value(),
              "cv13 编码拒绝：request_id 129 字节");
    }

    // 构造排序去重后的成员 ID 列表（"n%04d"，字典序与数值序一致）。
    auto manyIds = [](int nCount, int nFirst) {
        std::vector<std::string> vIds;
        vIds.reserve(static_cast<std::size_t>(nCount));
        for (int n = nFirst; n < nFirst + nCount; ++n) {
            char szId[16];
            std::snprintf(szId, sizeof(szId), "n%04d", n);
            vIds.emplace_back(szId);
        }
        return vIds;
    };

    // ---- 成员总数上限：恰 512（1 voter + 511 learners）编码与解码均成功 ----
    {
        const ActivationPayload payload =
            payloadOf("req-512", 0, {"n0000"}, manyIds(511, 1));
        const auto optEncoded = cv13::encodeActivationPayload(payload);
        check(optEncoded.has_value(), "cv13 编码接受：合并成员恰为 512");
        if (optEncoded.has_value()) {
            const auto optDecoded = cv13::decodeActivationPayload(*optEncoded);
            check(optDecoded.has_value(), "cv13 解码接受：合并成员恰为 512");
        }
    }

    // ---- 成员总数上限：513 跨两角色（1 voter + 512 learners）双方都拒绝 ----
    {
        const std::vector<std::string> vVoters = {"n0000"};
        const std::vector<std::string> vLearners = manyIds(512, 1);
        // 编码器：超限模型直接拒绝。
        check(!cv13::encodeActivationPayload(
                   payloadOf("req-513", 0, vVoters, vLearners)).has_value(),
              "cv13 编码拒绝：合并成员 513（跨两角色）");

        // 解码器：用独立的 JSON 构造（不经编码器），确保拒绝来自计数上限而非编码器。
        Json jsVoters = Json::array();
        for (const std::string &strId : vVoters) {
            jsVoters.push_back(strId);
        }
        Json jsLearners = Json::array();
        for (const std::string &strId : vLearners) {
            jsLearners.push_back(strId);
        }
        const Json jsBody = Json{{"configuration",
                                  Json{{"conf_index", 0},
                                       {"learners", jsLearners},
                                       {"voters", jsVoters}}},
                                 {"cv", 13},
                                 {"domain", "lineage_write_v2"},
                                 {"op", "lineage_activate_write_v2"},
                                 {"request_id", "req-513"},
                                 {"schema_version", 1}};
        check(!cv13::decodeActivationPayload(sp::dumpJson(jsBody)).has_value(),
              "cv13 解码拒绝：合并成员 513（跨两角色，独立构造的原始 JSON）");
    }

    // ---- 96 KiB 输入预算：exact 96*1024 接受、+1 拒绝（尾部 JSON 空白填充） ----
    {
        const std::size_t nBudget = 96 * 1024;
        check(strPinned.size() <= nBudget, "cv13 预算用例：pinned 体本身小于预算");
        const std::string strExact = strPinned + std::string(nBudget - strPinned.size(), ' ');
        check(strExact.size() == nBudget, "cv13 预算用例：填充到恰好 96 KiB");
        check(cv13::decodeActivationPayload(strExact).has_value(),
              "cv13 解码接受：恰好 96 KiB（尾部 JSON 空白）");
        const std::string strOver = strExact + " ";
        check(strOver.size() == nBudget + 1, "cv13 预算用例：超出 96 KiB 恰 1 字节");
        check(!cv13::decodeActivationPayload(strOver).has_value(),
              "cv13 解码拒绝：96 KiB + 1 字节（先预算后解析）");
    }

    // ---- 编码输出预算：合法模型可超过 96 KiB（转义使字节数约翻倍） ----
    {
        // 每个 ID 都是 ≤128 字节的合法 ID，但大量反斜杠在 JSON 里被转义为 `\\`，逐字节约翻倍。
        // 成员数与单 ID 长度均在合法范围内，超出的是**编码后的字节预算**：编码器必须返回 nullopt。
        std::vector<std::string> vEscaped;
        vEscaped.reserve(400);
        for (int n = 0; n < 400; ++n) {
            char szSuffix[12];
            std::snprintf(szSuffix, sizeof(szSuffix), "%04d", n);
            // 120 个反斜杠 + 4 位数字 = 124 字节（≤128），转义后约 244 字节。
            std::string strId(120, '\\');
            strId += szSuffix;
            vEscaped.push_back(strId);
        }
        // 400 * ~244 ≈ 97.6 KiB（再加 JSON 语法）> 96 KiB，而成员与 ID 长度都合法。
        check(!cv13::encodeActivationPayload(
                   payloadOf("req-big", 0, vEscaped, {})).has_value(),
              "cv13 编码拒绝：合法成员/ID 长度但编码后超过 96 KiB");
    }
}

// P4 B2.1：激活前逐成员显式域质询/应答的纯本地判据（header-only，无生产消费者）。
//
// 只测 include/engine/lineage_activation_probe.h 的 allMembersAffirmed：形状与绑定的 fail-closed
// 纯函数结论。不断言任何 TLS/incarnation 密码学验证（那属将来严格客户端），也不激活任何能力。
void testLineageActivationProbeContract() {
    namespace probe = sp::engine::lineage_activation_probe;
    using probe::ProbeChallenge;
    using probe::ProbeExchange;
    using probe::ProbeResponse;
    using probe::ProbeToken;
    using probe::ProbeVerdict;

    // 令牌：term/epoch 非零；conf_index 允许 0；voters/learners 已按字节字典序、唯一、不交叠。
    auto tokenOf = [](uint64_t u64Term, uint64_t u64Epoch, uint64_t u64Conf,
                      std::vector<std::string> vVoters, std::vector<std::string> vLearners) {
        ProbeToken token;
        token.m_u64LeaderTerm = u64Term;
        token.m_u64LeaderEpoch = u64Epoch;
        token.m_u64ConfIndex = u64Conf;
        token.m_vVoters = std::move(vVoters);
        token.m_vLearners = std::move(vLearners);
        return token;
    };
    // 一条“肯定”交换：完整回显期望质询、应答 ID 等于期望、incarnation 为 lowercase-hex32。
    auto affirmative = [](const ProbeChallenge &challenge, char cInc) {
        ProbeExchange exchange;
        exchange.m_expected = challenge;
        exchange.m_bExpectedPeerIdentityVerified = true;
        ProbeResponse response;
        response.m_eVerdict = ProbeVerdict::kAffirmative;
        response.m_challenge = challenge;
        response.m_strResponderNodeId = challenge.m_strExpectedNodeId;
        response.m_strResponderIncarnation = std::string(32, cInc);
        exchange.m_optResponse = response;
        return exchange;
    };
    auto challengeFor = [](const ProbeToken &token, const std::string &strNode, char cNonce) {
        ProbeChallenge challenge;
        challenge.m_strNonce = std::string(32, cNonce);
        challenge.m_strExpectedNodeId = strNode;
        challenge.m_token = token;
        return challenge;
    };

    const ProbeToken token = tokenOf(7, 3, 5, {"node-1", "node-2"}, {"node-3"});

    // 正向：2 voters + 1 learner，三人各一条肯定交换。
    {
        const std::vector<ProbeExchange> vExchanges = {
            affirmative(challengeFor(token, "node-1", 'a'), '1'),
            affirmative(challengeFor(token, "node-2", 'b'), '2'),
            affirmative(challengeFor(token, "node-3", 'c'), '3'),
        };
        check(probe::allMembersAffirmed(token, vExchanges),
              "激活质询：2 voters + 1 learner 全员肯定 -> true");
    }

    // 缺 learner：交换数少于参与人数 -> false。
    {
        const std::vector<ProbeExchange> vExchanges = {
            affirmative(challengeFor(token, "node-1", 'a'), '1'),
            affirmative(challengeFor(token, "node-2", 'b'), '2'),
        };
        check(!probe::allMembersAffirmed(token, vExchanges), "激活质询：缺 learner -> false");
    }

    // 重复成员（两条 node-1、缺 node-2）-> false。
    {
        const std::vector<ProbeExchange> vExchanges = {
            affirmative(challengeFor(token, "node-1", 'a'), '1'),
            affirmative(challengeFor(token, "node-1", 'b'), '1'),
            affirmative(challengeFor(token, "node-3", 'c'), '3'),
        };
        check(!probe::allMembersAffirmed(token, vExchanges), "激活质询：成员重复 -> false");
    }

    // 重复 nonce（不同成员复用同一 nonce）-> false。
    {
        const std::vector<ProbeExchange> vExchanges = {
            affirmative(challengeFor(token, "node-1", 'a'), '1'),
            affirmative(challengeFor(token, "node-2", 'a'), '2'),
            affirmative(challengeFor(token, "node-3", 'c'), '3'),
        };
        check(!probe::allMembersAffirmed(token, vExchanges), "激活质询：nonce 重复 -> false");
    }

    // 对端身份未被将来的严格客户端核验（布尔为假）-> false（不得存在其它捷径）。
    {
        const std::vector<ProbeExchange> vExchanges = {
            affirmative(challengeFor(token, "node-1", 'a'), '1'),
            affirmative(challengeFor(token, "node-2", 'b'), '2'),
            affirmative(challengeFor(token, "node-3", 'c'), '3'),
        };
        ProbeExchange bad = vExchanges[1];
        bad.m_bExpectedPeerIdentityVerified = false;
        std::vector<ProbeExchange> vBad = vExchanges;
        vBad[1] = bad;
        check(!probe::allMembersAffirmed(token, vBad), "激活质询：身份未核验 -> false");
    }

    // 应答节点 ID 不等于期望节点 -> false。
    {
        std::vector<ProbeExchange> vBad = {
            affirmative(challengeFor(token, "node-1", 'a'), '1'),
            affirmative(challengeFor(token, "node-2", 'b'), '2'),
            affirmative(challengeFor(token, "node-3", 'c'), '3'),
        };
        vBad[1].m_optResponse->m_strResponderNodeId = "node-9";
        check(!probe::allMembersAffirmed(token, vBad), "激活质询：应答节点不符 -> false");
    }

    // 回显 nonce 与期望不符 -> false。
    {
        std::vector<ProbeExchange> vBad = {
            affirmative(challengeFor(token, "node-1", 'a'), '1'),
            affirmative(challengeFor(token, "node-2", 'b'), '2'),
            affirmative(challengeFor(token, "node-3", 'c'), '3'),
        };
        vBad[2].m_optResponse->m_challenge.m_strNonce = std::string(32, 'f');
        check(!probe::allMembersAffirmed(token, vBad), "激活质询：回显 nonce 不符 -> false");
    }

    // 回显令牌 epoch 与期望不符 -> false。
    {
        std::vector<ProbeExchange> vBad = {
            affirmative(challengeFor(token, "node-1", 'a'), '1'),
            affirmative(challengeFor(token, "node-2", 'b'), '2'),
            affirmative(challengeFor(token, "node-3", 'c'), '3'),
        };
        vBad[0].m_optResponse->m_challenge.m_token.m_u64LeaderEpoch = 4;
        check(!probe::allMembersAffirmed(token, vBad), "激活质询：回显 epoch 不符 -> false");
    }

    // 回显配置（角色集）与期望不符 -> false。
    {
        std::vector<ProbeExchange> vBad = {
            affirmative(challengeFor(token, "node-1", 'a'), '1'),
            affirmative(challengeFor(token, "node-2", 'b'), '2'),
            affirmative(challengeFor(token, "node-3", 'c'), '3'),
        };
        vBad[2].m_optResponse->m_challenge.m_token.m_vLearners = {};
        check(!probe::allMembersAffirmed(token, vBad), "激活质询：回显配置不符 -> false");
    }

    // incarnation 非法（非 lowercase-hex32：大写/长度不符）-> false。
    {
        std::vector<ProbeExchange> vBad = {
            affirmative(challengeFor(token, "node-1", 'a'), '1'),
            affirmative(challengeFor(token, "node-2", 'b'), '2'),
            affirmative(challengeFor(token, "node-3", 'c'), '3'),
        };
        vBad[1].m_optResponse->m_strResponderIncarnation = std::string(32, 'A');  // 大写
        check(!probe::allMembersAffirmed(token, vBad), "激活质询：incarnation 非 lowercase-hex32 -> false");
        vBad[1].m_optResponse->m_strResponderIncarnation = std::string(31, 'a');  // 长度不符
        check(!probe::allMembersAffirmed(token, vBad), "激活质询：incarnation 长度不符 -> false");
    }

    // 非肯定结论（Unsupported / Inconclusive / Unspecified）-> false，且不抛异常。
    {
        for (const ProbeVerdict eVerdict :
             {ProbeVerdict::kUnsupported, ProbeVerdict::kInconclusive,
              ProbeVerdict::kUnspecified}) {
            std::vector<ProbeExchange> vBad = {
                affirmative(challengeFor(token, "node-1", 'a'), '1'),
                affirmative(challengeFor(token, "node-2", 'b'), '2'),
                affirmative(challengeFor(token, "node-3", 'c'), '3'),
            };
            vBad[2].m_optResponse->m_eVerdict = eVerdict;
            bool bThrew = false;
            bool bResult = true;
            try {
                bResult = probe::allMembersAffirmed(token, vBad);
            } catch (...) {
                bThrew = true;
            }
            check(!bThrew && !bResult, "激活质询：非肯定结论 -> false（不抛异常）");
        }
    }

    // 缺少应答（optional 为空）-> false。
    {
        std::vector<ProbeExchange> vBad = {
            affirmative(challengeFor(token, "node-1", 'a'), '1'),
            affirmative(challengeFor(token, "node-2", 'b'), '2'),
            affirmative(challengeFor(token, "node-3", 'c'), '3'),
        };
        vBad[0].m_optResponse.reset();
        check(!probe::allMembersAffirmed(token, vBad), "激活质询：缺应答 -> false");
    }

    // 期望令牌中的 term 为 0（未知）-> false（未知不能与未知相等）。
    {
        const ProbeToken tokenZeroTerm = tokenOf(0, 3, 5, {"node-1", "node-2"}, {"node-3"});
        const std::vector<ProbeExchange> vExchanges = {
            affirmative(challengeFor(tokenZeroTerm, "node-1", 'a'), '1'),
            affirmative(challengeFor(tokenZeroTerm, "node-2", 'b'), '2'),
            affirmative(challengeFor(tokenZeroTerm, "node-3", 'c'), '3'),
        };
        check(!probe::allMembersAffirmed(tokenZeroTerm, vExchanges),
              "激活质询：term=0 -> false");
    }

    // 期望令牌 epoch 为 0（未知）-> false。
    {
        const ProbeToken tokenZeroEpoch = tokenOf(7, 0, 5, {"node-1", "node-2"}, {"node-3"});
        const std::vector<ProbeExchange> vExchanges = {
            affirmative(challengeFor(tokenZeroEpoch, "node-1", 'a'), '1'),
            affirmative(challengeFor(tokenZeroEpoch, "node-2", 'b'), '2'),
            affirmative(challengeFor(tokenZeroEpoch, "node-3", 'c'), '3'),
        };
        check(!probe::allMembersAffirmed(tokenZeroEpoch, vExchanges),
              "激活质询：epoch=0 -> false");
    }

    // 角色集未排序 / 重复 / 交叠 -> false（复用 cv13 安全边缘）。
    {
        const ProbeToken tokenUnsorted = tokenOf(7, 3, 5, {"node-2", "node-1"}, {});
        check(!probe::allMembersAffirmed(tokenUnsorted, {}),
              "激活质询：令牌角色未排序 -> false");
        const ProbeToken tokenOverlap = tokenOf(7, 3, 5, {"node-1"}, {"node-1"});
        check(!probe::allMembersAffirmed(tokenOverlap, {}), "激活质询：voter/learner 交叠 -> false");
    }

    // conf_index=0 是合法令牌（播种）；但必须配合正确交换才为 true。
    {
        const ProbeToken tokenConf0 = tokenOf(7, 3, 0, {"node-1"}, {});
        const std::vector<ProbeExchange> vExchanges = {
            affirmative(challengeFor(tokenConf0, "node-1", 'a'), '1'),
        };
        check(probe::allMembersAffirmed(tokenConf0, vExchanges),
              "激活质询：conf_index=0 播种令牌 + 单人肯定 -> true");
    }

    // 超量：512 名册 + 513 条交换（含名册外一条）-> false（超预算/不匹配）。
    {
        std::vector<std::string> vMany;
        vMany.reserve(512);
        for (int n = 0; n < 512; ++n) {
            char szId[16];
            std::snprintf(szId, sizeof(szId), "n%04d", n);
            vMany.emplace_back(szId);
        }
        const ProbeToken tokenMany = tokenOf(7, 3, 5, vMany, {});
        std::vector<ProbeExchange> vTooMany;
        vTooMany.reserve(513);
        for (int n = 0; n < 513; ++n) {
            ProbeChallenge challenge;
            challenge.m_strNonce = std::string(32, 'x');
            challenge.m_strExpectedNodeId = (n < 512) ? vMany[n] : std::string("n9999");
            challenge.m_token = tokenMany;
            vTooMany.push_back(affirmative(challenge, '1'));
        }
        check(!probe::allMembersAffirmed(tokenMany, vTooMany),
              "激活质询：交换数超过名册 -> false");
    }
}

#ifdef SP_HAVE_NODE_RPC
// P4 B2.2：本机回环 + 双向 TLS 的夹具服务/客户端（仅测试二进制；不改生产/CMake/proto）。
//
// 覆盖：2 名 voter 监听 A/B + 1 名 learner 监听 C 的正向 all-affirm（含以真实独立交换探测自身）、
// 同实例同 incarnation 的重复调用（新 nonce）、同证书同 ID 的“监听重启”（新 incarnation）、
// 以及负例：CA 正确但服务器 SAN 不符（原始 RPC OK 且进入 handler，但严格客户端判定未核验）、
// CA 正确但客户端 SAN 不符（app 拒绝但进入 handler）、CN-only/URI/歧义 DNS（服务器侧）、
// 缺客户端证书与明文（非 OK 且未进入 handler）、rogue CA（握手失败、未进入 handler）、
// 未注册的最小其他 mTLS 服务（UNIMPLEMENTED）、故意错回显、以及已过期截止（不睡眠）。
namespace {

namespace lp = sp::engine::lineage_probe_fixture;

// 组合 CA PEM 与叶子对为传输层三件套。
lp::ProbeTlsPem toTlsPem(const sp::engine::lineage_probe_fixture::ProbeTestCa &ca,
                          const sp::engine::lineage_probe_fixture::ProbeTestPemPair &pair) {
    lp::ProbeTlsPem pem;
    pem.m_strRootCa = ca.rootPem();
    pem.m_strCertChain = pair.m_strCert;
    pem.m_strPrivateKey = pair.m_strKey;
    return pem;
}

// 一个监听实例：注册给定 service 到 127.0.0.1:0（严格双向 TLS），RAII 在销毁前 Shutdown。
struct Listener {
    std::unique_ptr<grpc::Server> m_upServer;
    std::uint16_t m_u16Port = 0;

    ~Listener() {
        if (m_upServer != nullptr) {
            m_upServer->Shutdown();  // 先停止，再在成员析构中销毁。
            m_upServer.reset();
        }
    }
};

// 启动一个监听；失败返回 false（端口为 0）。注意：service 生命周期由调用方持有。
bool startListener(const lp::ProbeTlsPem &pem, grpc::Service *pService, Listener *pOut) {
    int nPort = 0;
    grpc::ServerBuilder builder;
    builder.SetMaxReceiveMessageSize(128 * 1024);
    builder.SetMaxSendMessageSize(128 * 1024);
    builder.AddListeningPort("127.0.0.1:0", lp::makeProbeFixtureServerCredentials(pem), &nPort);
    builder.RegisterService(pService);
    std::unique_ptr<grpc::Server> upServer = builder.BuildAndStart();
    if (upServer == nullptr || nPort <= 0 || nPort > 65535) {
        return false;
    }
    pOut->m_upServer = std::move(upServer);
    pOut->m_u16Port = static_cast<std::uint16_t>(nPort);
    return true;
}

// 生成令牌：voters 与 learners 已按字节字典序、唯一、不交叠（调用方负责传入有序集合）。
sp::engine::lineage_activation_probe::ProbeToken tokenOf(
    std::vector<std::string> vVoters, std::vector<std::string> vLearners) {
    sp::engine::lineage_activation_probe::ProbeToken token;
    token.m_u64LeaderTerm = 9;
    token.m_u64LeaderEpoch = 4;
    token.m_u64ConfIndex = 6;
    token.m_vVoters = std::move(vVoters);
    token.m_vLearners = std::move(vLearners);
    return token;
}

// 单次探测：返回结果；截止用调用方给定的 steady 点（每个用例现造 ~3.5s）。
lp::ProbeCallResult callOnce(std::uint16_t u16Port, const lp::ProbeTlsPem &pem,
                             std::string_view vCluster, std::string_view vCaller,
                             std::string_view vExpected,
                             const sp::engine::lineage_activation_probe::ProbeToken &token) {
    const auto tpDeadline = std::chrono::steady_clock::now() + std::chrono::milliseconds(3500);
    return lp::callProbeFixture(u16Port, pem, vCluster, vCaller, vExpected, token, tpDeadline);
}

// 共用同一 cohort 截止：一次 all-affirm 组织内的多次调用共享一个 ~3.5s 的 steady 点。
std::chrono::steady_clock::time_point cohortDeadline() {
    return std::chrono::steady_clock::now() + std::chrono::milliseconds(3500);
}

/**
 * @brief 直接用生成的 stub 发起一次 `Probe`（绕过 callProbeFixture 的形状/凭据预检）。
 *
 * 用途：缺客户端证书、明文拨入、以及“gRPC 截止未到但 `RequestHeader.deadline_ms` 已过期”
 * 这类需要真实 RPC 才能观察的负例。通道参数禁用 HTTP 代理（回环拨号不被环境代理改写），
 * 有界收发消息，按调用方给定的凭据与 header.deadline_ms 发起；截止由调用方显式给出（future）。
 *
 * @param creds 通道凭据（SslCredentials 或 InsecureChannelCredentials）。
 * @param nHeaderDeadlineMs 写入 `RequestHeader.deadline_ms` 的绝对 Unix 毫秒（可已过期）。
 * @return 原始 gRPC 状态；响应体内容由调用方需要时另行核对（本 helper 只返回状态与是否 OK）。
 */
grpc::Status rawProbeCall(std::uint16_t u16Port,
                          const std::shared_ptr<grpc::ChannelCredentials> &creds,
                          std::string_view vCluster, std::string_view vCaller,
                          std::string_view vExpected,
                          const sp::engine::lineage_activation_probe::ProbeToken &token,
                          int64_t nHeaderDeadlineMs,
                          std::chrono::system_clock::time_point tpGrpcDeadline) {
    grpc::ChannelArguments args;
    args.SetInt(GRPC_ARG_ENABLE_HTTP_PROXY, 0);  // 回环拨号不受环境代理影响
    args.SetMaxReceiveMessageSize(128 * 1024);
    args.SetMaxSendMessageSize(128 * 1024);
    const std::string strTarget =
        "127.0.0.1:" + std::to_string(static_cast<int>(u16Port));
    std::shared_ptr<grpc::Channel> pChannel = grpc::CreateCustomChannel(strTarget, creds, args);
    if (pChannel == nullptr) {
        return grpc::Status(grpc::StatusCode::UNAVAILABLE, "no_channel");
    }
    std::unique_ptr<::sp::rpc::LineageProbeService::Stub> upStub =
        ::sp::rpc::LineageProbeService::NewStub(pChannel);
    if (upStub == nullptr) {
        return grpc::Status(grpc::StatusCode::UNAVAILABLE, "no_stub");
    }
    ::sp::rpc::LineageProbeRequest request;
    request.mutable_header()->set_cluster_id(std::string(vCluster));
    request.mutable_header()->set_node_id(std::string(vCaller));
    request.mutable_header()->set_term(token.m_u64LeaderTerm);
    request.mutable_header()->set_request_id(std::string(32, 'a'));
    request.mutable_header()->set_deadline_ms(nHeaderDeadlineMs);
    ::sp::rpc::LineageProbeChallenge *pChallenge = request.mutable_challenge();
    pChallenge->set_nonce(std::string(32, 'a'));
    pChallenge->set_expected_node_id(std::string(vExpected));
    pChallenge->mutable_token()->set_leader_term(token.m_u64LeaderTerm);
    pChallenge->mutable_token()->set_leader_epoch(token.m_u64LeaderEpoch);
    pChallenge->mutable_token()->set_conf_index(token.m_u64ConfIndex);
    for (const std::string &strVoter : token.m_vVoters) {
        pChallenge->mutable_token()->add_voters(strVoter);
    }
    for (const std::string &strLearner : token.m_vLearners) {
        pChallenge->mutable_token()->add_learners(strLearner);
    }
    ::sp::rpc::LineageProbeResponse response;
    grpc::ClientContext context;
    context.set_deadline(tpGrpcDeadline);
    return upStub->Probe(&context, request, &response);
}

}  // namespace

void testLineageActivationProbeLoopbackMtlS() {
    namespace probe = sp::engine::lineage_activation_probe;
    using sp::engine::lineage_probe_fixture::ProbeFixtureService;
    using sp::engine::lineage_probe_fixture::ProbeTestCa;
    using sp::engine::lineage_probe_fixture::ProbeTestPemPair;

    // 一份可信 CA；节点 ID 用严格小写回环标签，SAN = DNS:<id>,IP:127.0.0.1。
    ProbeTestCa caPrimary;
    ProbeTestCa caRogue;

    // 令牌：voters {listener-a,listener-b}，learners {listener-c}（均已字典序、唯一、不交叠）。
    const std::string kA = "listener-a";
    const std::string kB = "listener-b";
    const std::string kC = "listener-c";
    const probe::ProbeToken token = tokenOf({kA, kB}, {kC});
    const std::string kCluster = "probe-cluster";

    // 各节点的服务端证书（DNS ID + 回环 IP SAN）与客户端证书（同一 ID，clientAuth）。
    const ProbeTestPemPair srvA = caPrimary.issueLeaf(kA, "DNS:listener-a,IP:127.0.0.1");
    const ProbeTestPemPair srvB = caPrimary.issueLeaf(kB, "DNS:listener-b,IP:127.0.0.1");
    const ProbeTestPemPair srvC = caPrimary.issueLeaf(kC, "DNS:listener-c,IP:127.0.0.1");
    const ProbeTestPemPair cliA = caPrimary.issueLeaf(kA, "DNS:listener-a,IP:127.0.0.1");
    const ProbeTestPemPair cliB = caPrimary.issueLeaf(kB, "DNS:listener-b,IP:127.0.0.1");
    const ProbeTestPemPair cliC = caPrimary.issueLeaf(kC, "DNS:listener-c,IP:127.0.0.1");

    const lp::ProbeTlsPem tlsServerA = toTlsPem(caPrimary, srvA);
    const lp::ProbeTlsPem tlsServerB = toTlsPem(caPrimary, srvB);
    const lp::ProbeTlsPem tlsServerC = toTlsPem(caPrimary, srvC);
    // 客户端 A 视角：用自己的 CA + 自己的链/私钥。
    const lp::ProbeTlsPem tlsClientA = toTlsPem(caPrimary, cliA);

    // A/B/C 三个严格 mTLS 监听。
    ProbeFixtureService serviceA(kCluster, kA);
    ProbeFixtureService serviceB(kCluster, kB);
    ProbeFixtureService serviceC(kCluster, kC);
    Listener listenerA;
    Listener listenerB;
    Listener listenerC;
    const bool bStarted = startListener(tlsServerA, &serviceA, &listenerA) &&
                          startListener(tlsServerB, &serviceB, &listenerB) &&
                          startListener(tlsServerC, &serviceC, &listenerC);
    check(bStarted, "回环夹具：A/B/C 三个严格双向 TLS 监听启动");
    if (!bStarted) {
        return;
    }

    // 正向 1：A 分别探测自身（真实独立交换）、B、C，全部得到 AFFIRMATIVE 且身份已核验。
    // 这一“A 发起”的 cohort 共享同一个 steady 截止。
    {
        const auto tpCohortA = cohortDeadline();
        const auto rSelf = lp::callProbeFixture(listenerA.m_u16Port, tlsClientA, kCluster, kA, kA,
                                                token, tpCohortA);
        check(rSelf.m_eStatus == grpc::StatusCode::OK &&
                  rSelf.m_exchange.m_bExpectedPeerIdentityVerified &&
                  rSelf.m_exchange.m_optResponse.has_value() &&
                  rSelf.m_exchange.m_optResponse->m_eVerdict == probe::ProbeVerdict::kAffirmative,
              "回环夹具：A 探测自身（真实独立交换）-> AFFIRMATIVE 且身份已核验");
        const auto rB = lp::callProbeFixture(listenerB.m_u16Port, tlsClientA, kCluster, kA, kB,
                                             token, tpCohortA);
        check(rB.m_eStatus == grpc::StatusCode::OK &&
                  rB.m_exchange.m_bExpectedPeerIdentityVerified &&
                  rB.m_exchange.m_optResponse.has_value(),
              "回环夹具：A 探测 B -> OK 且身份已核验");
        const auto rC = lp::callProbeFixture(listenerC.m_u16Port, tlsClientA, kCluster, kA, kC,
                                             token, tpCohortA);
        check(rC.m_eStatus == grpc::StatusCode::OK &&
                  rC.m_exchange.m_bExpectedPeerIdentityVerified &&
                  rC.m_exchange.m_optResponse.has_value(),
              "回环夹具：A 探测 learner C -> OK 且身份已核验");

        // 组装全员交换证明输入：“B 发起”的 cohort（三人各一次）共享同一个 steady 截止。
        const auto tpCohortB = cohortDeadline();
        const lp::ProbeTlsPem tlsClientB = toTlsPem(caPrimary, cliB);
        const auto rAFromB = lp::callProbeFixture(listenerA.m_u16Port, tlsClientB, kCluster, kB, kA,
                                                  token, tpCohortB);
        const auto rBFromB = lp::callProbeFixture(listenerB.m_u16Port, tlsClientB, kCluster, kB, kB,
                                                  token, tpCohortB);
        const auto rCFromB = lp::callProbeFixture(listenerC.m_u16Port, tlsClientB, kCluster, kB, kC,
                                                  token, tpCohortB);
        if (rAFromB.m_exchange.m_optResponse.has_value() &&
            rBFromB.m_exchange.m_optResponse.has_value() &&
            rCFromB.m_exchange.m_optResponse.has_value()) {
            const std::vector<probe::ProbeExchange> vExchanges = {
                rAFromB.m_exchange, rBFromB.m_exchange, rCFromB.m_exchange};
            check(probe::allMembersAffirmed(token, vExchanges),
                  "回环夹具：三人真实交换经 allMembersAffirmed -> true");
        } else {
            check(false, "回环夹具：B 视角三人交换均应成功（不应走到此处）");
        }
    }

    // 正向 2：同一实例同 incarnation 的重复调用（每次新 nonce）。
    {
        const auto r1 = callOnce(listenerB.m_u16Port, tlsClientA, kCluster, kA, kB, token);
        const auto r2 = callOnce(listenerB.m_u16Port, tlsClientA, kCluster, kA, kB, token);
        const bool bSameIncarnation =
            r1.m_exchange.m_optResponse.has_value() && r2.m_exchange.m_optResponse.has_value() &&
            r1.m_exchange.m_optResponse->m_strResponderIncarnation ==
                r2.m_exchange.m_optResponse->m_strResponderIncarnation;
        const bool bDistinctNonce =
            r1.m_exchange.m_expected.m_strNonce != r2.m_exchange.m_expected.m_strNonce;
        check(r1.m_eStatus == grpc::StatusCode::OK && r2.m_eStatus == grpc::StatusCode::OK &&
                  bSameIncarnation && bDistinctNonce,
              "回环夹具：同实例重复调用同 incarnation 且 nonce 各异 -> 两次 AFFIRMATIVE");
    }

    // 负例 1：TLS 地址、服务逻辑 ID 和应答均正确，只有叶证书的节点 SAN 不符。
    {
        const std::string kX = "listener-x";
        const ProbeTestPemPair srvX = caPrimary.issueLeaf(kX, "DNS:listener-x,IP:127.0.0.1");
        ProbeFixtureService serviceX(kCluster, kA);  // 逻辑服务是 A，叶证书声称是 X。
        Listener listenerX;
        check(startListener(toTlsPem(caPrimary, srvX), &serviceX, &listenerX),
              "回环夹具（服务器 SAN 不符）：启动 kX 监听");
        // 服务端可给出合法应答；客户端仍须在同一次调用中拒绝 SAN 不匹配。
        const auto rWrongSan = callOnce(listenerX.m_u16Port, tlsClientA, kCluster, kA, kA, token);
        check(rWrongSan.m_eStatus == grpc::StatusCode::OK &&
                  !rWrongSan.m_exchange.m_bExpectedPeerIdentityVerified &&
                  !rWrongSan.m_exchange.m_optResponse.has_value() &&
                  serviceX.requestCount() > 0,
              "回环夹具（服务器 SAN 不符）：原始 RPC OK、handler 已进入，但严格客户端判定未核验");
    }

    // 负例 2：CA 正确但客户端 SAN/调用者与期望不符（caller 用 C 证书声明为 A）。
    {
        const auto rWrongCaller = callOnce(listenerB.m_u16Port, toTlsPem(caPrimary, cliC), kCluster,
                                           kA, kB, token);
        // 服务端按证书核对 caller：C 证书 DNS=listener-c 声明为 kA（CA 有效但 caller≠证书）。
        // 传输在 handler 进入后以 UNAUTHENTICATED 拒绝，客户端无应答。
        check(rWrongCaller.m_eStatus == grpc::StatusCode::UNAUTHENTICATED &&
                  !rWrongCaller.m_exchange.m_optResponse.has_value() &&
                  serviceB.requestCount() > 0,
              "回环夹具（客户端 SAN 不符）：UNAUTHENTICATED 且无应答，handler 已进入");
    }

    // 负例 3：主 CA 签发、**CN=kA 但无 SAN** 的客户端叶证书拨正常 B：握手成功（CA 有效），
    // 但服务端严格按 SAN 核对客户端身份，绝不回退到 CN -> UNAUTHENTICATED，handler 已进入。
    // （判别点：若实现允许 CN 回退，则会得到肯定应答而非 UNAUTHENTICATED。）
    {
        const ProbeTestPemPair cliCnOnly = caPrimary.issueLeaf(kA, "");  // 仅 CN 无 SAN
        const std::size_t nBefore = serviceB.requestCount();
        const auto rCn = callOnce(listenerB.m_u16Port, toTlsPem(caPrimary, cliCnOnly), kCluster, kA,
                                  kB, token);
        check(rCn.m_eStatus == grpc::StatusCode::UNAUTHENTICATED &&
                  !rCn.m_exchange.m_optResponse.has_value() &&
                  serviceB.requestCount() == nBefore + 1,
              "回环夹具（客户端 CN-only 无 SAN）：无 CN 回退 -> UNAUTHENTICATED 且 handler 已进入");
    }

    // 负例 4：URI SAN + 回环 IP（保留 IP 使 TLS 可达 handler）：服务器侧拒绝无 DNS SAN。
    {
        const ProbeTestPemPair srvUri = caPrimary.issueLeaf(kA, "URI:listener-a,IP:127.0.0.1");
        ProbeFixtureService serviceUri(kCluster, kA);
        Listener listenerUri;
        check(startListener(toTlsPem(caPrimary, srvUri), &serviceUri, &listenerUri),
              "回环夹具（URI SAN）：启动 URI+IP 的 kA 监听");
        const auto rUri = callOnce(listenerUri.m_u16Port, tlsClientA, kCluster, kA, kA, token);
        // URI SAN 不是有效 DNS SAN：TLS 可达且 handler 进入（证明拒绝发生在 app 层 SAN 判定），
        // 原始 gRPC 状态仍为 OK，但客户端不回填应答。
        check(rUri.m_eStatus == grpc::StatusCode::OK &&
                  !rUri.m_exchange.m_optResponse.has_value() && serviceUri.requestCount() > 0,
              "回环夹具（URI SAN）：TLS 可达 handler、原始 OK，但 app 层 SAN 判定拒绝 -> 无应答");
    }

    // 负例 5：歧义 DNS（两个 DNS SAN）服务器叶 + 回环 IP：TLS 可达 handler，但严格判定拒绝。
    {
        const ProbeTestPemPair srvAmb =
            caPrimary.issueLeaf(kA, "DNS:listener-a,DNS:listener-b,IP:127.0.0.1");
        ProbeFixtureService serviceAmb(kCluster, kA);
        Listener listenerAmb;
        check(startListener(toTlsPem(caPrimary, srvAmb), &serviceAmb, &listenerAmb),
              "回环夹具（歧义 DNS）：启动双 DNS SAN 的监听");
        const auto rAmb = callOnce(listenerAmb.m_u16Port, tlsClientA, kCluster, kA, kA, token);
        check(!rAmb.m_exchange.m_optResponse.has_value() && serviceAmb.requestCount() > 0,
              "回环夹具（歧义 DNS）：handler 进入但严格 SAN 判定拒绝 -> 无应答");
    }

    // 负例 6：缺客户端证书——用真实生成的 stub 发一次 RPC（不是 callProbeFixture 的预检）：
    // 客户端只信任 primary 根、**不带**任何证书/私钥；服务端要求客户端证书，握手失败 -> 真实
    // 非 OK，且 handler 不进入。
    {
        grpc::SslCredentialsOptions sslOptions;
        sslOptions.pem_root_certs = caPrimary.rootPem();
        // cert chain / private key 留空。
        const auto creds = grpc::SslCredentials(sslOptions);
        const std::size_t nBefore = serviceB.requestCount();
        const auto tpGrpc = std::chrono::system_clock::now() + std::chrono::milliseconds(3000);
        const int64_t nHeaderDeadlineMs = std::chrono::duration_cast<std::chrono::milliseconds>(
                                              std::chrono::system_clock::now().time_since_epoch())
                                              .count() +
                                          3000;
        const grpc::Status status = rawProbeCall(listenerB.m_u16Port, creds, kCluster, kA, kB, token,
                                                 nHeaderDeadlineMs, tpGrpc);
        check(!status.ok() && serviceB.requestCount() == nBefore,
              "回环夹具（缺客户端证书）：真实 stub 握手失败 -> 非 OK 且 handler 未进入");
    }

    // 负例 7：明文 stub（复用 rawProbeCall + 不安全凭据，同一份形状良好的请求拨 TLS 端口）：
    // 服务端强制 TLS -> 真实非 OK，handler 不进入。
    {
        const auto creds = grpc::InsecureChannelCredentials();
        const std::size_t nBefore = serviceB.requestCount();
        const auto tpGrpc = std::chrono::system_clock::now() + std::chrono::milliseconds(2000);
        const int64_t nHeaderDeadlineMs = std::chrono::duration_cast<std::chrono::milliseconds>(
                                              std::chrono::system_clock::now().time_since_epoch())
                                              .count() +
                                          2000;
        const grpc::Status status = rawProbeCall(listenerB.m_u16Port, creds, kCluster, kA, kB, token,
                                                 nHeaderDeadlineMs, tpGrpc);
        check(!status.ok() && serviceB.requestCount() == nBefore,
              "回环夹具（明文）：非 TLS 拨入 -> 真实非 OK 且 handler 未进入");
    }

    // 负例 7b：有效 mTLS 客户端拨向**节点 A**，gRPC 截止在未来、但 `RequestHeader.deadline_ms`
    // 已过期：服务端 handler 返回 DEADLINE_EXCEEDED；不是在途响应超时测试。
    {
        grpc::SslCredentialsOptions sslOptions;
        sslOptions.pem_root_certs = caPrimary.rootPem();
        sslOptions.pem_cert_chain = cliA.m_strCert;
        sslOptions.pem_private_key = cliA.m_strKey;
        const auto creds = grpc::SslCredentials(sslOptions);
        const std::size_t nBefore = serviceA.requestCount();
        const auto tpGrpc = std::chrono::system_clock::now() + std::chrono::milliseconds(3000);
        const int64_t nPastHeaderMs = std::chrono::duration_cast<std::chrono::milliseconds>(
                                          std::chrono::system_clock::now().time_since_epoch())
                                          .count() -
                                      1000;  // 已过期 1s
        const grpc::Status status = rawProbeCall(listenerA.m_u16Port, creds, kCluster, kA, kA, token,
                                                 nPastHeaderMs, tpGrpc);
        check(status.error_code() == grpc::StatusCode::DEADLINE_EXCEEDED &&
                  status.error_message() == "expired" && serviceA.requestCount() == nBefore + 1,
              "回环夹具（header 过期）：gRPC 截止未来，handler 因 header 已过期拒绝");
    }

    // 负例 8：客户端**信任 primary 根**（因此能验证服务器证书），但出示一张由 rogue CA 签发的
    // 叶证书：服务器校验客户端链时发现不受信 -> 握手失败，handler 不进入。
    {
        const ProbeTestPemPair rogueLeaf = caRogue.issueLeaf(kA, "DNS:listener-a,IP:127.0.0.1");
        lp::ProbeTlsPem rogueClient;
        rogueClient.m_strRootCa = caPrimary.rootPem();  // 客户端信任的是正确的根
        rogueClient.m_strCertChain = rogueLeaf.m_strCert;   // 但链由 rogue 签发
        rogueClient.m_strPrivateKey = rogueLeaf.m_strKey;
        const std::size_t nBefore = serviceB.requestCount();
        const auto rRogue = callOnce(listenerB.m_u16Port, rogueClient, kCluster, kA, kB, token);
        check(rRogue.m_eStatus != grpc::StatusCode::OK && serviceB.requestCount() == nBefore,
              "回环夹具（rogue 客户端链）：服务器拒绝不受信客户端链 -> 非 OK 且 handler 未进入");
    }

    // 负例 9：对端是已认证的最小其他 mTLS 服务（只注册具体 `ControlService::Service`，无
    // LineageProbeService）-> 调用 Probe 得到 UNIMPLEMENTED，无应答。监听用 B 的服务端证书。
    {
        // 具体生成的服务基类可直接实例化（纯虚由 gRPC 生成的默认实现承载）。
        ::sp::rpc::ControlService::Service controlService;
        Listener listenerControl;
        check(startListener(tlsServerB, &controlService, &listenerControl),
              "回环夹具（UNIMPLEMENTED）：启动只注册 ControlService 的最小监听");
        const auto rUnimplemented =
            callOnce(listenerControl.m_u16Port, tlsClientA, kCluster, kA, kB, token);
        check(rUnimplemented.m_eStatus == grpc::StatusCode::UNIMPLEMENTED &&
                  !rUnimplemented.m_exchange.m_optResponse.has_value(),
              "回环夹具（UNIMPLEMENTED）：Probe 未实现 -> UNIMPLEMENTED 且无应答");
    }

    // 负例 10：故意错回显（bWrongEchoForTest=true）-> 客户端不回填应答（回显不一致）。
    {
        const ProbeTestPemPair srvWrong = caPrimary.issueLeaf(kB, "DNS:listener-b,IP:127.0.0.1");
        ProbeFixtureService serviceWrong(kCluster, kB, /*bWrongEchoForTest=*/true);
        Listener listenerWrong;
        check(startListener(toTlsPem(caPrimary, srvWrong), &serviceWrong, &listenerWrong),
              "回环夹具（错回显）：启动 wrong-echo 监听");
        const auto rWrong = callOnce(listenerWrong.m_u16Port, tlsClientA, kCluster, kA, kB, token);
        check(rWrong.m_eStatus == grpc::StatusCode::OK &&
                  !rWrong.m_exchange.m_optResponse.has_value() &&
                  serviceWrong.requestCount() > 0,
              "回环夹具（错回显）：handler 进入但回显不一致 -> 无应答");
    }

    // 负例 11：已过期截止（不睡眠）：callProbeFixture 预检直接 DEADLINE_EXCEEDED，不发请求。
    {
        const std::size_t nBefore = serviceB.requestCount();
        const auto tpPast = std::chrono::steady_clock::now() - std::chrono::milliseconds(1);
        const lp::ProbeCallResult rExpired =
            lp::callProbeFixture(listenerB.m_u16Port, tlsClientA, kCluster, kA, kB, token, tpPast);
        check(rExpired.m_eStatus == grpc::StatusCode::DEADLINE_EXCEEDED &&
                  !rExpired.m_exchange.m_optResponse.has_value() &&
                  serviceB.requestCount() == nBefore,
              "回环夹具（过期截止）：DEADLINE_EXCEEDED 且无应答、未进入 handler");
    }

    // 监听重启（label 为监听重启，非进程重启）：同 CA/同 ID 新建 service -> 新 incarnation。
    {
        // 先取旧 B 的 incarnation（单次调用，避免重复 RPC）。
        const auto rBefore = callOnce(listenerB.m_u16Port, tlsClientA, kCluster, kA, kB, token);
        const std::string strIncBefore = rBefore.m_exchange.m_optResponse.has_value()
                                             ? rBefore.m_exchange.m_optResponse->m_strResponderIncarnation
                                             : std::string();
        check(!strIncBefore.empty(), "回环夹具（监听重启）：旧 B 可应答并带 incarnation");
        // 先停旧 B 监听，再用同一证书/同一 ID 起新 service。
        listenerB.m_upServer->Shutdown();
        listenerB.m_upServer.reset();
        ProbeFixtureService serviceB2(kCluster, kB);
        Listener listenerB2;
        check(startListener(tlsServerB, &serviceB2, &listenerB2),
              "回环夹具（监听重启）：同证书同 ID 重新监听");
        const auto rAfter = callOnce(listenerB2.m_u16Port, tlsClientA, kCluster, kA, kB, token);
        const std::string strIncAfter = rAfter.m_exchange.m_optResponse.has_value()
                                            ? rAfter.m_exchange.m_optResponse->m_strResponderIncarnation
                                            : std::string();
        check(!strIncAfter.empty() && strIncBefore != strIncAfter,
              "回环夹具（监听重启）：同证书同 ID 的新实例 incarnation 不同（非进程重启）");
    }
}
#endif  // SP_HAVE_NODE_RPC

void testRelationVectors() {
    using namespace sp::engine::lineage;
    std::string strError;
    const std::vector<std::string> vInvalid = {
        "invalid-admission-role", "invalid-usage-role", "invalid-relation-scope"};
    for (const std::string &strName : vInvalid) {
        const Json jsLink = loadVector("docs/examples/lineage-v1/" + strName + ".json");
        check(!validateRelationAssertion(jsLink, strError), strName + " 被关系校验拒绝");
    }
}

Json makeConversionFactWithLinks(size_t nLinkCount) {
    Json jsLinks = Json::array();
    const std::string strSubjectId(32, 'f');
    for (size_t nIndex = 0; nIndex < nLinkCount; ++nIndex) {
        char szId[33] = {0};
        std::snprintf(szId, sizeof(szId), "%032zx", nIndex + 1);
        jsLinks.push_back(Json{
            {"type", "converted_to"},
            {"from", packageRef(szId, 1)},
            {"to", packageRef(strSubjectId, 2)},
            {"scope", "RECORD"},
            {"input_roles", Json::array()},
        });
    }
    return Json{
        {"schema_version", 1},
        {"record_type", "platform_conversion"},
        {"native_id", "platform_conversion/" + strSubjectId + "/v2/completed"},
        {"subject", packageRef(strSubjectId, 2)},
        {"source_ref",
         Json{{"package_id", strSubjectId}, {"version", 1}, {"manifest_digest", sha('a')}}},
        {"native_ref", nullptr},
        {"source",
         Json{{"path", "conversion/report.json"},
              {"sha256", sha('b')},
              {"locator", Json{{"kind", "json_pointer"}, {"value", ""}}}}},
        {"links", jsLinks},
        {"gaps", Json::array()},
    };
}

/** @brief 构造带 materialized_in 的转换事实；可制造派生端点 pin 与结果包不一致。 */
Json makeDerivedConversionFact(const std::string &strPackageId, const std::string &strDigest,
                               bool bMismatchDerivedDigest) {
    const Json jsSubject = {
        {"kind", "package"}, {"id", strPackageId}, {"version", 1}, {"digest", strDigest}};
    const Json jsDerived = {
        {"kind", "derived_episode"},
        {"id", strPackageId},
        {"version", 1},
        {"episode_index", 0},
        {"digest", bMismatchDerivedDigest ? sha('9') : strDigest}};
    const Json jsEpisode = {{"kind", "episode"}, {"id", "episode/" + strPackageId}};
    return Json{
        {"schema_version", 1},
        {"record_type", "platform_conversion"},
        {"native_id", "platform_conversion/" + strPackageId + "/v1/completed"},
        {"subject", jsSubject},
        {"source_ref",
         Json{{"package_id", strPackageId}, {"version", 1}, {"manifest_digest", strDigest}}},
        {"native_ref", nullptr},
        {"source",
         Json{{"path", "conversion/report.json"},
              {"sha256", sha('b')},
              {"locator", Json{{"kind", "json_pointer"}, {"value", ""}}}}},
        {"links",
         Json::array({{{"type", "materialized_in"},
                       {"from", jsDerived},
                       {"to", jsSubject},
                       {"scope", "RECORD"},
                       {"input_roles", Json::array()}},
                      {{"type", "derived_from"},
                       {"from", jsDerived},
                       {"to", jsEpisode},
                       {"scope", "RECORD"},
                       {"input_roles", Json::array()}}})},
        {"gaps", Json::array()},
    };
}

void testSharding() {
    using namespace sp::engine::lineage;
    std::string strError;
    Json jsSingle = makeConversionFactWithLinks(100);
    check(normalizeNativeFact(jsSingle, strError), "100 条 link 的事实可规范化");
    check(validateNativeFact(jsSingle, strError), "100 条 link 的单个事实合法：" + strError);
    std::vector<Json> vSingle = shardNativeFact(jsSingle, strError);
    check(vSingle.size() == 1, "100 条 link 不分片");
    check(vSingle[0]["native_id"] == jsSingle["native_id"], "单片不追加 part 后缀");

    Json jsMany = makeConversionFactWithLinks(101);
    check(normalizeNativeFact(jsMany, strError), "101 条 link 的事实可规范化");
    check(!validateNativeFact(jsMany, strError), "101 条 link 不能作为单条事实落库");
    std::vector<Json> vParts = shardNativeFact(jsMany, strError);
    check(vParts.size() == 2, "101 条 link 拆成两片：" + strError);
    if (vParts.size() == 2) {
        check(vParts[0]["links"].size() == 100 && vParts[1]["links"].size() == 1,
              "分片大小为 100/1");
        check(vParts[0]["native_id"] == jsMany["native_id"].get<std::string>() + "/part/000001",
              "第一片带 000001 后缀");
        check(vParts[1]["native_id"] == jsMany["native_id"].get<std::string>() + "/part/000002",
              "第二片带 000002 后缀");
        check(vParts[0]["gaps"] == vParts[1]["gaps"], "每片复制相同 gaps");
        check(validateNativeFact(vParts[0], strError) && validateNativeFact(vParts[1], strError),
              "每一片单独通过校验");
    }
}


Json makePackageFact() {
    const std::string strPackageId = "0123456789abcdef0123456789abcdef";
    return Json{
        {"schema_version", 1},
        {"record_type", "platform_package"},
        {"native_id", "platform_package/" + strPackageId + "/v1"},
        {"subject", packageRef(strPackageId, 1)},
        {"source_ref", nullptr},
        {"native_ref",
         Json{{"kind", "PACKAGE_MANIFEST"}, {"package_id", strPackageId}, {"version", 1},
              {"manifest_digest", sha('a')}, {"sha256", sha('b')}}},
        {"source",
         Json{{"path", "manifest.json"},
              {"sha256", sha('c')},
              {"locator", Json{{"kind", "json_pointer"}, {"value", ""}}}}},
        {"links", Json::array()},
        {"gaps", Json::array()},
    };
}

// U0：把已规范化的事实转成 ProjectedRecord（与 ingestFacts 的内部映射一致）。
sp::engine::lineage::ProjectedRecord makePackageRecord(const Json &jsFact) {
    sp::engine::lineage::ProjectedRecord record;
    record.m_strRecordType = jsFact.value("record_type", "");
    record.m_strRecordId = jsFact.value("native_id", "");
    record.m_strProducerComponent = "platform/" + record.m_strRecordType;
    record.m_strProducerVersion = sp::engine::lineage::kNativeProducerVersion;
    record.m_jsSource = jsFact.value("source", Json::object());
    record.m_jsSubject = jsFact["subject"];
    record.m_vLinks = jsFact["links"];
    record.m_vGaps = jsFact["gaps"];
    record.m_jsPayload = jsFact;
    return record;
}

// consistent 批次测试用的普通记录（非更正）。
sp::engine::lineage::ProjectedRecord makeNormalRecord(const std::string &strComponent,
                                                      const std::string &strVersion,
                                                      const std::string &strRecordId,
                                                      const Json &jsSubject,
                                                      const Json &jsPayload) {
    sp::engine::lineage::ProjectedRecord record;
    record.m_strRecordType = "training_run";
    record.m_strRecordId = strRecordId;
    record.m_strProducerComponent = strComponent;
    record.m_strProducerVersion = strVersion;
    record.m_jsSubject = jsSubject;
    record.m_jsPayload = jsPayload.is_null() ? Json{{"schema_version", 1}} : jsPayload;
    return record;
}

// consistent 批次测试用的更正记录。
sp::engine::lineage::ProjectedRecord makeCorrectionRecord(const std::string &strComponent,
                                                          const std::string &strVersion,
                                                          const std::string &strRecordId,
                                                          const std::string &strSupersedes,
                                                          const Json &jsSubject) {
    sp::engine::lineage::ProjectedRecord record =
        makeNormalRecord(strComponent, strVersion, strRecordId, jsSubject, Json());
    record.m_jsCorrection = {{"supersedes_record_id", strSupersedes},
                             {"corrected_by", strComponent},
                             {"corrected_at", "2026-11-30T00:00:00Z"},
                             {"reason", "consistent-test"}};
    return record;
}

void testLineageStoreIngest(const fs::path &pathRoot) {
    using namespace sp::engine;
    using namespace sp::engine::lineage;
    const fs::path pathDb = pathRoot / "lineage-store";
    fs::remove_all(pathDb);
    const std::string strProject = "11111111111111111111111111111111";
    sp::Config config = makeEngineConfig(pathDb);
    MetaState meta(config, "lineage-store");
    meta.open();
    LineageStore store(meta);

    Json jsConversion = makeConversionFactWithLinks(2);
    std::string strError;
    check(normalizeNativeFact(jsConversion, strError), "仓储用例：转换事实可规范化");
    Json jsPackage = makePackageFact();
    check(normalizeNativeFact(jsPackage, strError), "仓储用例：包事实可规范化");
    const std::string strConversionSha = recordSha256(jsConversion);
    const std::string strPackageSha = recordSha256(jsPackage);

    IngestOutcome outcome;
    check(store.ingestFacts(strProject, {jsConversion, jsPackage}, "2026-11-11T00:00:00Z", outcome, strError),
          "仓储用例：批次登记成功：" + strError);
    check(outcome.m_nAccepted == 2, "仓储用例：接收两条事实");
    check(outcome.m_u64RegistrationSeq == 2, "仓储用例：登记序号推进到 2");
    check(outcome.m_nEdges == 2, "仓储用例：登记两条支持边");
    check(outcome.m_nEntities == 4, "仓储用例：主体与端点为 4 个实体");

    uint64_t u64Seq = 0;
    check(store.readRegistrationSeq(strProject, u64Seq) && u64Seq == 2,
          "仓储用例：序号持久化");
    const std::string strConversionNativeId = jsConversion["native_id"].get<std::string>();
    const std::optional<Json> optFact =
        store.readFact(strProject, strConversionNativeId, strConversionSha);
    check(optFact.has_value(), "仓储用例：事实可按身份点查");
    if (optFact.has_value()) {
        check((*optFact)["first_seq"] == 1, "仓储用例：事实保留首次序号");
        check((*optFact)["payload"] == jsConversion, "仓储用例：事实保存规范副本");
    }

    const std::string strSubjectNode = nodeId(strProject, jsConversion["subject"]);
    const std::optional<Json> optSubject = store.readEntity(strProject, strSubjectNode);
    check(optSubject.has_value() && (*optSubject)["state"] == "KNOWN",
          "仓储用例：主体定义为 KNOWN");
    const std::string strEndpointNode = nodeId(strProject, jsConversion["links"][0]["from"]);
    const std::optional<Json> optEndpoint = store.readEntity(strProject, strEndpointNode);
    check(optEndpoint.has_value() && (*optEndpoint)["state"] == "PENDING_REFERENCE",
          "仓储用例：未定义端点占位为 PENDING_REFERENCE");
    const Json &jsFirstLink = jsConversion["links"][0];
    const std::string strRelation =
        relationId(strProject, jsFirstLink["from"], jsFirstLink["to"],
                   jsFirstLink["type"].get<std::string>(), jsFirstLink["scope"].get<std::string>(),
                   strConversionSha);
    check(store.readEdge(strProject, strRelation).has_value(), "仓储用例：支持边可点查");

    std::vector<Json> vEntities;
    std::vector<Json> vEdges;
    check(store.scanGraph(strProject, vEntities, vEdges), "仓储用例：按项目扫描图");
    check(vEntities.size() == 4 && vEdges.size() == 2, "仓储用例：扫描计数与写入一致");

    IngestOutcome replay;
    check(store.ingestFacts(strProject, {jsConversion, jsPackage}, "2026-11-11T00:00:00Z", replay, strError),
          "仓储用例：同批重放成功");
    check(replay.m_nAccepted == 0 && replay.m_nAlreadyReceived == 2,
          "仓储用例：重放不新增事实");
    check(replay.m_u64RegistrationSeq == 2, "仓储用例：重放不推进序号");

    FeatureState feature;
    check(store.readFeature(feature) && !feature.m_bEnabled && feature.m_u64Revision == 0,
          "仓储用例：功能缺省关闭");
    uint64_t u64Revision = 0;
    check(store.writeFeature(true, 0, u64Revision) && u64Revision == 1,
          "仓储用例：首次启用功能");
    check(!store.writeFeature(false, 0, u64Revision), "仓储用例：旧 revision 的 CAS 被拒绝");
    check(store.writeFeature(false, 1, u64Revision) && u64Revision == 2,
          "仓储用例：按当前 revision 关闭功能");
    meta.close();

    MetaState reopened(config, "lineage-store");
    reopened.open();
    LineageStore storeReopened(reopened);
    check(storeReopened.readRegistrationSeq(strProject, u64Seq) && u64Seq == 2,
          "仓储用例：重开后序号仍在");
    FeatureState featureReopened;
    check(storeReopened.readFeature(featureReopened) && !featureReopened.m_bEnabled &&
              featureReopened.m_u64Revision == 2,
          "仓储用例：重开后功能状态仍在");
    check(storeReopened.readFact(strProject, strConversionNativeId, strConversionSha).has_value(),
          "仓储用例：重开后事实仍在");
    reopened.close();
}


/** @brief P1-6：更正链语义与 pending 反向索引。 */
/** @brief 实体状态修订链：PENDING → KNOWN 追加 revision，不覆盖首次定义。 */
/** @brief snapshot 冻结投影：验证接入方提供的上下文形状可被适配器接受。 */
/** @brief QC 投影：验证接入方提供的 index/annotation/context 形状可被适配器接受。 */
/** @brief review 投影：验证 review body + 冻结 qc 引用可被适配器接受。 */
/** @brief annotation 投影：验证提交版本 + JSONL 行形状。 */
void testAnnotationProjectionShape() {
    using namespace sp::engine::lineage;
    const std::string strPkg(32, 'f');
    const Json jsVersion = {
        {"package_id", strPkg},
        {"version", 2},
        {"episode_index", 0},
        {"annotation_digest", std::string(64, 'a')},
        {"manifest_digest", std::string(64, 'b')},
        {"source_ref", {{"package_id", strPkg}, {"version", 1}}}};
    const Json jsEntry = {
        {"episode_index", 0},
        {"events", Json::array({{{"event_id", "e1"}, {"type", "instruction"}}})},
        {"instruction", "pick"}};
    AdapterContext ctx;
    ctx.m_jsSourceSha256["annotation/events.jsonl"] = std::string(64, 'a');
    Json jsFact;
    std::string strError;
    const bool bOk = projectPlatformAnnotation(jsVersion, jsEntry, ctx, jsFact, strError);
    if (!bOk) {
        std::cerr << "annotation adapter error: " << strError << std::endl;
    }
    check(bOk, "annotation 用例：提交身份与行可投影");
    if (bOk) {
        std::string strValidate;
        check(validateNativeFact(jsFact, strValidate), "annotation 用例：投影结果可校验");
    }
}

void testReviewProjectionShape() {
    using namespace sp::engine::lineage;
    const std::string strQcId(32, 'a');
    const Json jsReview = {
        {"schema_version", 2},
        {"review_id", "review-1"},
        {"review_seq", 1},
        {"decision", "ACCEPT"},
        {"reason", "ok"},
        {"reviewer_id", "u-1"},
        {"created_at", "2026-11-16T00:00:00Z"},
        {"package_id", std::string(32, 'e')},
        {"episode_index", 0},
        {"qc_ref", {{"package_id", strQcId}, {"version", 1}, {"episode_index", 0},
                    {"report_sha256", std::string(64, 'b')}}},
        {"annotation_digest", std::string(64, 'c')}};
    AdapterContext ctx;
    ctx.m_jsEvidenceRefs["qc/" + strQcId + "/v1/episode/0"] = {
        {"kind", "qc"}, {"id", strQcId}, {"version", 1}, {"episode_index", 0},
        {"digest", std::string(64, 'd')}};
    Json jsFact;
    std::string strError;
    const bool bOk = projectPlatformReview(jsReview, ctx, jsFact, strError);
    if (!bOk) {
        std::cerr << "review adapter error: " << strError << std::endl;
    }
    check(bOk, "review 用例：冻结 qc 引用可投影");
    if (bOk) {
        std::string strValidate;
        check(validateNativeFact(jsFact, strValidate), "review 用例：投影结果可校验");
    }
}

void testQcProjectionShape() {
    using namespace sp::engine::lineage;
    const Json jsReport = {
        {"schema_version", 1},
        {"episode_index", 0},
        {"annotation_digest", std::string(64, 'c')},
        {"decision", "PASS"},
        {"issues", Json::array()}};
    const Json jsIndexEntry = {
        {"episode_index", 0},
        {"annotation_digest", std::string(64, 'c')},
        {"decision", "PASS"},
        {"result_ref", sp::Json{{"package_id", std::string(32, 'a')},
                                {"version", 1},
                                {"manifest_digest", std::string(64, 'd')}}}};
    const Json jsAnnotationRef = {{"kind", "annotation"},
                                  {"id", std::string(32, 'b')},
                                  {"version", 1},
                                  {"episode_index", 0},
                                  {"digest", std::string(64, 'c')}};
    AdapterContext ctx;
    ctx.m_jsSourceSha256["qc/episodes/000000.json"] =
        sp::sha256Hex(sp::dumpJson(jsReport));
    Json jsFact;
    std::string strError;
    const bool bOk = projectPlatformQc(jsIndexEntry, jsReport, jsAnnotationRef, ctx, jsFact,
                                       strError);
    if (!bOk) {
        std::cerr << "qc adapter error: " << strError << std::endl;
    }
    check(bOk, "QC 用例：接入方上下文可投影");
    if (bOk) {
        std::string strValidate;
        check(validateNativeFact(jsFact, strValidate), "QC 用例：投影结果可校验");
    }
}

void testSnapshotProjectionShape() {
    using namespace sp::engine::lineage;
    const std::string strEvidenceFile = "evidence/pkg1-0.json";
    const Json jsEvidence = {
        {"schema_version", 1},
        {"episode_id", "ep-1"},
        {"lerobot", {{"package_id", "pkg1"}, {"version", 1}, {"episode_index", 0}}},
        {"annotation", {{"package_id", "pkg1"}, {"package_version", 1},
                        {"digest", std::string(64, 'b')}}},
        {"qc", {{"package_id", "pkgq"}, {"version", 1},
                {"report_file", "evidence/pkg1-0-qc.json"}}},
        {"review", {{"review_id", "rv-1"}}}};
    const Json jsQcReport = {{"schema_version", 2}, {"episode_index", 0}};
    const std::string strEvidenceText = sp::dumpJson(jsEvidence);
    const std::string strQcText = sp::dumpJson(jsQcReport);
    const Json jsSplits = {{"schema_version", 1}, {"snapshot_id", "snap-1"},
                           {"train", Json::array({"ep-1"})}, {"val", Json::array()},
                           {"test", Json::array()}};
    const std::string strSplitsText = sp::dumpJson(jsSplits);
    const Json jsSnapshot = {
        {"schema_version", 1},
        {"snapshot_id", "snap-1"},
        {"episodes", Json::array({{{"episode_id", "ep-1"},
                                   {"evidence_file", strEvidenceFile},
                                   {"evidence_sha256", sp::sha256Hex(strEvidenceText)}}})},
        {"splits_file", "splits.json"},
        {"splits_sha256", sp::sha256Hex(strSplitsText)}};
    AdapterContext ctx;
    ctx.m_jsSourceSha256[std::string("snapshot.json")] = sp::sha256Hex(sp::dumpJson(jsSnapshot));
    ctx.m_jsSourceSha256["splits.json"] = sp::sha256Hex(strSplitsText);
    ctx.m_jsSourceSha256[strEvidenceFile] = sp::sha256Hex(strEvidenceText);
    ctx.m_jsSourceSha256["evidence/pkg1-0-qc.json"] = sp::sha256Hex(strQcText);
    ctx.m_jsSnapshotEvidence[strEvidenceFile] = jsEvidence;
    ctx.m_jsEvidenceRefs[strEvidenceFile] = {
        {"annotation", {{"kind", "annotation"}, {"id", "pkg1"}, {"version", 1},
                        {"episode_index", 0}, {"digest", std::string(64, 'b')}}},
        {"qc", {{"kind", "qc"}, {"id", "pkgq"}, {"version", 1}, {"episode_index", 0},
                {"digest", sp::sha256Hex(sp::canonicalJson(jsQcReport))}}},
        {"review", {{"kind", "review"}, {"id", "rv-1"}}}};
    Json jsFact;
    std::string strError;
    const bool bOk = projectPlatformSnapshot(jsSnapshot, jsSplits, ctx, jsFact, strError);
    if (!bOk) {
        std::cerr << "snapshot adapter error: " << strError << std::endl;
    }
    check(bOk, "快照用例：接入方上下文可投影");
    if (bOk) {
        std::string strValidate;
        check(validateNativeFact(jsFact, strValidate), "快照用例：投影结果可校验");
        check(jsFact.value("record_type", "") == "platform_snapshot",
              "快照用例：记录类型正确");
    }
}

/** @brief building 代双写：重建期间新写入同时落到 building 前缀。 */
void testBuildingDoubleWrite(const fs::path &pathRoot) {
    using namespace sp::engine;
    using namespace sp::engine::lineage;
    const fs::path pathDb = pathRoot / "lineage-building";
    fs::remove_all(pathDb);
    const std::string strProject = "11111111111111111111111111111111";
    sp::Config config = makeEngineConfig(pathDb);
    MetaState meta(config, "lineage-building");
    meta.open();
    LineageStore store(meta);
    (void)meta.putGeneric(MetaState::cfMeta(),
                          "lineage/generation/" + encodeSegment(strProject),
                          sp::dumpJson(sp::Json{{"project_id", strProject},
                                                {"active", 1},
                                                {"building", 2},
                                                {"covered_seq", 0}}));
    const Json jsSubject = {{"kind", "run"}, {"id", "run-bw"}};
    ProjectedRecord record;
    record.m_strRecordType = "training_run";
    record.m_strRecordId = "run-bw/r1";
    record.m_strProducerComponent = "trainer/service";
    record.m_strProducerVersion = "svc-1";
    record.m_jsSubject = jsSubject;
    record.m_jsPayload = {{"schema_version", 1}, {"run_id", "run-bw"}};
    IngestOutcome outcome;
    std::string strError;
    check(store.ingestRecords(strProject, {record}, "2026-11-16T00:00:00Z", {}, outcome,
                              strError) &&
              outcome.m_vStatuses[0] == "accepted",
          "双写用例：事实登记成功");
    const std::string strNode = nodeId(strProject, jsSubject);
    check(meta.getGeneric(MetaState::cfMeta(),
                          LineageStore::buildingEntityKey(strProject, 2, strNode))
              .has_value(),
          "双写用例：building 代写入实体");
    check(meta.getGeneric(MetaState::cfMeta(), LineageStore::entityKey(strProject, strNode))
              .has_value(),
          "双写用例：当前代同时写入");
    meta.close();
}

void testEntityRevisions(const fs::path &pathRoot) {
    using namespace sp::engine;
    using namespace sp::engine::lineage;
    const fs::path pathDb = pathRoot / "lineage-entity-rev";
    fs::remove_all(pathDb);
    const std::string strProject = "11111111111111111111111111111111";
    sp::Config config = makeEngineConfig(pathDb);
    MetaState meta(config, "lineage-entity-rev");
    meta.open();
    LineageStore store(meta);
    std::string strError;

    const Json jsRun = {{"kind", "run"}, {"id", "run-7"}};
    const Json jsCkpt = {{"kind", "checkpoint"},
                         {"run_id", "run-7"},
                         {"attempt_id", "attempt-1"},
                         {"step", 10},
                         {"digest", std::string(64, 'a')}};
    ProjectedRecord first;
    first.m_strRecordType = "training_run";
    first.m_strRecordId = "run-7/r1";
    first.m_strProducerComponent = "trainer/service";
    first.m_strProducerVersion = "svc-1";
    first.m_jsSubject = jsRun;
    first.m_vLinks = Json::array({{{"type", "produced_checkpoint"},
                                   {"from", jsRun},
                                   {"to", jsCkpt},
                                   {"scope", "RECORD"},
                                   {"input_roles", Json::array()}}});
    first.m_jsPayload = {{"schema_version", 1}, {"run_id", "run-7"}};
    IngestOutcome out1;
    check(store.ingestRecords(strProject, {first}, "2026-11-16T00:00:00Z", {}, out1, strError),
          "修订用例：首条事实登记");
    const std::string strCkptNode = nodeId(strProject, jsCkpt);
    const auto optPending = store.readEntity(strProject, strCkptNode);
    check(optPending.has_value() && optPending->value("state", "") == "PENDING_REFERENCE",
          "修订用例：端点先为 PENDING_REFERENCE");

    ProjectedRecord second;
    second.m_strRecordType = "checkpoint";
    second.m_strRecordId = "run-7/r2";
    second.m_strProducerComponent = "trainer/service";
    second.m_strProducerVersion = "svc-1";
    second.m_jsSubject = jsCkpt;
    second.m_jsPayload = {{"schema_version", 1}, {"run_id", "run-7"}};
    IngestOutcome out2;
    check(store.ingestRecords(strProject, {second}, "2026-11-16T00:00:01Z", {}, out2, strError) &&
              !out2.m_vStatuses.empty() && out2.m_vStatuses[0] == "accepted",
          "修订用例：主体定义登记");
    const auto optKnown = store.readEntity(strProject, strCkptNode);
    check(optKnown.has_value() && optKnown->value("state", "") == "KNOWN",
          "修订用例：状态升级为 KNOWN");
    check(optKnown.has_value() && optKnown->value("revisions", Json::array()).size() >= 2,
          "修订用例：保留两条状态修订");
    if (optKnown.has_value() && optKnown->value("revisions", Json::array()).size() >= 2) {
        const Json &jsRevisions = (*optKnown)["revisions"];
        check(jsRevisions[0].value("state", "") == "PENDING_REFERENCE" &&
                  jsRevisions[1].value("state", "") == "KNOWN",
              "修订用例：修订按登记顺序追加");
    }
    meta.close();
}

void testLineageCorrectionChain(const fs::path &pathRoot) {
    using namespace sp::engine;
    using namespace sp::engine::lineage;
    const fs::path pathDb = pathRoot / "lineage-correction";
    fs::remove_all(pathDb);
    const std::string strProject = "11111111111111111111111111111111";
    sp::Config config = makeEngineConfig(pathDb);
    MetaState meta(config, "lineage-correction");
    meta.open();
    LineageStore store(meta);
    std::string strError;

    const Json jsSubject = {{"kind", "run"}, {"id", "run-1"}};
    ProjectedRecord parent;
    parent.m_strRecordType = "training_run";
    parent.m_strRecordId = "run-1/r1";
    parent.m_strProducerComponent = "trainer/service";
    parent.m_strProducerVersion = "svc-1";
    parent.m_jsSubject = jsSubject;
    parent.m_jsPayload = {{"schema_version", 1}, {"run_id", "run-1"}};

    ProjectedRecord child = parent;
    child.m_strRecordId = "run-1/r2";
    child.m_jsCorrection = {{"supersedes_record_id", "run-1/r1"},
                            {"corrected_by", "trainer/service"},
                            {"corrected_at", "2026-11-12T00:00:00Z"},
                            {"reason", "补录"}};

    IngestOutcome outcome;
    check(store.ingestRecords(strProject, {child}, "2026-11-12T00:00:00Z", {}, outcome, strError) &&
              outcome.m_vStatuses.size() == 1 &&
              outcome.m_vStatuses[0] == "pending_reference",
          "更正用例：父未到进入 pending_reference");

    IngestOutcome parentOutcome;
    check(store.ingestRecords(strProject, {parent}, "2026-11-12T00:00:01Z", {}, parentOutcome,
                              strError) &&
              parentOutcome.m_vStatuses[0] == "accepted",
          "更正用例：父记录登记成功");

    IngestOutcome retry;
    check(store.ingestRecords(strProject, {child}, "2026-11-12T00:00:02Z", {}, retry, strError) &&
              retry.m_vStatuses[0] == "accepted",
          "更正用例：父到达后更正被接收");

    ProjectedRecord crossSubject = child;
    crossSubject.m_strRecordId = "run-1/r3";
    crossSubject.m_jsSubject = {{"kind", "run"}, {"id", "run-2"}};
    IngestOutcome crossOutcome;
    (void)store.ingestRecords(strProject, {crossSubject}, "2026-11-12T00:00:03Z", {},
                              crossOutcome, strError);
    check(crossOutcome.m_vStatuses[0] == "invalid", "更正用例：跨主体更正被拒");

    ProjectedRecord cyclic = child;
    cyclic.m_strRecordId = "run-1/r2";
    cyclic.m_jsCorrection["supersedes_record_id"] = "run-1/r2";
    IngestOutcome cyclicOutcome;
    (void)store.ingestRecords(strProject, {cyclic}, "2026-11-12T00:00:04Z", {}, cyclicOutcome,
                              strError);
    check(cyclicOutcome.m_vStatuses[0] == "invalid", "更正用例：自我更正成环被拒");

    // 跨 producer：指向另一 producer 的记录必须 invalid，而不是 pending。
    ProjectedRecord crossProducer = child;
    crossProducer.m_strProducerComponent = "other/service";
    crossProducer.m_strRecordId = "run-1/r4";
    IngestOutcome crossProducerOutcome;
    (void)store.ingestRecords(strProject, {crossProducer}, "2026-11-12T00:00:05Z", {},
                              crossProducerOutcome, strError);
    check(crossProducerOutcome.m_vStatuses[0] == "invalid",
          "更正用例：跨 producer 更正被拒");

    // 多跳：孙记录指向 r2，r2 的祖先 r1 主体一致则接收。
    ProjectedRecord grandchild = child;
    grandchild.m_strRecordId = "run-1/r5";
    grandchild.m_jsCorrection["supersedes_record_id"] = "run-1/r2";
    IngestOutcome grandchildOutcome;
    (void)store.ingestRecords(strProject, {grandchild}, "2026-11-12T00:00:06Z", {},
                              grandchildOutcome, strError);
    check(grandchildOutcome.m_vStatuses[0] == "accepted", "更正用例：多跳同主体更正被接收");

    // 待复核队列：新父未到 → pending 入队；父到达后 processReviewQueue 重新登记。
    {
        ProjectedRecord lateParent = parent;
        lateParent.m_strRecordId = "run-9/r1";
        lateParent.m_jsSubject = {{"kind", "run"}, {"id", "run-9"}};
        ProjectedRecord lateChild = lateParent;
        lateChild.m_strRecordId = "run-9/r2";
        lateChild.m_jsCorrection = {{"supersedes_record_id", "run-9/r1"},
                                    {"corrected_by", "trainer/service"},
                                    {"corrected_at", "2026-11-12T00:00:08Z"},
                                    {"reason", "补录"}};
        IngestOutcome lateOutcome;
        (void)store.ingestRecords(strProject, {lateChild}, "2026-11-12T00:00:08Z", {},
                                  lateOutcome, strError);
        check(lateOutcome.m_vStatuses[0] == "pending_reference",
              "复核用例：子记录等待父");
        IngestOutcome parentLate;
        (void)store.ingestRecords(strProject, {lateParent}, "2026-11-12T00:00:09Z", {},
                                  parentLate, strError);
        check(store.hasPendingReview(strProject), "复核用例：父到达后进入待复核队列");
        size_t nProcessed = 0;
        const bool bDrain = store.processReviewQueue(strProject, "2026-11-12T00:00:10Z",
                                                     nProcessed, strError);
        if (!bDrain || nProcessed == 0) {
            std::cerr << "drain=" << bDrain << " processed=" << nProcessed
                      << " err=" << strError << std::endl;
        }
        check(bDrain && nProcessed >= 1, "复核用例：队列消费重新登记成功");
    }

    // 并行更正：同一父的第二条不同更正进入 PARALLEL_CORRECTION 冲突组。
    ProjectedRecord sibling = child;
    sibling.m_strRecordId = "run-1/r6";
    IngestOutcome siblingOutcome;
    (void)store.ingestRecords(strProject, {sibling}, "2026-11-12T00:00:07Z", {},
                              siblingOutcome, strError);
    check(siblingOutcome.m_vStatuses[0] == "accepted" &&
              siblingOutcome.m_nConflicts == 0,
          "更正用例：并行更正本身被接收");
    {
        std::vector<Json> vConflicts;
        check(store.listConflicts(strProject, vConflicts) && vConflicts.size() >= 1,
              "更正用例：并行更正生成冲突组");
        bool bParallel = false;
        for (const Json &jsConflict : vConflicts) {
            if (jsConflict.value("reason_code", "") == "PARALLEL_CORRECTION") {
                bParallel = true;
            }
        }
        check(bParallel, "更正用例：冲突组标记为并行更正");
    }
    meta.close();
}

void testLineageCommands(const fs::path &pathRoot) {
    using namespace sp::engine;
    using namespace sp::engine::lineage;
    const fs::path pathDb = pathRoot / "lineage-commands";
    fs::remove_all(pathDb);
    sp::Config config = makeEngineConfig(pathDb);
    config.m_strNodeId = "node-1";
    config.m_vClusterNodes = {"node-1"};
    DistributedEngine engine(config, manualMetricsComponentsForTest());
    check(engine.start(), "命令用例：引擎启动");
    waitEngineLeader(engine, "命令用例");

    const std::string strProject = "11111111111111111111111111111111";
    const std::string strUserId = "lineage-test-admin";
    const std::string strSessionDigest = std::string(64, 'a');
    check(seedLineageAdminSessionForTest(engine, strProject, strUserId, strSessionDigest),
          "命令用例：测试管理员会话就绪");
    EngineResult capability = engine.lineageCapability(strProject);
    check(capability.m_nStatus == 200, "命令用例：能力读取 200");
    check(!capability.m_jsBody.value("enabled", true), "命令用例：缺省关闭");
    check(capability.m_jsBody.value("command_version", uint64_t{0}) == 11,
          "命令用例：能力上报 cv=11");
    check(capability.m_jsBody.value("registration_seq", uint64_t{1}) == 0,
          "命令用例：初始登记水位为 0");

    EngineResult admin = engine.lineageAdmin(true, 0, int64_t{1760000000000}, strUserId, strSessionDigest);
    check(admin.m_nStatus == 200, "命令用例：启用血缘 200");
    check(admin.m_jsBody.value("enabled", false), "命令用例：返回 enabled=true");
    check(admin.m_jsBody.value("revision", uint64_t{0}) == 1, "命令用例：修订号推进到 1");

    capability = engine.lineageCapability(strProject);
    check(capability.m_jsBody.value("enabled", false), "命令用例：能力反映已启用");
    // 能力按实际实现上报；开关状态由 enabled 单独表达。
    check(capability.m_jsBody.value("automatic_registration", false) &&
              capability.m_jsBody.value("external_import", false),
          "命令用例：能力反映已实现的自动登记与外部导入");

    Json jsConversion = makeConversionFactWithLinks(2);
    Json jsPackage = makePackageFact();
    std::string strError;
    check(normalizeNativeFact(jsConversion, strError), "命令用例：转换事实规范化");
    check(normalizeNativeFact(jsPackage, strError), "命令用例：包事实规范化");
    EngineResult ingest = engine.lineageIngest(strProject, {jsConversion, jsPackage});
    check(ingest.m_nStatus == 200, "命令用例：事实登记 200");
    check(ingest.m_jsBody.value("accepted", size_t{0}) == 2, "命令用例：接收两条事实");
    check(ingest.m_jsBody.value("registration_seq", uint64_t{0}) == 2,
          "命令用例：登记水位推进到 2");
    check(ingest.m_jsBody.value("edges", size_t{0}) == 2, "命令用例：登记两条边");

    capability = engine.lineageCapability(strProject);
    check(capability.m_jsBody.value("registration_seq", uint64_t{0}) == 2,
          "命令用例：能力读取到新水位");

    EngineResult replay = engine.lineageIngest(strProject, {jsConversion});
    check(replay.m_nStatus == 200 && replay.m_jsBody.value("accepted", size_t{1}) == 0 &&
              replay.m_jsBody.value("already_received", size_t{0}) == 1,
          "命令用例：重放事实不重复登记");

    EngineResult stale = engine.lineageAdmin(false, 0, int64_t{1760000000001}, strUserId, strSessionDigest);
    check(stale.m_nStatus == 409, "命令用例：旧 revision 返回 409");
    check(stale.m_jsBody["error"].value("code", "") == "lineage_revision_conflict",
          "命令用例：冲突码正确");

    EngineResult parsers = engine.lineageListParsers();
    check(parsers.m_nStatus == 200 && parsers.m_jsBody["items"].size() == 18,
          "命令用例：解析器注册表 18 项");

    EngineResult trace = engine.lineageQuery(strProject, "TRACE",
                                             Json{{"root", jsConversion["subject"]}}, strUserId, strSessionDigest);
    check(trace.m_nStatus == 200, "查询用例：trace 200");
    if (trace.m_nStatus == 200) {
        check(trace.m_jsBody.value("direction", "") == "TRACE", "查询用例：方向固定为 TRACE");
        check(trace.m_jsBody.contains("counts") && trace.m_jsBody["counts"].is_object() &&
                  trace.m_jsBody["counts"].value("edges", size_t{0}) >= 2,
              "查询用例：反向来源包含支持边");
        check(trace.m_jsBody.value("query_id", "").size() == 32, "查询用例：报告编号为 32hex");
        check(trace.m_jsBody.value("report_sha256", "").size() == 64, "查询用例：报告摘要");
    }
    if (trace.m_nStatus == 200) {
        // P1-5：报告边使用真实起始序号，不是查询水位本身。
        bool bRealSeq = true;
        for (const Json &jsEdge : trace.m_jsBody["edges"]) {
            if (jsEdge.value("valid_from_seq", uint64_t{0}) == 0) {
                bRealSeq = false;
            }
        }
        check(bRealSeq, "查询用例：边携带真实起始序号");
        check(trace.m_jsBody.contains("gaps") && trace.m_jsBody["gaps"].is_array(),
              "查询用例：报告保留缺口数组");
    }
    const std::string strQueryId = trace.m_nStatus == 200 ? trace.m_jsBody.value("query_id", "")
                                                         : std::string();

    if (!strQueryId.empty()) {
    EngineResult page = engine.lineageGetQuery(strProject, strQueryId, 1, std::string());
    check(page.m_nStatus == 200, "查询用例：报告续页 200");
    check(page.m_jsBody["nodes"].size() + page.m_jsBody["edges"].size() +
                  page.m_jsBody["gaps"].size() + page.m_jsBody["impacts"].size() <=
              1,
          "查询用例：limit=1 只返回一条记录");
    check(page.m_jsBody.value("has_next_page", false), "查询用例：首页声明还有下一页");

    EngineResult exportJson = engine.lineageExportQuery(strProject, strQueryId, "json");
    check(exportJson.m_nStatus == 200 && exportJson.m_optBody.has_value(),
          "查询用例：JSON 导出返回原始字节");
    check(!exportJson.m_optBody.has_value() ||
              exportJson.m_optBody->find("report_sha256") != std::string::npos,
          "查询用例：JSON 导出包含报告摘要");
    bool bOverlayOk = false;
    if (exportJson.m_optBody.has_value()) {
        try {
            const Json jsExport = sp::parseJsonStrict(*exportJson.m_optBody, "export");
            const Json &jsOverlay = jsExport["availability_overlay"];
            bOverlayOk = jsOverlay.contains("checked_at") &&
                         jsOverlay["items"].size() >= 1 &&
                         jsOverlay["items"][0].contains("state");
        } catch (const std::exception &) {
            bOverlayOk = false;
        }
    }
    check(bOverlayOk, "查询用例：导出附带非空可读性覆层");

    EngineResult exportCsv = engine.lineageExportQuery(strProject, strQueryId, "csv");
    check(exportCsv.m_nStatus == 200 && exportCsv.m_optBody.has_value(),
          "查询用例：CSV 导出返回原始字节");
    check(!exportCsv.m_optBody.has_value() ||
              exportCsv.m_optBody->rfind("row_type,query_id", 0) == 0,
          "查询用例：CSV 列顺序固定");
    check(!exportCsv.m_optBody.has_value() ||
              exportCsv.m_optBody->find("REPORT") != std::string::npos,
          "查询用例：CSV 保留 REPORT 行");

    }
    EngineResult outOfRange = engine.lineageQuery(
        strProject, "TRACE",
        Json{{"root", jsConversion["subject"]}, {"as_of_registration_seq", 99}}, strUserId,
        strSessionDigest);
    check(outOfRange.m_nStatus == 400 &&
              outOfRange.m_jsBody["error"].value("code", "") == "lineage_watermark_out_of_range",
          "查询用例：超水位返回 400");

    const std::string strConversionSha = recordSha256(jsConversion);
    const std::string strEvidence = evidenceId(strProject, "platform/platform_conversion",
                                               jsConversion["native_id"].get<std::string>(),
                                               strConversionSha);
    EngineResult evidence = engine.lineageGetEvidence(strProject, strEvidence);
    check(evidence.m_nStatus == 200, "证据用例：按摘要定位证据");
    check(evidence.m_jsBody.value("record_type", "") == "platform_conversion",
          "证据用例：证据返回记录类型");

    EngineResult purge = engine.lineagePurgeQuery(
        strProject, strQueryId, Json{{"expected_revision", 1}, {"reason", "回归清理"}}, strUserId,
        strSessionDigest, "purge-key-1");
    check(purge.m_nStatus == 200, "查询用例：清理报告 200");
    EngineResult purged = engine.lineageGetQuery(strProject, strQueryId, 50, std::string());
    check(purged.m_nStatus == 410 &&
              purged.m_jsBody["error"].value("code", "") == "lineage_query_purged",
          "查询用例：清理后读取 410");

    Json jsConflictFact = jsConversion;
    jsConflictFact["gaps"] = Json::array(
        {Json{{"field", "source_frame_map"}, {"reason", "REFERENCE_MISSING"}}});
    check(normalizeNativeFact(jsConflictFact, strError), "矛盾用例：冲突事实规范化");
    EngineResult conflicted = engine.lineageIngest(strProject, {jsConflictFact});
    check(conflicted.m_nStatus == 200 &&
              conflicted.m_jsBody.value("conflicts", size_t{0}) == 1,
          "矛盾用例：同身份异内容生成矛盾项");
    EngineResult conflicts = engine.lineageListConflicts(strProject, "OPEN", 50, "");
    check(conflicts.m_nStatus == 200 && conflicts.m_jsBody["items"].size() == 1,
          "矛盾用例：列表返回一个矛盾组");
    const std::string strConflictId =
        conflicts.m_nStatus == 200 && !conflicts.m_jsBody["items"].empty()
            ? conflicts.m_jsBody["items"][0].value("conflict_id", "")
            : std::string();
    check(strConflictId.size() == 32, "矛盾用例：矛盾组编号");
    if (!strConflictId.empty()) {
        EngineResult oneConflict = engine.lineageGetConflict(strProject, strConflictId);
        check(oneConflict.m_nStatus == 200 &&
                  oneConflict.m_jsBody["variants"].size() == 2,
              "矛盾用例：两个声明分支");
        const Json jsSelected =
            oneConflict.m_jsBody["variants"][1].value("record_sha256", "");
        const uint64_t u64ConflictRevision =
            oneConflict.m_jsBody.value("revision", uint64_t{1});
        EngineResult resolved = engine.lineageResolveConflict(
            strProject, strConflictId,
            Json{{"expected_revision", u64ConflictRevision},
                 {"decision", "SELECT_DECLARATION"},
                 {"selected_record_sha256", jsSelected},
                 {"reason", "人工确认采用"}},
            strUserId, strSessionDigest, "");
        check(resolved.m_nStatus == 200 && resolved.m_jsBody.value("state", "") == "RESOLVED",
              "矛盾用例：人工决定成功");
        EngineResult resolvedAgain = engine.lineageResolveConflict(
            strProject, strConflictId,
            Json{{"expected_revision", u64ConflictRevision + 1},
                 {"decision", "REJECT_ALL"},
                 {"selected_record_sha256", nullptr},
                 {"reason", "重复处理"}},
            strUserId, strSessionDigest, "");
        check(resolvedAgain.m_nStatus == 409, "矛盾用例：已处理组拒绝再次处理");
        // P1-4：决定必须投影到边可见区间——SELECT 后选中的声明在水位后生效。
        EngineResult afterSelect = engine.lineageQuery(
            strProject, "IMPACT",
            Json{{"root", jsConversion["subject"]}, {"max_edges", 50}}, strUserId, strSessionDigest);
        check(afterSelect.m_nStatus == 200, "矛盾用例：决定后查询 200");
        if (afterSelect.m_nStatus == 200) {
            const Json &jsCounts = afterSelect.m_jsBody["counts"];
            check(afterSelect.m_jsBody["edges"].size() <= jsCounts.value("edges", size_t{0}) + 1,
                  "矛盾用例：决定后边计数自洽");
            bool bOnlySelected = true;
            for (const Json &jsEdge : afterSelect.m_jsBody["edges"]) {
                if (jsEdge.value("valid_from_seq", uint64_t{0}) < u64ConflictRevision) {
                    bOnlySelected = false;
                }
            }
            check(bOnlySelected, "矛盾用例：未采用变体的边不再可见");
        }
    }

    EngineResult rebuild = engine.lineageCreateRebuild(strProject, Json::object(), strUserId,
                                                       strSessionDigest, "");
    check(rebuild.m_nStatus == 202 && rebuild.m_jsBody.value("kind", "") == "REBUILD" &&
              rebuild.m_jsBody.value("state", "") == "COMPLETE",
          "重建用例：索引重建完成");
    check(rebuild.m_jsBody.value("processed", size_t{0}) >= 2, "重建用例：扫描到全部事实");
    const std::string strRebuildId = rebuild.m_jsBody.value("maintenance_id", "");
    check(strRebuildId.size() == 32, "重建用例：任务编号");
    // 重建后查询必须仍命中（实体/边带新代，查询按 active 代过滤）。
    EngineResult afterRebuild = engine.lineageQuery(
        strProject, "TRACE", Json{{"root", jsConversion["subject"]}}, strUserId,
        strSessionDigest);
    check(afterRebuild.m_nStatus == 200, "重建用例：切换代次后查询仍命中");
    EngineResult rebuildTask = engine.lineageGetRebuild(strProject, strRebuildId);
    check(rebuildTask.m_nStatus == 200 && rebuildTask.m_jsBody.value("kind", "") == "REBUILD",
          "重建用例：任务可读取");

    // P1-1：internal 只允许四类内部投影；其余五类必须拒绝。
    {
        for (const char *pszOp : {"lineage_admin", "lineage_import_commit",
                                  "lineage_conflict_resolve", "lineage_query_publish",
                                  "lineage_query_purge"}) {
            check(!sp::engine::lineage::internalMayRun(pszOp),
                  std::string("授权用例：internal 拒绝 ") + pszOp);
        }
        for (const char *pszOp : {"lineage_ingest", "lineage_outbox_ack",
                                  "lineage_backfill_task", "lineage_rebuild"}) {
            check(sp::engine::lineage::internalMayRun(pszOp),
                  std::string("授权用例：internal 允许 ") + pszOp);
        }
        check(sp::engine::lineage::requiredPermissionFor("lineage_admin") == "admin",
              "授权用例：开关要求 admin");
        check(sp::engine::lineage::requiredPermissionFor("lineage_query_publish") == "data.read",
              "授权用例：查询发布要求 data.read");
    }
    // P1-1：缺会话不再隐式降为 internal。
    {
        EngineResult noCreds = engine.lineagePurgeQuery(
            strProject, std::string(32, '0'),
            Json{{"expected_revision", 1}, {"reason", "缺凭据"}}, "", "", "");
        check(noCreds.m_nStatus == 401 &&
                  noCreds.m_jsBody["error"].value("code", "") == "authentication_required",
              "授权用例：缺会话返回 401 而非 internal");
    }

    // 复核兜底：登记后自动排空待复核队列（review_drain 由 ticker 触发，这里验证入口）。
    {
        sp::engine::lineage::LineageStore store(engine.metaForTest());
        const sp::Json jsSubject{{"kind", "run"}, {"id", "run-52"}};
        sp::engine::lineage::ProjectedRecord parentRec;
        parentRec.m_strRecordType = "training_run";
        parentRec.m_strRecordId = "run-52/r1";
        parentRec.m_strProducerComponent = "trainer/service";
        parentRec.m_strProducerVersion = "svc-1";
        parentRec.m_jsSubject = jsSubject;
        parentRec.m_jsPayload = sp::Json{{"schema_version", 1}, {"run_id", "run-52"}};
        sp::engine::lineage::ProjectedRecord childRec = parentRec;
        childRec.m_strRecordId = "run-52/r2";
        childRec.m_jsCorrection = sp::Json{{"supersedes_record_id", "run-52/r1"},
                                           {"corrected_by", "trainer/service"},
                                           {"corrected_at", "2026-11-12T00:00:00Z"},
                                           {"reason", "补录"}};
        sp::engine::lineage::IngestOutcome outWait;
        std::string strWaitError;
        (void)store.ingestRecords(strProject, {childRec}, "2026-11-12T00:00:01Z", {}, outWait,
                                  strWaitError);
        sp::engine::lineage::IngestOutcome outParent;
        (void)store.ingestRecords(strProject, {parentRec}, "2026-11-12T00:00:02Z", {}, outParent,
                                  strWaitError);
        check(store.hasPendingReview(strProject), "复核用例：待复核队列非空");
        // cv26：登记后不再自动排空；显式提交带实际 apply 索引的 review_drain。
        sp::Json jsDrain = sp::parseJsonStrict(
            sp::engine::cmd::encodeLineageReviewDrain(strProject, 10, "2026-11-12T00:00:03Z"),
            "lineage review drain");
        jsDrain[sp::engine::lineage::kAuthField] = sp::engine::lineage::makeAuth(
            strProject, sp::engine::lineage::kActorInternal, std::string(), std::string(),
            std::string(), 0, 0);
        const sp::Json jsDrainResult =
            sp::parseJsonStrict(applyCommandForTest(engine, sp::dumpJson(jsDrain)),
                                "lineage review drain result");
        check(jsDrainResult.value("ok", false) &&
                  jsDrainResult["response"].value("reviewed", size_t{0}) >= 1,
              "复核用例：显式 cv26 review_drain 结清队列");
    }

    // P1-1：授权谓词与 internal 白名单（纯函数，apply 与 HTTP 共用）。
    {
        std::string strAuthError;
        const sp::Json jsInternal = sp::engine::lineage::makeAuth(
            strProject, sp::engine::lineage::kActorInternal, std::string(), std::string(),
            std::string(), 0, 0);
        check(sp::engine::lineage::authWellFormed(jsInternal, strAuthError),
              "授权用例：internal 上下文结构合法");
        check(!sp::engine::lineage::authWellFormed(sp::Json::object(), strAuthError),
              "授权用例：空上下文被拒");
        const sp::Json jsMissingUser = sp::engine::lineage::makeAuth(
            strProject, sp::engine::lineage::kActorUser, std::string(), std::string(),
            "data.manage", 0, 0);
        check(!sp::engine::lineage::authWellFormed(jsMissingUser, strAuthError),
              "授权用例：user 身份缺会话被拒");
        check(sp::engine::lineage::internalMayRun("lineage_ingest"),
              "授权用例：internal 可执行内部投影");
    }

    // outbox 后台排空：直接写 outbox 条目，ticker 2 秒内投影为事实。
    {
        sp::Json jsFact = jsPackage;
        jsFact["native_id"] = "pkg-outbox-sweep/1.0";
        std::string strNorm;
        check(sp::engine::lineage::normalizeNativeFact(jsFact, strNorm),
              "outbox 用例：事实可规范化");
        const std::string strSha = sp::engine::lineage::recordSha256(jsFact);
        const std::string strOutboxId =
            sp::sha256Hex(sp::canonicalJson(jsFact)).substr(0, 32);
        sp::engine::MetaState &meta = engine.metaForTest();
        check(meta.putGeneric(
                  sp::engine::MetaState::cfMeta(),
                  "lineage/outbox/" + sp::engine::encodeSegment(strProject) + "/" + strOutboxId,
                  sp::dumpJson(sp::Json{{"outbox_id", strOutboxId},
                                        {"fact", jsFact},
                                        {"created_at", "2026-11-16T00:00:00Z"}})),
              "outbox 用例：写入待投影条目");
        bool bDrained = false;
        for (int nWait = 0; nWait < 50; ++nWait) {
            if (meta.getGeneric(sp::engine::MetaState::cfMeta(),
                                "lineage/fact/" + sp::engine::encodeSegment(strProject) + "/" +
                                    sp::engine::encodeSegment(jsFact["native_id"].get<std::string>()) +
                                    "/" + strSha)
                    .has_value()) {
                bDrained = true;
                break;
            }
            std::this_thread::sleep_for(std::chrono::milliseconds(200));
        }
        check(bDrained, "outbox 用例：后台扫描把条目投影为事实");
    }

    // 异步恢复：创建者放弃的 QUEUED 任务由 ticker 领取并推进（源版本不存在 → FAILED）。
    {
        const std::string strImportId(32, 'c');
        const sp::Json jsTask = {
            {"import_id", strImportId},
            {"project_id", strProject},
            {"revision", 1},
            {"state", "QUEUED"},
            {"source_ref", sp::Json{{"package_id", std::string(32, '9')}, {"version", 1},
                                    {"manifest_digest", std::string(64, '9')}}},
            {"transfer_id", "transfer-sweep-test"},
            {"index_path", "lineage-index.json"},
            {"index_sha256", std::string(64, '9')},
            {"transfer_manifest_path", "manifest.json"},
            {"transfer_manifest_sha256", std::string(64, '9')},
            {"processed", 0},
            {"total", 0},
            {"initial_counts", sp::Json::object()},
            {"current_counts", sp::Json::object()},
            {"epoch", 1},
            {"attempt", 0},
            {"max_attempts", 3},
            {"lease_until", nullptr},
            {"cancel_requested", false},
            {"last_error_code", nullptr},
            {"created_at", sp::formatRfc3339(sp::nowUtc() - std::chrono::seconds(60))},
            {"started_at", nullptr},
            {"completed_at", nullptr}};
        sp::engine::MetaState &meta = engine.metaForTest();
        check(meta.putGeneric(sp::engine::MetaState::cfMeta(),
                              "lineage/import/" + sp::engine::encodeSegment(strProject) +
                                  "/" + strImportId,
                              sp::dumpJson(jsTask)) &&
                  meta.putGeneric(
                      sp::engine::MetaState::cfMeta(),
                      "lineage/import_meta/" + sp::engine::encodeSegment(strProject) + "/" +
                          strImportId,
                      sp::dumpJson(sp::Json{{"project_id", strProject},
                                            {"import_id", strImportId},
                                            {"epoch", 1},
                                            {"attempt", 0},
                                            {"lease_until_ms", 0},
                                            {"index_path", "lineage-index.json"},
                                            {"index_sha256", std::string(64, '9')},
                                            {"transfer_manifest_path", "manifest.json"},
                                            {"transfer_manifest_sha256", std::string(64, '9')},
                                            {"transfer_id", "transfer-sweep-test"},
                                            {"source_ref",
                                             jsTask["source_ref"]}})),
              "异步用例：写入弃置 QUEUED 任务与内部状态");
        std::string strState;
        for (int nWait = 0; nWait < 50; ++nWait) {
            const auto optRaw = meta.getGeneric(
                sp::engine::MetaState::cfMeta(),
                "lineage/import/" + sp::engine::encodeSegment(strProject) + "/" + strImportId);
            if (optRaw.has_value()) {
                strState = sp::parseJsonStrict(*optRaw, "task").value("state", "");
                if (strState == "FAILED" || strState == "SUCCEEDED" || strState == "PARTIAL") {
                    break;
                }
            }
            std::this_thread::sleep_for(std::chrono::milliseconds(200));
        }
        check(strState == "FAILED", "异步用例：兜底扫描把弃置任务推进为 FAILED");
    }

    // 查询时派生端点定义：只有与冻结结果包 pin 完全一致的 platform_conversion
    // materialized_in 才把导数端点从 PENDING_REFERENCE 提升为 KNOWN；水位之前不回溯。
    {
        const std::string strGoodPkg = "abcdefabcdefabcdefabcdefabcdef01";
        const std::string strBadPkg = "abcdefabcdefabcdefabcdefabcdef02";
        const std::string strGoodDigest = sha('8');
        const std::string strBadDigest = sha('7');
        Json jsGoodFact = makeDerivedConversionFact(strGoodPkg, strGoodDigest, false);
        Json jsBadFact = makeDerivedConversionFact(strBadPkg, strBadDigest, true);
        std::string strNormError;
        check(normalizeNativeFact(jsGoodFact, strNormError),
              "派生查询用例：规范转换事实：" + strNormError);
        check(normalizeNativeFact(jsBadFact, strNormError),
              "派生查询用例：pin 不一致的转换事实仍可规范化");
        sp::engine::lineage::LineageStore store(engine.metaForTest());
        uint64_t u64Before = 0;
        check(store.readRegistrationSeq(strProject, u64Before),
              "派生查询用例：读取提升前水位");
        EngineResult ingested = engine.lineageIngest(strProject, {jsGoodFact, jsBadFact});
        check(ingested.m_nStatus == 200 &&
                  ingested.m_jsBody.value("accepted", size_t{0}) == 2,
              "派生查询用例：两条转换事实登记成功");

        const Json jsGoodDerived = {{"kind", "derived_episode"},
                                    {"id", strGoodPkg},
                                    {"version", 1},
                                    {"episode_index", 0},
                                    {"digest", strGoodDigest}};
        const Json jsBadDerived = {{"kind", "derived_episode"},
                                   {"id", strBadPkg},
                                   {"version", 1},
                                   {"episode_index", 0},
                                   {"digest", sha('9')}};
        const auto fnNodeState = [](const Json &jsBody, const std::string &strNodeId) {
            for (const Json &jsNode : jsBody.value("nodes", Json::array())) {
                if (jsNode.value("node_id", "") == strNodeId) {
                    return jsNode.value("state", "");
                }
            }
            return std::string();
        };
        const std::string strGoodRoot = sp::engine::lineage::nodeId(strProject, jsGoodDerived);
        EngineResult traceGood =
            engine.lineageQuery(strProject, "TRACE", Json{{"root", jsGoodDerived}},
                                strUserId, strSessionDigest);
        check(traceGood.m_nStatus == 200, "派生查询用例：提升后根可查询");
        if (traceGood.m_nStatus == 200) {
            check(fnNodeState(traceGood.m_jsBody, strGoodRoot) == "KNOWN",
                  "派生查询用例：规范派生端点提升为 KNOWN");
            bool bMaterialized = false;
            bool bDerivedFrom = false;
            for (const Json &jsEdge : traceGood.m_jsBody["edges"]) {
                if (jsEdge.value("type", "") == "materialized_in") {
                    bMaterialized = true;
                }
                if (jsEdge.value("type", "") == "derived_from") {
                    bDerivedFrom = true;
                }
            }
            check(bMaterialized && bDerivedFrom,
                  "派生查询用例：实际返回 materialized_in/derived_from 支持边");
            check(traceGood.m_jsBody["counts"].value("edges", size_t{0}) >= 2,
                  "派生查询用例：报告计数包含当前有效边");
        }

        const std::string strBadRoot = sp::engine::lineage::nodeId(strProject, jsBadDerived);
        EngineResult traceBad =
            engine.lineageQuery(strProject, "TRACE", Json{{"root", jsBadDerived}},
                                strUserId, strSessionDigest);
        check(traceBad.m_nStatus == 200, "派生查询用例：pin 不一致的根仍可查询");
        if (traceBad.m_nStatus == 200) {
            check(fnNodeState(traceBad.m_jsBody, strBadRoot) == "PENDING_REFERENCE",
                  "派生查询用例：pin 不一致不提升为 KNOWN");
            check(traceBad.m_jsBody["counts"].value("edges", size_t{0}) == 0,
                  "派生查询用例：未定义派生端点不返回支持边");
        }

        // 同 node_id（entityIdentity 不含 derived digest）先出现错误摘要占位时，
        // 后续规范事实不得把错误 ref 静默提升；仅在 ref 精确一致时才提升。
        const std::string strConflictPkg = "abcdefabcdefabcdefabcdefabcdef03";
        const std::string strConflictDigest = sha('5');
        Json jsWrongDigestFact =
            makeDerivedConversionFact(strConflictPkg, strConflictDigest, true);
        jsWrongDigestFact["native_id"] =
            "platform_conversion/" + strConflictPkg + "/v1/placeholder";
        check(normalizeNativeFact(jsWrongDigestFact, strNormError),
              "派生查询用例：错误摘要占位事实可规范化");
        check(engine.lineageIngest(strProject, {jsWrongDigestFact}).m_nStatus == 200,
              "派生查询用例：错误摘要占位事实登记成功");
        Json jsCanonicalConflict =
            makeDerivedConversionFact(strConflictPkg, strConflictDigest, false);
        check(normalizeNativeFact(jsCanonicalConflict, strNormError),
              "派生查询用例：同 node_id 的规范事实可规范化");
        check(engine.lineageIngest(strProject, {jsCanonicalConflict}).m_nStatus == 200,
              "派生查询用例：同 node_id 的规范事实登记成功");
        const Json jsConflictDerived = {{"kind", "derived_episode"},
                                        {"id", strConflictPkg},
                                        {"version", 1},
                                        {"episode_index", 0},
                                        {"digest", strConflictDigest}};
        const std::string strConflictRoot =
            sp::engine::lineage::nodeId(strProject, jsConflictDerived);
        EngineResult traceConflict =
            engine.lineageQuery(strProject, "TRACE", Json{{"root", jsConflictDerived}},
                                strUserId, strSessionDigest);
        check(traceConflict.m_nStatus == 200, "派生查询用例：冲突摘要根仍可查询");
        if (traceConflict.m_nStatus == 200) {
            check(fnNodeState(traceConflict.m_jsBody, strConflictRoot) == "PENDING_REFERENCE",
                  "派生查询用例：占位 ref 摘要冲突时不提升");
            check(traceConflict.m_jsBody["counts"].value("edges", size_t{0}) == 0,
                  "派生查询用例：冲突摘要不返回支持边");
        }

        EngineResult traceBefore = engine.lineageQuery(
            strProject, "TRACE",
            Json{{"root", jsGoodDerived}, {"as_of_registration_seq", u64Before}}, strUserId,
            strSessionDigest);
        check(traceBefore.m_nStatus == 404,
              "派生查询用例：早于事实登记水位不回溯提升");
    }

    // P2：存在的代次记录 active 非正或类型非法必须显式 503，不得依赖 Json::value 抛异常或默认。
    {
        sp::engine::MetaState &meta = engine.metaForTest();
        const std::string strGenerationKey =
            "lineage/generation/" + sp::engine::encodeSegment(strProject);
        const std::optional<std::string> optGeneration =
            meta.getGeneric(sp::engine::MetaState::cfMeta(), strGenerationKey);
        if (!optGeneration.has_value()) {
            // 历史项目没有 generation 行时使用 canonical 代 1。
            check(meta.putGeneric(sp::engine::MetaState::cfMeta(), strGenerationKey,
                                  sp::dumpJson(Json{{"project_id", strProject}, {"active", 1}})),
                  "查询用例：登记默认 canonical 代");
        }
        check(engine.lineageQuery(strProject, "TRACE", Json{{"root", jsConversion["subject"]}},
                                  strUserId, strSessionDigest).m_nStatus == 200,
              "查询用例：现有代次记录可读");
        for (const Json &jsBadActive : {Json("not-a-number"), Json(0)}) {
            check(meta.putGeneric(sp::engine::MetaState::cfMeta(), strGenerationKey,
                                  sp::dumpJson(Json{{"project_id", strProject},
                                                    {"active", jsBadActive}})),
                  "查询用例：写入非法 active 代次记录");
            EngineResult badGeneration = engine.lineageQuery(
                strProject, "TRACE", Json{{"root", jsConversion["subject"]}}, strUserId,
                strSessionDigest);
            check(badGeneration.m_nStatus == 503 &&
                      badGeneration.m_jsBody["error"].value("code", "") ==
                          "database_unavailable",
                  "查询用例：当前代次记录 active 非法时显式 503");
        }
        check(optGeneration.has_value()
                  ? meta.putGeneric(sp::engine::MetaState::cfMeta(), strGenerationKey,
                                    *optGeneration)
                  : meta.applyBatch({sp::engine::MetaState::rawDelete(
                        sp::engine::MetaState::cfMeta(), strGenerationKey)}),
              "查询用例：恢复测试前代次记录状态");
    }

    // P2：同一快照读不被快照后的写入撕裂；事实读取失败必须显式 503，不得退化为空事实集。
    {
        sp::engine::MetaState &meta = engine.metaForTest();
        const std::string strCorruptFactKey =
            "lineage/fact/" + sp::engine::encodeSegment(strProject) + "/" +
            sp::engine::encodeSegment("corrupt-fact-p2") + "/" + std::string(64, '0');
        sp::engine::MetaStateReadSnapshot snapshot = meta.beginReadSnapshot();
        check(snapshot.valid(), "查询用例：一致读快照可用");
        check(meta.putGeneric(sp::engine::MetaState::cfMeta(), strCorruptFactKey, "{not json"),
              "查询用例：写入损坏事实记录");
        sp::engine::lineage::LineageStore store(meta);
        std::vector<Json> vSnapshotFacts;
        check(store.listFacts(snapshot, strProject, vSnapshotFacts),
              "查询用例：快照事实读取不受快照后写入影响");
        std::vector<Json> vLiveFacts;
        check(!store.listFacts(strProject, vLiveFacts),
              "查询用例：实时事实读取显式报告损坏");
        EngineResult corruptRead = engine.lineageQuery(
            strProject, "TRACE", Json{{"root", jsConversion["subject"]}}, strUserId,
            strSessionDigest);
        check(corruptRead.m_nStatus == 503 &&
                  corruptRead.m_jsBody["error"].value("code", "") == "database_unavailable",
              "查询用例：损坏事实在一致读中显式 503");
        snapshot = sp::engine::MetaStateReadSnapshot();
    }

    EngineResult disable = engine.lineageAdmin(false, 1, int64_t{1760000000002}, strUserId, strSessionDigest);
    check(disable.m_nStatus == 200 && disable.m_jsBody.value("revision", uint64_t{0}) == 2,
          "命令用例：按当前 revision 关闭");
    EngineResult disabledQuery = engine.lineageQuery(
        strProject, "TRACE", Json{{"root", jsConversion["subject"]}}, strUserId, strSessionDigest);
    check(disabledQuery.m_nStatus == 409 &&
              disabledQuery.m_jsBody["error"].value("code", "") == "lineage_disabled",
          "查询用例：功能关闭后拒绝新查询");
    engine.stop();
}

}  // namespace

bool seedLineageAdminSessionForTest(DistributedEngine &engine, const std::string &strProjectId,
                                    const std::string &strUserId,
                                    const std::string &strSessionDigest) {
    sp::engine::MetaState &meta = engine.metaForTest();
    sp::engine::WebUserRecord user;
    user.m_strUserId = strUserId;
    user.m_strUsername = strUserId;
    user.m_strUsernameNormalized = strUserId;
    user.m_strDisplayName = "lineage test admin";
    user.m_bAdmin = true;
    sp::engine::WebSessionRecord session;
    session.m_strDigest = strSessionDigest;
    session.m_strUserId = strUserId;
    session.m_strProjectId = strProjectId;
    session.m_strKind = "program";
    session.i64AbsoluteExpiresMs =
        std::chrono::duration_cast<std::chrono::milliseconds>(
            std::chrono::system_clock::now().time_since_epoch())
            .count() +
        3600000;
    sp::engine::WebUserProjectRecord grant;
    grant.m_strUserId = strUserId;
    grant.m_strProjectId = strProjectId;
    grant.m_bCanWrite = true;
    (void)meta.putProject(strProjectId,
                          sp::dumpJson(sp::Json{{"project_name", "lineage-test-project"}}));
    return meta.putGeneric(sp::engine::MetaState::cfMeta(), sp::engine::keyUser(strUserId),
                           sp::engine::encodeWebUser(user)) &&
           meta.putGeneric(sp::engine::MetaState::cfMeta(),
                           sp::engine::keyWebSession(strSessionDigest),
                           sp::engine::encodeWebSession(session)) &&
           meta.putGeneric(sp::engine::MetaState::cfMeta(),
                           sp::engine::keyUserProject(strUserId, strProjectId),
                           sp::engine::encodeUserProject(grant));
}

// U0：ingestRecordsWithPlan 的空计划必须与 ingestRecords 产生同一最终 KV。
// 旧路径不再直接 putGenericBatch，而是经同一 applyBatch；这里按项目全部键值逐键比对。
// U0：两个入口现在都经 ingestRecordsWithPlan 实现，因此本用例只证明
//   (a) 旧 ingestRecords 与“空 plan 的显式入口”这两条 wrapper 口径一致；
//   (b) vExtraPuts 的**旧提交前语义**仍然成立：先入 map、再被本批事实/序号覆盖。
// 它不能证明“旧实现与新实现逐字节等价”——那依赖 before/after 原始 diff 里旧函数体未变。
void testIngestRecordsPlanEquivalence(const fs::path &pathRoot) {
    using namespace sp::engine::lineage;
    const std::string strProject = "22222222222222222222222222222222";

    // 两个独立库：左走旧 ingestRecords，右走空计划的新入口。
    const fs::path pathLeft = pathRoot / "lineage-plan-baseline";
    const fs::path pathRight = pathRoot / "lineage-plan-empty";
    fs::remove_all(pathLeft);
    fs::remove_all(pathRight);
    Json jsFact = makePackageFact();
    std::string strError;
    check(normalizeNativeFact(jsFact, strError), "U0：事实可规范化");
    const std::string strSeqKey = LineageStore::seqKey(strProject);
    // 旧语义控制用：与 seqKey 同键的传入 extra 必须被本批序号覆盖（不能生效）。
    const std::vector<std::pair<std::string, std::string>> vExtraPuts = {
        {strSeqKey, std::to_string(uint64_t{4242})}};

    sp::Config configLeft = makeEngineConfig(pathLeft);
    MetaState metaLeft(configLeft, "lineage-plan-baseline");
    metaLeft.open();
    {
        LineageStore store(metaLeft);
        IngestOutcome outcome;
        std::string strIngestError;
        check(store.ingestRecords(strProject, {makePackageRecord(jsFact)}, "2026-11-17T00:00:00Z",
                                  vExtraPuts, outcome, strIngestError),
              "U0 wrapper：旧入口登记成功：" + strIngestError);
    }

    sp::Config configRight = makeEngineConfig(pathRight);
    MetaState metaRight(configRight, "lineage-plan-empty");
    metaRight.open();
    {
        LineageStore store(metaRight);
        IngestOutcome outcome;
        std::string strPlanError;
        bool bPlanCalled = false;
        const LineageWritePlan plan =
            [&](const IngestOutcome &, std::vector<MetaState::RawWrite> &vExtras,
                std::string &) {
                bPlanCalled = true;
                // 空计划不得追加任何写。
                check(vExtras.empty(), "U0 wrapper：空计划不产生 extras");
                return true;
            };
        check(store.ingestRecordsWithPlan(strProject, {makePackageRecord(jsFact)},
                                          "2026-11-17T00:00:00Z", vExtraPuts, plan, outcome,
                                          strPlanError),
              "U0 wrapper：显式空计划入口登记成功：" + strPlanError);
        check(bPlanCalled, "U0 wrapper：空计划仍被调用一次");
    }

    // 全键比对：事实/身份/实体/边/序号等项目前缀下的每个键都必须一致。
    const std::string strPrefix = "lineage/";
    const auto vLeft =
        metaLeft.scanGenericWithKeys(sp::engine::MetaState::cfMeta(), strPrefix);
    const auto vRight =
        metaRight.scanGenericWithKeys(sp::engine::MetaState::cfMeta(), strPrefix);
    check(vLeft.size() == vRight.size(),
          "U0 wrapper：两入口写入键数一致（" + std::to_string(vLeft.size()) + " vs " +
              std::to_string(vRight.size()) + "）");
    const size_t nCommon = std::min(vLeft.size(), vRight.size());
    bool bAllSame = true;
    for (size_t nIndex = 0; nIndex < nCommon; ++nIndex) {
        if (vLeft[nIndex].m_strKey != vRight[nIndex].m_strKey ||
            vLeft[nIndex].m_strValue != vRight[nIndex].m_strValue) {
            bAllSame = false;
            break;
        }
    }
    check(bAllSame, "U0 wrapper：逐键键与值完全相同（顺序也一致）");

    // 旧语义控制：vExtraPuts 先入 map，随后被本批序号覆盖，最终序号必须是真实值。
    uint64_t u64SeqLeft = 0;
    check(metaLeft.getGeneric(sp::engine::MetaState::cfMeta(), strSeqKey).has_value(),
          "U0 旧语义：序号键存在");
    const std::string strSeqValue =
        metaLeft.getGeneric(sp::engine::MetaState::cfMeta(), strSeqKey).value_or("");
    check(strSeqValue != "4242",
          "U0 旧语义：传入 extra 的序号值被本批真实序号覆盖（不是后者胜）");
    check(strSeqValue == "1", "U0 旧语义：覆盖值为真实登记序号 1");
    check(LineageStore(metaLeft).readRegistrationSeq(strProject, u64SeqLeft) && u64SeqLeft == 1,
          "U0 旧语义：读回序号为 1");
    // 两个库的序号值一致（证明两条 wrapper 同口径）。
    check(metaRight.getGeneric(sp::engine::MetaState::cfMeta(), strSeqKey).value_or("") ==
              strSeqValue,
          "U0 wrapper：两入口序号值一致");
    metaLeft.close();
    metaRight.close();
}

// U0：extras 跨 CF 与基础事实同批可见，且回调拿到**混合状态**的实际 outcome；
// m_vStatuses 与输入 vRecords 按索引一一对应（ordinal 对齐）。
void testIngestRecordsPlanCrossCfAtomic(const fs::path &pathRoot) {
    using namespace sp::engine::lineage;
    const std::string strProject = "33333333333333333333333333333333";
    const fs::path pathDb = pathRoot / "lineage-plan-crosscf";
    fs::remove_all(pathDb);

    // 三条事实：A 预登记（本轮 already_received）、B 与已登记同身份异内容（conflict）、
    // C 新身份（accepted）。用一个可复现改动的字段造出“同身份异内容”。
    Json jsA = makePackageFact();
    std::string strError;
    check(normalizeNativeFact(jsA, strError), "U0 跨 CF：事实 A 可规范化");
    Json jsB = jsA;
    jsB["native_id"] = "platform_package/0123456789abcdef0123456789abcdef/v2";
    jsB["subject"] = packageRef("0123456789abcdef0123456789abcdef", 2);
    jsB["native_ref"] =
        Json{{"kind", "PACKAGE_MANIFEST"}, {"package_id", "0123456789abcdef0123456789abcdef"},
             {"version", 2}, {"manifest_digest", sha('d')}, {"sha256", sha('e')}};
    check(normalizeNativeFact(jsB, strError), "U0 跨 CF：事实 B 可规范化");
    Json jsBConflict = jsB;
    jsBConflict["native_ref"]["sha256"] = sha('f');  // 同身份异内容 → conflict
    check(normalizeNativeFact(jsBConflict, strError), "U0 跨 CF：冲突版事实可规范化");
    Json jsC = jsA;
    jsC["native_id"] = "platform_package/0123456789abcdef0123456789abcdef/v3";
    jsC["subject"] = packageRef("0123456789abcdef0123456789abcdef", 3);
    jsC["native_ref"] =
        Json{{"kind", "PACKAGE_MANIFEST"}, {"package_id", "0123456789abcdef0123456789abcdef"},
             {"version", 3}, {"manifest_digest", sha('1')}, {"sha256", sha('2')}};
    check(normalizeNativeFact(jsC, strError), "U0 跨 CF：事实 C 可规范化");

    sp::Config config = makeEngineConfig(pathDb);
    MetaState meta(config, "lineage-plan-crosscf");
    meta.open();
    LineageStore store(meta);
    // 预登记 A 与 B（不同身份），为下一批造出 already_received 与 conflict。
    {
        IngestOutcome outcomeSeed;
        std::string strSeedError;
        check(store.ingestFacts(strProject, {jsA, jsB}, "2026-11-17T00:00:00Z", outcomeSeed,
                               strSeedError),
              "U0 跨 CF：预登记 A/B 成功：" + strSeedError);
    }

    const std::string strIdemKey = sp::engine::keyIdempotency("lineage", "u0-crosscf");
    IngestOutcome outcome;
    std::string strPlanError;
    bool bSawMixed = false;
    bool bOrdinalAligned = false;
    const LineageWritePlan plan = [&](const IngestOutcome &result,
                                      std::vector<MetaState::RawWrite> &vExtras,
                                      std::string &) {
        bSawMixed = result.m_nAccepted == 1 && result.m_nAlreadyReceived == 1 &&
                    result.m_nConflicts == 1;
        // ordinal 对齐实证：输入顺序为 [A(已收), B冲突, C新]，状态序列必须一一对应。
        bOrdinalAligned = result.m_vStatuses.size() == 3 &&
                          result.m_vStatuses[0] == "already_received" &&
                          result.m_vStatuses[1] == "conflict" &&
                          result.m_vStatuses[2] == "accepted";
        vExtras.push_back(MetaState::rawPut(MetaState::cfIdempotency(), strIdemKey,
                                            sp::dumpJson({{"fingerprint", "fp-u0"}})));
        return true;
    };
    check(store.ingestRecordsWithPlan(strProject, {makePackageRecord(jsA),
                                                   makePackageRecord(jsBConflict),
                                                   makePackageRecord(jsC)},
                                      "2026-11-17T00:00:01Z", {}, plan, outcome, strPlanError),
          "U0 跨 CF：混合批次提交成功：" + strPlanError);
    check(bSawMixed, "U0 跨 CF：回调拿到混合状态 outcome（accepted/already/conflict 各 1）");
    check(bOrdinalAligned, "U0 跨 CF：m_vStatuses 与输入索引一一对应（ordinal 对齐）");
    check(outcome.m_nAccepted == 1 && outcome.m_nAlreadyReceived == 1 &&
              outcome.m_nConflicts == 1,
          "U0 跨 CF：outcome 回填混合计数");
    check(meta.getGeneric(MetaState::cfIdempotency(), strIdemKey).has_value(),
          "U0 跨 CF：幂等记录已落 cfIdempotency");
    uint64_t u64Seq = 0;
    check(store.readRegistrationSeq(strProject, u64Seq) && u64Seq == 3,
          "U0 跨 CF：仅 accepted 的那条推进序号（2 → 3）");
    meta.close();
}

// U0：回调返回 false 时不得留下事实、序号或 extras 的任何持久写。
void testIngestRecordsPlanRejectWritesNothing(const fs::path &pathRoot) {
    using namespace sp::engine::lineage;
    const std::string strProject = "44444444444444444444444444444444";
    const fs::path pathDb = pathRoot / "lineage-plan-reject";
    fs::remove_all(pathDb);
    Json jsFact = makePackageFact();
    std::string strError;
    check(normalizeNativeFact(jsFact, strError), "U0 拒绝：事实可规范化");

    sp::Config config = makeEngineConfig(pathDb);
    MetaState meta(config, "lineage-plan-reject");
    meta.open();
    LineageStore store(meta);
    std::vector<ProjectedRecord> vRecords;
    ProjectedRecord record;
    record.m_strRecordType = jsFact.value("record_type", "");
    record.m_strRecordId = jsFact.value("native_id", "");
    record.m_strProducerComponent = "platform/" + record.m_strRecordType;
    record.m_strProducerVersion = kNativeProducerVersion;
    record.m_jsSource = jsFact.value("source", Json::object());
    record.m_jsSubject = jsFact["subject"];
    record.m_vLinks = jsFact["links"];
    record.m_vGaps = jsFact["gaps"];
    record.m_jsPayload = jsFact;
    vRecords.push_back(std::move(record));

    const std::string strIdemKey = sp::engine::keyIdempotency("lineage", "u0-reject");
    IngestOutcome outcome;
    std::string strPlanError;
    const LineageWritePlan plan = [&](const IngestOutcome &,
                                      std::vector<MetaState::RawWrite> &vExtras,
                                      std::string &strWhy) {
        vExtras.push_back(MetaState::rawPut(MetaState::cfIdempotency(), strIdemKey,
                                            sp::dumpJson({{"fingerprint", "fp"}})));
        strWhy = "计划拒绝（U0 用例）";
        return false;
    };
    const bool bCommitted =
        store.ingestRecordsWithPlan(strProject, vRecords, "2026-11-17T00:00:02Z", {}, plan,
                                   outcome, strPlanError);
    check(!bCommitted, "U0 拒绝：回调 false 使整批不提交");
    check(strPlanError == "计划拒绝（U0 用例）", "U0 拒绝：错误文案取自回调");
    check(!meta.getGeneric(MetaState::cfIdempotency(), strIdemKey).has_value(),
          "U0 拒绝：extras 未落盘");
    uint64_t u64Seq = 0;
    check(store.readRegistrationSeq(strProject, u64Seq) && u64Seq == 0,
          "U0 拒绝：登记序号未推进");
    const auto vFacts = meta.scanGenericWithKeys(MetaState::cfMeta(),
                                                 "lineage/fact/" + sp::engine::encodeSegment(strProject));
    check(vFacts.empty(), "U0 拒绝：事实键一个都没有");
    meta.close();
}

// U0：(CF,key) 冲突整批拒绝——extras 撞基础写集合、或 extras 内部重复。
void testIngestRecordsPlanRejectsKeyCollision(const fs::path &pathRoot) {
    using namespace sp::engine::lineage;
    const std::string strProject = "55555555555555555555555555555555";
    const fs::path pathDb = pathRoot / "lineage-plan-collision";
    fs::remove_all(pathDb);
    Json jsFact = makePackageFact();
    std::string strError;
    check(normalizeNativeFact(jsFact, strError), "U0 冲突：事实可规范化");

    sp::Config config = makeEngineConfig(pathDb);
    MetaState meta(config, "lineage-plan-collision");
    meta.open();
    LineageStore store(meta);
    std::vector<ProjectedRecord> vRecords;
    ProjectedRecord record;
    record.m_strRecordType = jsFact.value("record_type", "");
    record.m_strRecordId = jsFact.value("native_id", "");
    record.m_strProducerComponent = "platform/" + record.m_strRecordType;
    record.m_strProducerVersion = kNativeProducerVersion;
    record.m_jsSource = jsFact.value("source", Json::object());
    record.m_jsSubject = jsFact["subject"];
    record.m_vLinks = jsFact["links"];
    record.m_vGaps = jsFact["gaps"];
    record.m_jsPayload = jsFact;
    vRecords.push_back(std::move(record));

    // 场景一：extras 试图覆盖本批会写的序号键 → 必须拒绝，事实一并丢弃。
    {
        IngestOutcome outcome;
        std::string strPlanError;
        const LineageWritePlan plan = [&](const IngestOutcome &,
                                          std::vector<MetaState::RawWrite> &vExtras,
                                          std::string &) {
            vExtras.push_back(MetaState::rawPut(
                MetaState::cfMeta(), LineageStore::seqKey(strProject), std::to_string(uint64_t{99})));
            return true;
        };
        check(!store.ingestRecordsWithPlan(strProject, vRecords, "2026-11-17T00:00:03Z", {}, plan,
                                           outcome, strPlanError),
              "U0 冲突：覆盖序号键被拒绝");
        check(strPlanError.find("冲突") != std::string::npos,
              "U0 冲突：错误文案说明冲突");
        uint64_t u64Seq = 0;
        check(store.readRegistrationSeq(strProject, u64Seq) && u64Seq == 0,
              "U0 冲突：被拒后序号仍为 0");
        const auto vFacts = meta.scanGenericWithKeys(
            MetaState::cfMeta(), "lineage/fact/" + sp::engine::encodeSegment(strProject));
        check(vFacts.empty(), "U0 冲突：被拒后事实未落盘");
    }
    // 场景二：extras 内部重复同一键 → 拒绝，不做「后者胜」。
    {
        IngestOutcome outcome;
        std::string strPlanError;
        const std::string strIdemKey = sp::engine::keyIdempotency("lineage", "u0-dup");
        const LineageWritePlan plan = [&](const IngestOutcome &,
                                          std::vector<MetaState::RawWrite> &vExtras,
                                          std::string &) {
            vExtras.push_back(MetaState::rawPut(MetaState::cfIdempotency(), strIdemKey,
                                                sp::dumpJson({{"n", 1}})));
            vExtras.push_back(MetaState::rawPut(MetaState::cfIdempotency(), strIdemKey,
                                                sp::dumpJson({{"n", 2}})));
            return true;
        };
        check(!store.ingestRecordsWithPlan(strProject, vRecords, "2026-11-17T00:00:04Z", {}, plan,
                                           outcome, strPlanError),
              "U0 冲突：extras 内部重复键被拒绝");
        check(!meta.getGeneric(MetaState::cfIdempotency(), strIdemKey).has_value(),
              "U0 冲突：重复键未被写入");
    }
    meta.close();
}

// U0：delete 与 put 统一走 (cf,key) 判据——撞本批事实/序号整批拒；
// extras 内部 put→delete / delete→put / delete→delete 同键也拒。
// 唯一合法形态：删除本批未写、已存在的独立键（终结时释放 pin 即此形）。
void testIngestRecordsPlanDeleteRules(const fs::path &pathRoot) {
    using namespace sp::engine::lineage;
    const std::string strProject = "77777777777777777777777777777777";
    const fs::path pathDb = pathRoot / "lineage-plan-delete";
    fs::remove_all(pathDb);
    Json jsFact = makePackageFact();
    std::string strError;
    check(normalizeNativeFact(jsFact, strError), "U0 delete：事实可规范化");
    const std::vector<ProjectedRecord> vRecords = {makePackageRecord(jsFact)};

    sp::Config config = makeEngineConfig(pathDb);
    MetaState meta(config, "lineage-plan-delete");
    meta.open();
    LineageStore store(meta);
    const std::string strSeqKey = LineageStore::seqKey(strProject);

    // 场景一：删除本批会写的序号键 → 整批拒绝，事实也不落盘。
    {
        IngestOutcome outcome;
        std::string strPlanError;
        const LineageWritePlan plan = [&](const IngestOutcome &,
                                          std::vector<MetaState::RawWrite> &vExtras,
                                          std::string &) {
            vExtras.push_back(MetaState::rawDelete(MetaState::cfMeta(), strSeqKey));
            return true;
        };
        check(!store.ingestRecordsWithPlan(strProject, vRecords, "2026-11-17T00:00:07Z", {}, plan,
                                           outcome, strPlanError),
              "U0 delete：删除本批序号键被拒绝");
        check(strPlanError.find("删除") != std::string::npos,
              "U0 delete：错误文案说明删除冲突");
        const auto vFacts = meta.scanGenericWithKeys(
            MetaState::cfMeta(), "lineage/fact/" + sp::engine::encodeSegment(strProject));
        check(vFacts.empty(), "U0 delete：被拒后事实未落盘");
    }
    // 场景二：extras 内部 put→delete 同键 → 拒绝。
    {
        IngestOutcome outcome;
        std::string strPlanError;
        const std::string strKey = sp::engine::keyIdempotency("lineage", "u0-put-del");
        const LineageWritePlan plan = [&](const IngestOutcome &,
                                          std::vector<MetaState::RawWrite> &vExtras,
                                          std::string &) {
            vExtras.push_back(MetaState::rawPut(MetaState::cfIdempotency(), strKey, "{}"));
            vExtras.push_back(MetaState::rawDelete(MetaState::cfIdempotency(), strKey));
            return true;
        };
        check(!store.ingestRecordsWithPlan(strProject, vRecords, "2026-11-17T00:00:08Z", {}, plan,
                                           outcome, strPlanError),
              "U0 delete：extras put→delete 同键被拒绝");
        check(!meta.getGeneric(MetaState::cfIdempotency(), strKey).has_value(),
              "U0 delete：put→delete 被拒后该键不存在");
    }
    // 场景三：extras 内部 delete→put 同键 → 拒绝。
    {
        IngestOutcome outcome;
        std::string strPlanError;
        const std::string strKey = sp::engine::keyIdempotency("lineage", "u0-del-put");
        const LineageWritePlan plan = [&](const IngestOutcome &,
                                          std::vector<MetaState::RawWrite> &vExtras,
                                          std::string &) {
            vExtras.push_back(MetaState::rawDelete(MetaState::cfIdempotency(), strKey));
            vExtras.push_back(MetaState::rawPut(MetaState::cfIdempotency(), strKey, "{}"));
            return true;
        };
        check(!store.ingestRecordsWithPlan(strProject, vRecords, "2026-11-17T00:00:09Z", {}, plan,
                                           outcome, strPlanError),
              "U0 delete：extras delete→put 同键被拒绝");
        check(!meta.getGeneric(MetaState::cfIdempotency(), strKey).has_value(),
              "U0 delete：delete→put 被拒后该键不存在");
    }
    // 场景四：extras 内部 delete→delete 同键 → 拒绝。
    {
        IngestOutcome outcome;
        std::string strPlanError;
        const std::string strKey = sp::engine::keyIdempotency("lineage", "u0-del-del");
        const LineageWritePlan plan = [&](const IngestOutcome &,
                                          std::vector<MetaState::RawWrite> &vExtras,
                                          std::string &) {
            vExtras.push_back(MetaState::rawDelete(MetaState::cfIdempotency(), strKey));
            vExtras.push_back(MetaState::rawDelete(MetaState::cfIdempotency(), strKey));
            return true;
        };
        check(!store.ingestRecordsWithPlan(strProject, vRecords, "2026-11-17T00:00:10Z", {}, plan,
                                           outcome, strPlanError),
              "U0 delete：extras delete→delete 同键被拒绝");
    }
    // 场景五（合法 control）：删除本批未写、已存在的独立 pin 键 → 允许，且与本批事实同批生效。
    {
        const std::string strPinKey =
            "lineage/pin/" + sp::engine::encodeSegment(strProject) + "/src/import-deadbeef";
        check(meta.putGeneric(MetaState::cfMeta(), strPinKey, "{}"), "U0 delete：预置 pin 键");
        IngestOutcome outcome;
        std::string strPlanError;
        bool bPlanCalled = false;
        const LineageWritePlan plan = [&](const IngestOutcome &,
                                          std::vector<MetaState::RawWrite> &vExtras,
                                          std::string &) {
            bPlanCalled = true;
            vExtras.push_back(MetaState::rawDelete(MetaState::cfMeta(), strPinKey));
            return true;
        };
        check(store.ingestRecordsWithPlan(strProject, vRecords, "2026-11-17T00:00:11Z", {}, plan,
                                          outcome, strPlanError),
              "U0 delete：删除独立 pin 键被允许：" + strPlanError);
        check(bPlanCalled && outcome.m_nAccepted == 1, "U0 delete：pin 释放与本批事实同批成功");
        check(!meta.getGeneric(MetaState::cfMeta(), strPinKey).has_value(),
              "U0 delete：pin 键已释放");
        uint64_t u64Seq = 0;
        check(store.readRegistrationSeq(strProject, u64Seq) && u64Seq == 1,
              "U0 delete：合法批次推进序号到 1");
    }
    meta.close();
}

// U0：把某个前缀下的全部键值抓成有序快照，用于“失败前后逐键逐值一致”的断言。
std::vector<std::pair<std::string, std::string>> snapshotPrefix(sp::engine::MetaState &meta,
                                                               const std::string &strPrefix) {
    std::vector<std::pair<std::string, std::string>> vOut;
    for (const auto &entry : meta.scanGenericWithKeys(sp::engine::MetaState::cfMeta(), strPrefix)) {
        vOut.emplace_back(entry.m_strKey, entry.m_strValue);
    }
    return vOut;
}

// 逐键逐值（含键集合与顺序）比较两个快照。
bool sameSnapshot(const std::vector<std::pair<std::string, std::string>> &vLeft,
                  const std::vector<std::pair<std::string, std::string>> &vRight) {
    if (vLeft.size() != vRight.size()) {
        return false;
    }
    for (size_t nIndex = 0; nIndex < vLeft.size(); ++nIndex) {
        if (vLeft[nIndex].first != vRight[nIndex].first ||
            vLeft[nIndex].second != vRight[nIndex].second) {
            return false;
        }
    }
    return true;
}

// U0-A/B/C：模拟 DB 写入前拒绝（预写 failpoint）时的跨 CF 零写回归。
//
// 只断言接口承诺的部分：返回 false 与持久 KV 未变。**不**断言 outcome 的任何字段——
// 失败路径上 outcome 内容未定义（见 lineage_store.h 的失败语义注释）。
// 测试根沿用 SP_ENGINE_UNIT_ROOT 下的唯一子目录，不触碰其他测试根。
void testIngestRecordsPlanStorageFailureAtomic(const fs::path &pathRoot) {
    using namespace sp::engine;
    using namespace sp::engine::lineage;
    const std::string strProject = "88888888888888888888888888888888";
    const fs::path pathDb = pathRoot / "lineage-plan-storage-failure";
    fs::remove_all(pathDb);

    Json jsF1 = makePackageFact();
    std::string strError;
    check(normalizeNativeFact(jsF1, strError), "U0 写失败：事实 F1 可规范化");
    Json jsF2 = jsF1;
    jsF2["native_id"] = "platform_package/0123456789abcdef0123456789abcdef/v2";
    jsF2["subject"] = packageRef("0123456789abcdef0123456789abcdef", 2);
    jsF2["native_ref"] =
        Json{{"kind", "PACKAGE_MANIFEST"}, {"package_id", "0123456789abcdef0123456789abcdef"},
             {"version", 2}, {"manifest_digest", sha('d')}, {"sha256", sha('e')}};
    check(normalizeNativeFact(jsF2, strError), "U0 写失败：事实 F2 可规范化");

    const std::string strKeyK1 = sp::engine::keyIdempotency("lineage", "u0-atomic-k1");
    const std::string strKeyK2 = sp::engine::keyIdempotency("lineage", "u0-atomic-k2");
    const std::string strLineagePrefix = "lineage/";

    sp::Config config = makeEngineConfig(pathDb);
    MetaState meta(config, "lineage-plan-storage-failure");
    meta.open();
    LineageStore store(meta);

    // ---- 用例 A：空库首次批次注入失败 → 零写 ----
    {
        check(snapshotPrefix(meta, strLineagePrefix).empty(), "U0-A：起点 lineage 前缀为空");
        meta.failNextBatchForTest();
        const LineageWritePlan plan = [&](const IngestOutcome &,
                                          std::vector<MetaState::RawWrite> &vExtras,
                                          std::string &) {
            vExtras.push_back(MetaState::rawPut(MetaState::cfIdempotency(), strKeyK1,
                                                sp::dumpJson({{"fingerprint", "k1"}})));
            return true;
        };
        IngestOutcome outcome;
        std::string strPlanError;
        check(!store.ingestRecordsWithPlan(strProject, {makePackageRecord(jsF1)},
                                           "2026-11-17T01:00:00Z", {}, plan, outcome,
                                           strPlanError),
              "U0-A：预写 failpoint 拒绝返回 false");
        check(snapshotPrefix(meta, strLineagePrefix).empty(), "U0-A：lineage 前缀仍为空");
        check(!meta.getGeneric(MetaState::cfIdempotency(), strKeyK1).has_value(),
              "U0-A：幂等键 K1 未写入");
        uint64_t u64SeqA = 0;
        check(store.readRegistrationSeq(strProject, u64SeqA) && u64SeqA == 0,
              "U0-A：登记序号仍为 0");
    }

    // ---- 用例 B：已有旧值，第二批注入失败 → 全量快照与失败前逐键逐值相同 ----
    {
        IngestOutcome outcomeSeed;
        std::string strSeedError;
        const LineageWritePlan planSeed = [&](const IngestOutcome &,
                                              std::vector<MetaState::RawWrite> &vExtras,
                                              std::string &) {
            vExtras.push_back(MetaState::rawPut(MetaState::cfIdempotency(), strKeyK1,
                                                sp::dumpJson({{"fingerprint", "k1"}})));
            return true;
        };
        check(store.ingestRecordsWithPlan(strProject, {makePackageRecord(jsF1)},
                                          "2026-11-17T01:00:01Z", {}, planSeed, outcomeSeed,
                                          strSeedError),
              "U0-B：第一批成功：" + strSeedError);
        uint64_t u64SeqB0 = 0;
        check(store.readRegistrationSeq(strProject, u64SeqB0) && u64SeqB0 == 1,
              "U0-B：第一批后序号为 1");
        const auto vBefore = snapshotPrefix(meta, strLineagePrefix);
        check(!vBefore.empty(), "U0-B：失败前已存在旧值（非空快照）");

        meta.failNextBatchForTest();
        const LineageWritePlan planFail = [&](const IngestOutcome &,
                                              std::vector<MetaState::RawWrite> &vExtras,
                                              std::string &) {
            vExtras.push_back(MetaState::rawPut(MetaState::cfIdempotency(), strKeyK2,
                                                sp::dumpJson({{"fingerprint", "k2"}})));
            return true;
        };
        IngestOutcome outcome;
        std::string strPlanError;
        check(!store.ingestRecordsWithPlan(strProject, {makePackageRecord(jsF2)},
                                           "2026-11-17T01:00:02Z", {}, planFail, outcome,
                                           strPlanError),
              "U0-B：第二批预写 failpoint 拒绝返回 false");
        const auto vAfter = snapshotPrefix(meta, strLineagePrefix);
        check(sameSnapshot(vBefore, vAfter),
              "U0-B：失败前后 lineage 全量键值与顺序完全相同");
        check(!meta.getGeneric(MetaState::cfIdempotency(), strKeyK2).has_value(),
              "U0-B：第二批幂等键 K2 未写入");
        const auto vK1 = meta.getGeneric(MetaState::cfIdempotency(), strKeyK1);
        check(vK1.has_value() && vK1->find("k1") != std::string::npos,
              "U0-B：旧幂等键 K1 的值未被改动");
        uint64_t u64SeqB1 = 0;
        check(store.readRegistrationSeq(strProject, u64SeqB1) && u64SeqB1 == 1,
              "U0-B：失败后序号仍为 1");
    }

    // ---- 用例 C：失败后不再注入，重提第二批 → 成功且旧值不受影响 ----
    {
        IngestOutcome outcome;
        std::string strPlanError;
        const LineageWritePlan planOk = [&](const IngestOutcome &,
                                            std::vector<MetaState::RawWrite> &vExtras,
                                            std::string &) {
            vExtras.push_back(MetaState::rawPut(MetaState::cfIdempotency(), strKeyK2,
                                                sp::dumpJson({{"fingerprint", "k2"}})));
            return true;
        };
        check(store.ingestRecordsWithPlan(strProject, {makePackageRecord(jsF2)},
                                          "2026-11-17T01:00:03Z", {}, planOk, outcome,
                                          strPlanError),
              "U0-C：重提第二批成功：" + strPlanError);
        check(outcome.m_nAccepted == 1, "U0-C：成功后 outcome 描述本批实际结果（accepted=1）");
        check(meta.getGeneric(MetaState::cfIdempotency(), strKeyK2).has_value(),
              "U0-C：K2 已写入");
        const auto vK1 = meta.getGeneric(MetaState::cfIdempotency(), strKeyK1);
        check(vK1.has_value() && vK1->find("k1") != std::string::npos,
              "U0-C：K1 不受第二批影响");
        uint64_t u64SeqC = 0;
        check(store.readRegistrationSeq(strProject, u64SeqC) && u64SeqC == 2,
              "U0-C：序号推进到 2");
    }
    meta.close();
}

// ---------------------------------------------------------------------------
// consistent 语义（cv26 边界）：批内暂存可见、两种父子顺序、确定性身份裁决。
// legacy 默认行为仍由上列既有用例与本节末尾的 legacy 对照组锁定。
// ---------------------------------------------------------------------------
void testLineageConsistentBatchStaging(const fs::path &pathRoot) {
    using namespace sp::engine;
    using namespace sp::engine::lineage;
    using sp::dumpJson;
    using sp::parseJsonStrict;
    const std::string strProject = "99999999999999999999999999999991";
    const std::string strReceivedAt = "2026-11-30T00:00:00Z";
    const Json jsSubject = {{"kind", "run"}, {"id", "run-consistent"}};

    // A. 子记录在前、父记录在同批次之后：两者都 accepted，状态按输入顺序。
    {
        const fs::path pathDb = pathRoot / "lineage-consistent-child-first";
        fs::remove_all(pathDb);
        sp::Config config = makeEngineConfig(pathDb);
        MetaState meta(config, "lineage-consistent-child-first");
        meta.open();
        LineageStore store(meta);
        ProjectedRecord parent = makeNormalRecord("trainer/service", "svc-1",
                                                  "run-c/child-first-parent", jsSubject, Json());
        ProjectedRecord child = makeCorrectionRecord("trainer/service", "svc-1",
                                                     "run-c/child-first",
                                                     "run-c/child-first-parent", jsSubject);
        IngestOutcome outcome;
        std::string strIngestError;
        check(store.ingestRecords(strProject, {child, parent}, strReceivedAt, {}, outcome,
                                  strIngestError, IngestSemantics::kConsistent),
              "consistent：子先父后同批登记成功：" + strIngestError);
        check(outcome.m_vStatuses.size() == 2 && outcome.m_vStatuses[0] == "accepted" &&
                  outcome.m_vStatuses[1] == "accepted",
              "consistent：子先父后按输入顺序双 accepted");
        check(outcome.m_nAccepted == 2 && outcome.m_u64RegistrationSeq == 2,
              "consistent：子先父后两条事实均推进序号");
        const auto optChildIdentity =
            store.readIdentity(strProject, "trainer/service", "run-c/child-first");
        const auto optParentIdentity =
            store.readIdentity(strProject, "trainer/service", "run-c/child-first-parent");
        check(optChildIdentity.has_value() && optParentIdentity.has_value(),
              "consistent：子与父身份都已落盘");
        if (optChildIdentity.has_value() && optParentIdentity.has_value()) {
            const auto optChildFact = store.readFact(
                strProject, "run-c/child-first",
                optChildIdentity->value("record_sha256", ""));
            const auto optParentFact = store.readFact(
                strProject, "run-c/child-first-parent",
                optParentIdentity->value("record_sha256", ""));
            check(optParentFact.has_value() && optChildFact.has_value() &&
                      optParentFact->value("first_seq", uint64_t{0}) == 1 &&
                      optChildFact->value("first_seq", uint64_t{0}) == 2,
                  "consistent：父先实际接受（父 first_seq=1、子 first_seq=2）");
        }
        check(!store.hasPendingReview(strProject), "consistent：同批父子不留下待复核项");
        meta.close();
    }

    // B. 父记录在前、子记录在后：同样双 accepted。
    {
        const fs::path pathDb = pathRoot / "lineage-consistent-parent-first";
        fs::remove_all(pathDb);
        sp::Config config = makeEngineConfig(pathDb);
        MetaState meta(config, "lineage-consistent-parent-first");
        meta.open();
        LineageStore store(meta);
        ProjectedRecord parent = makeNormalRecord("trainer/service", "svc-1",
                                                  "run-c/parent-first-parent", jsSubject, Json());
        ProjectedRecord child = makeCorrectionRecord("trainer/service", "svc-1",
                                                     "run-c/parent-first",
                                                     "run-c/parent-first-parent", jsSubject);
        IngestOutcome outcome;
        std::string strIngestError;
        check(store.ingestRecords(strProject, {parent, child}, strReceivedAt, {}, outcome,
                                  strIngestError, IngestSemantics::kConsistent),
              "consistent：父先子后同批登记成功：" + strIngestError);
        check(outcome.m_vStatuses.size() == 2 && outcome.m_vStatuses[0] == "accepted" &&
                  outcome.m_vStatuses[1] == "accepted",
              "consistent：父先子后按输入顺序双 accepted");
        check(outcome.m_nAccepted == 2 && outcome.m_u64RegistrationSeq == 2,
              "consistent：父先子后两条事实均推进序号");
        check(!store.hasPendingReview(strProject), "consistent：父先子后不留下待复核项");
        meta.close();
    }

    // C. 同批同身份异摘要：首个 accepted，后者 conflict，不覆盖身份映射。
    {
        const fs::path pathDb = pathRoot / "lineage-consistent-identity-conflict";
        fs::remove_all(pathDb);
        sp::Config config = makeEngineConfig(pathDb);
        MetaState meta(config, "lineage-consistent-identity-conflict");
        meta.open();
        LineageStore store(meta);
        ProjectedRecord first =
            makeNormalRecord("trainer/service", "svc-1", "run-c/same-identity", jsSubject,
                             Json{{"schema_version", 1}, {"v", 1}});
        ProjectedRecord second =
            makeNormalRecord("trainer/service", "svc-1", "run-c/same-identity", jsSubject,
                             Json{{"schema_version", 1}, {"v", 2}});
        IngestOutcome outcome;
        std::string strIngestError;
        check(store.ingestRecords(strProject, {first, second}, strReceivedAt, {}, outcome,
                                  strIngestError, IngestSemantics::kConsistent),
              "consistent：同身份异摘要批次提交成功：" + strIngestError);
        check(outcome.m_vStatuses.size() == 2 && outcome.m_vStatuses[0] == "accepted" &&
                  outcome.m_vStatuses[1] == "conflict",
              "consistent：同身份异摘要首个 accepted、后者 conflict");
        check(outcome.m_nAccepted == 1 && outcome.m_nConflicts == 1 &&
                  outcome.m_u64RegistrationSeq == 1,
              "consistent：同身份异摘要只推进一次序号");
        const auto optIdentity =
            store.readIdentity(strProject, "trainer/service", "run-c/same-identity");
        check(optIdentity.has_value(), "consistent：同身份异摘要身份存在");
        if (optIdentity.has_value()) {
            const std::string strSha = optIdentity->value("record_sha256", "");
            const auto optFact = store.readFact(strProject, "run-c/same-identity", strSha);
            check(optFact.has_value() && optFact->value("payload", Json::object()).value("v", 0) == 1,
                  "consistent：身份保留首个摘要对应的事实");
        }
        std::vector<Json> vConflicts;
        check(store.listConflicts(strProject, vConflicts) && !vConflicts.empty(),
              "consistent：同身份异摘要写入矛盾组");
        meta.close();
    }

    // D. 同批跨 producer 父引用：子 invalid（不是 pending），父照常接收。
    {
        const fs::path pathDb = pathRoot / "lineage-consistent-cross-producer";
        fs::remove_all(pathDb);
        sp::Config config = makeEngineConfig(pathDb);
        MetaState meta(config, "lineage-consistent-cross-producer");
        meta.open();
        LineageStore store(meta);
        ProjectedRecord parent =
            makeNormalRecord("other/service", "svc-9", "run-c/cross-parent", jsSubject, Json());
        ProjectedRecord child = makeCorrectionRecord("trainer/service", "svc-1",
                                                     "run-c/cross-child",
                                                     "run-c/cross-parent", jsSubject);
        IngestOutcome outcome;
        std::string strIngestError;
        check(store.ingestRecords(strProject, {child, parent}, strReceivedAt, {}, outcome,
                                  strIngestError, IngestSemantics::kConsistent),
              "consistent：同批跨 producer 批次提交成功：" + strIngestError);
        check(outcome.m_vStatuses.size() == 2 && outcome.m_vStatuses[0] == "invalid" &&
                  outcome.m_vStatuses[1] == "accepted",
              "consistent：同批跨 producer 子 invalid、父 accepted");
        check(outcome.m_nPendingReference == 0, "consistent：同批跨 producer 不落为 pending");
        check(!store.hasPendingReview(strProject), "consistent：跨 producer 不入待复核队列");
        meta.close();
    }

    // E. 同 producer 候选未就绪时，不能被其它 producer 同名记录误判为 cross-producer。
    {
        const fs::path pathDb = pathRoot / "lineage-consistent-cross-producer-mixed";
        fs::remove_all(pathDb);
        sp::Config config = makeEngineConfig(pathDb);
        MetaState meta(config, "lineage-consistent-cross-producer-mixed");
        meta.open();
        LineageStore store(meta);
        ProjectedRecord child = makeCorrectionRecord("trainer/service", "svc-1",
                                                     "run-c/mixed-child",
                                                     "run-c/mixed-parent", jsSubject);
        ProjectedRecord other =
            makeNormalRecord("other/service", "svc-9", "run-c/mixed-parent", jsSubject, Json());
        ProjectedRecord same =
            makeNormalRecord("trainer/service", "svc-1", "run-c/mixed-parent", jsSubject, Json());
        IngestOutcome outcome;
        std::string strIngestError;
        check(store.ingestRecords(strProject, {child, other, same}, strReceivedAt, {}, outcome,
                                  strIngestError, IngestSemantics::kConsistent),
              "consistent：同 producer 候选 + 其它 producer 同名批次成功：" + strIngestError);
        check(outcome.m_vStatuses.size() == 3 && outcome.m_vStatuses[0] == "accepted" &&
                  outcome.m_vStatuses[1] == "accepted" &&
                  outcome.m_vStatuses[2] == "accepted",
              "consistent：同 producer 候选存在时子不被其它 producer 误判 invalid");
        check(outcome.m_nPendingReference == 0 && outcome.m_nAccepted == 3,
              "consistent：混合 producer 用例全部实际接受");
        check(store.readIdentity(strProject, "trainer/service", "run-c/mixed-child").has_value(),
              "consistent：混合 producer 子身份已落盘");
        meta.close();
    }

    // F. first-ready 规则：等待父的候选用先就绪者作为 winner，且实际落盘与 winner 一致。
    {
        const fs::path pathDb = pathRoot / "lineage-consistent-first-ready";
        fs::remove_all(pathDb);
        sp::Config config = makeEngineConfig(pathDb);
        MetaState meta(config, "lineage-consistent-first-ready");
        meta.open();
        LineageStore store(meta);
        const Json jsAltSubject = {{"kind", "run"}, {"id", "run-first-ready-alt"}};
        ProjectedRecord waiting = makeCorrectionRecord(
            "trainer/service", "svc-1", "run-c/first-ready-a", "run-c/first-ready-parent",
            jsSubject);
        ProjectedRecord ready = makeNormalRecord(
            "trainer/service", "svc-1", "run-c/first-ready-a", jsAltSubject,
            Json{{"schema_version", 1}, {"v", 2}});
        ProjectedRecord parent = makeNormalRecord("trainer/service", "svc-1",
                                                  "run-c/first-ready-parent", jsSubject, Json());
        ProjectedRecord dependent = makeCorrectionRecord(
            "trainer/service", "svc-1", "run-c/first-ready-child", "run-c/first-ready-a",
            jsAltSubject);
        // 输入序：waiting(0) 需要父；ready(1) 无依赖；parent(2)；dependent(3) 依赖 winner。
        IngestOutcome outcome;
        std::string strIngestError;
        check(store.ingestRecords(strProject, {waiting, ready, parent, dependent}, strReceivedAt,
                                  {}, outcome, strIngestError, IngestSemantics::kConsistent),
              "consistent：first-ready 批次提交成功：" + strIngestError);
        check(outcome.m_vStatuses.size() == 4 && outcome.m_vStatuses[0] == "conflict" &&
                  outcome.m_vStatuses[1] == "accepted" &&
                  outcome.m_vStatuses[2] == "accepted" &&
                  outcome.m_vStatuses[3] == "accepted",
              "consistent：first-ready 先就绪者 accepted、等待候选 conflict");
        check(outcome.m_nAccepted == 3 && outcome.m_nConflicts == 1 &&
                  outcome.m_u64RegistrationSeq == 3,
              "consistent：first-ready 只接受 3 条事实");
        const auto optIdentity =
            store.readIdentity(strProject, "trainer/service", "run-c/first-ready-a");
        check(optIdentity.has_value(), "consistent：first-ready 身份存在");
        if (optIdentity.has_value()) {
            const auto optFact = store.readFact(strProject, "run-c/first-ready-a",
                                                optIdentity->value("record_sha256", ""));
            check(optFact.has_value() &&
                      optFact->value("payload", Json::object()).value("v", 0) == 2,
                  "consistent：实际落盘事实来自先就绪的 winner（v=2），不是等待候选");
        }
        check(store.readIdentity(strProject, "trainer/service", "run-c/first-ready-child")
                  .has_value(),
              "consistent：依赖 winner 的更正已解锁接受");
        meta.close();
    }

    // G. 同批纯更正环：两条都 invalid，不永久 pending。
    {
        const fs::path pathDb = pathRoot / "lineage-consistent-cycle";
        fs::remove_all(pathDb);
        sp::Config config = makeEngineConfig(pathDb);
        MetaState meta(config, "lineage-consistent-cycle");
        meta.open();
        LineageStore store(meta);
        ProjectedRecord first = makeCorrectionRecord("trainer/service", "svc-1", "run-c/cycle-a",
                                                     "run-c/cycle-b", jsSubject);
        ProjectedRecord second = makeCorrectionRecord("trainer/service", "svc-1", "run-c/cycle-b",
                                                      "run-c/cycle-a", jsSubject);
        IngestOutcome outcome;
        std::string strIngestError;
        check(store.ingestRecords(strProject, {first, second}, strReceivedAt, {}, outcome,
                                  strIngestError, IngestSemantics::kConsistent),
              "consistent：同批纯更正环提交完成：" + strIngestError);
        check(outcome.m_vStatuses.size() == 2 && outcome.m_vStatuses[0] == "invalid" &&
                  outcome.m_vStatuses[1] == "invalid",
              "consistent：同批纯更正环两条都 invalid");
        check(outcome.m_nAccepted == 0 && outcome.m_nPendingReference == 0 &&
                  outcome.m_u64RegistrationSeq == 0,
              "consistent：纯更正环不推进序号、不产生 pending");
        check(!store.hasPendingReview(strProject), "consistent：纯更正环不入待复核队列");
        meta.close();
    }

    // H. ingestFacts 也透传 kConsistent：同身份异摘要首个 accepted、后者 conflict。
    {
        const fs::path pathDb = pathRoot / "lineage-consistent-ingest-facts";
        fs::remove_all(pathDb);
        sp::Config config = makeEngineConfig(pathDb);
        MetaState meta(config, "lineage-consistent-ingest-facts");
        meta.open();
        LineageStore store(meta);
        Json jsFirst = makePackageFact();
        std::string strFactError;
        check(normalizeNativeFact(jsFirst, strFactError),
              "consistent ingestFacts：首个事实可规范化");
        Json jsSecond = jsFirst;
        jsSecond["native_ref"]["sha256"] = sha('f');
        check(normalizeNativeFact(jsSecond, strFactError),
              "consistent ingestFacts：同身份异摘要事实可规范化");
        IngestOutcome outcome;
        check(store.ingestFacts(strProject, {jsFirst, jsSecond}, strReceivedAt, outcome,
                                strFactError, IngestSemantics::kConsistent),
              "consistent ingestFacts：批次提交成功：" + strFactError);
        check(outcome.m_vStatuses.size() == 2 && outcome.m_vStatuses[0] == "accepted" &&
                  outcome.m_vStatuses[1] == "conflict" &&
                  outcome.m_u64RegistrationSeq == 1,
              "consistent ingestFacts：同身份异摘要首个 accepted、后者 conflict");
        meta.close();
    }

    // I. legacy 对照：默认语义仍保留旧行为（同批子先父后 → 子 pending，且不排入复核）。
    {
        const fs::path pathDb = pathRoot / "lineage-legacy-child-first";
        fs::remove_all(pathDb);
        sp::Config config = makeEngineConfig(pathDb);
        MetaState meta(config, "lineage-legacy-child-first");
        meta.open();
        LineageStore store(meta);
        ProjectedRecord parent = makeNormalRecord("trainer/service", "svc-1",
                                                  "run-c/legacy-parent", jsSubject, Json());
        ProjectedRecord child = makeCorrectionRecord("trainer/service", "svc-1",
                                                     "run-c/legacy-child", "run-c/legacy-parent",
                                                     jsSubject);
        IngestOutcome outcome;
        std::string strIngestError;
        check(store.ingestRecords(strProject, {child, parent}, strReceivedAt, {}, outcome,
                                  strIngestError),
              "legacy 对照：默认入口登记成功：" + strIngestError);
        check(outcome.m_vStatuses.size() == 2 &&
                  outcome.m_vStatuses[0] == "pending_reference" &&
                  outcome.m_vStatuses[1] == "accepted",
              "legacy 对照：子先父后仍按旧行为 pending");
        check(outcome.m_nPendingReference == 1 && outcome.m_u64RegistrationSeq == 1,
              "legacy 对照：pending 不推进序号、父记录推进到 1");
        check(!store.readIdentity(strProject, "trainer/service", "run-c/legacy-child").has_value(),
              "legacy 对照：pending 子未写入身份");
        check(!store.hasPendingReview(strProject),
              "legacy 对照：同批暂存不可见，队列未建立（旧行为未改变）");
        meta.close();
    }

    // J. legacy 已存在 PARALLEL_CORRECTION 时，P′ 只追加当前摘要并 revision +1；
    //    旧父摘要只在新建组时插入（HEAD:514–535 语义）。
    {
        const fs::path pathDb = pathRoot / "lineage-legacy-conflict-revision";
        fs::remove_all(pathDb);
        sp::Config config = makeEngineConfig(pathDb);
        MetaState meta(config, "lineage-legacy-conflict-revision");
        meta.open();
        LineageStore store(meta);
        const std::string strProjectJ = "99999999999999999999999999999999";
        const Json jsSubjectJ = {{"kind", "run"}, {"id", "run-rev"}};
        ProjectedRecord parent =
            makeNormalRecord("trainer/service", "svc-1", "rev/p", jsSubjectJ,
                             Json{{"schema_version", 1}, {"v", 1}});
        ProjectedRecord child1 =
            makeCorrectionRecord("trainer/service", "svc-1", "rev/c1", "rev/p", jsSubjectJ);
        ProjectedRecord child2 =
            makeCorrectionRecord("trainer/service", "svc-1", "rev/c2", "rev/p", jsSubjectJ);
        ProjectedRecord other =
            makeNormalRecord("trainer/service", "svc-1", "rev/p", jsSubjectJ,
                             Json{{"schema_version", 1}, {"v", 2}});
        IngestOutcome outcome;
        std::string strIngestError;
        check(store.ingestRecords(strProjectJ, {parent}, "t0", {}, outcome, strIngestError),
              "冲突 revision：P 登记成功：" + strIngestError);
        const std::string strParentSha =
            store.readIdentity(strProjectJ, "trainer/service", "rev/p")
                .value_or(Json::object())
                .value("record_sha256", std::string());
        check(!strParentSha.empty(), "冲突 revision：P 身份摘要存在");
        check(store.ingestRecords(strProjectJ, {child1}, "t1", {}, outcome, strIngestError),
              "冲突 revision：兄弟 1 登记成功：" + strIngestError);
        check(store.ingestRecords(strProjectJ, {child2}, "t2", {}, outcome, strIngestError),
              "冲突 revision：兄弟 2 登记成功：" + strIngestError);
        const auto fnParallel = [](const std::vector<Json> &vConflicts) -> const Json * {
            for (const Json &jsConflict : vConflicts) {
                if (jsConflict.value("reason_code", std::string()) == "PARALLEL_CORRECTION") {
                    return &jsConflict;
                }
            }
            return nullptr;
        };
        std::vector<Json> vBefore;
        check(store.listConflicts(strProjectJ, vBefore), "冲突 revision：读取初始冲突组");
        const Json *pBefore = fnParallel(vBefore);
        check(pBefore != nullptr && pBefore->value("revision", uint64_t{0}) == 3 &&
                  pBefore->value("variants", Json::array()).size() == 2,
              "冲突 revision：两个兄弟形成 revision=3 / 2 variants");
        check(store.ingestRecords(strProjectJ, {other}, "t3", {}, outcome, strIngestError) &&
                  outcome.m_nConflicts == 1,
              "冲突 revision：P′ 按旧语义 conflict");
        std::vector<Json> vAfter;
        check(store.listConflicts(strProjectJ, vAfter), "冲突 revision：读取更新后冲突组");
        const Json *pAfter = fnParallel(vAfter);
        check(pAfter != nullptr, "冲突 revision：PARALLEL_CORRECTION 组仍存在");
        if (pAfter != nullptr) {
            const Json vVariants = pAfter->value("variants", Json::array());
            check(pAfter->value("revision", uint64_t{0}) == 4,
                  "冲突 revision：P′ 只在既有组上 +1（不是 +2）");
            check(vVariants.size() == 3 &&
                      vVariants[0].value("record_id", std::string()) == "rev/c1" &&
                      vVariants[1].value("record_id", std::string()) == "rev/c2" &&
                      vVariants[2].value("record_id", std::string()) == "rev/p",
                  "冲突 revision：旧变体顺序/内容不变，P′ 追加在末尾");
            bool bOldShaPresent = false;
            for (const Json &jsVariant : vVariants) {
                if (jsVariant.value("record_sha256", std::string()) == strParentSha) {
                    bOldShaPresent = true;
                }
            }
            check(!bOldShaPresent, "冲突 revision：既有组未补入旧父摘要");
        }
        meta.close();
    }

    // K. 同批未接受的其它 producer 同名候选不能作为终态跨源证据：
    //    A:c→A:p、B:p→B:q 两父均未到 → 两者 pending；真 A:p 到达后复核 A:c 成功。
    //    同批真已接受的其它 producer 事实仍由 D 用例保持 invalid。
    {
        const fs::path pathDb = pathRoot / "lineage-cross-producer-pending";
        fs::remove_all(pathDb);
        sp::Config config = makeEngineConfig(pathDb);
        MetaState meta(config, "lineage-cross-producer-pending");
        meta.open();
        LineageStore store(meta);
        const Json jsSubjectK = {{"kind", "run"}, {"id", "run-cross-pending"}};
        ProjectedRecord aChild =
            makeCorrectionRecord("trainer/a", "svc-1", "a/c", "p", jsSubjectK);
        ProjectedRecord bPending =
            makeCorrectionRecord("trainer/b", "svc-1", "p", "q", jsSubjectK);
        IngestOutcome outcome;
        std::string strIngestError;
        check(store.ingestRecords(strProject, {aChild, bPending}, strReceivedAt, {}, outcome,
                                  strIngestError, IngestSemantics::kConsistent),
              "跨源 pending：同批双 pending 登记成功：" + strIngestError);
        check(outcome.m_vStatuses.size() == 2 &&
                  outcome.m_vStatuses[0] == "pending_reference" &&
                  outcome.m_vStatuses[1] == "pending_reference" &&
                  outcome.m_u64RegistrationSeq == 0,
              "跨源 pending：未接受的其它 producer 候选不把 A:c 判 invalid");
        ProjectedRecord aParent = makeNormalRecord("trainer/a", "svc-1", "p", jsSubjectK, Json());
        check(store.ingestRecords(strProject, {aParent}, strReceivedAt, {}, outcome,
                                  strIngestError, IngestSemantics::kConsistent),
              "跨源 pending：真 A:p 登记成功：" + strIngestError);
        check(store.hasPendingReview(strProject), "跨源 pending：A:p 到达后进入复核队列");
        size_t nProcessed = 0;
        check(store.processReviewQueueConsistent(strProject, strReceivedAt, 10, 900, nProcessed,
                                                 strIngestError) &&
                  nProcessed == 1,
              "跨源 pending：复核 A:c 结清 1 条：" + strIngestError);
        check(store.readIdentity(strProject, "trainer/a", "a/c").has_value(),
              "跨源 pending：A:c 最终登记成功");
        check(!store.readIdentity(strProject, "trainer/b", "p").has_value(),
              "跨源 pending：B:p 仍等待 B:q，未被当作事实");
        meta.close();
    }
}

// consistent 复核队列：每次 drain 的 limit、>100 等待者不丢弃、同 apply 索引不翻页。
void testReviewQueueConsistentDrain(const fs::path &pathRoot) {
    using namespace sp::engine;
    using namespace sp::engine::lineage;
    using sp::dumpJson;
    using sp::parseJsonStrict;
    const std::string strProject = "99999999999999999999999999999992";
    const std::string strReceivedAt = "2026-11-30T00:00:01Z";
    const Json jsSubject = {{"kind", "run"}, {"id", "run-drain"}};
    const fs::path pathDb = pathRoot / "lineage-review-consistent-drain";
    fs::remove_all(pathDb);
    sp::Config config = makeEngineConfig(pathDb);
    MetaState meta(config, "lineage-review-consistent-drain");
    meta.open();
    LineageStore store(meta);
    std::string strError;

    std::vector<ProjectedRecord> vChildren;
    vChildren.reserve(130);
    for (int n = 0; n < 130; ++n) {
        char szId[32];
        std::snprintf(szId, sizeof(szId), "run-drain/child-%03d", n);
        vChildren.push_back(makeCorrectionRecord("trainer/service", "svc-1", szId,
                                                 "run-drain/parent", jsSubject));
    }
    IngestOutcome childrenOutcome;
    check(store.ingestRecords(strProject, vChildren, strReceivedAt, {}, childrenOutcome, strError,
                              IngestSemantics::kConsistent),
          "复核 drain：130 条等待者登记成功：" + strError);
    check(childrenOutcome.m_nPendingReference == 130 && childrenOutcome.m_u64RegistrationSeq == 0,
          "复核 drain：父未到时 130 条全部 pending 且不推进序号");

    IngestOutcome parentOutcome;
    ProjectedRecord parent =
        makeNormalRecord("trainer/service", "svc-1", "run-drain/parent", jsSubject, Json());
    check(store.ingestRecords(strProject, {parent}, strReceivedAt, {}, parentOutcome, strError,
                              IngestSemantics::kConsistent),
          "复核 drain：父记录登记成功：" + strError);
    check(parentOutcome.m_nAccepted == 1 && parentOutcome.m_u64RegistrationSeq == 1,
          "复核 drain：父记录推进序号到 1");
    const std::string strQueueKey =
        "lineage/review/" + encodeSegment(strProject) + "/1";
    const std::string strProgressKey =
        "lineage/review/progress/" + encodeSegment(strProject);
    const auto fnItems = [&](const std::string &strKey) {
        Json jsItems = Json::array();
        const auto optValue = meta.getGeneric(MetaState::cfMeta(), strKey);
        if (!optValue.has_value()) {
            return jsItems;
        }
        try {
            jsItems = parseJsonStrict(*optValue, "review queue").value("items", Json::array());
        } catch (const std::exception &) {
            jsItems = Json::array();
        }
        return jsItems;
    };
    check(store.hasPendingReview(strProject), "复核 drain：父到达后进入待复核队列");
    check(fnItems(strQueueKey).size() == 130,
          "复核 drain：同一父下的 130 条等待者全部入队（未截断为 100）");

    struct DrainStep {
        uint64_t m_u64ApplyIndex;
        size_t m_nLimit;
        size_t m_nExpectedProcessed;
        size_t m_nExpectedRemaining;
        uint64_t m_u64ExpectedSeq;
    };
    const std::vector<DrainStep> vSteps = {
        {100, 40, 40, 90, 41}, {101, 40, 40, 50, 81}, {102, 40, 40, 10, 121},
        {103, 40, 10, 0, 131}};
    for (const DrainStep &step : vSteps) {
        size_t nProcessed = 0;
        std::string strDrainError;
        check(store.processReviewQueueConsistent(strProject, strReceivedAt, step.m_nLimit,
                                                 step.m_u64ApplyIndex, nProcessed,
                                                 strDrainError),
              "复核 drain：applyIndex=" + std::to_string(step.m_u64ApplyIndex) + " 成功：" +
                  strDrainError);
        check(nProcessed == step.m_nExpectedProcessed,
              "复核 drain：limit 是每次 drain 上限（processed=" +
                  std::to_string(nProcessed) + "）");
        check(fnItems(strQueueKey).size() == step.m_nExpectedRemaining,
              "复核 drain：未选中项保留在队列（remaining=" +
                  std::to_string(fnItems(strQueueKey).size()) + "）");
        uint64_t u64Seq = 0;
        check(store.readRegistrationSeq(strProject, u64Seq) &&
                  u64Seq == step.m_u64ExpectedSeq,
              "复核 drain：序号按实际结清项推进");
        const auto optMarker = meta.getGeneric(MetaState::cfMeta(), strProgressKey);
        check(optMarker.has_value(), "复核 drain：进度标记已落盘");
        if (optMarker.has_value()) {
            const Json jsMarker = parseJsonStrict(*optMarker, "review progress");
            check(jsMarker.value("apply_index", uint64_t{0}) == step.m_u64ApplyIndex,
                  "复核 drain：进度标记记录当前 apply 索引");
            check(jsMarker.value("processed", uint64_t{0}) ==
                      static_cast<uint64_t>(step.m_nExpectedProcessed),
                  "复核 drain：进度标记记录本次结清数");
        }
    }
    check(!meta.getGeneric(MetaState::cfMeta(), strQueueKey).has_value(),
          "复核 drain：队列全部结清后删除队列键");
    check(!store.hasPendingReview(strProject), "复核 drain：结清后无待复核项");

    // 同一 apply 索引重放：不得消费下一页，也不得重复推进序号。
    size_t nReplay = 0;
    std::string strReplayError;
    check(store.processReviewQueueConsistent(strProject, strReceivedAt, 40, 103, nReplay,
                                             strReplayError),
          "复核重放：同一 apply 索引返回成功：" + strReplayError);
    check(nReplay == 10, "复核重放：返回上次结清数而不是继续消费");
    uint64_t u64SeqAfterReplay = 0;
    check(store.readRegistrationSeq(strProject, u64SeqAfterReplay) && u64SeqAfterReplay == 131,
          "复核重放：同一 apply 索引不推进序号");
    std::vector<Json> vFacts;
    check(store.listFacts(strProject, vFacts) && vFacts.size() == 131,
          "复核 drain：事实总数 = 父 1 + 子 130");
    meta.close();
}

// consistent 复核队列：非终态、CAS 不匹配、畸形/墓碑证据保留；失败窗口同批不半写。
void testReviewQueueConsistentRetainsEvidence(const fs::path &pathRoot) {
    using namespace sp::engine;
    using namespace sp::engine::lineage;
    using sp::dumpJson;
    using sp::parseJsonStrict;
    const std::string strReceivedAt = "2026-11-30T00:00:02Z";
    const Json jsSubject = {{"kind", "run"}, {"id", "run-retain"}};
    const std::string strProgressSuffix = "lineage/review/progress/";

    // A. CAS 不匹配：父身份摘要变化时保留队列项，不消费。
    {
        const std::string strProject = "99999999999999999999999999999993";
        const fs::path pathDb = pathRoot / "lineage-review-consistent-cas";
        fs::remove_all(pathDb);
        sp::Config config = makeEngineConfig(pathDb);
        MetaState meta(config, "lineage-review-consistent-cas");
        meta.open();
        LineageStore store(meta);
        std::string strError;
        ProjectedRecord child = makeCorrectionRecord("trainer/service", "svc-1", "cas/child",
                                                     "cas/parent", jsSubject);
        IngestOutcome childOutcome;
        check(store.ingestRecords(strProject, {child}, strReceivedAt, {}, childOutcome, strError,
                                  IngestSemantics::kConsistent),
              "CAS 用例：等待者登记成功：" + strError);
        ProjectedRecord parent =
            makeNormalRecord("trainer/service", "svc-1", "cas/parent", jsSubject, Json());
        IngestOutcome parentOutcome;
        check(store.ingestRecords(strProject, {parent}, strReceivedAt, {}, parentOutcome, strError,
                                  IngestSemantics::kConsistent),
              "CAS 用例：父记录登记成功：" + strError);
        const std::string strQueueKey = "lineage/review/" + encodeSegment(strProject) + "/1";
        const std::string strIdentityKey =
            LineageStore::identityKey(strProject, "trainer/service", "cas/parent");
        const auto optOriginal = meta.getGeneric(MetaState::cfMeta(), strIdentityKey);
        check(optOriginal.has_value(), "CAS 用例：父身份存在");
        check(meta.putGeneric(MetaState::cfMeta(), strIdentityKey,
                              dumpJson({{"record_sha256", sha('f')}, {"first_seq", 1}})),
              "CAS 用例：模拟父身份被替换");
        size_t nProcessed = 0;
        check(store.processReviewQueueConsistent(strProject, strReceivedAt, 10, 200, nProcessed,
                                                 strError) &&
                  nProcessed == 0,
              "CAS 用例：摘要不匹配时本轮不结清");
        uint64_t u64Seq = 0;
        check(store.readRegistrationSeq(strProject, u64Seq) && u64Seq == 1,
              "CAS 用例：不匹配不推进序号");
        check(meta.getGeneric(MetaState::cfMeta(), strQueueKey).has_value(),
              "CAS 用例：队列键保留");
        if (optOriginal.has_value()) {
            check(meta.putGeneric(MetaState::cfMeta(), strIdentityKey, *optOriginal),
                  "CAS 用例：恢复父身份");
        }
        check(store.processReviewQueueConsistent(strProject, strReceivedAt, 10, 201, nProcessed,
                                                 strError) &&
                  nProcessed == 1,
              "CAS 用例：恢复后重新结清");
        check(!meta.getGeneric(MetaState::cfMeta(), strQueueKey).has_value(),
              "CAS 用例：结清后删除队列键");
        meta.close();
    }

    // B. 畸形项、非终态项与旧 CONSUMED 墓碑：保留且不重建事实。
    {
        const std::string strProject = "99999999999999999999999999999994";
        const fs::path pathDb = pathRoot / "lineage-review-consistent-malformed";
        fs::remove_all(pathDb);
        sp::Config config = makeEngineConfig(pathDb);
        MetaState meta(config, "lineage-review-consistent-malformed");
        meta.open();
        LineageStore store(meta);
        std::string strError;
        ProjectedRecord child = makeCorrectionRecord("trainer/service", "svc-1", "mal/child",
                                                     "mal/parent", jsSubject);
        IngestOutcome childOutcome;
        check(store.ingestRecords(strProject, {child}, strReceivedAt, {}, childOutcome, strError,
                                  IngestSemantics::kConsistent),
              "畸形用例：等待者登记成功：" + strError);
        ProjectedRecord parent =
            makeNormalRecord("trainer/service", "svc-1", "mal/parent", jsSubject, Json());
        IngestOutcome parentOutcome;
        check(store.ingestRecords(strProject, {parent}, strReceivedAt, {}, parentOutcome, strError,
                                  IngestSemantics::kConsistent),
              "畸形用例：父记录登记成功：" + strError);
        const std::string strQueueKey = "lineage/review/" + encodeSegment(strProject) + "/1";
        const auto optQueue = meta.getGeneric(MetaState::cfMeta(), strQueueKey);
        check(optQueue.has_value(), "畸形用例：队列存在");
        if (optQueue.has_value()) {
            Json jsQueue = parseJsonStrict(*optQueue, "queue");
            jsQueue["items"].push_back(Json{{"record_id", "missing-record-field"}});
            jsQueue["items"].push_back(Json{{"record", "{not-json"}});
            const Json jsBadSubjectEnvelope = {
                {"record_type", "training_run"},
                {"record_id", "bad-subject"},
                {"producer", {{"component", "trainer/service"}, {"version", "svc-1"}}},
                {"occurred_at", nullptr},
                {"event_seq", nullptr},
                {"correction", nullptr},
                {"payload", {{"schema_version", 1}}}};
            jsQueue["items"].push_back(Json{{"record", dumpJson(jsBadSubjectEnvelope)},
                                            {"subject", {{"kind", "latest"}, {"id", "x"}}},
                                            {"links", Json::array()},
                                            {"gaps", Json::array()}});
            // expected_parent 非空但 correction 非对象：必须 retained，不能当普通 fact 消费。
            const Json jsExpectedNoCorrection = {
                {"record_type", "training_run"},
                {"record_id", "expected-no-correction"},
                {"producer", {{"component", "trainer/service"}, {"version", "svc-1"}}},
                {"occurred_at", nullptr},
                {"event_seq", nullptr},
                {"correction", "not-an-object"},
                {"payload", {{"schema_version", 1}}}};
            jsQueue["items"].push_back(Json{{"record", dumpJson(jsExpectedNoCorrection)},
                                            {"record_id", "expected-no-correction"},
                                            {"expected_parent_sha256", sha('a')},
                                            {"links", Json::array()},
                                            {"gaps", Json::array()}});
            // correction 对象但 supersedes wrong type：fnSupersedes 不得 .value 抛异常。
            const Json jsBadSupersedes = {
                {"record_type", "training_run"},
                {"record_id", "bad-supersedes"},
                {"producer", {{"component", "trainer/service"}, {"version", "svc-1"}}},
                {"occurred_at", nullptr},
                {"event_seq", nullptr},
                {"correction",
                 {{"supersedes_record_id", 5}, {"corrected_by", "trainer/service"}}},
                {"payload", {{"schema_version", 1}}}};
            jsQueue["items"].push_back(Json{{"record", dumpJson(jsBadSupersedes)},
                                            {"record_id", "bad-supersedes"},
                                            {"links", Json::array()},
                                            {"gaps", Json::array()}});
            check(meta.putGeneric(MetaState::cfMeta(), strQueueKey, dumpJson(jsQueue)),
                  "畸形用例：追加畸形项");
        }
        size_t nProcessed = 0;
        check(store.processReviewQueueConsistent(strProject, strReceivedAt, 10, 210, nProcessed,
                                                 strError) &&
                  nProcessed == 1,
              "畸形用例：有效项结清 1 条");
        const auto optAfter = meta.getGeneric(MetaState::cfMeta(), strQueueKey);
        check(optAfter.has_value(), "畸形用例：队列键保留");
        if (optAfter.has_value()) {
            const Json jsAfter = parseJsonStrict(*optAfter, "queue");
            check(jsAfter.value("items", Json::array()).size() == 5,
                  "畸形用例：五条畸形证据原样保留");
        }
        check(!store.readIdentity(strProject, "trainer/service", "expected-no-correction")
                   .has_value() &&
                  !store.readIdentity(strProject, "trainer/service", "bad-supersedes")
                       .has_value(),
              "畸形用例：expected/坏类型 correction 项未被消费为 fact");
        // 非终态项：其更正父仍未到达，drain 后应保持 pending 并留在队列。
        const std::string strQueueKey2 = "lineage/review/" + encodeSegment(strProject) + "/99";
        const Json jsEnvelope = {
            {"record_type", "training_run"},
            {"record_id", "nonterm/child"},
            {"producer", {{"component", "trainer/service"}, {"version", "svc-1"}}},
            {"occurred_at", nullptr},
            {"event_seq", nullptr},
            {"correction",
             {{"supersedes_record_id", "nonterm/missing-parent"},
              {"corrected_by", "trainer/service"},
              {"corrected_at", strReceivedAt},
              {"reason", "nonterminal"}}},
            {"payload", {{"schema_version", 1}}}};
        const Json jsItem = {{"record", dumpJson(jsEnvelope)},
                             {"subject", jsSubject},
                             {"links", Json::array()},
                             {"gaps", Json::array()},
                             {"received_at", strReceivedAt}};
        const Json jsQueue2 = {{"project_id", strProject},
                               {"parent_record_id", "nonterm/parent"},
                               {"parent_seq", 99},
                               {"items", Json::array({jsItem})}};
        check(meta.putGeneric(MetaState::cfMeta(), strQueueKey2, dumpJson(jsQueue2)),
              "非终态用例：预置非终态队列项");
        // 旧墓碑：consistent drain 不得把它重建为完整队列。
        const std::string strTombstoneKey =
            "lineage/review/" + encodeSegment(strProject) + "/98";
        check(meta.putGeneric(MetaState::cfMeta(), strTombstoneKey,
                              dumpJson({{"state", "CONSUMED"}, {"consumed_at", strReceivedAt}})),
              "墓碑用例：预置旧 CONSUMED 键");
        std::vector<Json> vFactsBefore;
        check(store.listFacts(strProject, vFactsBefore), "非终态用例：读取事实起点");
        const size_t nFactsCountBefore = vFactsBefore.size();
        check(store.processReviewQueueConsistent(strProject, strReceivedAt, 10, 211, nProcessed,
                                                 strError) &&
                  nProcessed == 0,
              "非终态用例：pending 项不结清");
        const auto optNonterm = meta.getGeneric(MetaState::cfMeta(), strQueueKey2);
        check(optNonterm.has_value(), "非终态用例：队列键保留");
        if (optNonterm.has_value()) {
            check(parseJsonStrict(*optNonterm, "queue")
                      .value("items", Json::array())
                      .size() == 1,
                  "非终态用例：pending 项原样保留");
        }
        const auto optTombstone = meta.getGeneric(MetaState::cfMeta(), strTombstoneKey);
        check(optTombstone.has_value() &&
                  parseJsonStrict(*optTombstone, "tombstone").value("state", "") == "CONSUMED",
              "墓碑用例：旧墓碑保持 CONSUMED，不被重建");
        std::vector<Json> vFactsAfter;
        check(store.listFacts(strProject, vFactsAfter) &&
                  vFactsAfter.size() == nFactsCountBefore,
              "非终态/墓碑用例：未凭空生成事实");
        meta.close();
    }

    // C. 失败窗口：applyBatch 注入失败时事实/队列/进度标记都不落盘；重试同索引可成功。
    {
        const std::string strProject = "99999999999999999999999999999995";
        const fs::path pathDb = pathRoot / "lineage-review-consistent-failure";
        fs::remove_all(pathDb);
        sp::Config config = makeEngineConfig(pathDb);
        MetaState meta(config, "lineage-review-consistent-failure");
        meta.open();
        LineageStore store(meta);
        std::string strError;
        std::vector<ProjectedRecord> vChildren;
        for (int n = 0; n < 3; ++n) {
            char szId[32];
            std::snprintf(szId, sizeof(szId), "fail/child-%d", n);
            vChildren.push_back(makeCorrectionRecord("trainer/service", "svc-1", szId,
                                                     "fail/parent", jsSubject));
        }
        IngestOutcome childOutcome;
        check(store.ingestRecords(strProject, vChildren, strReceivedAt, {}, childOutcome, strError,
                                  IngestSemantics::kConsistent),
              "失败窗口：等待者登记成功：" + strError);
        ProjectedRecord parent =
            makeNormalRecord("trainer/service", "svc-1", "fail/parent", jsSubject, Json());
        IngestOutcome parentOutcome;
        check(store.ingestRecords(strProject, {parent}, strReceivedAt, {}, parentOutcome, strError,
                                  IngestSemantics::kConsistent),
              "失败窗口：父记录登记成功：" + strError);
        const std::string strQueueKey = "lineage/review/" + encodeSegment(strProject) + "/1";
        const std::string strProgressKey =
            strProgressSuffix + encodeSegment(strProject);
        const auto fnQueueSize = [&]() {
            const auto optValue = meta.getGeneric(MetaState::cfMeta(), strQueueKey);
            if (!optValue.has_value()) {
                return size_t{0};
            }
            try {
                return parseJsonStrict(*optValue, "queue").value("items", Json::array()).size();
            } catch (const std::exception &) {
                return size_t{0};
            }
        };
        check(fnQueueSize() == 3, "失败窗口：队列初始 3 条");
        const auto vBeforeFailure = snapshotPrefix(meta, "lineage/");
        meta.failNextBatchForTest();
        size_t nProcessed = 0;
        check(!store.processReviewQueueConsistent(strProject, strReceivedAt, 2, 300, nProcessed,
                                                  strError),
              "失败窗口：注入 applyBatch 失败返回 false");
        check(strError == "血缘批次落盘失败", "失败窗口：错误文案为批次落盘失败");
        check(sameSnapshot(vBeforeFailure, snapshotPrefix(meta, "lineage/")),
              "失败窗口：lineage 全量键值与失败前逐键逐值一致");
        check(fnQueueSize() == 3, "失败窗口：队列条目未被删除");
        uint64_t u64Seq = 0;
        check(store.readRegistrationSeq(strProject, u64Seq) && u64Seq == 1,
              "失败窗口：序号未推进");
        check(!meta.getGeneric(MetaState::cfMeta(), strProgressKey).has_value(),
              "失败窗口：进度标记未落盘");
        check(!store.readIdentity(strProject, "trainer/service", "fail/child-0").has_value(),
              "失败窗口：等待者事实未落盘");

        check(store.processReviewQueueConsistent(strProject, strReceivedAt, 2, 300, nProcessed,
                                                 strError) &&
                  nProcessed == 2,
              "失败窗口：同索引重试成功结清 2 条");
        check(fnQueueSize() == 1, "失败窗口：重试后剩余 1 条");
        check(store.readRegistrationSeq(strProject, u64Seq) && u64Seq == 3,
              "失败窗口：重试后序号推进到 3");
        const auto optMarker = meta.getGeneric(MetaState::cfMeta(), strProgressKey);
        check(optMarker.has_value(), "失败窗口：重试后进度标记存在");
        if (optMarker.has_value()) {
            const Json jsMarker = parseJsonStrict(*optMarker, "marker");
            check(jsMarker.value("apply_index", uint64_t{0}) == 300 &&
                      jsMarker.value("processed", uint64_t{0}) == 2,
                  "失败窗口：进度标记与本次结清数一致");
        }
        check(store.processReviewQueueConsistent(strProject, strReceivedAt, 2, 301, nProcessed,
                                                 strError) &&
                  nProcessed == 1,
              "失败窗口：下一索引结清剩余 1 条");
        check(!meta.getGeneric(MetaState::cfMeta(), strQueueKey).has_value(),
              "失败窗口：剩余项结清后删除队列键");
        meta.close();
    }
}

// consistent 复核队列：游标按稳定 record_id 越过非终态/畸形前缀；扫描预算与处理上限分离；
// 队列删除后可按 key 续扫，扫到尾部绕回。
void testReviewQueueConsistentCursor(const fs::path &pathRoot) {
    using namespace sp::engine;
    using namespace sp::engine::lineage;
    using sp::dumpJson;
    using sp::parseJsonStrict;
    const std::string strReceivedAt = "2026-11-30T00:00:03Z";
    const Json jsSubject = {{"kind", "run"}, {"id", "run-cursor"}};
    const auto fnEnvelope = [](const std::string &strRecordId, bool bCorrection,
                               const std::string &strSupersedes) {
        return Json{{"record_type", "training_run"},
                    {"record_id", strRecordId},
                    {"producer", {{"component", "trainer/service"}, {"version", "svc-1"}}},
                    {"occurred_at", nullptr},
                    {"event_seq", nullptr},
                    {"correction",
                     bCorrection
                         ? Json{{"supersedes_record_id", strSupersedes},
                                {"corrected_by", "trainer/service"},
                                {"corrected_at", "2026-11-30T00:00:00Z"},
                                {"reason", "cursor"}}
                         : Json()},
                    {"payload", {{"schema_version", 1}}}};
    };

    // A. 非终态前缀 + 可处理项：游标越过 pending 项，删除后仍按 record_id 续扫，尾部绕回。
    {
        const std::string strProject = "99999999999999999999999999999996";
        const fs::path pathDb = pathRoot / "lineage-review-consistent-cursor";
        fs::remove_all(pathDb);
        sp::Config config = makeEngineConfig(pathDb);
        MetaState meta(config, "lineage-review-consistent-cursor");
        meta.open();
        LineageStore store(meta);
        std::string strError;
        ProjectedRecord child = makeCorrectionRecord("trainer/service", "svc-1", "cursor/child",
                                                     "cursor/parent", jsSubject);
        IngestOutcome childOutcome;
        check(store.ingestRecords(strProject, {child}, strReceivedAt, {}, childOutcome, strError,
                                  IngestSemantics::kConsistent),
              "游标用例：等待者登记成功：" + strError);
        ProjectedRecord parent =
            makeNormalRecord("trainer/service", "svc-1", "cursor/parent", jsSubject, Json());
        IngestOutcome parentOutcome;
        check(store.ingestRecords(strProject, {parent}, strReceivedAt, {}, parentOutcome, strError,
                                  IngestSemantics::kConsistent),
              "游标用例：父记录登记成功：" + strError);
        const std::string strQueueKey = "lineage/review/" + encodeSegment(strProject) + "/1";
        const auto optQueue = meta.getGeneric(MetaState::cfMeta(), strQueueKey);
        check(optQueue.has_value(), "游标用例：队列存在");
        if (optQueue.has_value()) {
            Json jsQueue = parseJsonStrict(*optQueue, "queue");
            const Json vValid = jsQueue.value("items", Json::array());
            check(vValid.is_array() && vValid.size() == 1, "游标用例：原队列含 1 个有效项");
            Json jsNonterm = {{"record", dumpJson(fnEnvelope("cursor/nonterm", true,
                                                             "cursor/missing-parent"))},
                              {"record_id", "cursor/nonterm"},
                              {"subject", jsSubject},
                              {"links", Json::array()},
                              {"gaps", Json::array()},
                              {"received_at", strReceivedAt}};
            Json vItems = Json::array({jsNonterm});
            for (const Json &jsItem : vValid) {
                vItems.push_back(jsItem);
            }
            jsQueue["items"] = vItems;
            check(meta.putGeneric(MetaState::cfMeta(), strQueueKey, dumpJson(jsQueue)),
                  "游标用例：预置 [pending, 可处理] 两项");
        }
        const std::string strProgressKey =
            "lineage/review/progress/" + encodeSegment(strProject);
        size_t nProcessed = 0;
        check(store.processReviewQueueConsistent(strProject, strReceivedAt, 1, 400, nProcessed,
                                                 strError) &&
                  nProcessed == 0,
              "游标用例：第一轮只选中 pending 项、不结清");
        {
            const auto optMarker = meta.getGeneric(MetaState::cfMeta(), strProgressKey);
            check(optMarker.has_value(), "游标用例：第一轮写游标");
            if (optMarker.has_value()) {
                const Json jsMarker = parseJsonStrict(*optMarker, "marker");
                check(jsMarker.value("resume_key", std::string()) == strQueueKey &&
                          jsMarker.value("resume_offset", uint64_t{99}) == 1,
                      "游标用例：游标指向下一项的重写后 offset");
            }
        }
        check(store.processReviewQueueConsistent(strProject, strReceivedAt, 1, 401, nProcessed,
                                                 strError) &&
                  nProcessed == 1,
              "游标用例：第二轮从 record_id 续扫并结清可处理项");
        const auto fnQueueSize = [&]() {
            const auto optValue = meta.getGeneric(MetaState::cfMeta(), strQueueKey);
            if (!optValue.has_value()) {
                return size_t{0};
            }
            try {
                return parseJsonStrict(*optValue, "queue").value("items", Json::array()).size();
            } catch (const std::exception &) {
                return size_t{0};
            }
        };
        check(fnQueueSize() == 1, "游标用例：仅删除已结清项，pending 项保留");
        check(store.readIdentity(strProject, "trainer/service", "cursor/child").has_value(),
              "游标用例：可处理项已实际登记");
        // 第三轮：不命中 limit 上限，扫到尾部后游标重置为从头开始。
        check(store.processReviewQueueConsistent(strProject, strReceivedAt, 1, 402, nProcessed,
                                                 strError) &&
                  nProcessed == 0,
              "游标用例：尾部重置并重新选中 pending");
        {
            const auto optMarker = meta.getGeneric(MetaState::cfMeta(), strProgressKey);
            check(optMarker.has_value(), "游标用例：空扫也写游标");
            if (optMarker.has_value()) {
                const Json jsMarker = parseJsonStrict(*optMarker, "marker");
                check(jsMarker.value("resume_key", std::string()).empty(),
                      "游标用例：扫到尾部后游标绕回空");
            }
        }
        // 追加第二个队列 key，验证 limit 用尽后下一轮跨 key 续扫。
        const std::string strQueueKey2 = "lineage/review/" + encodeSegment(strProject) + "/2";
        const Json jsQueue2 = {
            {"project_id", strProject},
            {"parent_record_id", "cursor/other-parent"},
            {"parent_seq", 2},
            {"items", Json::array({Json{{"record", dumpJson(fnEnvelope("cursor/second", false,
                                                                      ""))},
                                        {"record_id", "cursor/second"},
                                        {"links", Json::array()},
                                        {"gaps", Json::array()},
                                        {"received_at", strReceivedAt}}})}};
        check(meta.putGeneric(MetaState::cfMeta(), strQueueKey2, dumpJson(jsQueue2)),
              "游标用例：预置第二个队列 key");
        check(store.processReviewQueueConsistent(strProject, strReceivedAt, 1, 403, nProcessed,
                                                 strError) &&
                  nProcessed == 0,
              "游标用例：选中 /1 的 pending 项后因 limit 停在 /2 之前");
        check(fnQueueSize() == 1, "游标用例：pending 项保留");
        check(store.processReviewQueueConsistent(strProject, strReceivedAt, 1, 404, nProcessed,
                                                 strError) &&
                  nProcessed == 1,
              "游标用例：下一轮跨 key 结清 /2");
        check(store.readIdentity(strProject, "trainer/service", "cursor/second").has_value(),
              "游标用例：第二个队列 key 的项已登记");
        meta.close();
    }

    // B. 扫描预算：大量畸形项先耗尽预算，下一轮继续并结清后方有效项。
    {
        const std::string strProject = "99999999999999999999999999999997";
        const fs::path pathDb = pathRoot / "lineage-review-consistent-scan-budget";
        fs::remove_all(pathDb);
        sp::Config config = makeEngineConfig(pathDb);
        MetaState meta(config, "lineage-review-consistent-scan-budget");
        meta.open();
        LineageStore store(meta);
        std::string strError;
        const std::string strQueueKey = "lineage/review/" + encodeSegment(strProject) + "/2";
        Json jsQueue = {{"project_id", strProject},
                        {"parent_record_id", "budget/parent"},
                        {"parent_seq", 2},
                        {"items", Json::array()}};
        for (int n = 0; n < 400; ++n) {
            char szId[32];
            std::snprintf(szId, sizeof(szId), "budget-bad-%03d", n);
            jsQueue["items"].push_back(Json{{"record_id", szId}});
        }
        jsQueue["items"].push_back(
            Json{{"record", dumpJson(fnEnvelope("budget-good", false, ""))},
                 {"record_id", "budget-good"},
                 {"links", Json::array()},
                 {"gaps", Json::array()},
                 {"received_at", strReceivedAt}});
        check(meta.putGeneric(MetaState::cfMeta(), strQueueKey, dumpJson(jsQueue)),
              "扫描预算用例：预置 400 畸形项 + 1 有效项");
        const std::string strProgressKey =
            "lineage/review/progress/" + encodeSegment(strProject);
        size_t nProcessed = 0;
        check(store.processReviewQueueConsistent(strProject, strReceivedAt, 1, 500, nProcessed,
                                                 strError) &&
                  nProcessed == 0,
              "扫描预算用例：第一轮只消耗扫描预算、不结清");
        {
            const auto optMarker = meta.getGeneric(MetaState::cfMeta(), strProgressKey);
            check(optMarker.has_value(), "扫描预算用例：第一轮写游标");
            if (optMarker.has_value()) {
                const Json jsMarker = parseJsonStrict(*optMarker, "marker");
                check(jsMarker.value("resume_offset", uint64_t{0}) == 320,
                      "扫描预算用例：游标停在本轮最后扫描项之后");
            }
        }
        check(store.processReviewQueueConsistent(strProject, strReceivedAt, 1, 501, nProcessed,
                                                 strError) &&
                  nProcessed == 1,
              "扫描预算用例：第二轮续扫并结清后方有效项");
        check(store.readIdentity(strProject, "trainer/service", "budget-good").has_value(),
              "扫描预算用例：后方有效项已登记");
        meta.close();
    }

    // C. 复核保留原始 source/received_at。
    {
        const std::string strProject = "99999999999999999999999999999998";
        const fs::path pathDb = pathRoot / "lineage-review-consistent-source";
        fs::remove_all(pathDb);
        sp::Config config = makeEngineConfig(pathDb);
        MetaState meta(config, "lineage-review-consistent-source");
        meta.open();
        LineageStore store(meta);
        std::string strError;
        ProjectedRecord child = makeCorrectionRecord("trainer/service", "svc-1", "src/child",
                                                     "src/parent", jsSubject);
        IngestOutcome childOutcome;
        check(store.ingestRecords(strProject, {child}, strReceivedAt, {}, childOutcome, strError,
                                  IngestSemantics::kConsistent),
              "source 用例：等待者登记成功：" + strError);
        ProjectedRecord parent =
            makeNormalRecord("trainer/service", "svc-1", "src/parent", jsSubject, Json());
        IngestOutcome parentOutcome;
        check(store.ingestRecords(strProject, {parent}, strReceivedAt, {}, parentOutcome, strError,
                                  IngestSemantics::kConsistent),
              "source 用例：父记录登记成功：" + strError);
        const std::string strQueueKey = "lineage/review/" + encodeSegment(strProject) + "/1";
        const std::string strOriginalReceivedAt = "2020-01-01T00:00:00Z";
        const Json jsOriginalSource = {{"path", "original/path"},
                                       {"sha256", sha('a')},
                                       {"locator",
                                        {{"kind", "json_pointer"}, {"value", ""}}}};
        const auto optQueue = meta.getGeneric(MetaState::cfMeta(), strQueueKey);
        check(optQueue.has_value(), "source 用例：队列存在");
        if (optQueue.has_value()) {
            Json jsQueue = parseJsonStrict(*optQueue, "queue");
            if (!jsQueue["items"].empty()) {
                jsQueue["items"][0]["source"] = jsOriginalSource;
                jsQueue["items"][0]["received_at"] = strOriginalReceivedAt;
            }
            check(meta.putGeneric(MetaState::cfMeta(), strQueueKey, dumpJson(jsQueue)),
                  "source 用例：把原始 source/received_at 写回等待项");
        }
        size_t nProcessed = 0;
        check(store.processReviewQueueConsistent(strProject, strReceivedAt, 1, 600, nProcessed,
                                                 strError) &&
                  nProcessed == 1,
              "source 用例：复核结清");
        const auto optIdentity = store.readIdentity(strProject, "trainer/service", "src/child");
        check(optIdentity.has_value(), "source 用例：子身份存在");
        if (optIdentity.has_value()) {
            const auto optFact =
                store.readFact(strProject, "src/child", optIdentity->value("record_sha256", ""));
            check(optFact.has_value(), "source 用例：子事实存在");
            if (optFact.has_value()) {
                check(optFact->value("received_at", std::string()) == strOriginalReceivedAt,
                      "source 用例：保留原始 received_at");
                check(optFact->value("source", Json::object()) == jsOriginalSource,
                      "source 用例：保留原始 source");
            }
        }
        meta.close();
    }
}

// U0：全 already_received 的批次基础写集合为空，计划仍须执行以支持只写幂等。
void testIngestRecordsPlanRunsOnAllDuplicateBatch(const fs::path &pathRoot) {
    using namespace sp::engine::lineage;
    const std::string strProject = "66666666666666666666666666666666";
    const fs::path pathDb = pathRoot / "lineage-plan-dup";
    fs::remove_all(pathDb);
    Json jsFact = makePackageFact();
    std::string strError;
    check(normalizeNativeFact(jsFact, strError), "U0 全重复：事实可规范化");

    sp::Config config = makeEngineConfig(pathDb);
    MetaState meta(config, "lineage-plan-dup");
    meta.open();
    LineageStore store(meta);
    std::vector<ProjectedRecord> vRecords;
    ProjectedRecord record;
    record.m_strRecordType = jsFact.value("record_type", "");
    record.m_strRecordId = jsFact.value("native_id", "");
    record.m_strProducerComponent = "platform/" + record.m_strRecordType;
    record.m_strProducerVersion = kNativeProducerVersion;
    record.m_jsSource = jsFact.value("source", Json::object());
    record.m_jsSubject = jsFact["subject"];
    record.m_vLinks = jsFact["links"];
    record.m_vGaps = jsFact["gaps"];
    record.m_jsPayload = jsFact;
    vRecords.push_back(std::move(record));

    // 第一次：正常接收。
    {
        IngestOutcome outcome;
        std::string strFirstError;
        check(store.ingestRecordsWithPlan(strProject, vRecords, "2026-11-17T00:00:05Z", {},
                                          LineageWritePlan(), outcome, strFirstError),
              "U0 全重复：首次登记成功：" + strFirstError);
        check(outcome.m_nAccepted == 1, "U0 全重复：首次 accepted=1");
    }
    // 第二次：同摘要重传 → 全部 already_received，基础写集合为空。
    const std::string strIdemKey = sp::engine::keyIdempotency("lineage", "u0-dup-batch");
    IngestOutcome outcome;
    std::string strPlanError;
    bool bPlanCalled = false;
    size_t nSeenAlready = 0;
    const LineageWritePlan plan = [&](const IngestOutcome &result,
                                      std::vector<MetaState::RawWrite> &vExtras,
                                      std::string &) {
        bPlanCalled = true;
        nSeenAlready = result.m_nAlreadyReceived;
        vExtras.push_back(MetaState::rawPut(MetaState::cfIdempotency(), strIdemKey,
                                            sp::dumpJson({{"fingerprint", "fp-dup"}})));
        return true;
    };
    check(store.ingestRecordsWithPlan(strProject, vRecords, "2026-11-17T00:00:06Z", {}, plan,
                                      outcome, strPlanError),
          "U0 全重复：重传批次提交成功：" + strPlanError);
    check(bPlanCalled, "U0 全重复：基础写集合为空时计划仍被调用");
    check(outcome.m_nAlreadyReceived == 1, "U0 全重复：outcome 记录 already_received=1");
    check(nSeenAlready == 1, "U0 全重复：回调拿到实际 already_received 计数");
    check(meta.getGeneric(MetaState::cfIdempotency(), strIdemKey).has_value(),
          "U0 全重复：幂等记录单独落盘成功");
    uint64_t u64Seq = 0;
    check(store.readRegistrationSeq(strProject, u64Seq) && u64Seq == 1,
          "U0 全重复：重传不推进登记序号");
    meta.close();
}

// ---------------------------------------------------------------------------
// cv24 维护族单测：配额恢复/校正、租约续期与终结围栏、staging 代回收
// ---------------------------------------------------------------------------

std::string applyLineageInternalForTest(DistributedEngine &engine,
                                        const std::string &strCommand,
                                        const std::string &strProjectId) {
    sp::Json jsCommand = sp::parseJsonStrict(strCommand, "lineage test command");
    jsCommand[sp::engine::lineage::kAuthField] = sp::engine::lineage::makeAuth(
        strProjectId, sp::engine::lineage::kActorInternal, std::string(), std::string(),
        std::string(), 0, 0);
    return applyCommandForTest(engine, sp::dumpJson(jsCommand));
}

sp::Json readMetaJsonForTest(DistributedEngine &engine, const std::string &strKey) {
    const auto optValue = engine.metaForTest().getGeneric(MetaState::cfMeta(), strKey);
    if (!optValue.has_value()) {
        return sp::Json::object();
    }
    return sp::parseJsonStrict(*optValue, strKey);
}

std::string applyLineageUserForTest(DistributedEngine &engine, const std::string &strCommand,
                                    const std::string &strProjectId, const std::string &strUserId,
                                    const std::string &strSessionDigest,
                                    const std::string &strPermission) {
    sp::Json jsCommand = sp::parseJsonStrict(strCommand, "lineage user command");
    const int64_t i64NowMs =
        std::chrono::duration_cast<std::chrono::milliseconds>(
            std::chrono::system_clock::now().time_since_epoch())
            .count();
    jsCommand[sp::engine::lineage::kAuthField] = sp::engine::lineage::makeAuth(
        strProjectId, sp::engine::lineage::kActorUser, strUserId, strSessionDigest,
        strPermission, 0, i64NowMs);
    return applyCommandForTest(engine, sp::dumpJson(jsCommand));
}

std::string applyLineageInternalAtIndexForTest(DistributedEngine &engine,
                                               const std::string &strCommand,
                                               const std::string &strProjectId,
                                               uint64_t u64Index) {
    sp::Json jsCommand = sp::parseJsonStrict(strCommand, "lineage test command");
    jsCommand[sp::engine::lineage::kAuthField] = sp::engine::lineage::makeAuth(
        strProjectId, sp::engine::lineage::kActorInternal, std::string(), std::string(),
        std::string(), 0, 0);
    return applyCommandForTest(engine, sp::dumpJson(jsCommand), u64Index);
}

std::string applyLineageUserAtIndexForTest(DistributedEngine &engine,
                                           const std::string &strCommand,
                                           const std::string &strProjectId,
                                           const std::string &strUserId,
                                           const std::string &strSessionDigest,
                                           const std::string &strPermission, uint64_t u64Index) {
    sp::Json jsCommand = sp::parseJsonStrict(strCommand, "lineage user command");
    const int64_t i64NowMs =
        std::chrono::duration_cast<std::chrono::milliseconds>(
            std::chrono::system_clock::now().time_since_epoch())
            .count();
    jsCommand[sp::engine::lineage::kAuthField] = sp::engine::lineage::makeAuth(
        strProjectId, sp::engine::lineage::kActorUser, strUserId, strSessionDigest,
        strPermission, 0, i64NowMs);
    return applyCommandForTest(engine, sp::dumpJson(jsCommand), u64Index);
}

void testLineageMaintenanceQuota(const fs::path &pathRoot) {
    using namespace sp::engine;
    using namespace sp::engine::lineage;
    const fs::path pathDb = pathRoot / "lineage-maint-quota";
    fs::remove_all(pathDb);
    sp::Config config = makeEngineConfig(pathDb);
    config.m_strNodeId = "node-1";
    config.m_vClusterNodes = {"node-1"};
    DistributedEngine engine(config, manualMetricsComponentsForTest());
    check(engine.start(), "配额维护用例：引擎启动");
    waitEngineLeader(engine, "配额维护用例");
    const std::string strProject = "11111111111111111111111111111111";
    const std::string strUserId = "lineage-maint-admin";
    const std::string strSession = std::string(64, 'b');
    check(seedLineageAdminSessionForTest(engine, strProject, strUserId, strSession),
          "配额维护用例：管理员会话就绪");
    check(engine.lineageAdmin(true, 0, int64_t{1760000000000}, strUserId, strSession).m_nStatus ==
              200,
          "配额维护用例：启用血缘");

    Json jsConversion = makeConversionFactWithLinks(1);
    Json jsPackage = makePackageFact();
    std::string strError;
    check(normalizeNativeFact(jsConversion, strError) &&
              normalizeNativeFact(jsPackage, strError),
          "配额维护用例：事实规范化");
    EngineResult ingested = engine.lineageIngest(strProject, {jsConversion, jsPackage});
    check(ingested.m_nStatus == 200, "配额维护用例：登记事实");

    EngineResult traceA = engine.lineageQuery(
        strProject, "TRACE", Json{{"root", jsConversion["subject"]}}, strUserId, strSession);
    EngineResult traceB = engine.lineageQuery(
        strProject, "TRACE", Json{{"root", jsPackage["subject"]}}, strUserId, strSession);
    check(traceA.m_nStatus == 200 && traceB.m_nStatus == 200, "配额维护用例：发布两份报告");
    const std::string strQueryA =
        traceA.m_nStatus == 200 ? traceA.m_jsBody.value("query_id", std::string()) : std::string();
    const std::string strQueryB =
        traceB.m_nStatus == 200 ? traceB.m_jsBody.value("query_id", std::string()) : std::string();
    check(strQueryA.size() == 32 && strQueryB.size() == 32 && strQueryA != strQueryB,
          "配额维护用例：两份报告编号不同");
    check(readMetaJsonForTest(engine, "lineage/quota/" + encodeSegment(strProject))
                  .value("reports", uint64_t{0}) == 2,
          "配额维护用例：发布后 reports=2");

    // cv11 旧路径：只写墓碑，不改配额（历史日志/旧二进制语义）。
    sp::Json jsLegacyPurge = sp::parseJsonStrict(
        applyLineageUserForTest(
            engine,
            cmd::encodeLineageQueryPurge(strProject, strQueryB, 1, "legacy purge",
                                         "2026-11-28T00:00:00Z"),
            strProject, strUserId, strSession, "data.manage"),
        "legacy purge");
    check(jsLegacyPurge.value("ok", false), "配额维护用例：cv11 旧清理成功");
    check(readMetaJsonForTest(engine, "lineage/quota/" + encodeSegment(strProject))
                  .value("reports", uint64_t{0}) == 2,
          "配额维护用例：cv11 旧清理不改 reports（字节级旧语义）");
    check(engine.lineageGetQuery(strProject, strQueryB, 50, std::string()).m_nStatus == 410,
          "配额维护用例：cv11 旧清理写墓碑");

    // cv24 新路径：墓碑与计数递减同批，只由修改后的公共入口提交。
    EngineResult purge = engine.lineagePurgeQuery(
        strProject, strQueryA, Json{{"expected_revision", 1}, {"reason", "配额恢复"}},
        strUserId, strSession, "purge-quota-1");
    check(purge.m_nStatus == 200, "配额维护用例：cv24 清理报告 200");
    check(readMetaJsonForTest(engine, "lineage/quota/" + encodeSegment(strProject))
                  .value("reports", uint64_t{0}) == 1,
          "配额维护用例：cv24 purge 同批递减 reports");
    // 同键同请求重放：命中 cv24 同批回执，返回首次响应且不再次递减。
    EngineResult purgeReplay = engine.lineagePurgeQuery(
        strProject, strQueryA, Json{{"expected_revision", 1}, {"reason", "配额恢复"}},
        strUserId, strSession, "purge-quota-1");
    check(purgeReplay.m_nStatus == 200 && purgeReplay.m_jsBody.value("replayed", false),
          "配额维护用例：同键同请求命中 cv24 回执");
    check(readMetaJsonForTest(engine, "lineage/quota/" + encodeSegment(strProject))
                  .value("reports", uint64_t{0}) == 1,
          "配额维护用例：回执重放不再次递减");
    EngineResult purgeAgain = engine.lineagePurgeQuery(
        strProject, strQueryA, Json{{"expected_revision", 1}, {"reason", "重复清理"}},
        strUserId, strSession, "purge-quota-2");
    check(purgeAgain.m_nStatus == 409 &&
              purgeAgain.m_jsBody["error"].value("code", "") == "invalid_state",
          "配额维护用例：重复清理被拒");
    check(readMetaJsonForTest(engine, "lineage/quota/" + encodeSegment(strProject))
                  .value("reports", uint64_t{0}) == 1,
          "配额维护用例：重复清理不再次递减");

    // 旧墓碑造成的虚高：把计数改成 7，并保留 active_imports=4。
    check(engine.metaForTest().putGeneric(
              MetaState::cfMeta(), "lineage/quota/" + encodeSegment(strProject),
              sp::dumpJson(sp::Json{{"reports", 7}, {"active_imports", 4}})),
          "配额维护用例：构造历史虚高计数");
    sp::Json jsReconcile = sp::parseJsonStrict(
        applyLineageInternalForTest(
            engine,
            cmd::encodeLineageReconcileReportQuota(strProject, "2026-11-28T00:00:00Z",
                                                   "legacy overcount"),
            strProject),
        "reconcile result");
    check(jsReconcile.value("ok", false) &&
              jsReconcile["response"].value("complete", false),
          "配额维护用例：单页校正完成");
    sp::Json jsQuota = readMetaJsonForTest(engine, "lineage/quota/" + encodeSegment(strProject));
    check(jsQuota.value("reports", uint64_t{0}) == 0,
          "配额维护用例：校正为逻辑可见报告数（两份墓碑均不计）");
    check(jsQuota.value("active_imports", uint64_t{0}) == 4,
          "配额维护用例：校正保留 active_imports");
    check(!readMetaJsonForTest(engine, "lineage/quota_reconcile/" + encodeSegment(strProject))
               .empty(),
          "配额维护用例：写入一次性校正标记");

    // 已校正后再次请求：不重扫、不覆盖后续计数。
    check(engine.metaForTest().putGeneric(
              MetaState::cfMeta(), "lineage/quota/" + encodeSegment(strProject),
              sp::dumpJson(sp::Json{{"reports", 2}, {"active_imports", 4}})),
          "配额维护用例：模拟后续增量");
    sp::Json jsReplay = sp::parseJsonStrict(
        applyLineageInternalForTest(
            engine,
            cmd::encodeLineageReconcileReportQuota(strProject, "2026-11-28T00:00:01Z", "again"),
            strProject),
        "reconcile replay");
    check(jsReplay.value("ok", false) &&
              jsReplay["response"].value("already_reconciled", false),
          "配额维护用例：已校正标记使重复请求幂等");
    check(readMetaJsonForTest(engine, "lineage/quota/" + encodeSegment(strProject))
                  .value("reports", uint64_t{0}) == 2,
          "配额维护用例：重复校正不覆盖后续增量");

    // 校正 DONE 后：迟到的 cv11 清理必须被拒，报告保持可见；cv24 用同一调用方 key
    // 清理不同报告必须按项目+报告隔离，不能命中上一份报告的回执。
    EngineResult traceC = engine.lineageQuery(
        strProject, "IMPACT", Json{{"root", jsPackage["subject"]}}, strUserId, strSession);
    check(traceC.m_nStatus == 200, "配额维护用例：发布第三份报告");
    const std::string strQueryC =
        traceC.m_nStatus == 200 ? traceC.m_jsBody.value("query_id", std::string()) : std::string();
    sp::Json jsLateLegacy = sp::parseJsonStrict(
        applyLineageUserForTest(
            engine,
            cmd::encodeLineageQueryPurge(strProject, strQueryC, 1, "late legacy",
                                         "2026-11-28T00:00:03Z"),
            strProject, strUserId, strSession, "data.manage"),
        "late legacy purge");
    check(jsLateLegacy.value("code", "") == "lineage_purge_upgrade_required",
          "配额维护用例：校正 DONE 后迟到 cv11 清理被拒");
    check(engine.lineageGetQuery(strProject, strQueryC, 50, std::string()).m_nStatus == 200,
          "配额维护用例：迟到 cv11 清理不写墓碑");
    EngineResult purgeC = engine.lineagePurgeQuery(
        strProject, strQueryC, Json{{"expected_revision", 1}, {"reason", "范围隔离"}},
        strUserId, strSession, "purge-quota-1");
    check(purgeC.m_nStatus == 200, "配额维护用例：同 key 不同报告按范围隔离并成功");
    check(readMetaJsonForTest(engine, "lineage/quota/" + encodeSegment(strProject))
                  .value("reports", uint64_t{0}) == 2,
          "配额维护用例：第三份报告清理后计数递减");

    // 损坏配额 fail closed：不猜 0、不写墓碑。先发布第四份报告作为清理目标。
    EngineResult traceD = engine.lineageQuery(
        strProject, "IMPACT", Json{{"root", jsConversion["subject"]}}, strUserId, strSession);
    check(traceD.m_nStatus == 200, "配额维护用例：发布第四份报告");
    const std::string strQueryD =
        traceD.m_nStatus == 200 ? traceD.m_jsBody.value("query_id", std::string()) : std::string();
    check(engine.metaForTest().putGeneric(
              MetaState::cfMeta(), "lineage/quota/" + encodeSegment(strProject), "not-json"),
          "配额维护用例：构造损坏配额");
    sp::Json jsCorrupt = sp::parseJsonStrict(
        applyLineageInternalForTest(
            engine,
            cmd::encodeLineageReconcileReportQuota(strProject, "2026-11-28T00:00:02Z", "corrupt"),
            strProject),
        "reconcile corrupt");
    check(!jsCorrupt.value("ok", true) &&
              jsCorrupt.value("code", "") == "lineage_quota_corrupt",
          "配额维护用例：损坏配额校正被确定性拒绝");
    check(engine.lineagePurgeQuery(
              strProject, strQueryD, Json{{"expected_revision", 1}, {"reason", "损坏配额"}},
              strUserId, strSession, "purge-corrupt")
                  .m_nStatus == 500,
          "配额维护用例：损坏配额 purge 失败");
    check(engine.lineageGetQuery(strProject, strQueryD, 50, std::string()).m_nStatus == 200,
          "配额维护用例：损坏配额下报告未被误清理");
    engine.stop();
}

void testLineageReconcilePagingReplay(const fs::path &pathRoot) {
    using namespace sp::engine;
    const fs::path pathDb = pathRoot / "lineage-maint-reconcile-page";
    fs::remove_all(pathDb);
    sp::Config config = makeEngineConfig(pathDb);
    config.m_strNodeId = "node-1";
    config.m_vClusterNodes = {"node-1"};
    DistributedEngine engine(config, manualMetricsComponentsForTest());
    check(engine.start(), "校正分页用例：引擎启动");
    waitEngineLeader(engine, "校正分页用例");
    const std::string strProject = "22222222222222222222222222222222";
    const std::string strUserId = "lineage-page-admin";
    const std::string strSession = std::string(64, 'f');
    check(seedLineageAdminSessionForTest(engine, strProject, strUserId, strSession),
          "校正分页用例：管理员会话就绪");
    constexpr int kTotal = 1025;
    constexpr int kPurged = 5;
    for (int nIndex = 0; nIndex < kTotal; ++nIndex) {
        char szId[33] = {0};
        std::snprintf(szId, sizeof(szId), "%032x", nIndex);
        const std::string strKey = "lineage/query/" + encodeSegment(strProject) + "/" + szId;
        check(engine.metaForTest().putGeneric(
                  MetaState::cfMeta(), strKey,
                  sp::dumpJson(sp::Json{{"schema_version", 1},
                                        {"query_id", std::string(szId)},
                                        {"revision", 1},
                                        {"purged", nIndex < kPurged}})),
              "校正分页用例：预置报告记录");
    }
    check(engine.metaForTest().putGeneric(
              MetaState::cfMeta(), "lineage/quota/" + encodeSegment(strProject),
              sp::dumpJson(sp::Json{{"reports", 9999}, {"active_imports", 7}})),
          "校正分页用例：预置虚高配额");

    sp::Json jsPage1 = sp::parseJsonStrict(
        applyLineageInternalAtIndexForTest(
            engine,
            cmd::encodeLineageReconcileReportQuota(strProject, "2026-11-28T00:00:00Z", "page1"),
            strProject, 9000),
        "page1");
    check(jsPage1.value("ok", false) &&
              !jsPage1["response"].value("complete", true) &&
              jsPage1["response"].value("scanned", uint64_t{0}) == 1024,
          "校正分页用例：第一页 1024 键、未完成");
    check(readMetaJsonForTest(engine, "lineage/quota/" + encodeSegment(strProject))
                  .value("reports", uint64_t{0}) == 9999,
          "校正分页用例：分页期间不改 reports");
    sp::Json jsMarker = readMetaJsonForTest(
        engine, "lineage/quota_reconcile/" + encodeSegment(strProject));
    check(jsMarker.value("state", "") == "IN_PROGRESS" &&
              jsMarker.value("apply_index", uint64_t{0}) == 9000,
          "校正分页用例：标记 IN_PROGRESS 并记录 apply 索引");

    // 分页间插入 cv11 purge：必须被围栏拒绝，报告保持可见。
    char szTarget[33] = {0};
    std::snprintf(szTarget, sizeof(szTarget), "%032x", kPurged + 10);
    sp::Json jsInterposed = sp::parseJsonStrict(
        applyLineageUserAtIndexForTest(
            engine,
            cmd::encodeLineageQueryPurge(strProject, std::string(szTarget), 1, "interposed",
                                         "2026-11-28T00:00:01Z"),
            strProject, strUserId, strSession, "data.manage", 9001),
        "interposed legacy purge");
    check(jsInterposed.value("code", "") == "lineage_quota_reconciling",
          "校正分页用例：分页间 cv11 purge 被围栏");
    check(!readMetaJsonForTest(engine, "lineage/query/" + encodeSegment(strProject) + "/" +
                                           std::string(szTarget))
               .value("purged", true),
          "校正分页用例：被围栏报告原始记录仍未标记 purged");

    // 同一 apply 索引重放第一页：不得再推进一页。
    sp::Json jsPage1Replay = sp::parseJsonStrict(
        applyLineageInternalAtIndexForTest(
            engine,
            cmd::encodeLineageReconcileReportQuota(strProject, "2026-11-28T00:00:00Z", "page1"),
            strProject, 9000),
        "page1 replay");
    check(jsPage1Replay.value("ok", false) &&
              jsPage1Replay["response"].value("replayed", false),
          "校正分页用例：同索引重放第一页幂等");
    jsMarker = readMetaJsonForTest(engine,
                                   "lineage/quota_reconcile/" + encodeSegment(strProject));
    check(jsMarker.value("scanned", uint64_t{0}) == 1024 &&
              jsMarker.value("state", "") == "IN_PROGRESS",
          "校正分页用例：重放不重复推进分页");

    sp::Json jsPage2 = sp::parseJsonStrict(
        applyLineageInternalAtIndexForTest(
            engine,
            cmd::encodeLineageReconcileReportQuota(strProject, "2026-11-28T00:00:02Z", "page2"),
            strProject, 9002),
        "page2");
    check(jsPage2.value("ok", false) &&
              jsPage2["response"].value("complete", false) &&
              jsPage2["response"].value("reports", uint64_t{0}) ==
                  static_cast<uint64_t>(kTotal - kPurged),
          "校正分页用例：第二页完成并给出逻辑可见数");
    sp::Json jsQuota = readMetaJsonForTest(engine,
                                           "lineage/quota/" + encodeSegment(strProject));
    check(jsQuota.value("reports", uint64_t{0}) ==
              static_cast<uint64_t>(kTotal - kPurged) &&
              jsQuota.value("active_imports", uint64_t{0}) == 7,
          "校正分页用例：完成后写精确计数并保留 active_imports");
    sp::Json jsPage2Replay = sp::parseJsonStrict(
        applyLineageInternalAtIndexForTest(
            engine,
            cmd::encodeLineageReconcileReportQuota(strProject, "2026-11-28T00:00:02Z", "page2"),
            strProject, 9002),
        "page2 replay");
    check(jsPage2Replay.value("ok", false) &&
              jsPage2Replay["response"].value("replayed", false),
          "校正分页用例：同索引重放完成页幂等");
    check(readMetaJsonForTest(engine, "lineage/quota/" + encodeSegment(strProject))
                  .value("reports", uint64_t{0}) ==
              static_cast<uint64_t>(kTotal - kPurged),
          "校正分页用例：完成页重放不覆盖计数");
    engine.stop();
}

void testLineageMaintenanceLease(const fs::path &pathRoot) {
    using namespace sp::engine;
    const fs::path pathDb = pathRoot / "lineage-maint-lease";
    fs::remove_all(pathDb);
    sp::Config config = makeEngineConfig(pathDb);
    config.m_strNodeId = "node-1";
    config.m_vClusterNodes = {"node-1"};
    DistributedEngine engine(config, manualMetricsComponentsForTest());
    check(engine.start(), "租约维护用例：引擎启动");
    waitEngineLeader(engine, "租约维护用例");
    const std::string strProject = "11111111111111111111111111111111";
    const std::string strImport = std::string(32, 'c');
    Json jsTask = {{"import_id", strImport},
                   {"state", "QUEUED"},
                   {"attempt", 0},
                   {"created_at", "2026-11-28T00:00:00Z"},
                   {"revision", 0}};
    sp::Json jsEnqueue = sp::parseJsonStrict(
        applyLineageInternalForTest(
            engine,
            cmd::encodeLineageImportState(strProject, strImport, "enqueue", jsTask, Json(),
                                          Json(), 0),
            strProject),
        "enqueue");
    check(jsEnqueue.value("ok", false), "租约维护用例：入队成功");
    Json jsClaim = {{"import_id", strImport},
                    {"project_id", strProject},
                    {"state", "RUNNING"},
                    {"attempt", 0},
                    {"now_ms", uint64_t{1000000}},
                    {"started_at", "2026-11-28T00:00:01Z"}};
    check(sp::parseJsonStrict(
              applyLineageInternalForTest(
                  engine,
                  cmd::encodeLineageImportState(strProject, strImport, "claim", jsClaim, Json(),
                                                Json(), 1),
                  strProject),
              "claim")
              .value("ok", false),
          "租约维护用例：cv11 claim 成功（租约 60s）");
    const std::string strMetaKey = "lineage/import_meta/" + encodeSegment(strProject) + "/" +
                                   strImport;
    sp::Json jsMeta = readMetaJsonForTest(engine, strMetaKey);
    check(jsMeta.value("epoch", uint64_t{0}) == 2 && jsMeta.value("attempt", uint64_t{0}) == 1 &&
              jsMeta.value("lease_until_ms", uint64_t{0}) == 1060000,
          "租约维护用例：claim 写入 epoch/attempt/60s 租约");

    sp::Json jsRenew = sp::parseJsonStrict(
        applyLineageInternalForTest(
            engine,
            cmd::encodeLineageRenewImportLease(strProject, strImport, 2, 1, 5, 1030000,
                                               120000),
            strProject),
        "renew");
    check(jsRenew.value("ok", false), "租约维护用例：cv24 续期成功");
    jsMeta = readMetaJsonForTest(engine, strMetaKey);
    check(jsMeta.value("lease_until_ms", uint64_t{0}) == 1150000 &&
              jsMeta.value("lease_renew_count", uint64_t{0}) == 1 &&
              jsMeta.value("lease_term", uint64_t{0}) == 5,
          "租约维护用例：续期写 120s 新截止与计数");
    sp::Json jsRenewReplay = sp::parseJsonStrict(
        applyLineageInternalForTest(
            engine,
            cmd::encodeLineageRenewImportLease(strProject, strImport, 2, 1, 5, 1030000,
                                               120000),
            strProject),
        "renew replay");
    check(jsRenewReplay.value("ok", false) &&
              jsRenewReplay["response"].value("replayed", false),
          "租约维护用例：同命令重放幂等");
    check(readMetaJsonForTest(engine, strMetaKey).value("lease_renew_count", uint64_t{0}) == 1,
          "租约维护用例：重放不重复累加续期次数");

    sp::Json jsStaleTerm = sp::parseJsonStrict(
        applyLineageInternalForTest(
            engine,
            cmd::encodeLineageRenewImportLease(strProject, strImport, 2, 1, 4, 1040000,
                                               120000),
            strProject),
        "stale term");
    check(jsStaleTerm.value("code", "") == "lineage_stale_term",
          "租约维护用例：低任期续期被拒");
    check(sp::parseJsonStrict(
              applyLineageInternalForTest(
                  engine,
                  cmd::encodeLineageRenewImportLease(strProject, strImport, 2, 1, 5, 1100000,
                                                     120000),
                  strProject),
              "renew 2")
              .value("ok", false),
          "租约维护用例：第二次续期成功");
    sp::Json jsNotExtended = sp::parseJsonStrict(
        applyLineageInternalForTest(
            engine,
            cmd::encodeLineageRenewImportLease(strProject, strImport, 2, 1, 5, 1040000,
                                               120000),
            strProject),
        "not extended");
    check(jsNotExtended.value("code", "") == "lineage_lease_not_extended",
          "租约维护用例：不严格延长即拒绝");
    check(sp::parseJsonStrict(
              applyLineageInternalForTest(
                  engine,
                  cmd::encodeLineageRenewImportLease(strProject, strImport, 2, 1, 5, 1130000,
                                                     120000),
                  strProject),
              "renew 3")
              .value("ok", false),
          "租约维护用例：第三次续期成功");
    sp::Json jsExhausted = sp::parseJsonStrict(
        applyLineageInternalForTest(
            engine,
            cmd::encodeLineageRenewImportLease(strProject, strImport, 2, 1, 5, 1140000,
                                               120000),
            strProject),
        "renew exhausted");
    check(jsExhausted.value("code", "") == "lineage_lease_exhausted",
          "租约维护用例：续期次数耗尽被拒");
    sp::Json jsExpired = sp::parseJsonStrict(
        applyLineageInternalForTest(
            engine,
            cmd::encodeLineageRenewImportLease(strProject, strImport, 2, 1, 5, 1250000,
                                               120000),
            strProject),
        "renew expired");
    check(jsExpired.value("code", "") == "lineage_lease_expired",
          "租约维护用例：now == deadline 即过期（与 claim 边界一致）");

    // 第二个任务：验证终结命令的签发截止时间/任期围栏。
    const std::string strImport2 = std::string(32, 'd');
    Json jsTask2 = jsTask;
    jsTask2["import_id"] = strImport2;
    check(sp::parseJsonStrict(
              applyLineageInternalForTest(
                  engine,
                  cmd::encodeLineageImportState(strProject, strImport2, "enqueue", jsTask2,
                                                Json(), Json(), 0),
                  strProject),
              "enqueue2")
              .value("ok", false),
          "租约维护用例：第二个任务入队");
    Json jsClaim2 = jsClaim;
    jsClaim2["import_id"] = strImport2;
    jsClaim2["now_ms"] = uint64_t{2000000};
    check(sp::parseJsonStrict(
              applyLineageInternalForTest(
                  engine,
                  cmd::encodeLineageImportState(strProject, strImport2, "claim", jsClaim2, Json(),
                                                Json(), 1),
                  strProject),
              "claim2")
              .value("ok", false),
          "租约维护用例：第二个任务领取");
    check(sp::parseJsonStrict(
              applyLineageInternalForTest(
                  engine,
                  cmd::encodeLineageRenewImportLease(strProject, strImport2, 2, 1, 7, 2030000,
                                                     120000),
                  strProject),
              "renew2")
              .value("ok", false),
          "租约维护用例：第二个任务续期");
    Json jsFinal = jsTask2;
    jsFinal["state"] = "FAILED";
    jsFinal["attempt"] = 1;
    jsFinal["completed_at"] = "2026-11-28T00:00:03Z";
    const auto fnComplete = [&](uint64_t u64Deadline, uint64_t u64Now) {
        return sp::parseJsonStrict(
            applyLineageInternalForTest(
                engine,
                cmd::encodeLineageCompleteImportLease(strProject, strImport2, "fail", jsFinal,
                                                      Json(), Json(), 2, 1, 7, u64Deadline,
                                                      u64Now),
                strProject),
            "complete");
    };
    check(fnComplete(999, 2100000).value("code", "") == "lineage_lease_revision_conflict",
          "租约维护用例：签发截止时间不符被拒");
    check(fnComplete(2150000, 2150000).value("code", "") == "lineage_lease_expired",
          "租约维护用例：终结时 now == deadline 即过期");
    sp::Json jsDone = fnComplete(2150000, 2100000);
    check(jsDone.value("ok", false), "租约维护用例：带围栏的终结成功");
    check(readMetaJsonForTest(engine, "lineage/import/" + encodeSegment(strProject) + "/" +
                                           strImport2)
                  .value("state", "") == "FAILED",
          "租约维护用例：终结推进到 FAILED");
    sp::Json jsDoneReplay = fnComplete(2150000, 2100000);
    check(jsDoneReplay.value("code", "") == "lineage_invalid_state",
          "租约维护用例：终结重放为确定性业务拒绝（实际 " +
              jsDoneReplay.value("code", "") + "）");
    engine.stop();
}

void testLineageMaintenanceReclaim(const fs::path &pathRoot) {
    using namespace sp::engine;
    using namespace sp::engine::lineage;
    const fs::path pathDb = pathRoot / "lineage-maint-reclaim";
    fs::remove_all(pathDb);
    sp::Config config = makeEngineConfig(pathDb);
    config.m_strNodeId = "node-1";
    config.m_vClusterNodes = {"node-1"};
    DistributedEngine engine(config, manualMetricsComponentsForTest());
    check(engine.start(), "代回收用例：引擎启动");
    waitEngineLeader(engine, "代回收用例");
    const std::string strProject = "11111111111111111111111111111111";
    const std::string strUserId = "lineage-reclaim-admin";
    const std::string strSession = std::string(64, 'e');
    check(seedLineageAdminSessionForTest(engine, strProject, strUserId, strSession),
          "代回收用例：管理员会话就绪");
    check(engine.lineageAdmin(true, 0, int64_t{1760000000000}, strUserId, strSession).m_nStatus ==
              200,
          "代回收用例：启用血缘");
    Json jsConversion = makeConversionFactWithLinks(2);
    std::string strError;
    check(normalizeNativeFact(jsConversion, strError), "代回收用例：事实规范化");
    check(engine.lineageIngest(strProject, {jsConversion}).m_nStatus == 200,
          "代回收用例：登记事实");

    // 三次真实重建：active 依次 2、3、4，building/<2..4> 为各次 finish 后的 staging 副本。
    for (int nRebuild = 1; nRebuild <= 3; ++nRebuild) {
        const std::string strId(32, static_cast<char>('a' + nRebuild));
        const std::string strNow = "2026-11-28T00:00:0" + std::to_string(nRebuild) + "Z";
        check(sp::parseJsonStrict(
                  applyLineageInternalForTest(
                      engine,
                      cmd::encodeLineageRebuildPhase(strProject, strId, "prepare", 0, 0, strNow),
                      strProject),
              "prepare")
                  .value("ok", false),
              "代回收用例：重建 prepare");
        check(sp::parseJsonStrict(
                  applyLineageInternalForTest(
                      engine,
                      cmd::encodeLineageRebuildPhase(strProject, strId, "process", 0, 200, strNow),
                      strProject),
              "process")
                  .value("ok", false),
              "代回收用例：重建 process");
        check(sp::parseJsonStrict(
                  applyLineageInternalForTest(
                      engine,
                      cmd::encodeLineageRebuildPhase(strProject, strId, "finish", 0, 0, strNow),
                      strProject),
              "finish")
                  .value("ok", false),
              "代回收用例：重建 finish");
    }
    const std::string strGenKey = "lineage/generation/" + encodeSegment(strProject);
    check(readMetaJsonForTest(engine, strGenKey).value("active", uint64_t{0}) == 4,
          "代回收用例：三次重建后 active=4");
    for (uint64_t u64Gen = 2; u64Gen <= 4; ++u64Gen) {
        check(!engine.metaForTest()
                   .scanGeneric(MetaState::cfMeta(),
                                LineageStore::buildingPrefix(strProject, u64Gen))
                   .empty(),
              "代回收用例：staging 副本存在 gen=" + std::to_string(u64Gen));
    }

    // 在途查询线程：回收 staging 期间持续读取 canonical 图，必须全部 200。
    std::atomic<int> nQueryOk{0};
    std::atomic<bool> bQueryStop{false};
    std::thread queryThread([&]() {
        while (!bQueryStop.load()) {
            EngineResult result = engine.lineageQuery(
                strProject, "TRACE", Json{{"root", jsConversion["subject"]}}, strUserId,
                strSession);
            if (result.m_nStatus == 200) {
                ++nQueryOk;
            }
        }
    });

    const auto fnReclaimAt = [&](uint64_t u64Gen, uint64_t u64MaxKeys, uint64_t u64Index) {
        return sp::parseJsonStrict(
            applyLineageInternalAtIndexForTest(
                engine,
                cmd::encodeLineageReclaimGeneration(strProject, u64Gen, 4, 0, 1, u64MaxKeys,
                                                    "2026-11-28T00:01:00Z"),
                strProject, u64Index),
            "reclaim");
    };
    bool bAllReclaimOk = true;
    sp::Json jsGen1 = fnReclaimAt(1, 512, 9000);
    bAllReclaimOk = bAllReclaimOk && jsGen1.value("ok", false) &&
                    jsGen1["response"].value("fully_reclaimed", false);
    const size_t nGen2Before = engine.metaForTest()
                                   .scanGeneric(MetaState::cfMeta(),
                                                LineageStore::buildingPrefix(strProject, 2))
                                   .size();
    check(nGen2Before > 1, "代回收用例：gen2 staging 多键");
    sp::Json jsPartial = fnReclaimAt(2, 1, 9001);
    check(jsPartial.value("ok", false) &&
              !jsPartial["response"].value("fully_reclaimed", true) &&
              jsPartial["response"].value("reclaimed", uint64_t{0}) == 1,
          "代回收用例：单键上限产生部分回收");
    check(engine.metaForTest()
                  .scanGeneric(MetaState::cfMeta(),
                               LineageStore::buildingPrefix(strProject, 2))
                  .size() == nGen2Before - 1,
          "代回收用例：部分回收只删一页");
    // 同一 apply 索引重放：不得从 prefix 头再删下一页。
    sp::Json jsPartialReplay = fnReclaimAt(2, 1, 9001);
    check(jsPartialReplay.value("ok", false) &&
              jsPartialReplay["response"].value("replayed", false) &&
              jsPartialReplay["response"].value("reclaimed", uint64_t{1}) == 0,
          "代回收用例：部分页同索引重放幂等");
    check(engine.metaForTest()
                  .scanGeneric(MetaState::cfMeta(),
                               LineageStore::buildingPrefix(strProject, 2))
                  .size() == nGen2Before - 1,
          "代回收用例：部分页重放不再删除");
    sp::Json jsGen2 = fnReclaimAt(2, 512, 9002);
    bAllReclaimOk = bAllReclaimOk && jsGen2.value("ok", false) &&
                    jsGen2["response"].value("fully_reclaimed", false);
    sp::Json jsGen3 = fnReclaimAt(3, 512, 9003);
    bAllReclaimOk = bAllReclaimOk && jsGen3.value("ok", false) &&
                    jsGen3["response"].value("fully_reclaimed", false);
    sp::Json jsGen4 = fnReclaimAt(4, 512, 9004);
    bAllReclaimOk = bAllReclaimOk && jsGen4.value("ok", false) &&
                    jsGen4["response"].value("fully_reclaimed", false);
    bQueryStop.store(true);
    queryThread.join();
    check(bAllReclaimOk, "代回收用例：1..4 连续回收成功（含 active staging）");
    check(nQueryOk.load() > 0, "代回收用例：回收期间在途查询成功");
    for (uint64_t u64Gen = 2; u64Gen <= 4; ++u64Gen) {
        check(engine.metaForTest()
                  .scanGeneric(MetaState::cfMeta(),
                               LineageStore::buildingPrefix(strProject, u64Gen))
                  .empty(),
              "代回收用例：staging 副本已删除 gen=" + std::to_string(u64Gen));
    }
    check(!engine.metaForTest()
               .scanGeneric(MetaState::cfMeta(), "lineage/entity/" + encodeSegment(strProject) +
                                                     "/")
               .empty(),
          "代回收用例：canonical 实体键保留");
    check(!readMetaJsonForTest(engine, "lineage/generation_reclaim/" + encodeSegment(strProject))
               .empty(),
          "代回收用例：独立回收游标已写入");
    check(!readMetaJsonForTest(engine, "lineage/rebuild_fence/" + encodeSegment(strProject))
               .empty(),
          "代回收用例：cv24 重建围栏标记已写入");
    check(engine.lineageQuery(strProject, "TRACE", Json{{"root", jsConversion["subject"]}},
                              strUserId, strSession)
                  .m_nStatus == 200,
          "代回收用例：回收后查询仍成功");

    sp::Json jsReplay = sp::parseJsonStrict(
        applyLineageInternalForTest(
            engine,
            cmd::encodeLineageReclaimGeneration(strProject, 3, 4, 0, 1, 512,
                                                "2026-11-28T00:01:01Z"),
            strProject),
        "reclaim replay");
    check(jsReplay.value("ok", false) &&
              jsReplay["response"].value("reclaimed", uint64_t{1}) == 0,
          "代回收用例：已回收代号重放幂等");
    // 围栏生效后，已完成任务的 finish/process 重放被拒，不能消费已回收的 staging。
    const std::string strDoneId(32, 'd');
    check(sp::parseJsonStrict(
              applyLineageInternalForTest(
                  engine,
                  cmd::encodeLineageRebuildPhase(strProject, strDoneId, "finish", 0, 0,
                                                 "2026-11-28T00:01:02Z"),
                  strProject),
              "stale finish")
              .value("code", "") == "lineage_invalid_state",
          "代回收用例：标记后旧 finish 被拒");
    engine.stop();
}

// 分阶段在线重建与并发 ingest 交错：prepare 后只处理一页，building 在途时登记新事实
// （双写 active 与 building 代），追平剩余页后切换。再注入一次批写失败，验证 finish
// 整批失败、active/building 保持可恢复；重试 finish 后原子切换，新事实仍可查询。
void testLineageRebuildInterleavedIngest(const fs::path &pathRoot) {
    using namespace sp::engine;
    using namespace sp::engine::lineage;
    const fs::path pathDb = pathRoot / "lineage-rebuild-interleaved";
    fs::remove_all(pathDb);
    sp::Config config = makeEngineConfig(pathDb);
    config.m_strNodeId = "node-1";
    config.m_vClusterNodes = {"node-1"};
    DistributedEngine engine(config, manualMetricsComponentsForTest());
    check(engine.start(), "重建交错用例：引擎启动");
    waitEngineLeader(engine, "重建交错用例");
    const std::string strProject = "11111111111111111111111111111111";
    const std::string strUserId = "lineage-rebuild-admin";
    const std::string strSession = std::string(64, 'c');
    check(seedLineageAdminSessionForTest(engine, strProject, strUserId, strSession),
          "重建交错用例：管理员会话就绪");
    check(engine.lineageAdmin(true, 0, int64_t{1760000000000}, strUserId, strSession).m_nStatus ==
              200,
          "重建交错用例：启用血缘");

    Json jsFirst = makeConversionFactWithLinks(1);
    Json jsSecond = makeDerivedConversionFact(std::string(32, 'a'), sha('d'), false);
    Json jsThird = makePackageFact();
    std::string strError;
    check(normalizeNativeFact(jsFirst, strError) && normalizeNativeFact(jsSecond, strError) &&
              normalizeNativeFact(jsThird, strError),
          "重建交错用例：事实规范化");
    EngineResult ingested = engine.lineageIngest(strProject, {jsFirst, jsSecond});
    check(ingested.m_nStatus == 200, "重建交错用例：登记初始两条事实");

    const std::string strGenKey = "lineage/generation/" + encodeSegment(strProject);
    const uint64_t u64ActiveBefore =
        readMetaJsonForTest(engine, strGenKey).value("active", uint64_t{1});
    check(u64ActiveBefore == 1, "重建交错用例：初始 active=1");

    const std::string strRebuildId(32, '7');
    const std::string strNow = "2026-12-07T00:00:00Z";
    sp::Json jsPrepare = sp::parseJsonStrict(
        applyLineageInternalForTest(
            engine,
            cmd::encodeLineageRebuildPhase(strProject, strRebuildId, "prepare", 0, 0, strNow),
            strProject),
        "prepare");
    check(jsPrepare.value("ok", false),
          "重建交错用例：prepare 成功：" + sp::dumpJson(jsPrepare));
    const uint64_t u64Building = jsPrepare["response"].value("building", uint64_t{0});
    check(u64Building == u64ActiveBefore + 1, "重建交错用例：building = active + 1");
    sp::Json jsGenBuilding = readMetaJsonForTest(engine, strGenKey);
    check(jsGenBuilding.value("active", uint64_t{0}) == u64ActiveBefore &&
              jsGenBuilding.value("building", uint64_t{0}) == u64Building,
          "重建交错用例：prepare 只置 building，不改 active");

    // 只处理一页（batch=1）：两条初始事实中仅第一条进入 staging。
    sp::Json jsProcess1 = sp::parseJsonStrict(
        applyLineageInternalForTest(
            engine,
            cmd::encodeLineageRebuildPhase(strProject, strRebuildId, "process", 0, 1, strNow),
            strProject),
        "process page 1");
    check(jsProcess1.value("ok", false),
          "重建交错用例：首批 process 成功：" + sp::dumpJson(jsProcess1));
    check(jsProcess1["response"].value("builder_cursor", uint64_t{0}) == 1,
          "重建交错用例：首批只消费一页");
    check(!jsProcess1["response"].value("builder_done", false),
          "重建交错用例：仍有剩余页待处理");

    // building 在途时登记第三条事实：必须同时写 canonical 与 building 代。
    EngineResult thirdIngested = engine.lineageIngest(strProject, {jsThird});
    check(thirdIngested.m_nStatus == 200,
          "重建交错用例：building 在途时登记交错事实");
    const std::string strThirdNodeId = nodeId(strProject, jsThird["subject"]);
    const std::string strThirdStagingKey =
        LineageStore::buildingEntityKey(strProject, u64Building, strThirdNodeId);
    sp::Json jsThirdStaging = readMetaJsonForTest(engine, strThirdStagingKey);
    check(!jsThirdStaging.empty() &&
              jsThirdStaging.value("ref", Json::object()) == jsThird["subject"],
          "重建交错用例：交错事实双写进 building 代");
    const std::string strThirdCanonicalKey = LineageStore::entityKey(strProject, strThirdNodeId);
    check(readMetaJsonForTest(engine, strThirdCanonicalKey)
                  .value("generation", uint64_t{0}) == u64ActiveBefore,
          "重建交错用例：交错事实同时写进当前 active 代");

    // 追平剩余页：游标从首批末尾继续，直到 builder_done。
    uint64_t u64Cursor = jsProcess1["response"].value("builder_cursor", uint64_t{0});
    bool bBuilderDone = false;
    for (int nStep = 0; nStep < 8 && !bBuilderDone; ++nStep) {
        sp::Json jsPage = sp::parseJsonStrict(
            applyLineageInternalForTest(
                engine,
                cmd::encodeLineageRebuildPhase(strProject, strRebuildId, "process", u64Cursor, 1,
                                               strNow),
                strProject),
            "process remaining");
        check(jsPage.value("ok", false),
              "重建交错用例：剩余页 process 成功：" + sp::dumpJson(jsPage));
        u64Cursor = jsPage["response"].value("builder_cursor", uint64_t{0});
        bBuilderDone = jsPage["response"].value("builder_done", false);
    }
    check(bBuilderDone, "重建交错用例：剩余页追平");
    check(u64Cursor == 3, "重建交错用例：三页（含交错事实）全部处理");
    check(readMetaJsonForTest(engine, strThirdStagingKey).value("generation", uint64_t{0}) ==
              u64Building,
          "重建交错用例：追平页后交错事实 staging 代已刷新");

    // 注入一次批写失败：finish 必须整批失败，不得半切换。
    metaStateForTest(engine)->failNextBatchForTest();
    sp::Json jsFinishFail = sp::parseJsonStrict(
        applyLineageInternalForTest(
            engine,
            cmd::encodeLineageRebuildPhase(strProject, strRebuildId, "finish", 0, 0, strNow),
            strProject),
        "finish under injected failure");
    check(!jsFinishFail.value("ok", true) &&
              jsFinishFail.value("code", "") == "database_unavailable",
          "重建交错用例：注入批写失败后 finish 失败：" + sp::dumpJson(jsFinishFail));
    sp::Json jsGenFailed = readMetaJsonForTest(engine, strGenKey);
    check(jsGenFailed.value("active", uint64_t{0}) == u64ActiveBefore &&
              jsGenFailed.value("building", uint64_t{0}) == u64Building,
          "重建交错用例：失败后 active 与 building 均保持原值");
    sp::Json jsTaskFailed = readMetaJsonForTest(
        engine, "lineage/maintenance/" + encodeSegment(strProject) + "/" + strRebuildId);
    check(jsTaskFailed.value("state", "") == "RUNNING" &&
              jsTaskFailed.value("building", uint64_t{0}) == u64Building,
          "重建交错用例：失败后可恢复（任务仍 RUNNING 且持有 building）");
    check(readMetaJsonForTest(engine, strThirdCanonicalKey).value("generation", uint64_t{0}) ==
              u64ActiveBefore,
          "重建交错用例：失败后 canonical 未混入 staging 代");

    // 重试 finish：原子切换 active 并清空 building。
    sp::Json jsFinish = sp::parseJsonStrict(
        applyLineageInternalForTest(
            engine,
            cmd::encodeLineageRebuildPhase(strProject, strRebuildId, "finish", 0, 0, strNow),
            strProject),
        "finish retry");
    check(jsFinish.value("ok", false),
          "重建交错用例：重试 finish 成功：" + sp::dumpJson(jsFinish));
    sp::Json jsGenFinal = readMetaJsonForTest(engine, strGenKey);
    check(jsGenFinal.value("active", uint64_t{0}) == u64Building,
          "重建交错用例：active 前进到 building 代");
    const auto iterFinalBuilding = jsGenFinal.find("building");
    check(iterFinalBuilding != jsGenFinal.end() && iterFinalBuilding->is_null(),
          "重建交错用例：切换后 building 指针清空");
    check(readMetaJsonForTest(engine, strThirdCanonicalKey).value("generation", uint64_t{0}) ==
              u64Building,
          "重建交错用例：切换后 canonical 使用新代");
    check(readMetaJsonForTest(
              engine, "lineage/maintenance/" + encodeSegment(strProject) + "/" + strRebuildId)
                  .value("state", "") == "COMPLETE",
          "重建交错用例：任务完成");

    // 交错事实在切换后必须仍可查询/追踪。
    EngineResult traceThird = engine.lineageQuery(
        strProject, "TRACE", Json{{"root", jsThird["subject"]}}, strUserId, strSession);
    check(traceThird.m_nStatus == 200,
          "重建交错用例：切换后交错事实可追踪：" +
              (traceThird.m_nStatus == 200 ? std::string("ok")
                                           : sp::dumpJson(traceThird.m_jsBody)));
    EngineResult traceFirst = engine.lineageQuery(
        strProject, "TRACE", Json{{"root", jsFirst["subject"]}}, strUserId, strSession);
    check(traceFirst.m_nStatus == 200, "重建交错用例：切换后初始事实仍可追踪");
    engine.stop();
}

// ---------------------------------------------------------------------------
// 报告配额争用的原生回归：只走公开 engine/Raft 提案路径（lineageQuery /
// lineagePurgeQuery），不以并发直接投喂 apply helper 代替真实提交。
//
// 两个到点：9999/10000。迟到请求在**预检之后、首次提交之前**被测试钩子停住，主线程
// 随后完成另一份发布，把计数推到上限；迟到请求再继续提案，因此它只能由 apply 侧的
// 配额裁决拒绝（429），而不是被预检提前挡下。若删掉 apply 串行裁决，迟到发布会成功落盘，
// 可见报告数变成 10001，用例失败。
//
// 清理侧用两个不同幂等 key 并发清理同一报告：apply 串行只允许一个写墓碑并递减，
// 另一个必须命中已清理状态；随后验证空出的名额能被重新准入。
// ---------------------------------------------------------------------------

namespace {

// 仅本用例使用的提交边界闸门（thread_local 只拦截目标线程，后台维护线程不受影响）。
thread_local bool tlHoldAtNextCommit = false;

struct CommitHoldGate {
    std::mutex m_mtx;
    std::condition_variable m_cv;
    bool m_bHeld = false;
    bool m_bRelease = false;

    void hold() {
        std::unique_lock<std::mutex> lk(m_mtx);
        m_bHeld = true;
        m_cv.notify_all();
        m_cv.wait(lk, [this] { return m_bRelease; });
    }
    bool waitHeld(int nTimeoutMs) {
        std::unique_lock<std::mutex> lk(m_mtx);
        return m_cv.wait_for(lk, std::chrono::milliseconds(nTimeoutMs),
                             [this] { return m_bHeld; });
    }
    void release() {
        std::lock_guard<std::mutex> lk(m_mtx);
        m_bRelease = true;
        m_cv.notify_all();
    }
};

uint64_t readReportQuotaForTest(sp::engine::DistributedEngine &engine,
                                const std::string &strProject) {
    return readMetaJsonForTest(engine, "lineage/quota/" +
                                           sp::engine::encodeSegment(strProject))
        .value("reports", uint64_t{0});
}

struct ReportVisibility {
    uint64_t m_u64Total = 0;
    uint64_t m_u64Visible = 0;
};

ReportVisibility scanReportVisibilityForTest(sp::engine::DistributedEngine &engine,
                                             const std::string &strProject) {
    ReportVisibility visibility;
    const std::string strPrefix =
        "lineage/query/" + sp::engine::encodeSegment(strProject) + "/";
    for (const sp::engine::MetaState::RawEntry &entry :
         engine.metaForTest().scanGenericWithKeys(sp::engine::MetaState::cfMeta(), strPrefix)) {
        ++visibility.m_u64Total;
        try {
            if (!sp::parseJsonStrict(entry.m_strValue, "报告记录").value("purged", false)) {
                ++visibility.m_u64Visible;
            }
        } catch (const std::exception &) {
            // 损坏记录视为可见：让总量断言失败，绝不把读不懂的记录静默算作已清理。
            ++visibility.m_u64Visible;
        }
    }
    return visibility;
}

}  // namespace

void testLineageReportQuotaContention(const fs::path &pathRoot) {
    using namespace sp::engine;
    using namespace sp::engine::lineage;
    const fs::path pathDb = pathRoot / "lineage-report-quota-contention";
    fs::remove_all(pathDb);
    sp::Config config = makeEngineConfig(pathDb);
    config.m_strNodeId = "node-1";
    config.m_vClusterNodes = {"node-1"};
    // 闸门先于引擎构造，保证引擎真正停止前钩子引用的对象一直有效；钩子在启动前安装，
    // 避免与后台线程并发写同一个 std::function。
    CommitHoldGate gate;
    DistributedEngine engine(config, manualMetricsComponentsForTest());
    setBeforeVersionedProposeHookForTest(engine, [&gate] {
        if (!tlHoldAtNextCommit) {
            return;
        }
        tlHoldAtNextCommit = false;  // 只在首次提交停一次
        gate.hold();
    });
    check(engine.start(), "配额争用用例：引擎启动");
    waitEngineLeader(engine, "配额争用用例");
    const std::string strProject = "44444444444444444444444444444444";
    const std::string strUserId = "lineage-quota-admin";
    const std::string strSession = std::string(64, 'd');
    check(seedLineageAdminSessionForTest(engine, strProject, strUserId, strSession),
          "配额争用用例：管理员会话就绪");
    check(engine.lineageAdmin(true, 0, int64_t{1760000000000}, strUserId, strSession).m_nStatus ==
              200,
          "配额争用用例：启用血缘");

    Json jsConversion = makeConversionFactWithLinks(1);
    Json jsPackage = makePackageFact();
    std::string strError;
    check(normalizeNativeFact(jsConversion, strError) &&
              normalizeNativeFact(jsPackage, strError),
          "配额争用用例：事实规范化");
    EngineResult ingested = engine.lineageIngest(strProject, {jsConversion, jsPackage});
    check(ingested.m_nStatus == 200, "配额争用用例：登记事实");

    // 预置 9999 条逻辑可见报告（fixture 直写，不经 apply helper），只差一份到上限。
    const std::string strReportPrefix = "lineage/query/" + encodeSegment(strProject) + "/";
    constexpr int kSeedReports = 9999;
    bool bSeeded = true;
    for (int nBase = 0; nBase < kSeedReports && bSeeded; nBase += 512) {
        std::vector<std::pair<std::string, std::string>> vBatch;
        const int nEnd = std::min(kSeedReports, nBase + 512);
        for (int nIndex = nBase; nIndex < nEnd; ++nIndex) {
            char szId[33] = {0};
            std::snprintf(szId, sizeof(szId), "%032x", nIndex);
            vBatch.emplace_back(
                strReportPrefix + szId,
                sp::dumpJson(sp::Json{{"schema_version", 1},
                                      {"query_id", std::string(szId)},
                                      {"revision", 1},
                                      {"purged", false}}));
        }
        bSeeded = engine.metaForTest().putGenericBatch(MetaState::cfMeta(), vBatch);
    }
    check(bSeeded, "配额争用用例：预置 9999 条可见报告");
    check(engine.metaForTest().putGeneric(
              MetaState::cfMeta(), "lineage/quota/" + encodeSegment(strProject),
              sp::dumpJson(sp::Json{{"reports", uint64_t{kSeedReports}},
                                    {"active_imports", uint64_t{0}}})),
          "配额争用用例：预置配额 9999");
    check(readReportQuotaForTest(engine, strProject) == uint64_t{kSeedReports},
          "配额争用用例：配额预置值生效");
    const ReportVisibility beforeContend = scanReportVisibilityForTest(engine, strProject);
    check(beforeContend.m_u64Total == uint64_t{kSeedReports} &&
              beforeContend.m_u64Visible == uint64_t{kSeedReports},
          "配额争用用例：预置可见报告数 9999");

    // 迟到发布先在预检后停住；主线程完成另一份发布把计数推到 10000；迟到请求继续后
    // 只能由 apply 侧拒绝。两条发布使用不同 root，报告内容必不相同。
    EngineResult lateResult;
    std::thread lateThread([&] {
        tlHoldAtNextCommit = true;
        lateResult = engine.lineageQuery(
            strProject, "TRACE", sp::Json{{"root", jsPackage["subject"]}}, strUserId, strSession);
        tlHoldAtNextCommit = false;
    });
    check(gate.waitHeld(30000), "配额争用用例：迟到发布已在预检后、提交前停住");
    EngineResult earlyResult = engine.lineageQuery(
        strProject, "TRACE", sp::Json{{"root", jsConversion["subject"]}}, strUserId, strSession);
    gate.release();
    lateThread.join();

    check(earlyResult.m_nStatus == 200,
          "配额争用用例：先到发布成功(" + std::to_string(earlyResult.m_nStatus) + ")");
    check(lateResult.m_nStatus == 429,
          "配额争用用例：后到发布返回 429(" + std::to_string(lateResult.m_nStatus) + ")");
    check(lateResult.m_jsBody["error"].value("code", "") == "lineage_quota_exceeded",
          "配额争用用例：后到发布命中配额错误码");
    const std::string strWinnerId =
        earlyResult.m_nStatus == 200 ? earlyResult.m_jsBody.value("query_id", std::string())
                                     : std::string();
    check(strWinnerId.size() == 32, "配额争用用例：成功发布报告编号合法");
    check(readReportQuotaForTest(engine, strProject) == uint64_t{10000},
          "配额争用用例：配额恰好到达上限一次");
    const ReportVisibility afterPublish = scanReportVisibilityForTest(engine, strProject);
    check(afterPublish.m_u64Total == uint64_t{10000} &&
              afterPublish.m_u64Visible == uint64_t{10000},
          "配额争用用例：无超限报告落盘（total=" +
              std::to_string(afterPublish.m_u64Total) +
              ", visible=" + std::to_string(afterPublish.m_u64Visible) + "）");
    if (!strWinnerId.empty()) {
        check(engine.lineageGetQuery(strProject, strWinnerId, 0, std::string()).m_nStatus == 200,
              "配额争用用例：成功报告可读");
    }

    if (strWinnerId.size() == 32) {
        // 两个调用方以不同幂等 key 并发清理同一报告：apply 串行，只允许一份递减。
        std::atomic<bool> bPurgeGo{false};
        EngineResult purgeOne;
        EngineResult purgeTwo;
        std::thread purgeThreadOne([&] {
            while (!bPurgeGo.load()) {
                std::this_thread::yield();
            }
            purgeOne = engine.lineagePurgeQuery(
                strProject, strWinnerId,
                sp::Json{{"expected_revision", 1}, {"reason", "并发清理一"}}, strUserId,
                strSession, "purge-contend-one");
        });
        std::thread purgeThreadTwo([&] {
            while (!bPurgeGo.load()) {
                std::this_thread::yield();
            }
            purgeTwo = engine.lineagePurgeQuery(
                strProject, strWinnerId,
                sp::Json{{"expected_revision", 1}, {"reason", "并发清理二"}}, strUserId,
                strSession, "purge-contend-two");
        });
        bPurgeGo.store(true);
        purgeThreadOne.join();
        purgeThreadTwo.join();

        const bool bOneOk = purgeOne.m_nStatus == 200;
        const bool bTwoOk = purgeTwo.m_nStatus == 200;
        check(bOneOk != bTwoOk, "配额争用用例：不同 key 并发清理恰好一个成功");
        const EngineResult &failedPurge = bOneOk ? purgeTwo : purgeOne;
        check(failedPurge.m_nStatus == 409 &&
                  failedPurge.m_jsBody["error"].value("code", "") == "invalid_state",
              "配额争用用例：另一清理调用命中已清理状态");
        check(readReportQuotaForTest(engine, strProject) == uint64_t{9999},
              "配额争用用例：并发清理只递减一次");
        const ReportVisibility afterPurge = scanReportVisibilityForTest(engine, strProject);
        check(afterPurge.m_u64Total == uint64_t{10000} &&
                  afterPurge.m_u64Visible == uint64_t{9999},
              "配额争用用例：清理后可见数为 9999");
        check(engine.lineageGetQuery(strProject, strWinnerId, 0, std::string()).m_nStatus == 410,
              "配额争用用例：被清理报告不可见");

        // 空出一个名额后必须可重新准入：新报告成功，可见数回到上限。
        EngineResult readmitted = engine.lineageQuery(
            strProject, "TRACE", sp::Json{{"root", jsPackage["subject"]}}, strUserId, strSession);
        check(readmitted.m_nStatus == 200,
              "配额争用用例：清理后重新准入成功(" + std::to_string(readmitted.m_nStatus) + ")");
        check(readReportQuotaForTest(engine, strProject) == uint64_t{10000},
              "配额争用用例：重新准入后配额回到上限");
        const ReportVisibility afterReadmit = scanReportVisibilityForTest(engine, strProject);
        check(afterReadmit.m_u64Total == uint64_t{10001} &&
                  afterReadmit.m_u64Visible == uint64_t{10000},
              "配额争用用例：重新准入后可见数仍等于上限");
        check(engine.lineageGetQuery(strProject, strWinnerId, 0, std::string()).m_nStatus == 410,
              "配额争用用例：重新准入不复活已清理报告");
    }
    engine.stop();
    setBeforeVersionedProposeHookForTest(engine, {});
}

// CV45：一次性激活的失败/成功/重放与生产者门控。全部直接投喂 apply，验证：
// - 失败激活不留下 marker、回执或 CV45 水位；
// - 成功激活把 marker+回执+水位 45 同批落盘；
// - 同索引重放不重复推进 revision/水位；
// - 旧 lineage_admin 可关闭 enabled 但不得清除 marker；
// - marker 激活后旧 CV 发布在读取包之前即被拒绝；marker 缺失时 CV45 发布被拒绝；
// - 无关 op / 旧 lineage_admin 带 cv45 必须 halt。
void testCv45AtomicOutboxGate(const fs::path &pathRoot) {
    using namespace sp::engine;
    using namespace sp::engine::lineage;

    const std::string strProject = "22222222222222222222222222222222";
    const std::string strUserId = "cv45-test-admin";
    const std::string strSession = std::string(64, 'c');
    const std::string strFeatureKey = "lineage/feature";

    auto fnActivationCommand = [&](uint64_t u64Expected, const std::string &strKey,
                                   const std::string &strFp) {
        return sp::Json{
            {"op", cmd::kLineageAtomicOutboxActivateV1},
            {"cv", cmd::kAtomicOutboxCommandVersion},
            {"enabled", true},
            {"expected_revision", u64Expected},
            {"atomic_outbox", true},
            {"updated_at", "2026-12-07T00:00:00Z"},
            {"now_ms", int64_t{1765000000000}},
            {"lineage_idempotency",
             sp::Json{{"tenant", "lineage"}, {"key", strKey}, {"fingerprint", strFp}}},
            {"idempotency_tenant", "admin"},
            {"idempotency_key", strKey},
            {"idempotency_fingerprint", strFp}};
    };

    // ---- 失败激活：CAS 不匹配，不留下任何持久证据 ----------------
    {
        const fs::path pathDb = pathRoot / "cv45-activation-fail";
        fs::remove_all(pathDb);
        sp::Config config = makeEngineConfig(pathDb);
        config.m_strNodeId = "node-1";
        config.m_vClusterNodes = {"node-1"};
        DistributedEngine engine(config, manualMetricsComponentsForTest());
        check(engine.start(), "cv45 失败激活：引擎启动");
        waitEngineLeader(engine, "cv45 失败激活");
        check(seedLineageAdminSessionForTest(engine, strProject, strUserId, strSession),
              "cv45 失败激活：管理员会话就绪");
        MetaState *pMeta = metaStateForTest(engine);
        const uint64_t u64Before = pMeta->maxCommandVersion();
        const sp::Json jsCmd = fnActivationCommand(5, "cv45-fail", "fp-fail");
        const std::string strResult = applyLineageUserAtIndexForTest(
            engine, sp::dumpJson(jsCmd), strProject, strUserId, strSession, "admin", 7101);
        const sp::Json jsResult = sp::parseJsonStrict(strResult, "cv45 fail result");
        check(!jsResult.value("ok", true), "cv45 失败激活：CAS 不匹配返回业务失败");
        check(jsResult.value("code", std::string()) == "lineage_revision_conflict",
              "cv45 失败激活：返回 revision conflict");
        check(pMeta->maxCommandVersion() == u64Before,
              "cv45 失败激活：不推进命令版本水位");
        check(!pMeta->getGeneric(MetaState::cfMeta(), strFeatureKey).has_value(),
              "cv45 失败激活：不写功能记录");
        check(!pMeta->getGeneric(MetaState::cfIdempotency(),
                                 keyIdempotency("admin", "cv45-fail")).has_value(),
              "cv45 失败激活：不写幂等回执");

        // 缺少复制态幂等身份：gateway 的 key 不能替代 apply 校验，拒绝且不写任何状态。
        sp::Json jsNoIdem = fnActivationCommand(0, "cv45-no-idem", "fp-no-idem");
        jsNoIdem.erase("idempotency_tenant");
        jsNoIdem.erase("idempotency_key");
        jsNoIdem.erase("idempotency_fingerprint");
        const sp::Json jsNoIdemResult = sp::parseJsonStrict(
            applyLineageUserAtIndexForTest(engine, sp::dumpJson(jsNoIdem), strProject,
                                           strUserId, strSession, "admin", 7102),
            "cv45 no idem");
        check(!jsNoIdemResult.value("ok", true) &&
                  jsNoIdemResult.value("code", std::string()) == "invalid_request",
              "cv45 失败激活：缺少幂等身份被拒绝");
        check(pMeta->maxCommandVersion() == u64Before,
              "cv45 失败激活：缺少幂等身份不推进水位");
        check(!pMeta->getGeneric(MetaState::cfMeta(), strFeatureKey).has_value(),
              "cv45 失败激活：缺少幂等身份不写 marker");

        // 回执原始字节损坏：必须 storage_failure，不能当作缺省后重新激活。
        check(pMeta->putGeneric(MetaState::cfIdempotency(),
                                keyIdempotency("admin", "cv45-corrupt"), "{bad json"),
              "cv45 失败激活：损坏回执种子写入");
        const sp::Json jsCorrupt = fnActivationCommand(0, "cv45-corrupt", "fp-corrupt");
        const sp::Json jsCorruptResult = sp::parseJsonStrict(
            applyLineageUserAtIndexForTest(engine, sp::dumpJson(jsCorrupt), strProject,
                                           strUserId, strSession, "admin", 7103),
            "cv45 corrupt receipt");
        check(jsCorruptResult.value("storage_failure", false),
              "cv45 失败激活：损坏回执返回 storage_failure");
        check(pMeta->maxCommandVersion() == u64Before,
              "cv45 失败激活：损坏回执不推进水位");
        check(!pMeta->getGeneric(MetaState::cfMeta(), strFeatureKey).has_value(),
              "cv45 失败激活：损坏回执不写 marker");

        // 合法 JSON 但 response 不满足严格激活回执形状：marker 非 true / revision 非正数。
        auto fnSeedReceipt = [&](const std::string &strKey) {
            return pMeta->putGeneric(
                MetaState::cfIdempotency(), keyIdempotency("admin", strKey),
                sp::dumpJson(sp::Json{
                    {"status", 200},
                    {"fingerprint", "fp-" + strKey},
                    {"tenant", "admin"},
                    {"key", strKey},
                    {"response", sp::Json{{"atomic_outbox", false},
                                          {"enabled", true},
                                          {"revision", uint64_t{1}}}}}));
        };
        check(fnSeedReceipt("cv45-bad-marker"), "cv45 失败激活：坏 marker 回执种子写入");
        const sp::Json jsBadMarker = fnActivationCommand(0, "cv45-bad-marker",
                                                         "fp-cv45-bad-marker");
        const sp::Json jsBadMarkerResult = sp::parseJsonStrict(
            applyLineageUserAtIndexForTest(engine, sp::dumpJson(jsBadMarker), strProject,
                                           strUserId, strSession, "admin", 7104),
            "cv45 bad marker receipt");
        check(jsBadMarkerResult.value("storage_failure", false),
              "cv45 失败激活：回执 marker 非 true 返回 storage_failure");
        check(pMeta->maxCommandVersion() == u64Before,
              "cv45 失败激活：坏 marker 回执不推进水位");

        auto fnSeedBadRevision = [&]() {
            return pMeta->putGeneric(
                MetaState::cfIdempotency(), keyIdempotency("admin", "cv45-bad-rev"),
                sp::dumpJson(sp::Json{
                    {"status", 200},
                    {"fingerprint", "fp-cv45-bad-rev"},
                    {"tenant", "admin"},
                    {"key", "cv45-bad-rev"},
                    {"response", sp::Json{{"atomic_outbox", true},
                                          {"enabled", true},
                                          {"revision", uint64_t{0}}}}}));
        };
        check(fnSeedBadRevision(), "cv45 失败激活：坏 revision 回执种子写入");
        const sp::Json jsBadRev = fnActivationCommand(0, "cv45-bad-rev", "fp-cv45-bad-rev");
        const sp::Json jsBadRevResult = sp::parseJsonStrict(
            applyLineageUserAtIndexForTest(engine, sp::dumpJson(jsBadRev), strProject,
                                           strUserId, strSession, "admin", 7105),
            "cv45 bad revision receipt");
        check(jsBadRevResult.value("storage_failure", false),
              "cv45 失败激活：回执 revision 非正数返回 storage_failure");
        check(!pMeta->getGeneric(MetaState::cfMeta(), strFeatureKey).has_value(),
              "cv45 失败激活：坏 revision 回执不写 marker");
        engine.stop();
    }

    // ---- 成功激活、同索引重放、旧开关不得清除 marker ----------------
    {
        const fs::path pathDb = pathRoot / "cv45-activation-ok";
        fs::remove_all(pathDb);
        sp::Config config = makeEngineConfig(pathDb);
        config.m_strNodeId = "node-1";
        config.m_vClusterNodes = {"node-1"};
        DistributedEngine engine(config, manualMetricsComponentsForTest());
        check(engine.start(), "cv45 成功激活：引擎启动");
        waitEngineLeader(engine, "cv45 成功激活");
        check(seedLineageAdminSessionForTest(engine, strProject, strUserId, strSession),
              "cv45 成功激活：管理员会话就绪");
        MetaState *pMeta = metaStateForTest(engine);
        const sp::Json jsCmd = fnActivationCommand(0, "cv45-ok", "fp-ok");
        const std::string strResult = applyLineageUserAtIndexForTest(
            engine, sp::dumpJson(jsCmd), strProject, strUserId, strSession, "admin", 7201);
        const sp::Json jsResult = sp::parseJsonStrict(strResult, "cv45 ok result");
        check(jsResult.value("ok", false), "cv45 成功激活：apply 成功");
        check(jsResult.value("response", sp::Json::object()).value("revision", uint64_t{0}) == 1,
              "cv45 成功激活：revision=1");
        check(pMeta->maxCommandVersion() == cmd::kAtomicOutboxCommandVersion,
              "cv45 成功激活：水位=45");
        const auto optFeature = pMeta->getGeneric(MetaState::cfMeta(), strFeatureKey);
        check(optFeature.has_value(), "cv45 成功激活：功能记录落盘");
        if (optFeature.has_value()) {
            const sp::Json jsFeature = sp::parseJsonStrict(*optFeature, "cv45 feature");
            check(jsFeature.value("atomic_outbox", false),
                  "cv45 成功激活：atomic_outbox=true");
            check(jsFeature.value("enabled", false), "cv45 成功激活：enabled=true");
            check(jsFeature.value("revision", uint64_t{0}) == 1,
                  "cv45 成功激活：记录 revision=1");
        }
        check(pMeta->getGeneric(MetaState::cfIdempotency(),
                                keyIdempotency("admin", "cv45-ok")).has_value(),
              "cv45 成功激活：幂等回执同批落盘");
        EngineResult capability = engine.lineageCapability(strProject);
        check(capability.m_nStatus == 200 &&
                  capability.m_jsBody.value("atomic_outbox", false),
              "cv45 成功激活：能力上报 marker");

        // 同索引重放：返回原结果，不重复推进 revision/水位。
        const std::string strReplay = applyLineageUserAtIndexForTest(
            engine, sp::dumpJson(jsCmd), strProject, strUserId, strSession, "admin", 7201);
        const sp::Json jsReplay = sp::parseJsonStrict(strReplay, "cv45 replay");
        check(jsReplay.value("ok", false), "cv45 重放：成功");
        check(jsReplay.value("response", sp::Json::object()).value("revision", uint64_t{0}) == 1,
              "cv45 重放：返回原 revision/body");
        check(pMeta->maxCommandVersion() == cmd::kAtomicOutboxCommandVersion,
              "cv45 重放：水位仍为 45");
        const auto optFeatureReplay = pMeta->getGeneric(MetaState::cfMeta(), strFeatureKey);
        check(optFeatureReplay.has_value() &&
                  sp::parseJsonStrict(*optFeatureReplay, "cv45 replay feature")
                          .value("revision", uint64_t{0}) == 1,
              "cv45 重放：revision 仍为 1");

        // 旧 lineage_admin 关闭 enabled：保留 marker，revision 前进。
        const sp::Json jsOld = {
            {"op", cmd::kLineageAdmin},
            {"enabled", false},
            {"expected_revision", uint64_t{1}},
            {"updated_at", "2026-12-07T00:00:01Z"},
            {"now_ms", int64_t{1765000000001}}};
        const std::string strOld = applyLineageUserAtIndexForTest(
            engine, sp::dumpJson(jsOld), strProject, strUserId, strSession, "admin", 7202);
        check(sp::parseJsonStrict(strOld, "cv45 old admin").value("ok", false),
              "cv45 旧开关：apply 成功");
        const auto optFeatureOld = pMeta->getGeneric(MetaState::cfMeta(), strFeatureKey);
        check(optFeatureOld.has_value(), "cv45 旧开关：功能记录仍存在");
        if (optFeatureOld.has_value()) {
            const sp::Json jsFeature = sp::parseJsonStrict(*optFeatureOld, "cv45 old feature");
            check(!jsFeature.value("enabled", true), "cv45 旧开关：enabled=false");
            check(jsFeature.value("atomic_outbox", false),
                  "cv45 旧开关：不得清除 atomic_outbox");
            check(jsFeature.value("revision", uint64_t{0}) == 2,
                  "cv45 旧开关：revision 前进到 2");
        }

        // marker 激活后旧 CV 发布必须在读取包之前被拒绝，且不推进水位。
        const sp::Json jsOldPublish = {
            {"op", cmd::kPublishVersionV3},
            {"cv", uint64_t{6}},
            {"project_id", strProject},
            {"package_id", std::string(32, 'a')},
            {"version", 1},
            {"manifest_digest", std::string(64, 'b')},
            {"version_json", "{}"},
            {"package_json", "{}"},
            {"idempotency_key", "old-publish"}};
        const std::string strOldPublish =
            applyCommandForTest(engine, sp::dumpJson(jsOldPublish), 7203);
        const sp::Json jsOldPublishResult =
            sp::parseJsonStrict(strOldPublish, "cv45 old publish");
        check(!jsOldPublishResult.value("ok", true) &&
                  jsOldPublishResult.value("code", std::string()) ==
                      "lineage_atomic_outbox_required",
              "cv45 生产者：marker 激活后旧 CV 发布被拒绝");
        check(pMeta->maxCommandVersion() == cmd::kAtomicOutboxCommandVersion,
              "cv45 生产者：旧 CV 拒绝不改变水位");
        engine.stop();
    }

    // ---- marker+enabled：发布 outbox 必须恰好一个、身份与事实摘要一致 ----
    {
        const fs::path pathDb = pathRoot / "cv45-publish-outbox";
        fs::remove_all(pathDb);
        sp::Config config = makeEngineConfig(pathDb);
        config.m_strNodeId = "node-1";
        config.m_vClusterNodes = {"node-1"};
        DistributedEngine engine(config, manualMetricsComponentsForTest());
        check(engine.start(), "cv45 发布 outbox：引擎启动");
        waitEngineLeader(engine, "cv45 发布 outbox");
        check(seedLineageAdminSessionForTest(engine, strProject, strUserId, strSession),
              "cv45 发布 outbox：管理员会话就绪");
        MetaState *pMeta = metaStateForTest(engine);
        const sp::Json jsActivate = fnActivationCommand(0, "cv45-publish-activate", "fp-pub");
        const sp::Json jsActivateResult = sp::parseJsonStrict(
            applyLineageUserAtIndexForTest(engine, sp::dumpJson(jsActivate), strProject,
                                           strUserId, strSession, "admin", 7401),
            "cv45 publish activation");
        check(jsActivateResult.value("ok", false),
              "cv45 发布 outbox：激活成功");

        const std::string strPkg = std::string(32, 'd');
        PackageStore package;
        package.m_strPackageId = strPkg;
        package.m_strProjectId = strProject;
        package.m_u64NextVersion = 2;
        package.m_u64LatestVersion = 0;
        package.m_strCreatedAt = "2026-12-07T00:00:00Z";
        pMeta->putPackageMeta(strPkg, packageToJson(package));
        const sp::Json jsManifest = {
            {"entries", sp::Json::array({{{"path", "raw/data.bin"},
                                          {"sha256", std::string(64, 'e')},
                                          {"role", "raw"}}})}};
        const std::string strManifestDigest =
            sp::sha256Hex(sp::canonicalJson(jsManifest));
        VersionStore version;
        version.m_strPackageId = strPkg;
        version.m_u64Version = 1;
        version.m_u64ExpectedParent = 0;
        version.m_strState = "DRAFT";
        version.m_strNote = "unit";
        version.m_optManifest = jsManifest;
        version.m_strManifestDigest = strManifestDigest;
        version.m_strCreatedAt = "2026-12-07T00:00:00Z";
        pMeta->putPackageVersion(strPkg, 1, sp::dumpJson(versionToJson(version, 0)));
        VersionStore hinted = version;
        hinted.m_strPublishedAt = "2026-12-07T00:00:01Z";
        const std::string strVersionJson = sp::dumpJson(versionToJson(hinted, 0));
        const std::string strPackageJson = packageToJson(package);
        const sp::Json jsIdentity = {{"package_id", strPkg},
                                     {"version", uint64_t{1}},
                                     {"manifest_digest", strManifestDigest}};
        lineage::AdapterContext lineageCtx;
        sp::Json jsFact;
        std::string strFactError;
        check(lineage::projectPlatformPackage(jsIdentity, jsManifest, lineageCtx, jsFact,
                                              strFactError),
              "cv45 发布 outbox：测试平台包事实生成");
        const std::string strExpectedOutbox =
            sp::sha256Hex(sp::canonicalJson(jsFact)).substr(0, 32);

        auto fnPublish = [&](const sp::Json &jsOutbox) {
            return sp::Json{{"op", cmd::kPublishVersionV3},
                            {"cv", cmd::kAtomicOutboxCommandVersion},
                            {"project_id", strProject},
                            {"package_id", strPkg},
                            {"version", 1},
                            {"manifest_digest", strManifestDigest},
                            {"version_json", strVersionJson},
                            {"package_json", strPackageJson},
                            {"idempotency_key", "cv45-publish"},
                            {"lineage_outbox", jsOutbox}};
        };
        const uint64_t u64Watermark = pMeta->maxCommandVersion();

        const sp::Json jsMissing = sp::parseJsonStrict(
            applyCommandForTest(engine, sp::dumpJson(fnPublish(sp::Json::array())), 7402),
            "cv45 publish missing outbox");
        check(!jsMissing.value("ok", true) &&
                  jsMissing.value("code", std::string()) == "lineage_projection_required",
              "cv45 发布 outbox：缺失事实被拒绝");
        check(pMeta->maxCommandVersion() == u64Watermark,
              "cv45 发布 outbox：缺失事实不推进水位");

        const sp::Json jsBadId = sp::parseJsonStrict(
            applyCommandForTest(
                engine,
                sp::dumpJson(fnPublish(sp::Json::array(
                    {{{"outbox_id", std::string(32, '0')},
                      {"fact", jsFact},
                      {"created_at", "2026-12-07T00:00:02Z"}}}))),
                7403),
            "cv45 publish bad id");
        check(!jsBadId.value("ok", true) &&
                  jsBadId.value("code", std::string()) == "lineage_projection_required",
              "cv45 发布 outbox：outbox_id 与事实摘要不一致被拒绝");
        check(pMeta->maxCommandVersion() == u64Watermark,
              "cv45 发布 outbox：伪造 id 不推进水位");

        // 同包/版本但不同 Manifest 摘要：即使 outbox_id 与事实自洽也必须拒绝。
        sp::Json jsBadDigest = jsFact;
        jsBadDigest["subject"]["digest"] = std::string(64, 'f');
        const std::string strBadDigestOutbox =
            sp::sha256Hex(sp::canonicalJson(jsBadDigest)).substr(0, 32);
        const sp::Json jsDigestMismatch = sp::parseJsonStrict(
            applyCommandForTest(
                engine,
                sp::dumpJson(fnPublish(sp::Json::array(
                    {{{"outbox_id", strBadDigestOutbox},
                      {"fact", jsBadDigest},
                      {"created_at", "2026-12-07T00:00:02Z"}}}))),
                7405),
            "cv45 publish digest mismatch");
        check(!jsDigestMismatch.value("ok", true) &&
                  jsDigestMismatch.value("code", std::string()) ==
                      "lineage_projection_required",
              "cv45 发布 outbox：Manifest 摘要不匹配被拒绝");
        check(pMeta->maxCommandVersion() == u64Watermark,
              "cv45 发布 outbox：摘要不匹配不推进水位");

        const sp::Json jsValid = sp::parseJsonStrict(
            applyCommandForTest(
                engine,
                sp::dumpJson(fnPublish(sp::Json::array(
                    {{{"outbox_id", strExpectedOutbox},
                      {"fact", jsFact},
                      {"created_at", "2026-12-07T00:00:03Z"}}}))),
                7404),
            "cv45 publish valid");
        check(jsValid.value("ok", false),
              "cv45 发布 outbox：合法事实路径成功");
        check(pMeta->getGeneric(MetaState::cfMeta(),
                                "lineage/outbox/" + encodeSegment(strProject) + "/" +
                                    strExpectedOutbox)
                  .has_value(),
              "cv45 发布 outbox：事实按已验证身份落盘");
        check(pMeta->maxCommandVersion() == u64Watermark,
              "cv45 发布 outbox：生产者成功不另行提升水位");
        engine.stop();
    }

    // ---- marker 缺失时 CV45 发布拒绝；无关 op/旧 lineage_admin 带 CV45 halt ----
    {
        const fs::path pathDb = pathRoot / "cv45-producer-missing-marker";
        fs::remove_all(pathDb);
        sp::Config config = makeEngineConfig(pathDb);
        config.m_strNodeId = "node-1";
        config.m_vClusterNodes = {"node-1"};
        DistributedEngine engine(config, manualMetricsComponentsForTest());
        check(engine.start(), "cv45 生产者缺 marker：引擎启动");
        waitEngineLeader(engine, "cv45 生产者缺 marker");
        MetaState *pMeta = metaStateForTest(engine);
        const uint64_t u64Before = pMeta->maxCommandVersion();
        const sp::Json jsPublish = {
            {"op", cmd::kPublishVersionV3},
            {"cv", cmd::kAtomicOutboxCommandVersion},
            {"project_id", strProject},
            {"package_id", std::string(32, 'a')},
            {"version", 1},
            {"manifest_digest", std::string(64, 'b')},
            {"version_json", "{}"},
            {"package_json", "{}"},
            {"idempotency_key", "cv45-missing-marker"}};
        const sp::Json jsPublishResult = sp::parseJsonStrict(
            applyCommandForTest(engine, sp::dumpJson(jsPublish), 7301), "cv45 publish");
        check(!jsPublishResult.value("ok", true) &&
                  jsPublishResult.value("code", std::string()) ==
                      "lineage_atomic_outbox_required",
              "cv45 生产者：marker 缺失时拒绝 CV45 发布");
        check(pMeta->maxCommandVersion() == u64Before,
              "cv45 生产者：拒绝不推进水位");

        const std::string strUnrelated = applyCommandForTest(
            engine,
            R"({"op":"put_node","node_id":"n","endpoint":"e","state":"ACTIVE","voter":1,"cv":45})",
            7302);
        check(strUnrelated.find("apply_halted") != std::string::npos,
              "cv45 版本：无关 op 带 45 必须 halt");
        check(pMeta->maxCommandVersion() == u64Before,
              "cv45 版本：halt 不推进水位");

        const std::string strOldAdminCv45 = applyCommandForTest(
            engine,
            R"({"op":"lineage_admin","enabled":true,"expected_revision":0,"cv":45})",
            7303);
        check(strOldAdminCv45.find("apply_halted") != std::string::npos,
              "cv45 版本：旧 lineage_admin 带 45 必须 halt");
        check(pMeta->maxCommandVersion() == u64Before,
              "cv45 版本：旧 op halt 不推进水位");
        engine.stop();
    }
}


void testCv47PurgeGuardAndMapping(const fs::path &pathRoot) {
    using namespace sp::engine;
    using namespace sp::engine::lineage;
    const fs::path pathDb = pathRoot / "lineage-cv47-purge-guard";
    fs::remove_all(pathDb);
    sp::Config config = makeEngineConfig(pathDb);
    config.m_strNodeId = "node-1";
    config.m_vClusterNodes = {"node-1"};
    DistributedEngine engine(config, manualMetricsComponentsForTest());
    check(engine.start(), "cv47 purge guard: engine start");
    waitEngineLeader(engine, "cv47 purge guard");
    const std::string strProject = "33333333333333333333333333333333";
    const std::string strUserId = "lineage-cv47-admin";
    const std::string strSession = std::string(64, 'd');
    check(seedLineageAdminSessionForTest(engine, strProject, strUserId, strSession),
          "cv47 purge guard: admin session");
    check(engine.lineageAdmin(true, 0, int64_t{1760000000000}, strUserId, strSession).m_nStatus ==
              200,
          "cv47 purge guard: enable lineage");
    MetaState &meta = engine.metaForTest();
    check(meta.putGeneric(MetaState::cfMeta(), "feature/report_blob_gate",
                          sp::dumpJson(sp::Json{{"enabled", true}})),
          "cv47 purge guard: seed gate");

    const std::string strQueryA = "aaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaa";
    const std::string strQueryB = "bbbbbbbbbbbbbbbbbbbbbbbbbbbbbbbb";
    const std::string strQueryMissing = "cccccccccccccccccccccccccccccccc";
    const std::string strSha = std::string(64, 'e');
    const auto fnReportKey = [&](const std::string &strQuery) {
        return "lineage/query/" + encodeSegment(strProject) + "/" + strQuery;
    };
    const auto fnSeedReport = [&](const std::string &strQuery, uint64_t u64Revision,
                                  bool bPurged) {
        return meta.putGeneric(
            MetaState::cfMeta(), fnReportKey(strQuery),
            sp::dumpJson(sp::Json{{"schema_version", 2},
                                  {"query_id", strQuery},
                                  {"revision", u64Revision},
                                  {"report_sha256", strSha},
                                  {"observed_at", "2026-12-07T00:00:00Z"},
                                  {"purged", bPurged}}));
    };
    const auto fnQuotaKey = "lineage/quota/" + encodeSegment(strProject);
    const auto fnMarkerKey = "lineage/quota_reconcile/" + encodeSegment(strProject);
    check(fnSeedReport(strQueryA, 1, false) && fnSeedReport(strQueryB, 2, false),
          "cv47 purge guard: seed reports");
    check(meta.putGeneric(MetaState::cfMeta(), fnQuotaKey,
                          sp::dumpJson(sp::Json{{"reports", 5}})),
          "cv47 purge guard: seed quota");
    const auto fnQuota = [&]() {
        return readMetaJsonForTest(engine, fnQuotaKey).value("reports", uint64_t{0});
    };

    // PUBLISH guard is before any placement/fence/planner work.
    check(meta.putGeneric(MetaState::cfMeta(), fnMarkerKey,
                          sp::dumpJson(sp::Json{{"state", "IN_PROGRESS"}})),
          "cv47 purge guard: seed reconcile marker");
    sp::Json jsPublishCommand = sp::parseJsonStrict(
        cmd::encodeLineageReportBlobPublish(sp::Json{{"project_id", strProject},
                                                     {"query_id", strQueryA}}),
        "cv47 publish guard command");
    sp::Json jsPublishGuard = sp::parseJsonStrict(
        applyLineageUserForTest(engine, sp::dumpJson(jsPublishCommand), strProject,
                                strUserId, strSession, "data.read"),
        "cv47 publish guard result");
    check(!jsPublishGuard.value("ok", false) &&
              jsPublishGuard.value("code", std::string()) == "lineage_quota_reconciling",
          "cv47 publish guard: reconciling -> 503 code");

    // Purge guard via the public route + translate mapping.
    EngineResult purgeBlocked = engine.lineagePurgeQuery(
        strProject, strQueryA, sp::Json{{"expected_revision", 1}, {"reason", "guard"}},
        strUserId, strSession, "cv47-purge-guard-1");
    check(purgeBlocked.m_nStatus == 503 &&
              purgeBlocked.m_jsBody["error"].value("code", "") ==
                  "lineage_quota_reconciling",
          "cv47 purge guard: reconciling -> 503");
    check(fnQuota() == 5, "cv47 purge guard: no decrement during reconcile");

    check(meta.putGeneric(MetaState::cfMeta(), fnMarkerKey,
                          sp::dumpJson(sp::Json{{"state", "DONE"}})),
          "cv47 purge guard: finish reconcile marker");
    EngineResult purgeFirst = engine.lineagePurgeQuery(
        strProject, strQueryA, sp::Json{{"expected_revision", 1}, {"reason", "guard"}},
        strUserId, strSession, "cv47-purge-guard-1");
    check(purgeFirst.m_nStatus == 200, "cv47 purge: first 200");
    check(fnQuota() == 4, "cv47 purge: decremented once");
    EngineResult purgeReplay = engine.lineagePurgeQuery(
        strProject, strQueryA, sp::Json{{"expected_revision", 1}, {"reason", "guard"}},
        strUserId, strSession, "cv47-purge-guard-1");
    check(purgeReplay.m_nStatus == 200, "cv47 purge: same scoped key replay 200");
    check(fnQuota() == 4, "cv47 purge: replay does not decrement");

    EngineResult purgeOtherKey = engine.lineagePurgeQuery(
        strProject, strQueryA, sp::Json{{"expected_revision", 1}, {"reason", "guard"}},
        strUserId, strSession, "cv47-purge-guard-2");
    check(purgeOtherKey.m_nStatus == 410 &&
              purgeOtherKey.m_jsBody["error"].value("code", "") ==
                  "lineage_query_purged",
          "cv47 purge: different key after purge -> 410");
    EngineResult purgeConflict = engine.lineagePurgeQuery(
        strProject, strQueryB, sp::Json{{"expected_revision", 1}, {"reason", "guard"}},
        strUserId, strSession, "cv47-purge-guard-3");
    check(purgeConflict.m_nStatus == 409 &&
              purgeConflict.m_jsBody["error"].value("code", "") ==
                  "lineage_revision_conflict",
          "cv47 purge: revision conflict -> 409");
    EngineResult purgeMissing = engine.lineagePurgeQuery(
        strProject, strQueryMissing,
        sp::Json{{"expected_revision", 1}, {"reason", "guard"}}, strUserId, strSession,
        "cv47-purge-guard-4");
    check(purgeMissing.m_nStatus == 404 &&
              purgeMissing.m_jsBody["error"].value("code", "") == "not_found",
          "cv47 purge: missing report -> 404");
    check(fnQuota() == 4, "cv47 purge: errors do not decrement");

    engine.stop();
}

void testCv47ReadStorageFailureStopsLastApplied(const fs::path &pathRoot) {
    using namespace sp;
    using namespace sp::engine;
    const fs::path pathDb = pathRoot / "lineage-cv47-read-storage-failure";
    fs::remove_all(pathDb);
    sp::Config config = makeEngineConfig(pathDb);
    config.m_strNodeId = "node-1";
    config.m_vClusterNodes = {"node-1"};
    DistributedEngine engine(config, manualMetricsComponentsForTest());
    check(engine.start(), "cv47 read failure: engine start");
    waitEngineLeader(engine, "cv47 read failure");

    const std::string strProject = "44444444444444444444444444444444";
    const std::string strQuery = "55555555555555555555555555555555";
    const std::string strBlob = "66666666666666666666666666666666";
    const std::string strBody = R"({"query_id":")" + strQuery + R"(","nodes":[],"edges":[]})";
    const std::string strSha = sha256Hex(strBody);
    const std::string strChunk = strSha;
    const std::string strUserId = "lineage-cv47-rf-admin";
    const std::string strSession = std::string(64, 'e');
    check(seedLineageAdminSessionForTest(engine, strProject, strUserId, strSession),
          "cv47 read failure: admin session");
    check(engine.lineageAdmin(true, 0, int64_t{1760000000000}, strUserId, strSession).m_nStatus ==
              200,
          "cv47 read failure: enable lineage");
    MetaState &meta = engine.metaForTest();
    check(meta.putGeneric(MetaState::cfMeta(), "feature/report_blob_gate",
                          dumpJson(Json{{"enabled", true}})),
          "cv47 read failure: seed gate");

    Placement placement;
    const uint32_t u32PgId = placement.pgForObject(strBlob);
    const Json jsFenceFields = {
        {"placement_epoch", uint64_t{0}},
        {"placement_state", "IDLE"},
        {"pg_id", uint64_t{u32PgId}},
        {"target_replicas", Json::array({"node-1"})}};

    const uint64_t u64IndexBase = raftAppliedIndexForTest(engine);
    const auto fnCheckStorageFailureApply = [&](const std::string &strLabel,
                                                const std::string &strFailPrefix,
                                                const std::string &strEncodedCmd,
                                                uint64_t u64Idx) {
        const uint64_t u64MaxVerBefore = meta.maxCommandVersion();
        meta.failNextReadForTest(strFailPrefix);
        const Json jsRes = parseJsonStrict(
            applyLineageUserAtIndexForTest(engine, strEncodedCmd, strProject, strUserId,
                                           strSession, "data.manage", u64Idx),
            strLabel);
        check(!jsRes.value("ok", true) && jsRes.value("storage_failure", false),
              strLabel + ": apply sets storage_failure=true, got=" + dumpJson(jsRes));
        check(meta.maxCommandVersion() == u64MaxVerBefore,
              strLabel + ": maxCommandVersion unchanged on storage failure");
        check(!engine.applyHalted(), strLabel + ": storage failure does not set applyHalted");
    };

    // 1) STAGE
    Json jsStage = jsFenceFields;
    jsStage["project_id"] = strProject;
    jsStage["query_id"] = strQuery;
    jsStage["report_sha256"] = strSha;
    jsStage["blob_id"] = strBlob;
    jsStage["size_bytes"] = static_cast<uint64_t>(strBody.size());
    jsStage["chunk_id"] = strChunk;
    jsStage["chunk_length"] = static_cast<uint64_t>(strBody.size());
    jsStage["observed_at"] = "2026-12-14T00:00:00Z";
    jsStage["as_of_registration_seq"] = uint64_t{0};
    jsStage["idempotency_tenant"] = "lineage_report_blob";
    jsStage["idempotency_key"] = "cv47-rf-stage-1";
    jsStage["idempotency_fingerprint"] = std::string(64, '1');
    jsStage["idempotency_created_at_ms"] = int64_t{1760000000000};
    const std::string strStageCmd = cmd::encodeLineageReportBlobStage(jsStage);

    fnCheckStorageFailureApply("cv47 rf stage(stage-gen)", "lineage/report-blob/stage-gen/",
                               strStageCmd, u64IndexBase + 100);
    fnCheckStorageFailureApply("cv47 rf stage(reconcile)", "lineage/quota_reconcile/",
                               cmd::encodeLineageReportBlobPurge(
                                   {{"project_id", strProject},
                                    {"query_id", strQuery},
                                    {"expected_revision", 1},
                                    {"purged_at", "2026-12-14T00:00:01Z"},
                                    {"reason", "reconcile read fail"},
                                    {"idempotency_tenant", "lineage_report_blob"},
                                    {"idempotency_key", "cv47-rf-purge-reconcile"},
                                    {"idempotency_fingerprint", std::string(64, '0')},
                                    {"idempotency_created_at_ms", int64_t{1760000000000}}}),
                               u64IndexBase + 101);

    const Json jsStageOk = parseJsonStrict(
        applyLineageUserAtIndexForTest(engine, strStageCmd, strProject, strUserId, strSession,
                                       "data.manage", u64IndexBase + 102),
        "cv47 stage ok");
    check(jsStageOk.value("ok", false),
          "cv47 rf stage: succeeds once readable: " + dumpJson(jsStageOk));
    const Json jsStageResp = jsStageOk.value("response", Json::object());
    const uint64_t u64StageGen = jsStageResp.value("stage_generation", uint64_t{0});
    const uint64_t u64ChunkGen = jsStageResp.value("chunk_generation", uint64_t{0});
    check(u64StageGen > 0 && u64ChunkGen > 0, "cv47 rf stage: allocations returned");

    // 2) CHUNK-COMMIT
    Json jsChunkCommit = jsFenceFields;
    jsChunkCommit["project_id"] = strProject;
    jsChunkCommit["blob_id"] = strBlob;
    jsChunkCommit["chunk_id"] = strChunk;
    jsChunkCommit["chunk_length"] = static_cast<uint64_t>(strBody.size());
    jsChunkCommit["chunk_generation"] = u64ChunkGen;
    jsChunkCommit["created_at_ms"] = int64_t{1760000000000};
    jsChunkCommit["durable_replicas"] = Json::array({"node-1"});
    jsChunkCommit["replica_proofs"] = Json::array(
        {Json{{"node_id", "node-1"},
              {"chunk_id", strChunk},
              {"generation", u64ChunkGen},
              {"length", static_cast<uint64_t>(strBody.size())},
              {"durable", true},
              {"bytes_verified", true}}});
    const std::string strChunkCommitCmd =
        cmd::encodeLineageReportBlobChunkCommit(jsChunkCommit);
    fnCheckStorageFailureApply("cv47 rf chunk-commit(fence)", "lineage/report-blob/fence/",
                               strChunkCommitCmd, u64IndexBase + 103);

    const Json jsChunkCommitOk = parseJsonStrict(
        applyLineageUserAtIndexForTest(engine, strChunkCommitCmd, strProject, strUserId,
                                       strSession, "data.manage", u64IndexBase + 104),
        "cv47 chunk-commit ok");
    check(jsChunkCommitOk.value("ok", false),
          "cv47 rf chunk-commit: succeeds once readable: " + dumpJson(jsChunkCommitOk));

    // 3) PUBLISH
    Json jsPublish = jsFenceFields;
    jsPublish["project_id"] = strProject;
    jsPublish["query_id"] = strQuery;
    jsPublish["report_sha256"] = strSha;
    jsPublish["blob_id"] = strBlob;
    jsPublish["size_bytes"] = static_cast<uint64_t>(strBody.size());
    jsPublish["stage_generation"] = u64StageGen;
    jsPublish["chunk_id"] = strChunk;
    jsPublish["chunk_length"] = static_cast<uint64_t>(strBody.size());
    jsPublish["chunk_generation"] = u64ChunkGen;
    jsPublish["durable_replicas"] = Json::array({"node-1"});
    jsPublish["header"] = Json{{"query_id", strQuery}, {"nodes", Json::array()}};
    jsPublish["observed_at"] = "2026-12-14T00:00:00Z";
    jsPublish["created_at_ms"] = int64_t{1760000000000};
    jsPublish["idempotency_tenant"] = "lineage_report_blob";
    jsPublish["idempotency_key"] = "cv47-rf-publish-1";
    jsPublish["idempotency_fingerprint"] = std::string(64, '2');
    jsPublish["idempotency_created_at_ms"] = int64_t{1760000000000};
    const std::string strPublishCmd = cmd::encodeLineageReportBlobPublish(jsPublish);
    fnCheckStorageFailureApply("cv47 rf publish(quota)", "lineage/quota/",
                               strPublishCmd, u64IndexBase + 105);

    const Json jsPublishOk = parseJsonStrict(
        applyLineageUserAtIndexForTest(engine, strPublishCmd, strProject, strUserId, strSession,
                                       "data.manage", u64IndexBase + 106),
        "cv47 publish ok");
    check(jsPublishOk.value("ok", false),
          "cv47 rf publish: succeeds once readable: " + dumpJson(jsPublishOk));

    // 4) PURGE: inject one-shot read failure on real single-replica Raft commit+apply path.
    // First apply fails with storage_failure (halting lastApplied until retry succeeds),
    // then Raft retries and completes the purge cleanly instead of misclassifying as corrupt.
    meta.failNextReadForTest("lineage/quota/");
    const EngineResult purgeRes = engine.lineagePurgeQuery(
        strProject, strQuery, Json{{"expected_revision", 1}, {"reason", "rf raft retry"}},
        strUserId, strSession, "cv47-rf-purge-raft-1");
    check(purgeRes.m_nStatus == 200,
          "cv47 rf purge: single-replica Raft retries after storage_failure and succeeds: " +
              dumpJson(purgeRes.m_jsBody));
    const Json jsReportAfter = readMetaJsonForTest(
        engine, "lineage/query/" + encodeSegment(strProject) + "/" + strQuery);
    check(jsReportAfter.value("purged", false),
          "cv47 rf purge: report actually purged on retry");

    // Direct apply check for PURGE owner read failure as well (after re-seeding report+owner).
    check(meta.putGeneric(MetaState::cfMeta(),
                          "lineage/query/" + encodeSegment(strProject) + "/" + strQuery,
                          dumpJson(Json{{"schema_version", 2},
                                        {"query_id", strQuery},
                                        {"revision", 1},
                                        {"report_blob_id", strBlob},
                                        {"report_sha256", strSha},
                                        {"observed_at", "2026-12-14T00:00:00Z"},
                                        {"purged", false}})),
          "cv47 rf purge: re-seed report for direct owner check");
    fnCheckStorageFailureApply("cv47 rf purge(owner)", "lineage/report-blob/owner/",
                               cmd::encodeLineageReportBlobPurge(
                                   {{"project_id", strProject},
                                    {"query_id", strQuery},
                                    {"expected_revision", 1},
                                    {"purged_at", "2026-12-14T00:00:02Z"},
                                    {"reason", "owner read fail"},
                                    {"idempotency_tenant", "lineage_report_blob"},
                                    {"idempotency_key", "cv47-rf-purge-owner"},
                                    {"idempotency_fingerprint", std::string(64, '3')},
                                    {"idempotency_created_at_ms", int64_t{1760000000000}}}),
                               raftAppliedIndexForTest(engine) + 10);

    engine.stop();
    fs::remove_all(pathDb);
}

int main() {
    const char *szRoot = std::getenv("SP_ENGINE_UNIT_ROOT");
    const fs::path pathRoot = (szRoot != nullptr && *szRoot != '\0')
                                  ? fs::path(szRoot)
                                  : fs::path("/tmp/sp-engine-lineage");
    testEntityIdentityAndNodeId();
    testRelationRegistry();
    testNormalizationVectors();
    testCv13ActivationCodec();
    testLineageActivationProbeContract();
#ifdef SP_HAVE_NODE_RPC
    testLineageActivationProbeLoopbackMtlS();
#endif
    testRelationVectors();
    testSharding();
    testLineageStoreIngest(pathRoot);
    testAnnotationProjectionShape();
    testReviewProjectionShape();
    testQcProjectionShape();
    testSnapshotProjectionShape();
    testBuildingDoubleWrite(pathRoot);
    testEntityRevisions(pathRoot);
    testLineageCorrectionChain(pathRoot);
    testLineageCommands(pathRoot);
    testCv45AtomicOutboxGate(pathRoot);
    testLineageMaintenanceQuota(pathRoot);
    testCv47PurgeGuardAndMapping(pathRoot);
    testCv47ReadStorageFailureStopsLastApplied(pathRoot);
    testLineageReconcilePagingReplay(pathRoot);
    testLineageMaintenanceLease(pathRoot);
    testLineageMaintenanceReclaim(pathRoot);
    testLineageRebuildInterleavedIngest(pathRoot);
    testLineageReportQuotaContention(pathRoot);
    testIngestRecordsPlanEquivalence(pathRoot);
    testIngestRecordsPlanDeleteRules(pathRoot);
    testIngestRecordsPlanCrossCfAtomic(pathRoot);
    testIngestRecordsPlanRejectWritesNothing(pathRoot);
    testIngestRecordsPlanRejectsKeyCollision(pathRoot);
    testIngestRecordsPlanRunsOnAllDuplicateBatch(pathRoot);
    testIngestRecordsPlanStorageFailureAtomic(pathRoot);
    testLineageConsistentBatchStaging(pathRoot);
    testReviewQueueConsistentDrain(pathRoot);
    testReviewQueueConsistentRetainsEvidence(pathRoot);
    testReviewQueueConsistentCursor(pathRoot);
    std::cout << "血缘核心：" << g_nEngineChecks << " 项检查，失败 " << g_nEngineFailures
              << " 项\n";
    return g_nEngineFailures == 0 ? 0 : 1;
}
