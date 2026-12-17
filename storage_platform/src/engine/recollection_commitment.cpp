#include "engine/recollection_commitment.h"

#include <algorithm>
#include <cstdint>
#include <exception>

#include "engine/keycodec.h"
#include "engine/metastate.h"

namespace sp::engine {
namespace {

bool isDigest(const std::string &strValue) {
    return strValue.size() == 64 &&
           std::all_of(strValue.begin(), strValue.end(), [](char ch) {
               return (ch >= '0' && ch <= '9') || (ch >= 'a' && ch <= 'f');
           });
}

}  // namespace

std::string recollectionCommitmentKey(const std::string &strProject,
                                     const std::string &strTask,
                                     const std::string &strScene) {
    return "active-learning/recollection-commitment/" + encodeSegment(strProject) +
           encodeSegment(strTask) + encodeSegment(strScene);
}

bool readRecollectionCommitment(MetaState &meta, const std::string &strProject,
                                const std::string &strTask, const std::string &strScene,
                                Json &jsCommitment) {
    jsCommitment = nullptr;
    const auto optRaw = meta.getGeneric(MetaState::cfMeta(),
                                      recollectionCommitmentKey(strProject, strTask, strScene));
    if (!optRaw) return true;
    try {
        Json jsRow = parseJsonStrict(*optRaw, "复采额度承诺");
        const Json &jsPlan = jsRow.at("plan_ref");
        const Json &jsTarget = jsRow.at("target_count");
        const Json &jsAllocated = jsRow.at("allocated_count");
        const Json &jsRevision = jsPlan.at("revision");
        if (jsRow.at("schema_version") != 1 || jsRow.at("project_id") != strProject ||
            jsRow.at("task_id") != strTask || jsRow.at("scene_id") != strScene ||
            !jsTarget.is_number_unsigned() || !jsAllocated.is_number_unsigned() ||
            !jsRevision.is_number_unsigned() || jsRevision == 0 ||
            !jsPlan.at("plan_id").is_string() || jsPlan.at("plan_id").get<std::string>().empty() ||
            !isDigest(jsPlan.at("sha256").get<std::string>()) ||
            !isDigest(jsRow.at("proposal_digest").get<std::string>()) ||
            !jsRow.at("instruction").is_string() || jsRow.at("instruction").get<std::string>().empty() ||
            jsTarget == 0 || jsTarget.get<std::uint64_t>() > 512 ||
            jsAllocated.get<std::uint64_t>() > jsTarget.get<std::uint64_t>()) {
            return false;
        }
        jsCommitment = std::move(jsRow);
        return true;
    } catch (const std::exception &) {
        return false;
    }
}

}  // namespace sp::engine
