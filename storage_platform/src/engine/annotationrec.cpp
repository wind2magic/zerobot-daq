/**
 * @file annotationrec.cpp
 * @brief 标注域记录的 JSON 编解码：工作区、标签集、episode 与审核记录。
 *
 * 约束：
 *   - 键名属于持久化格式，改名等同于改磁盘与快照格式。
 *   - 解码走 parseJsonStrict；解析失败返回 nullopt，不向调用方抛异常。
 *   - 缺失字段取类型零值；`active` 默认 true，`lease_purpose` 默认 "annotation"。
 *   - 审核记录整体保存原始对象（m_jsBody），解码时在其上补齐归属字段。
 */

#include "engine/annotationrec.h"

#include <stdexcept>

namespace sp {
namespace engine {
namespace {

std::string stringOrEmpty(const Json &jsObject, const char *szKey) {
    const auto iterField = jsObject.find(szKey);
    if (iterField == jsObject.end() || iterField->is_null()) {
        return std::string();
    }
    return iterField->is_string() ? iterField->get<std::string>() : std::string();
}

}  // namespace

std::string encodeAnnotationWorkspace(const AnnotationWorkspaceRecord &record) {
    return dumpJson({{"project_id", record.m_strProjectId},
                     {"package_id", record.m_strPackageId},
                     {"source_version", record.m_u64SourceVersion},
                     {"raw_digest", record.m_strRawDigest},
                     {"prep_state", record.m_strPrepState},
                     {"task_id", record.m_strTaskId},
                     {"prep_revision", record.m_u64PrepRevision},
                     {"preview_package_id", record.m_strPreviewPackageId},
                     {"preview_version", record.m_u64PreviewVersion},
                     {"index_blob_id", record.m_strIndexBlobId},
                     {"progress", record.m_nProgress},
                     {"error", record.m_strError},
                     {"updated_at_ms", record.i64UpdatedAtMs}});
}

std::optional<AnnotationWorkspaceRecord> decodeAnnotationWorkspace(const std::string &strJson) {
    Json js;
    try {
        js = parseJsonStrict(strJson, "AnnotationWorkspaceRecord");
    } catch (const std::exception &) {
        return std::nullopt;
    }
    AnnotationWorkspaceRecord record;
    record.m_strProjectId = stringOrEmpty(js, "project_id");
    record.m_strPackageId = stringOrEmpty(js, "package_id");
    record.m_u64SourceVersion = js.value("source_version", 0ULL);
    record.m_strRawDigest = stringOrEmpty(js, "raw_digest");
    record.m_strPrepState = stringOrEmpty(js, "prep_state");
    record.m_strTaskId = stringOrEmpty(js, "task_id");
    record.m_u64PrepRevision = js.value("prep_revision", 0ULL);
    record.m_strPreviewPackageId = stringOrEmpty(js, "preview_package_id");
    record.m_u64PreviewVersion = js.value("preview_version", 0ULL);
    record.m_strIndexBlobId = stringOrEmpty(js, "index_blob_id");
    record.m_nProgress = js.value("progress", 0);
    record.m_strError = stringOrEmpty(js, "error");
    record.i64UpdatedAtMs = js.value("updated_at_ms", int64_t{0});
    return record;
}

std::string encodeAnnotationLabels(const AnnotationLabelSetRecord &record) {
    Json jsLabels = Json::array();
    for (const AnnotationLabel &label : record.m_vLabels) {
        jsLabels.push_back({{"label_id", label.m_strLabelId},
                            {"name", label.m_strName},
                            {"color", label.m_strColor},
                            {"active", label.m_bActive}});
    }
    return dumpJson({{"project_id", record.m_strProjectId},
                     {"revision", record.m_u64Revision},
                     {"labels", jsLabels}});
}

std::optional<AnnotationLabelSetRecord> decodeAnnotationLabels(const std::string &strJson) {
    Json js;
    try {
        js = parseJsonStrict(strJson, "AnnotationLabelSetRecord");
    } catch (const std::exception &) {
        return std::nullopt;
    }
    AnnotationLabelSetRecord record;
    record.m_strProjectId = stringOrEmpty(js, "project_id");
    record.m_u64Revision = js.value("revision", 0ULL);
    if (js.contains("labels") && js["labels"].is_array()) {
        for (const Json &jsLabel : js["labels"]) {
            AnnotationLabel label;
            label.m_strLabelId = stringOrEmpty(jsLabel, "label_id");
            label.m_strName = stringOrEmpty(jsLabel, "name");
            label.m_strColor = stringOrEmpty(jsLabel, "color");
            label.m_bActive = jsLabel.value("active", true);
            record.m_vLabels.push_back(label);
        }
    }
    return record;
}

std::string encodeAnnotationEpisode(const AnnotationEpisodeRecord &record) {
    Json js = {{"project_id", record.m_strProjectId},
               {"package_id", record.m_strPackageId},
               {"episode_index", record.m_u64EpisodeIndex},
               {"published_version", record.m_u64PublishedVersion},
               {"draft_revision", record.m_u64DraftRevision},
               {"draft_json", record.m_strDraftJson},
               {"episode_json", record.m_strEpisodeJson},
               {"draft_saved_at_ms", record.i64DraftSavedAtMs},
               {"lease_user_id", record.m_strLeaseUserId},
               {"lease_purpose", record.m_strLeasePurpose},
               {"lease_token_digest", record.m_strLeaseTokenDigest},
               {"lease_expires_ms", record.i64LeaseExpiresMs},
               {"annotator_id", record.m_strAnnotatorId},
               {"review_seq", record.m_u64ReviewSeq}};
    // 只在新写入且确有来源时输出；空来源省略字段，保证 cv1/7/10/26 的旧命令重放与新
    // 二进制按旧语义写出的字节一致（混合版本不因多一个空字段而分叉）。
    if (!record.m_strAiSourcesJson.empty()) {
        js["ai_sources"] = record.m_strAiSourcesJson;
    }
    return dumpJson(js);
}

std::string encodeAnnotationReview(const AnnotationReviewRecord &record) {
    Json jsOut = record.m_jsBody.is_object() ? record.m_jsBody : Json::object();
    jsOut["project_id"] = record.m_strProjectId;
    jsOut["package_id"] = record.m_strPackageId;
    jsOut["episode_index"] = record.m_u64EpisodeIndex;
    jsOut["review_seq"] = record.m_u64ReviewSeq;
    return dumpJson(jsOut);
}

std::optional<AnnotationReviewRecord> decodeAnnotationReview(const std::string &strJson) {
    Json js;
    try {
        js = parseJsonStrict(strJson, "AnnotationReviewRecord");
    } catch (const std::exception &) {
        return std::nullopt;
    }
    if (!js.is_object()) {
        return std::nullopt;
    }
    AnnotationReviewRecord record;
    record.m_strProjectId = stringOrEmpty(js, "project_id");
    record.m_strPackageId = stringOrEmpty(js, "package_id");
    record.m_u64EpisodeIndex = js.value("episode_index", 0ULL);
    record.m_u64ReviewSeq = js.value("review_seq", 0ULL);
    record.m_jsBody = js;
    return record;
}

std::optional<AnnotationEpisodeRecord> decodeAnnotationEpisode(const std::string &strJson) {
    Json js;
    try {
        js = parseJsonStrict(strJson, "AnnotationEpisodeRecord");
    } catch (const std::exception &) {
        return std::nullopt;
    }
    AnnotationEpisodeRecord record;
    record.m_strProjectId = stringOrEmpty(js, "project_id");
    record.m_strPackageId = stringOrEmpty(js, "package_id");
    record.m_u64EpisodeIndex = js.value("episode_index", 0ULL);
    record.m_u64PublishedVersion = js.value("published_version", 0ULL);
    record.m_u64DraftRevision = js.value("draft_revision", 0ULL);
    record.m_strDraftJson = stringOrEmpty(js, "draft_json");
    record.m_strAiSourcesJson = stringOrEmpty(js, "ai_sources");
    record.m_strEpisodeJson = stringOrEmpty(js, "episode_json");
    record.i64DraftSavedAtMs = js.value("draft_saved_at_ms", int64_t{0});
    record.m_strLeaseUserId = stringOrEmpty(js, "lease_user_id");
    record.m_strLeasePurpose = js.value("lease_purpose", "annotation");
    record.m_strLeaseTokenDigest = stringOrEmpty(js, "lease_token_digest");
    record.i64LeaseExpiresMs = js.value("lease_expires_ms", int64_t{0});
    record.m_strAnnotatorId = stringOrEmpty(js, "annotator_id");
    record.m_u64ReviewSeq = js.value("review_seq", 0ULL);
    return record;
}

}  // namespace engine
}  // namespace sp
