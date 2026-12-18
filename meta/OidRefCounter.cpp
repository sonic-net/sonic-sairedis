#include "OidRefCounter.h"

#include "swss/logger.h"

#include <inttypes.h>
#include <limits>

using namespace saimeta;

namespace
{
    void incrementReferenceCount(sai_object_id_t oid, int32_t& count)
    {
        // SWSS_LOG_ENTER omitted: the caller already logs this hot path.
        if (count == std::numeric_limits<int32_t>::max())
        {
            SWSS_LOG_THROW("FATAL: object oid 0x%" PRIx64 " reference count would overflow", oid);
        }

        ++count;
    }
}

void OidRefCounter::clear()
{
    SWSS_LOG_ENTER();

    m_pendingIncrementCount = 0;
    m_bulkIncrementsActive = false;
    m_hash.clear();
}

bool OidRefCounter::objectReferenceExists(
        _In_ sai_object_id_t oid) const
{
    SWSS_LOG_ENTER();

    bool exists = m_hash.find(oid) != m_hash.end();

    SWSS_LOG_DEBUG("object 0x%" PRIx64 " reference: %s", oid, exists ? "exists" : "missing");

    return exists;
}

void OidRefCounter::startBulkReferenceIncrements()
{
    SWSS_LOG_ENTER();

    if (m_bulkIncrementsActive)
    {
        flushBulkReferenceIncrements();
    }

    m_bulkIncrementsActive = true;
}

void OidRefCounter::flushBulkReferenceIncrements()
{
    SWSS_LOG_ENTER();

    const auto count = m_pendingIncrementCount;
    m_pendingIncrementCount = 0;
    m_bulkIncrementsActive = false;

    for (std::size_t i = 0; i < count; ++i)
    {
        const auto& pending = m_pendingIncrements[i];
        // An OID must exist when buffered. Erasing a reference flushes first.
        m_hash.at(pending.oid) = pending.count;
    }
}

void OidRefCounter::objectReferenceIncrement(
        _In_ sai_object_id_t oid)
{
    SWSS_LOG_ENTER();

    if (oid == SAI_NULL_OBJECT_ID)
    {
        // We don't keep track of NULL object id's.
        return;
    }

    if (m_bulkIncrementsActive)
    {
        for (std::size_t i = 0; i < m_pendingIncrementCount; ++i)
        {
            auto& pending = m_pendingIncrements[i];
            if (pending.oid == oid)
            {
                incrementReferenceCount(oid, pending.count);
                return;
            }
        }
    }

    auto it = m_hash.find(oid);
    if (it == m_hash.end())
    {
        SWSS_LOG_THROW("FATAL: object oid 0x%" PRIx64 " not in reference map", oid);
    }

    if (m_bulkIncrementsActive && m_pendingIncrementCount < m_pendingIncrements.size())
    {
        int32_t count = it->second;
        incrementReferenceCount(oid, count);
        m_pendingIncrements[m_pendingIncrementCount++] = {oid, count};
        return;
    }

    incrementReferenceCount(oid, it->second);

    SWSS_LOG_DEBUG("increased reference on oid 0x%" PRIx64 " to %d", oid, it->second);
}

void OidRefCounter::objectReferenceIncrement(
        _In_ const sai_object_list_t& list)
{
    SWSS_LOG_ENTER();

    for (uint32_t i = 0; i < list.count; ++i)
    {
        objectReferenceIncrement(list.list[i]);
    }
}

void OidRefCounter::objectReferenceDecrement(
        _In_ sai_object_id_t oid)
{
    SWSS_LOG_ENTER();

    if (oid == SAI_NULL_OBJECT_ID)
    {
        // We don't keep track of NULL object id's.
        return;
    }

    if (m_bulkIncrementsActive)
    {
        flushBulkReferenceIncrements();
    }

    if (!objectReferenceExists(oid))
    {
        SWSS_LOG_THROW("FATAL: object oid 0x%" PRIx64 " not in reference map", oid);
    }

    m_hash[oid]--;

    if (m_hash[oid] < 0)
    {
        SWSS_LOG_THROW("FATAL: object oid 0x%" PRIx64 " reference count is negative!", oid);
    }

    SWSS_LOG_DEBUG("decreased reference on oid 0x%" PRIx64 " to %d", oid, m_hash[oid]);
}

void OidRefCounter::objectReferenceDecrement(
        _In_ const sai_object_list_t& list)
{
    SWSS_LOG_ENTER();

    for (uint32_t i = 0; i < list.count; ++i)
    {
        objectReferenceDecrement(list.list[i]);
    }
}

void OidRefCounter::objectReferenceInsert(
        _In_ sai_object_id_t oid)
{
    SWSS_LOG_ENTER();

    if (objectReferenceExists(oid))
    {
        SWSS_LOG_THROW("FATAL: object oid 0x%" PRIx64 " already in reference map", oid);
    }

    m_hash[oid] = 0;

    SWSS_LOG_DEBUG("inserted reference on 0x%" PRIx64 "", oid);
}

void OidRefCounter::objectReferenceRemove(
        _In_ sai_object_id_t oid)
{
    SWSS_LOG_ENTER();

    if (m_bulkIncrementsActive)
    {
        flushBulkReferenceIncrements();
    }

    if (objectReferenceExists(oid))
    {
        int32_t count = getObjectReferenceCount(oid);

        if (count > 0)
        {
            SWSS_LOG_THROW("FATAL: removing object oid 0x%" PRIx64 " but reference count is: %d", oid, count);
        }
    }
    else
    {
        SWSS_LOG_THROW("FATAL: object oid 0x%" PRIx64 " reference not in map", oid);
    }

    SWSS_LOG_DEBUG("removing object oid 0x%" PRIx64 " reference", oid);

    m_hash.erase(oid);
}

int32_t OidRefCounter::getObjectReferenceCount(
        _In_ sai_object_id_t oid) const
{
    SWSS_LOG_ENTER();

    if (objectReferenceExists(oid))
    {
        int32_t count = m_hash.at(oid);

        SWSS_LOG_DEBUG("reference count on oid 0x%" PRIx64 " is %d", oid, count);

        return count;
    }

    SWSS_LOG_THROW("FATAL: object oid 0x%" PRIx64 " reference not in map", oid);
}

bool OidRefCounter::isObjectInUse(
        _In_ sai_object_id_t oid) const
{
    SWSS_LOG_ENTER();

    return getObjectReferenceCount(oid) > 0;
}

std::unordered_map<sai_object_id_t, int32_t> OidRefCounter::getAllReferences() const
{
    SWSS_LOG_ENTER();

    return m_hash; // copy
}

std::vector<sai_object_id_t> OidRefCounter::getAllOids() const
{
    SWSS_LOG_ENTER();

    std::vector<sai_object_id_t> vec;

    for (auto& it: m_hash)
    {
        vec.push_back(it.first);
    }

    return vec;
}

void OidRefCounter::objectReferenceClear(
        _In_ sai_object_id_t oid)
{
    SWSS_LOG_ENTER();

    if (m_bulkIncrementsActive)
    {
        flushBulkReferenceIncrements();
    }

    if (objectReferenceExists(oid))
    {
        SWSS_LOG_DEBUG("removing object oid 0x%" PRIx64 " reference", oid);

        m_hash.erase(oid);
    }
    else
    {
        SWSS_LOG_THROW("FATAL: object oid 0x%" PRIx64 " reference not in map", oid);
    }
}
