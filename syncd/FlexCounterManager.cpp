#include "FlexCounterManager.h"
#include "VidManager.h"

#include "swss/logger.h"

using namespace syncd;

#define MUTEX std::lock_guard<std::mutex> _lock(m_mutex);

FlexCounterManager::FlexCounterManager(
        _In_ std::shared_ptr<sairedis::SaiInterface> vendorSai,
        _In_ const std::string& dbCounters,
        _In_ const std::string& supportingBulkInstances,
        _In_ const std::shared_ptr<VirtualOidTranslator>& translator,
        _In_ bool authenticate):
    m_vendorSai(vendorSai),
    m_dbCounters(dbCounters),
    m_translator(translator),
    m_supportingBulkGroups(supportingBulkInstances),
    m_authenticate(authenticate)
{
    SWSS_LOG_ENTER();

    // empty
}

std::shared_ptr<FlexCounter> FlexCounterManager::getInstance(
        _In_ const std::string& instanceId)
{
    MUTEX;

    SWSS_LOG_ENTER();

    if (m_flexCounters.count(instanceId) == 0)
    {
        bool supportingBulk = (m_supportingBulkGroups.find(instanceId) != std::string::npos);
        auto counter = std::make_shared<FlexCounter>(
                instanceId, m_vendorSai, m_dbCounters, supportingBulk, m_translator, m_authenticate);

        m_flexCounters[instanceId] = counter;
    }

    return m_flexCounters.at(instanceId);
}

void FlexCounterManager::removeInstance(
        _In_ const std::string& instanceId)
{
    MUTEX;

    SWSS_LOG_ENTER();

    m_flexCounters.erase(instanceId);
}

void FlexCounterManager::removeAllCounters()
{
    MUTEX;

    SWSS_LOG_ENTER();

    m_flexCounters.clear();
}

void FlexCounterManager::removeCounterPlugins(
        _In_ const std::string& instanceId)
{
    SWSS_LOG_ENTER();

    auto fc = getInstance(instanceId);

    fc->removeCounterPlugins();

    if (fc->isDiscarded())
    {
        removeInstance(instanceId);
    }
}

void FlexCounterManager::addCounterPlugin(
        _In_ const std::string& instanceId,
        _In_ const std::vector<swss::FieldValueTuple>& values)
{
    SWSS_LOG_ENTER();

    auto fc = getInstance(instanceId);

    fc->addCounterPlugin(values);
}

void FlexCounterManager::addCounter(
        _In_ sai_object_id_t vid,
        _In_ sai_object_id_t rid,
        _In_ const std::string& instanceId,
        _In_ const std::vector<swss::FieldValueTuple>& values)
{
    SWSS_LOG_ENTER();

    auto fc = getInstance(instanceId);

    fc->addCounter(vid, rid, values);

    if (fc->isDiscarded())
    {
        removeInstance(instanceId);
    }
}

void FlexCounterManager::bulkAddCounter(
        _In_ const std::vector<sai_object_id_t> &vids,
        _In_ const std::vector<sai_object_id_t> &rids,
        _In_ const std::string& instanceId,
        _In_ const std::vector<swss::FieldValueTuple>& values)
{
    SWSS_LOG_ENTER();

    auto fc = getInstance(instanceId);

    sai_object_type_t objectType = VidManager::objectTypeQuery(vids.at(0)); // VID and RID will have the same object type

    fc->bulkAddCounter(objectType, vids, rids, values);

    if (fc->isDiscarded())
    {
        removeInstance(instanceId);
    }
}

void FlexCounterManager::removeCounter(
        _In_ sai_object_id_t vid,
        _In_ const std::string& instanceId)
{
    SWSS_LOG_ENTER();

    auto fc = getInstance(instanceId);

    fc->removeCounter(vid);

    if (fc->isDiscarded())
    {
        removeInstance(instanceId);
    }
}

std::vector<std::pair<std::string, sai_object_id_t>> FlexCounterManager::removeCounters(
        _In_ const std::function<bool(sai_object_id_t)>& shouldRemove)
{
    SWSS_LOG_ENTER();

    std::map<std::string, std::shared_ptr<FlexCounter>> flexCounters;

    {
        MUTEX;

        flexCounters = m_flexCounters;
    }

    std::vector<std::pair<std::string, sai_object_id_t>> removed;

    for (auto& kv: flexCounters)
    {
        auto& fc = kv.second;

        for (auto vid: fc->getCounterVids())
        {
            if (shouldRemove(vid))
            {
                fc->removeCounter(vid);

                removed.emplace_back(kv.first, vid);
            }
        }

        if (fc->isDiscarded())
        {
            removeInstance(kv.first);
        }
    }

    return removed;
}
