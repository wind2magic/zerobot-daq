/**
 * @file collection_attribution_store.cpp
 * @brief 采集任务归属差异事件的 MetaState 只读适配与 staged 入口。
 *
 * 本文件不调用 applyBatch、不读 Blob/时钟/网络；stage 入口只把事件与 current pointer
 * 两条 RawWrite 追加到调用方父写集合。CT 默认读快照在编排接入前不受影响。
 */

#include "engine/collection_attribution_store.h"

#include <exception>

namespace sp::engine {

CollectionAttributionMetaStateReader::CollectionAttributionMetaStateReader(MetaState &meta)
    : m_meta(meta) {}

CollectionAttributionReadValue CollectionAttributionMetaStateReader::get(
    const std::string &strKey) {
    CollectionAttributionReadValue value;
    try {
        const std::optional<std::string> optRaw =
            m_meta.getGeneric(MetaState::cfMeta(), strKey);
        value.m_bOk = true;
        value.m_bFound = optRaw.has_value();
        if (optRaw.has_value()) value.m_strValue = *optRaw;
    } catch (const std::exception &) {
        value = CollectionAttributionReadValue{};
    }
    return value;
}

CollectionAttributionReadPage CollectionAttributionMetaStateReader::scanPrefix(
    const std::string &strPrefix, const std::string &strStartKey, std::size_t nMaxEntries,
    std::uint64_t u64MaxBytes) {
    CollectionAttributionReadPage page;
    try {
        const MetaState::BoundedScanResult raw = m_meta.scanPrefixBounded(
            MetaState::cfMeta(), strPrefix, strStartKey, nMaxEntries, u64MaxBytes);
        page.m_bOk = raw.m_bOk;
        page.m_bHasMore = raw.m_bHasMore;
        if (raw.m_bOk) {
            page.m_vEntries.reserve(raw.m_vEntries.size());
            for (const MetaState::RawEntry &entry : raw.m_vEntries) {
                page.m_vEntries.push_back(
                    CollectionAttributionReadEntry{entry.m_strKey, entry.m_strValue});
            }
        }
    } catch (const std::exception &) {
        page = CollectionAttributionReadPage{};
    }
    return page;
}

CollectionAttributionStageResult stageCollectionAttributionDecision(
    MetaState &meta, const CollectionAttributionStageRequest &request,
    std::vector<MetaState::RawWrite> &vParentWrites) {
    CollectionAttributionMetaStateReader reader(meta);
    return stageCollectionAttributionDecision(reader, request, vParentWrites);
}

CollectionAttributionListPage listCollectionAttributionEvents(
    MetaState &meta, const CollectionAttributionListRequest &request) {
    CollectionAttributionMetaStateReader reader(meta);
    return listCollectionAttributionEvents(reader, request);
}

}  // namespace sp::engine
