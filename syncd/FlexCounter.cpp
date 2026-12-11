#include <inttypes.h>
#include <algorithm>
#include <unordered_map>
#include <map>
#include <vector>
#include <string>
#include <mutex>

#include "FlexCounter.h"
#include "PollCycleGuard.h"
#include "UpdateLock.h"
#include "VendorSaiOptions.h"
#include "VidManager.h"
#include "VirtualOidTranslator.h"

#include <chrono>
#include <nlohmann/json.hpp>
#include "meta/sai_serialize.h"

#include "swss/redisapi.h"
#include "swss/tokenize.h"
#include "swss/dbconnector.h"

using namespace syncd;
using namespace std;
using json = nlohmann::json;


#define MUTEX std::unique_lock<std::mutex> _lock(m_syncState.mutex);
#define MUTEX_UNLOCK _lock.unlock();
#define UPDATE_LOCK UpdateLock _lock(m_syncState);
#define QUERY_LOCK UpdateLock _lock(m_syncState, UpdateLock::Mode::ReadOnly);

namespace
{
    // Iterators into live maps cannot survive a checkpoint: a waiting update may
    // erase or replace entries. Snapshot only keys and look up current data later.
    template <typename Map>
    std::vector<typename Map::key_type> snapshotKeys(
            _In_ const Map& objects)
    {
        SWSS_LOG_ENTER();

        std::vector<typename Map::key_type> keys;
        keys.reserve(objects.size());

        for (const auto& object : objects)
        {
            keys.push_back(object.first);
        }

        return keys;
    }
}

// Reconnect backoff used when the poll interval is not yet configured.
#define FLEX_COUNTER_RECONNECT_BACKOFF_MS 1000

// Log one message per this many consecutive poll failures, so that a persistent
// COUNTERS_DB outage does not flood syslog at the poll rate.
#define FLEX_COUNTER_POLL_FAILURE_LOG_INTERVAL 60

static const std::string COUNTER_TYPE_PORT = "Port Counter";
static const std::string ATTR_TYPE_PORT_PHY_ATTR = "Port Phy Attributes";
static const std::string ATTR_TYPE_PORT_PHY_SERDES_ATTR = "Port Phy Serdes Attributes";
static const std::string COUNTER_TYPE_PORT_DEBUG = "Port Debug Counter";
static const std::string COUNTER_TYPE_QUEUE = "Queue Counter";
static const std::string COUNTER_TYPE_PG = "Priority Group Counter";
static const std::string COUNTER_TYPE_RIF = "Rif Counter";
static const std::string COUNTER_TYPE_SWITCH_DEBUG = "Switch Debug Counter";
static const std::string COUNTER_TYPE_MACSEC_FLOW = "MACSEC Flow Counter";
static const std::string COUNTER_TYPE_MACSEC_SA = "MACSEC SA Counter";
static const std::string COUNTER_TYPE_FLOW = "Flow Counter";
static const std::string COUNTER_TYPE_TUNNEL = "Tunnel Counter";
static const std::string COUNTER_TYPE_BUFFER_POOL = "Buffer Pool Counter";
static const std::string COUNTER_TYPE_ENI = "DASH ENI Counter";
static const std::string COUNTER_TYPE_HA_SET = "DASH HA Set Counter";
static const std::string COUNTER_TYPE_METER_BUCKET = "DASH Meter Bucket Counter";
static const std::string COUNTER_TYPE_POLICER = "Policer Counter";
static const std::string COUNTER_TYPE_SRV6 = "SRv6 Counter";
static const std::string COUNTER_TYPE_SWITCH = "Switch Counter";
static const std::string ATTR_TYPE_QUEUE = "Queue Attribute";
static const std::string ATTR_TYPE_PG = "Priority Group Attribute";
static const std::string ATTR_TYPE_MACSEC_SA = "MACSEC SA Attribute";
static const std::string ATTR_TYPE_ACL_COUNTER = "ACL Counter Attribute";
static const std::string COUNTER_TYPE_WRED_ECN_QUEUE = "WRED Queue Counter";
static const std::string COUNTER_TYPE_WRED_ECN_PORT = "WRED Port Counter";
static const std::string COUNTER_TYPE_ICMP_ECHO_SESSION = "ICMP Echo Session Counter";
static const std::string ATTR_TYPE_OTN_ATTENUATOR_ATTR = "OTN Attenuator Attributes";
static const std::string ATTR_TYPE_OTN_OA_ATTR = "OTN OA Attributes";

static const std::unordered_map<std::string, bool> statusMap =
{
    { "enable",  true  },
    { "disable", false }
};

static const std::unordered_map<std::string, sai_stats_mode_t> statsModeMap =
{
    { STATS_MODE_READ,           SAI_STATS_MODE_READ           },
    { STATS_MODE_READ_AND_CLEAR, SAI_STATS_MODE_READ_AND_CLEAR }
};

const std::map<std::string, std::string> FlexCounter::m_plugIn2CounterType = {
    {QUEUE_PLUGIN_FIELD, COUNTER_TYPE_QUEUE},
    {PG_PLUGIN_FIELD, COUNTER_TYPE_PG},
    {PORT_PLUGIN_FIELD, COUNTER_TYPE_PORT},
    {RIF_PLUGIN_FIELD, COUNTER_TYPE_RIF},
    {BUFFER_POOL_PLUGIN_FIELD, COUNTER_TYPE_BUFFER_POOL},
    {TUNNEL_PLUGIN_FIELD, COUNTER_TYPE_TUNNEL},
    {FLOW_COUNTER_PLUGIN_FIELD, COUNTER_TYPE_FLOW},
    {WRED_QUEUE_PLUGIN_FIELD, COUNTER_TYPE_WRED_ECN_QUEUE},
    {WRED_PORT_PLUGIN_FIELD, COUNTER_TYPE_WRED_ECN_PORT},
    {OTN_ATTENUATOR_PLUGIN_FIELD, ATTR_TYPE_OTN_ATTENUATOR_ATTR},
    {OTN_OA_PLUGIN_FIELD, ATTR_TYPE_OTN_OA_ATTR},
};

const std::map<std::tuple<sai_object_type_t, std::string>, std::string> FlexCounter::m_objectTypeField2CounterType = {
    {{SAI_OBJECT_TYPE_PORT, PORT_COUNTER_ID_LIST}, COUNTER_TYPE_PORT},
    {{SAI_OBJECT_TYPE_PORT, PORT_PHY_ATTR_ID_LIST}, ATTR_TYPE_PORT_PHY_ATTR},
    {{SAI_OBJECT_TYPE_PORT_SERDES, PORT_PHY_SERDES_ATTR_ID_LIST}, ATTR_TYPE_PORT_PHY_SERDES_ATTR},
    {{SAI_OBJECT_TYPE_PORT, PORT_DEBUG_COUNTER_ID_LIST}, COUNTER_TYPE_PORT_DEBUG},
    {{SAI_OBJECT_TYPE_QUEUE, QUEUE_COUNTER_ID_LIST}, COUNTER_TYPE_QUEUE},
    {{SAI_OBJECT_TYPE_QUEUE, QUEUE_ATTR_ID_LIST}, ATTR_TYPE_QUEUE},
    {{SAI_OBJECT_TYPE_INGRESS_PRIORITY_GROUP, PG_COUNTER_ID_LIST}, COUNTER_TYPE_PG},
    {{SAI_OBJECT_TYPE_INGRESS_PRIORITY_GROUP, PG_ATTR_ID_LIST}, ATTR_TYPE_PG},
    {{SAI_OBJECT_TYPE_ROUTER_INTERFACE, RIF_COUNTER_ID_LIST}, COUNTER_TYPE_RIF},
    {{SAI_OBJECT_TYPE_SWITCH, SWITCH_DEBUG_COUNTER_ID_LIST}, COUNTER_TYPE_SWITCH_DEBUG},
    {{SAI_OBJECT_TYPE_MACSEC_FLOW, MACSEC_FLOW_COUNTER_ID_LIST}, COUNTER_TYPE_MACSEC_FLOW},
    {{SAI_OBJECT_TYPE_MACSEC_SA, MACSEC_SA_COUNTER_ID_LIST}, COUNTER_TYPE_MACSEC_SA},
    {{SAI_OBJECT_TYPE_MACSEC_SA, MACSEC_SA_ATTR_ID_LIST}, ATTR_TYPE_MACSEC_SA},
    {{SAI_OBJECT_TYPE_ACL_COUNTER, ACL_COUNTER_ATTR_ID_LIST}, ATTR_TYPE_ACL_COUNTER},
    {{SAI_OBJECT_TYPE_COUNTER, FLOW_COUNTER_ID_LIST}, COUNTER_TYPE_FLOW},
    {{SAI_OBJECT_TYPE_POLICER, POLICER_COUNTER_ID_LIST}, COUNTER_TYPE_POLICER},
    {{SAI_OBJECT_TYPE_TUNNEL, TUNNEL_COUNTER_ID_LIST}, COUNTER_TYPE_TUNNEL},
    {{(sai_object_type_t)SAI_OBJECT_TYPE_ENI, ENI_COUNTER_ID_LIST}, COUNTER_TYPE_ENI},
    {{(sai_object_type_t)SAI_OBJECT_TYPE_HA_SET, HA_SET_COUNTER_ID_LIST}, COUNTER_TYPE_HA_SET},
    {{(sai_object_type_t)SAI_OBJECT_TYPE_ENI, DASH_METER_COUNTER_ID_LIST}, COUNTER_TYPE_METER_BUCKET},
    {{SAI_OBJECT_TYPE_COUNTER, SRV6_COUNTER_ID_LIST}, COUNTER_TYPE_SRV6},
    {{SAI_OBJECT_TYPE_SWITCH, SWITCH_COUNTER_ID_LIST}, COUNTER_TYPE_SWITCH},
    {{SAI_OBJECT_TYPE_ICMP_ECHO_SESSION, ICMP_ECHO_SESSION_COUNTER_ID_LIST}, COUNTER_TYPE_ICMP_ECHO_SESSION},
    {{(sai_object_type_t)SAI_OBJECT_TYPE_OTN_ATTENUATOR, OTN_ATTENUATOR_ATTR_ID_LIST}, ATTR_TYPE_OTN_ATTENUATOR_ATTR},
    {{(sai_object_type_t)SAI_OBJECT_TYPE_OTN_OA, OTN_OA_ATTR_ID_LIST}, ATTR_TYPE_OTN_OA_ATTR},
};

BaseCounterContext::BaseCounterContext(
        _In_ const std::string& name,
        _In_ const std::string& instance,
        _In_ std::shared_ptr<const PollingState> pollingState):
    m_name(name),
    m_instanceId(instance),
    m_pollingState(std::move(pollingState))
{
    SWSS_LOG_ENTER();

    if (!m_pollingState)
    {
        SWSS_LOG_THROW("Counter context requires polling state");
    }
}

void BaseCounterContext::clearSamples(
        _In_ sai_stats_mode_t statsMode)
{
    SWSS_LOG_ENTER();

    m_sampledEpochs.clear();
    m_pollStatsMode = statsMode;
    m_pollEpochs.clear();

    // Freeze registration epochs for the whole context, including VIDs
    // split across scalar and bulk prefixes. New registrations are first
    // admitted in the next sweep.
    const auto& registrations = m_pollingState->registrations;
    auto registration = registrations.lower_bound({m_name, SAI_NULL_OBJECT_ID});

    while (registration != registrations.end() && registration->first.first == m_name)
    {
        m_pollEpochs.emplace(registration->first.second, registration->second.epoch);
        ++registration;
    }
}

bool BaseCounterContext::isPollRegistrationCurrent(
        _In_ sai_object_id_t vid) const
{
    SWSS_LOG_ENTER();

    const auto initial = m_pollEpochs.find(vid);
    const auto& registrations = m_pollingState->registrations;
    const auto current = registrations.find({m_name, vid});

    return initial != m_pollEpochs.end() && current != registrations.end() &&
        initial->second == current->second.epoch;
}

void BaseCounterContext::markSampled(
        _In_ sai_object_id_t vid)
{
    SWSS_LOG_ENTER();

    if (isPollRegistrationCurrent(vid))
    {
        m_sampledEpochs[vid] = m_pollEpochs.at(vid);
    }
}

bool BaseCounterContext::isSampleReady(
        _In_ sai_object_id_t vid) const
{
    SWSS_LOG_ENTER();

    // Preserve existing plugin membership, including failed polls, when no
    // update interrupted the sweep. Read-only queries preserve those inputs.
    // A sweep interrupted by an update must not expose a newly
    // enrolled or removed/re-enrolled registration using an earlier lifetime's
    // sample. Refreshes of existing registrations wait for this pass and its
    // plugins, preserving completed cleared samples before accepted changes
    // are applied.
    // Object removal deliberately excludes registrations from later plugins:
    // their final cleared sample is not guaranteed an aggregate. This prevents
    // post-removal scripts from consuming/recreating stale VID data.
    if (!m_pollingState->yielded)
    {
        return true;
    }

    const auto sample = m_sampledEpochs.find(vid);

    if (sample == m_sampledEpochs.end())
    {
        return false;
    }

    const auto& registrations = m_pollingState->registrations;
    const auto registration = registrations.find({m_name, vid});

    return registration != registrations.end() &&
        registration->second.epoch == sample->second;
}

void BaseCounterContext::addPlugins(
    _In_ const std::vector<std::string>& shaStrings)
{
    SWSS_LOG_ENTER();

    for (const auto &sha : shaStrings)
    {
        auto ret = m_plugins.insert(sha);
        if (ret.second)
        {
            SWSS_LOG_NOTICE("%s counters plugin %s registered", m_name.c_str(), sha.c_str());
        }
        else
        {
            SWSS_LOG_NOTICE("Plugin %s already registered, skipping", sha.c_str());
        }
    }
}

void BaseCounterContext::setNoDoubleCheckBulkCapability(
    _In_ bool noDoubleCheckBulkCapability)
{
    SWSS_LOG_ENTER();
    no_double_check_bulk_capability = noDoubleCheckBulkCapability;
}

void BaseCounterContext::setBulkChunkSize(
    _In_ uint32_t bulkChunkSize)
{
    SWSS_LOG_ENTER();
    default_bulk_chunk_size = bulkChunkSize;
}

void BaseCounterContext::setBulkChunkSizePerPrefix(
    _In_ const std::string& bulkChunkSizePerPrefix)
{
    SWSS_LOG_ENTER();
    m_bulkChunkSizePerPrefix = bulkChunkSizePerPrefix;
}

template <typename StatType,
          typename Enable = void>
struct CounterIds
{
    CounterIds(
            _In_ sai_object_id_t id,
            _In_ const std::vector<StatType> &ids
    ): rid(id), counter_ids(ids) {}
    void setStatsMode(sai_stats_mode_t statsMode) {}
    sai_stats_mode_t getStatsMode() const
    {
        SWSS_LOG_ENTER();
        SWSS_LOG_THROW("This counter type has no stats mode field");
        // GCC 8.3 requires a return value here
        return SAI_STATS_MODE_READ_AND_CLEAR;
    }
    sai_object_id_t rid;
    std::vector<StatType> counter_ids;
};

// CounterIds structure contains stats mode, now buffer pool is the only one
// has member stats_mode.
template <typename StatType>
struct CounterIds<StatType, typename std::enable_if_t<std::is_same<StatType, sai_buffer_pool_stat_t>::value> >
{
    CounterIds(
            _In_ sai_object_id_t id,
            _In_ const std::vector<StatType> &ids
    ): rid(id), counter_ids(ids)
    {
        SWSS_LOG_ENTER();
    }

    void setStatsMode(sai_stats_mode_t statsMode)
    {
        SWSS_LOG_ENTER();
        stats_mode = statsMode;
    }

    sai_stats_mode_t getStatsMode() const
    {
        SWSS_LOG_ENTER();
        return stats_mode;
    }
    sai_object_id_t rid;
    std::vector<StatType> counter_ids;
    sai_stats_mode_t stats_mode;
};

template <typename T>
struct HasStatsMode
{
    template <typename U>
    static void check(decltype(&U::stats_mode));
    template <typename U>
    static int check(...);

    enum { value = std::is_void<decltype(check<T>(0))>::value };
};

// BulkStatsContext is used to store bulk counter related
// data and avoid construct them each time calling SAI bulk API
template <typename StatType>
struct BulkStatsContext
{
    std::vector<sai_object_id_t> object_vids;
    std::vector<sai_object_key_t> object_keys;
    std::vector<StatType> counter_ids;
    std::vector<sai_status_t> object_statuses;
    std::vector<uint64_t> counters;
    std::string name;
    uint32_t default_bulk_chunk_size;
    std::unordered_set<sai_object_id_t> object_vids_set;
};

// TODO: use if const expression when cpp17 is supported
template <typename StatType>
std::string serializeStat(
        _In_ const StatType stat)
{
    SWSS_LOG_ENTER();
    SWSS_LOG_THROW("serializeStat for default type parameter is not implemented");
    // GCC 8.3 requires a return value here
    return "";
}

template <>
std::string serializeStat(
        _In_ const sai_port_stat_t stat)
{
    SWSS_LOG_ENTER();
    return sai_serialize_port_stat(stat);
}

template <>
std::string serializeStat(
        _In_ const sai_policer_stat_t stat)
{
    SWSS_LOG_ENTER();
    return sai_serialize_policer_stat(stat);
}

template <>
std::string serializeStat(
        _In_ const sai_queue_stat_t stat)
{
    SWSS_LOG_ENTER();
    return sai_serialize_queue_stat(stat);
}

template <>
std::string serializeStat(
        _In_ const sai_ingress_priority_group_stat_t stat)
{
    SWSS_LOG_ENTER();
    return sai_serialize_ingress_priority_group_stat(stat);
}

template <>
std::string serializeStat(
        _In_ const sai_router_interface_stat_t stat)
{
    SWSS_LOG_ENTER();
    return sai_serialize_router_interface_stat(stat);
}

template <>
std::string serializeStat(
        _In_ const sai_switch_stat_t stat)
{
    SWSS_LOG_ENTER();
    return sai_serialize_switch_stat(stat);
}

template <>
std::string serializeStat(
        _In_ const sai_macsec_flow_stat_t stat)
{
    SWSS_LOG_ENTER();
    return sai_serialize_macsec_flow_stat(stat);
}

template <>
std::string serializeStat(
        _In_ const sai_macsec_sa_stat_t stat)
{
    SWSS_LOG_ENTER();
    return sai_serialize_macsec_sa_stat(stat);
}

template <>
std::string serializeStat(
        _In_ const sai_counter_stat_t stat)
{
    SWSS_LOG_ENTER();
    return sai_serialize_counter_stat(stat);
}

template <>
std::string serializeStat(
        _In_ const sai_tunnel_stat_t stat)
{
    SWSS_LOG_ENTER();
    return sai_serialize_tunnel_stat(stat);
}

template <>
std::string serializeStat(
        _In_ const sai_buffer_pool_stat_t stat)
{
    SWSS_LOG_ENTER();
    return sai_serialize_buffer_pool_stat(stat);
}

template <>
std::string serializeStat(
        _In_ const sai_eni_stat_t stat)
{
    SWSS_LOG_ENTER();
    return sai_serialize_eni_stat(stat);
}

template <>
std::string serializeStat(
        _In_ const sai_meter_bucket_entry_stat_t stat)
{
    SWSS_LOG_ENTER();
    return sai_serialize_meter_bucket_entry_stat(stat);
}

template <>
std::string serializeStat(
        _In_ const sai_ha_set_stat_t stat)
{
    SWSS_LOG_ENTER();
    return sai_serialize_ha_set_stat(stat);
}

template <>
std::string serializeStat(
        _In_ const sai_icmp_echo_session_stat_t stat)
{
    SWSS_LOG_ENTER();
    return sai_serialize_icmp_echo_session_stat(stat);
}

/*
 * Counter name as written to COUNTERS_DB, serialized once per thread, since
 * each poll writes the names of all counters of all objects, and serializing
 * an enum value searches all values of the enum.
 */
template <typename StatType>
const std::string& serializeStatCached(
        _In_ const StatType stat)
{
    // SWSS_LOG_ENTER(); // disabled for performance reasons, called per counter

    static thread_local std::unordered_map<int32_t, std::string> names;

    auto it = names.find(static_cast<int32_t>(stat));

    if (it == names.end())
    {
        it = names.emplace(static_cast<int32_t>(stat), serializeStat(stat)).first;
    }

    return it->second;
}

template <typename StatType>
void deserializeStat(
        _In_ const char* name,
        _Out_ StatType *stat)
{
    SWSS_LOG_ENTER();
    SWSS_LOG_THROW("deserializeStat for default type parameter is not implemented");
}

template <>
void deserializeStat(
        _In_ const char* name,
        _Out_ sai_port_stat_t *stat)
{
    SWSS_LOG_ENTER();
    sai_deserialize_port_stat(name, stat);
}

template <>
void deserializeStat(
        _In_ const char* name,
        _Out_ sai_policer_stat_t *stat)
{
    SWSS_LOG_ENTER();
    sai_deserialize_policer_stat(name, stat);
}

template <>
void deserializeStat(
        _In_ const char* name,
        _Out_ sai_queue_stat_t *stat)
{
    SWSS_LOG_ENTER();
    sai_deserialize_queue_stat(name, stat);
}

template <>
void deserializeStat(
        _In_ const char* name,
        _Out_ sai_ingress_priority_group_stat_t *stat)
{
    SWSS_LOG_ENTER();
    sai_deserialize_ingress_priority_group_stat(name, stat);
}

template <>
void deserializeStat(
        _In_ const char* name,
        _Out_ sai_router_interface_stat_t *stat)
{
    SWSS_LOG_ENTER();
    sai_deserialize_router_interface_stat(name, stat);
}

template <>
void deserializeStat(
        _In_ const char* name,
        _Out_ sai_switch_stat_t *stat)
{
    SWSS_LOG_ENTER();
    sai_deserialize_switch_stat(name, stat);
}

template <>
void deserializeStat(
        _In_ const char* name,
        _Out_ sai_macsec_flow_stat_t *stat)
{
    SWSS_LOG_ENTER();
    sai_deserialize_macsec_flow_stat(name, stat);
}

template <>
void deserializeStat(
        _In_ const char* name,
        _Out_ sai_macsec_sa_stat_t *stat)
{
    SWSS_LOG_ENTER();
    sai_deserialize_macsec_sa_stat(name, stat);
}

template <>
void deserializeStat(
        _In_ const char* name,
        _Out_ sai_counter_stat_t *stat)
{
    SWSS_LOG_ENTER();
    sai_deserialize_counter_stat(name, stat);
}

template <>
void deserializeStat(
        _In_ const char* name,
        _Out_ sai_tunnel_stat_t *stat)
{
    SWSS_LOG_ENTER();
    sai_deserialize_tunnel_stat(name, stat);
}

template <>
void deserializeStat(
        _In_ const char* name,
        _Out_ sai_buffer_pool_stat_t *stat)
{
    SWSS_LOG_ENTER();
    sai_deserialize_buffer_pool_stat(name, stat);
}

template <>
void deserializeStat(
        _In_ const char* name,
        _Out_ sai_eni_stat_t *stat)
{
    SWSS_LOG_ENTER();
    sai_deserialize_eni_stat(name, stat);
}

template <>
void deserializeStat(
        _In_ const char* name,
        _Out_ sai_meter_bucket_entry_stat_t *stat)
{
    SWSS_LOG_ENTER();
    sai_deserialize_meter_bucket_entry_stat(name, stat);
}

template <>
void deserializeStat(
        _In_ const char* name,
        _Out_ sai_ha_set_stat_t *stat)
{
    SWSS_LOG_ENTER();
    sai_deserialize_ha_set_stat(name, stat);
}

template <>
void deserializeStat(
        _In_ const char* name,
        _Out_ sai_icmp_echo_session_stat_t *stat)
{
    SWSS_LOG_ENTER();
    sai_deserialize_icmp_echo_session_stat(name, stat);
}
template <typename AttrType>
void deserializeAttr(
        _In_ const std::string& name,
        _Out_ AttrType &attr)
{
    SWSS_LOG_ENTER();
    SWSS_LOG_THROW("deserializeAttr for default type parameter is not implemented");
}

template <>
void deserializeAttr(
        _In_ const std::string& name,
        _Out_ sai_queue_attr_t &attr)
{
    SWSS_LOG_ENTER();
    sai_deserialize_queue_attr(name, attr);
}

template <>
void deserializeAttr(
        _In_ const std::string& name,
        _Out_ sai_ingress_priority_group_attr_t &attr)
{
    SWSS_LOG_ENTER();
    sai_deserialize_ingress_priority_group_attr(name, attr);
}

template <>
void deserializeAttr(
        _In_ const std::string& name,
        _Out_ sai_macsec_sa_attr_t &attr)
{
    SWSS_LOG_ENTER();
    sai_deserialize_macsec_sa_attr(name, attr);
}

template <>
void deserializeAttr(
        _In_ const std::string& name,
        _Out_ sai_acl_counter_attr_t &attr)
{
    SWSS_LOG_ENTER();
    sai_deserialize_acl_counter_attr(name, attr);
}

template <>
void deserializeAttr(
        _In_ const std::string& name,
        _Out_ sai_port_attr_t &attr)
{
    SWSS_LOG_ENTER();
    sai_deserialize_port_attr(name, attr);
}

template <>
void deserializeAttr(
        _In_ const std::string& name,
        _Out_ sai_otn_attenuator_attr_t &attr)
{
    SWSS_LOG_ENTER();
    sai_deserialize_otn_attenuator_attr(name, attr);
}

template <>
void deserializeAttr(
        _In_ const std::string& name,
        _Out_ sai_otn_oa_attr_t &attr)
{
    SWSS_LOG_ENTER();
    sai_deserialize_otn_oa_attr(name, attr);
}

template <typename StatType>
class CounterContext : public BaseCounterContext
{
    std::map<std::string, uint32_t> m_counterChunkSizeMapFromPrefix;

protected:
    sai_object_id_t m_switchId = SAI_NULL_OBJECT_ID;
    struct CounterGroupRef
    {
        size_t idx;
        size_t size;
    };
    CounterGroupRef makeCounterGroupRef(size_t idx, size_t size)
    {
        SWSS_LOG_ENTER();
        return {idx, size};
    }
public:
    typedef CounterIds<StatType> CounterIdsType;
    typedef BulkStatsContext<StatType> BulkContextType;
    struct BulkPollPlan
    {
        std::vector<sai_object_id_t> object_vids;

        std::vector<sai_object_key_t> object_keys;

        std::vector<sai_status_t> object_statuses;

        std::vector<uint64_t> counters;

        std::vector<StatType> counter_ids;

        std::shared_ptr<BulkContextType> result_context;

        std::string name;

        uint32_t default_bulk_chunk_size;
    };

    CounterContext(
            _In_ const std::string &name,
            _In_ const std::string &instance,
            _In_ sai_object_type_t object_type,
            _In_ sairedis::SaiInterface *vendor_sai,
            _In_ std::shared_ptr<const BaseCounterContext::PollingState> pollingState):
    BaseCounterContext(name, instance, std::move(pollingState)),
    m_objectType(object_type),
    m_vendorSai(vendor_sai)
    {
        SWSS_LOG_ENTER();
    }

    std::set<sai_object_id_t> getRegisteredObjectVids(
            _In_ const std::vector<sai_object_id_t>& vids) const override
    {
        SWSS_LOG_ENTER();

        std::set<sai_object_id_t> result;

        if (vids.empty())
        {
            return result;
        }

        const std::set<sai_object_id_t> requested(vids.begin(), vids.end());

        for (const auto vid : requested)
        {
            const auto object = m_objectIdsMap.find(vid);

            if (object != m_objectIdsMap.end())
            {
                result.insert(vid);
            }
        }

        // Scan each fragment once, not once per VID in a bulk enrollment.
        for (const auto& fragment : m_bulkContexts)
        {
            const auto& ctx = *fragment.second;

            for (size_t i = 0; i < ctx.object_vids.size(); ++i)
            {
                if (requested.count(ctx.object_vids[i]))
                {
                    result.insert(ctx.object_vids[i]);
                }
            }
        }

        return result;
    }

    virtual void addObjectWithCounterGroups(
            _In_ sai_object_id_t vid,
            _In_ sai_object_id_t rid,
            _In_ const std::vector<std::string> &idStrings,
            _In_ const std::string &per_object_stats_mode) override
    {
        SWSS_LOG_ENTER();
        sai_stats_mode_t instance_stats_mode = SAI_STATS_MODE_READ_AND_CLEAR;
        sai_stats_mode_t effective_stats_mode;
        // TODO: use if const expression when c++17 is supported
        if (HasStatsMode<CounterIdsType>::value)
        {
            if (per_object_stats_mode == STATS_MODE_READ_AND_CLEAR)
            {
                instance_stats_mode = SAI_STATS_MODE_READ_AND_CLEAR;
            }
            else if (per_object_stats_mode == STATS_MODE_READ)
            {
                instance_stats_mode = SAI_STATS_MODE_READ;
            }
            else
            {
                SWSS_LOG_WARN("Stats mode %s not supported for flex counter. Using STATS_MODE_READ_AND_CLEAR", per_object_stats_mode.c_str());
            }

            effective_stats_mode = (m_pollingState->statsMode == SAI_STATS_MODE_READ_AND_CLEAR ||
                                    instance_stats_mode == SAI_STATS_MODE_READ_AND_CLEAR) ? SAI_STATS_MODE_READ_AND_CLEAR : SAI_STATS_MODE_READ;
        }
        else
        {
            effective_stats_mode = m_pollingState->statsMode;
        }

        std::vector<StatType> counter_ids;
        for (const auto &str : idStrings)
        {
            StatType stat;
            deserializeStat(str.c_str(), &stat);
            counter_ids.push_back(stat);
        }

        std::set<StatType> counter_ids_set = setupBaseCounterGroup(rid, counter_ids, effective_stats_mode);
        counter_ids = std::vector<StatType>(counter_ids_set.begin(), counter_ids_set.end());
        updateSupportedCounterGroups(rid, vid, counter_ids, effective_stats_mode);

        if (m_objectSupportedCountersGroupMap.count(vid) == 0)
        {
            return; // This vid has no supported counters
        }
        size_t groupIndex = m_objectSupportedCountersGroupMap[vid];
        std::set<StatType>& supportedIdsSet = m_supportedCounterGroups[groupIndex];
        if (supportedIdsSet.empty())
        {
            return;
        }
        std::vector<StatType> supportedIds(supportedIdsSet.begin(), supportedIdsSet.end());

        if (double_confirm_supported_counters)
        {
            std::vector<uint64_t> stats(supportedIds.size());

            if (!collectData(rid, supportedIds, effective_stats_mode, false, stats))
            {
                SWSS_LOG_ERROR("%s RID %s VID %s can't provide the statistic",  m_name.c_str(),
                               sai_serialize_object_id(rid).c_str(), sai_serialize_object_id(vid).c_str());
                throw std::runtime_error("Test counter poll failed on populating m_objectIdsMap");
            }
        }

        bool supportBulk;
        // TODO: use if const expression when cpp17 is supported
        if (HasStatsMode<CounterIdsType>::value)
        {
            supportBulk = false;
        }
        else
        {
            supportBulk = no_double_check_bulk_capability || checkBulkCapability(vid, rid, supportedIds);
        }

        if (!supportBulk)
        {
            auto counter_data = std::make_shared<CounterIds<StatType>>(rid, supportedIds);
            // TODO: use if const expression when cpp17 is supported
            if (HasStatsMode<CounterIdsType>::value)
            {
                counter_data->setStatsMode(instance_stats_mode);
            }
            m_objectIdsMap.emplace(vid, counter_data);
        }
        else if (m_counterChunkSizeMapFromPrefix.empty())
        {
            std::sort(supportedIds.begin(), supportedIds.end());
            auto bulkContext = getBulkStatsContext(supportedIds, "default", default_bulk_chunk_size);
            addBulkStatsContext(vid, rid, supportedIds, *bulkContext.get());
        }
        else
        {
            std::map<std::string, vector<StatType>> counter_prefix_map;
            std::vector<StatType> default_partition;
            createCounterBulkChunkSizePerPrefixPartition(supportedIds, counter_prefix_map, default_partition);

            for (auto &counterPrefix : counter_prefix_map)
            {
                std::sort(counterPrefix.second.begin(), counterPrefix.second.end());
                auto bulkContext = getBulkStatsContext(counterPrefix.second, counterPrefix.first, m_counterChunkSizeMapFromPrefix[counterPrefix.first]);
                addBulkStatsContext(vid, rid, counterPrefix.second, *bulkContext.get());
            }

            std::sort(default_partition.begin(), default_partition.end());
            auto bulkContext = getBulkStatsContext(default_partition, "default", default_bulk_chunk_size);
            addBulkStatsContext(vid, rid, default_partition, *bulkContext.get());
        }
    }

    // For those object type who support per object stats mode, e.g. buffer pool.
    virtual void addObject(
            _In_ sai_object_id_t vid,
            _In_ sai_object_id_t rid,
            _In_ const std::vector<std::string> &idStrings,
            _In_ const std::string &per_object_stats_mode) override
    {
        SWSS_LOG_ENTER();
        sai_stats_mode_t instance_stats_mode = SAI_STATS_MODE_READ_AND_CLEAR;
        sai_stats_mode_t effective_stats_mode;
        // TODO: use if const expression when c++17 is supported
        if (HasStatsMode<CounterIdsType>::value)
        {
            if (per_object_stats_mode == STATS_MODE_READ_AND_CLEAR)
            {
                instance_stats_mode = SAI_STATS_MODE_READ_AND_CLEAR;
            }
            else if (per_object_stats_mode == STATS_MODE_READ)
            {
                instance_stats_mode = SAI_STATS_MODE_READ;
            }
            else
            {
                SWSS_LOG_WARN("Stats mode %s not supported for flex counter. Using STATS_MODE_READ_AND_CLEAR", per_object_stats_mode.c_str());
            }

            effective_stats_mode = (m_pollingState->statsMode == SAI_STATS_MODE_READ_AND_CLEAR ||
                                    instance_stats_mode == SAI_STATS_MODE_READ_AND_CLEAR) ? SAI_STATS_MODE_READ_AND_CLEAR : SAI_STATS_MODE_READ;
        }
        else
        {
            effective_stats_mode = m_pollingState->statsMode;
        }

        std::vector<StatType> counter_ids;
        for (const auto &str : idStrings)
        {
            StatType stat;
            deserializeStat(str.c_str(), &stat);
            counter_ids.push_back(stat);
        }

        updateSupportedCounters(rid, counter_ids, effective_stats_mode);

        std::vector<StatType> supportedIds;
        for (auto &counter : counter_ids)
        {
            if (isCounterSupported(counter))
            {
                supportedIds.push_back(counter);
            }
        }

        if (supportedIds.empty())
        {
            SWSS_LOG_NOTICE("%s %s does not has supported counters", m_name.c_str(), sai_serialize_object_id(rid).c_str());
            return;
        }

        if (double_confirm_supported_counters)
        {
            std::vector<uint64_t> stats(supportedIds.size());
            if (!collectData(rid, supportedIds, effective_stats_mode, false, stats))
            {
                SWSS_LOG_ERROR("%s RID %s can't provide the statistic",  m_name.c_str(), sai_serialize_object_id(rid).c_str());
                return;
            }
        }

         // Perform a remove and re-add to simplify the logic here
        removeObject(vid, false);

        bool supportBulk;
        // TODO: use if const expression when cpp17 is supported
        if (HasStatsMode<CounterIdsType>::value)
        {
            supportBulk = false;
        }
        else
        {
            supportBulk = no_double_check_bulk_capability || checkBulkCapability(vid, rid, supportedIds);
        }

        if (!supportBulk)
        {
            auto counter_data = std::make_shared<CounterIds<StatType>>(rid, supportedIds);
            // TODO: use if const expression when cpp17 is supported
            if (HasStatsMode<CounterIdsType>::value)
            {
                counter_data->setStatsMode(instance_stats_mode);
            }
            m_objectIdsMap.emplace(vid, counter_data);
        }
        else if (m_counterChunkSizeMapFromPrefix.empty())
        {
            std::sort(supportedIds.begin(), supportedIds.end());
            auto bulkContext = getBulkStatsContext(supportedIds, "default", default_bulk_chunk_size);
            addBulkStatsContext(vid, rid, supportedIds, *bulkContext.get());
        }
        else
        {
            std::map<std::string, vector<StatType>> counter_prefix_map;
            std::vector<StatType> default_partition;
            createCounterBulkChunkSizePerPrefixPartition(supportedIds, counter_prefix_map, default_partition);

            for (auto &counterPrefix : counter_prefix_map)
            {
                std::sort(counterPrefix.second.begin(), counterPrefix.second.end());
                auto bulkContext = getBulkStatsContext(counterPrefix.second, counterPrefix.first, m_counterChunkSizeMapFromPrefix[counterPrefix.first]);
                addBulkStatsContext(vid, rid, counterPrefix.second, *bulkContext.get());
            }

            std::sort(default_partition.begin(), default_partition.end());
            auto bulkContext = getBulkStatsContext(default_partition, "default", default_bulk_chunk_size);
            addBulkStatsContext(vid, rid, default_partition, *bulkContext.get());
        }
    }

    bool parseBulkChunkSizePerPrefixConfigString(
        _In_ const std::string& prefixConfigString)
    {
        SWSS_LOG_ENTER();

        m_counterChunkSizeMapFromPrefix.clear();

        if (!prefixConfigString.empty() && prefixConfigString != "NULL")
        {
            try
            {
                auto tokens = swss::tokenize(prefixConfigString, ';');

                for (auto &token: tokens)
                {
                    auto counter_name_bulk_size = swss::tokenize(token, ':');

                    SWSS_LOG_INFO("New partition %s bulk chunk size %s",
                            counter_name_bulk_size.at(0).c_str(),
                            counter_name_bulk_size.at(1).c_str());
                    m_counterChunkSizeMapFromPrefix[counter_name_bulk_size.at(0)] = stoi(counter_name_bulk_size.at(1));
                }
            }
            catch (...)
            {
                SWSS_LOG_ERROR("Invalid bulk chunk size per counter ID field %s", prefixConfigString.c_str());
                m_counterChunkSizeMapFromPrefix.clear();
                return false;
            }
        }

        return true;
    }

    void createCounterBulkChunkSizePerPrefixPartition(
        _In_ const std::vector<StatType>& supportedIds,
        _Out_ std::map<std::string, std::vector<StatType>> &counter_prefix_map,
        _Out_ std::vector<StatType> &default_partition,
        _In_ bool log=false)
    {
        SWSS_LOG_ENTER();

        default_partition.clear();
        for (auto &counter : supportedIds)
        {
            std::string counterStr = serializeStat(counter);
            bool found = false;
            for (auto searchRef: m_counterChunkSizeMapFromPrefix)
            {
                if (!searchRef.first.empty() && counterStr.find(searchRef.first) != std::string::npos)
                {
                    found = true;
                    counter_prefix_map[searchRef.first].push_back(counter);
                    if (log)
                    {
                        SWSS_LOG_INFO("Put counter %s to partition %s", counterStr.c_str(), searchRef.first.c_str());
                    }
                    break;
                }
            }
            if (!found)
            {
                default_partition.push_back(counter);

                if (log)
                {
                    SWSS_LOG_INFO("Put counter %s to the default partition", counterStr.c_str());
                }
            }
        }
    }

    void setBulkChunkSize(
        _In_ uint32_t bulkChunkSize) override
    {
        SWSS_LOG_ENTER();
        default_bulk_chunk_size = bulkChunkSize;
        SWSS_LOG_INFO("Bulk chunk size updated to %u", bulkChunkSize);

        for (auto &bulkStatsContext : m_bulkContexts)
        {
            auto const &name = (*bulkStatsContext.second.get()).name;
            if (name == "default")
            {
                SWSS_LOG_INFO("Bulk chunk size of default updated to %u", bulkChunkSize);
                (*bulkStatsContext.second.get()).default_bulk_chunk_size = default_bulk_chunk_size;
                break;
            }
        }
    }

    void setBulkChunkSizePerPrefix(
        _In_ const std::string& bulkChunkSizePerPrefix) override
    {
        SWSS_LOG_ENTER();

        m_bulkChunkSizePerPrefix = bulkChunkSizePerPrefix;

        // No operation if the input string is invalid or no bulk context has been created
        if (!parseBulkChunkSizePerPrefixConfigString(bulkChunkSizePerPrefix) || m_bulkContexts.empty())
        {
            return;
        }

        if (m_bulkContexts.size() == 1)
        {
            // Only one bulk context exists which means
            // it is the first time per counter chunk size is configured and a unified counter ID set is polled for all objects
            auto it = m_bulkContexts.begin();
            std::shared_ptr<BulkContextType> singleBulkContext = it->second;
            const std::vector<StatType> &allCounterIds = singleBulkContext.get()->counter_ids;
            std::map<std::string, vector<StatType>> counterChunkSizePerPrefix;
            std::vector<StatType> defaultPartition;

            if (m_counterChunkSizeMapFromPrefix.empty())
            {
                // There is still no per counter prefix chunk size configured as the chunk size map is still empty.
                singleBulkContext.get()->default_bulk_chunk_size = default_bulk_chunk_size;
            }
            else
            {
                // Split the counter IDs according to the counter ID prefix mapping and store them into m_bulkContexts
                SWSS_LOG_NOTICE("Split counter IDs set by prefix for the first time %s", bulkChunkSizePerPrefix.c_str());
                createCounterBulkChunkSizePerPrefixPartition(allCounterIds, counterChunkSizePerPrefix, defaultPartition, true);

                for (auto &counterPrefix : counterChunkSizePerPrefix)
                {
                    std::sort(counterPrefix.second.begin(), counterPrefix.second.end());
                    auto bulkContext = getBulkStatsContext(counterPrefix.second, counterPrefix.first, m_counterChunkSizeMapFromPrefix[counterPrefix.first]);

                    bulkContext.get()->counter_ids = move(counterPrefix.second);
                    bulkContext.get()->object_statuses.resize(singleBulkContext.get()->object_statuses.size());
                    bulkContext.get()->object_vids = singleBulkContext.get()->object_vids;
                    bulkContext.get()->object_vids_set = singleBulkContext.get()->object_vids_set;
                    bulkContext.get()->object_keys = singleBulkContext.get()->object_keys;
                    bulkContext.get()->counters.resize(bulkContext.get()->counter_ids.size() * bulkContext.get()->object_vids.size());

                    SWSS_LOG_INFO("Re-initializing counter partition %s", counterPrefix.first.c_str());
                }

                std::sort(defaultPartition.begin(), defaultPartition.end());
                setBulkStatsContext(defaultPartition, singleBulkContext);
                singleBulkContext.get()->counters.resize(singleBulkContext.get()->counter_ids.size() * singleBulkContext.get()->object_vids.size());
                m_bulkContexts.erase(it);
                SWSS_LOG_INFO("Removed the previous default counter partition");
            }
        }
        else if (m_counterChunkSizeMapFromPrefix.empty())
        {
            // There have been multiple bulk contexts which can result from
            // 1. per counter prefix chunk size configuration
            // 2. different objects support different counter ID set
            // And there is no per counter prefix chunk size configured any more
            // Multiple bulk contexts will be merged into one if they share the same object IDs set, which means case (1).
            std::set<sai_object_id_t> oid_set;
            std::vector<StatType> counter_ids;
            std::shared_ptr<BulkContextType> defaultBulkContext;
            for (auto &context : m_bulkContexts)
            {
                if (oid_set.empty())
                {
                    oid_set.insert(context.second.get()->object_vids.begin(), context.second.get()->object_vids.end());
                }
                else
                {
                    std::set<sai_object_id_t> tmp_oid_set(context.second.get()->object_vids.begin(), context.second.get()->object_vids.end());
                    if (tmp_oid_set != oid_set)
                    {
                        SWSS_LOG_ERROR("Can not merge partition because they contains different objects");
                        return;
                    }
                }
                if (context.second.get()->name == "default")
                {
                    defaultBulkContext = context.second;
                }
                counter_ids.insert(counter_ids.end(), context.second.get()->counter_ids.begin(), context.second.get()->counter_ids.end());
            }

            m_bulkContexts.clear();

            std::sort(counter_ids.begin(), counter_ids.end());
            setBulkStatsContext(counter_ids, defaultBulkContext);
            defaultBulkContext.get()->counters.resize(defaultBulkContext.get()->counter_ids.size() * defaultBulkContext.get()->object_vids.size());
        }
        else
        {
            // Multiple bulk contexts and per counter prefix chunk size
            // Update the chunk size only in this case.
            SWSS_LOG_NOTICE("Update bulk chunk size only %s", bulkChunkSizePerPrefix.c_str());

            auto counterChunkSizeMapFromPrefix = m_counterChunkSizeMapFromPrefix;
            for (auto &bulkStatsContext : m_bulkContexts)
            {
                auto const &name = (*bulkStatsContext.second.get()).name;

                if (name == "default")
                {
                    continue;
                }

                auto const &searchRef = counterChunkSizeMapFromPrefix.find(name);
                if (searchRef != counterChunkSizeMapFromPrefix.end())
                {
                    auto const &chunkSize = searchRef->second;

                    SWSS_LOG_INFO("Reset counter prefix %s chunk size %d", name.c_str(), chunkSize);
                    (*bulkStatsContext.second.get()).default_bulk_chunk_size = chunkSize;
                    counterChunkSizeMapFromPrefix.erase(searchRef);
                }
                else
                {
                    SWSS_LOG_WARN("Update bulk chunk size: bulk chunk size for prefix %s is not provided", name.c_str());
                }
            }

            for (auto &it : counterChunkSizeMapFromPrefix)
            {
                SWSS_LOG_WARN("Update bulk chunk size: prefix %s does not exist", it.first.c_str());
            }
        }

        for (auto &it : m_bulkContexts)
        {
            auto &context = *it.second.get();
            SWSS_LOG_INFO("%s %s partition %s number of OIDs %zu number of counter IDs %zu number of counters %zu",
                          m_name.c_str(),
                          m_instanceId.c_str(),
                          context.name.c_str(),
                          context.object_keys.size(),
                          context.counter_ids.size(),
                          context.counters.size());
        }
    }

    virtual void bulkAddObjectWithCounterGroups(
                _In_ const std::vector<sai_object_id_t>& vids,
                _In_ const std::vector<sai_object_id_t>& rids,
                _In_ const std::vector<std::string>& idStrings,
                _In_ const std::string &per_object_stats_mode) override
    {
        SWSS_LOG_ENTER();
        sai_stats_mode_t effective_stats_mode;
        // TODO: use if const expression when c++17 is supported
        if (HasStatsMode<CounterIdsType>::value)
        {
            // Bulk operation is not supported by the counter group.
            SWSS_LOG_INFO("Counter group %s %s does not support bulk. Fallback to single call", m_name.c_str(), m_instanceId.c_str());

            // Fall back to old way
            for (size_t i = 0; i < vids.size(); i++)
            {
                auto rid = rids[i];
                auto vid = vids[i];
                addObjectWithCounterGroups(vid, rid, idStrings, per_object_stats_mode);
            }

            return;
        }
        else
        {
            effective_stats_mode = m_pollingState->statsMode;
        }

        std::vector<StatType> allCounterIds;
        for (const auto &str : idStrings)
        {
            StatType stat;
            deserializeStat(str.c_str(), &stat);
            allCounterIds.push_back(stat);
        }

        std::set<StatType> counter_ids_set = setupBaseCounterGroup(rids[0], allCounterIds, effective_stats_mode);
        allCounterIds = std::vector<StatType>(counter_ids_set.begin(), counter_ids_set.end());
        std::sort(allCounterIds.begin(), allCounterIds.end());
        for (size_t i = 0; i < vids.size(); i++)
        {
            updateSupportedCounterGroups(rids[i], vids[i], allCounterIds, effective_stats_mode);
        }

        // Check if any counter group exists
        if (m_objectSupportedCountersGroupMap.empty())
        {
            SWSS_LOG_NOTICE("%s %s does not have supported counters", m_name.c_str(), m_instanceId.c_str());
            return;
        }

        std::map<std::vector<StatType>, std::tuple<const std::string, uint32_t>> bulkUnsupportedCounters;
        auto statsMode = m_pollingState->statsMode == SAI_STATS_MODE_READ ? SAI_STATS_MODE_BULK_READ : SAI_STATS_MODE_BULK_READ_AND_CLEAR;
        auto checkAndUpdateBulkCapability = [&](const std::vector<StatType> &counter_ids, const std::string &prefix, uint32_t bulk_chunk_size)
        {
            BulkContextType ctx;
            // Check bulk capabilities again
            std::vector<StatType> supportedBulkIds;
            sai_status_t status = SAI_STATUS_SUCCESS;
            if (m_supportedBulkCounters.empty())
            {
                status = querySupportedCounters(rids[0], statsMode, m_supportedBulkCounters);
            }
            if (status == SAI_STATUS_SUCCESS && !m_supportedBulkCounters.empty())
            {
                for (auto stat : counter_ids)
                {
                    if (m_supportedBulkCounters.count(stat) != 0)
                    {
                        supportedBulkIds.push_back(stat);
                    }
                }
            }
            if (supportedBulkIds.size() < counter_ids.size())
            {
                // Bulk polling is unsupported for the whole group but single polling is supported
                // Add all objects to m_objectIdsMap so that they will be polled using single API
                for (size_t i = 0; i < vids.size(); i++)
                {
                    auto rid = rids[i];
                    auto vid = vids[i];

                    size_t groupIndex = m_objectSupportedCountersGroupMap[vid];
                    std::vector<StatType> intf_counter_ids(m_supportedCounterGroups[groupIndex].begin(), m_supportedCounterGroups[groupIndex].end());
                    if (intf_counter_ids.empty())
                    {
                        continue;
                    }
                    std::vector<uint64_t> stats(intf_counter_ids.size());
                    if (!collectData(rid, intf_counter_ids, effective_stats_mode, false, stats))
                    {
                        SWSS_LOG_ERROR("%s RID %s VID %s can't provide the statistic",  m_name.c_str(),
                               sai_serialize_object_id(rid).c_str(), sai_serialize_object_id(vid).c_str());
                        throw std::runtime_error("Test counter poll failed on populating m_objectIdsMap");
                    }
                    m_objectIdsMap[vid] = std::make_shared<CounterIds<StatType>>(rid, intf_counter_ids);
                    SWSS_LOG_INFO("Fallback to single call for object 0x%" PRIx64, vid);
                }
                return;
            }

            ctx.counter_ids = counter_ids;
            addBulkStatsContext(vids, rids, counter_ids, ctx);
            status = m_vendorSai->bulkGetStats(
                SAI_NULL_OBJECT_ID,
                m_objectType,
                static_cast<uint32_t>(ctx.object_keys.size()),
                ctx.object_keys.data(),
                static_cast<uint32_t>(ctx.counter_ids.size()),
                reinterpret_cast<const sai_stat_id_t *>(ctx.counter_ids.data()),
                statsMode,
                ctx.object_statuses.data(),
                ctx.counters.data());
            if (status == SAI_STATUS_SUCCESS)
            {
                auto bulkContext = getBulkStatsContext(counter_ids, prefix, bulk_chunk_size);
                addBulkStatsContext(vids, rids, counter_ids, *bulkContext.get());
            }
            else
            {
                // Bulk is not supported for this counter prefix
                // Append it to bulkUnsupportedCounters
                std::tuple<const std::string, uint32_t> value(prefix, bulk_chunk_size);
                bulkUnsupportedCounters.emplace(counter_ids, value);
                SWSS_LOG_INFO("Counters starting with %s do not support bulk. Fallback to single call for these counters", prefix.c_str());
            }
        };

        // Use counter group with the most counters
        const std::set<StatType>& largest_set = m_supportedCounterGroups[m_counterGroupsSorted[0].idx];
        std::vector<StatType> supportedIds(largest_set.begin(), largest_set.end());

        if (m_counterChunkSizeMapFromPrefix.empty())
        {
            std::sort(supportedIds.begin(), supportedIds.end());
            checkAndUpdateBulkCapability(supportedIds, "default", default_bulk_chunk_size);
        }
        else
        {
            std::map<std::string, vector<StatType>> counter_prefix_map;
            std::vector<StatType> default_partition;
            createCounterBulkChunkSizePerPrefixPartition(supportedIds, counter_prefix_map, default_partition);

            for (auto &counterPrefix : counter_prefix_map)
            {
                std::sort(counterPrefix.second.begin(), counterPrefix.second.end());
            }

            std::sort(default_partition.begin(), default_partition.end());

            for (auto &counterPrefix : counter_prefix_map)
            {
                checkAndUpdateBulkCapability(counterPrefix.second, counterPrefix.first, m_counterChunkSizeMapFromPrefix[counterPrefix.first]);
            }

            checkAndUpdateBulkCapability(default_partition, "default", default_bulk_chunk_size);
        }

        if (!bulkUnsupportedCounters.empty())
        {
            SWSS_LOG_NOTICE("Partial counters do not support bulk. Re-check bulk capability for each object");

            for (auto &it : bulkUnsupportedCounters)
            {
                std::vector<sai_object_id_t> bulkSupportedRIDs;
                std::vector<sai_object_id_t> bulkSupportedVIDs;
                for (size_t i = 0; i < vids.size(); i++)
                {
                    auto rid = rids[i];
                    auto vid = vids[i];
                    std::vector<uint64_t> stats(it.first.size());
                    if (checkBulkCapability(vid, rid, it.first))
                    {
                        bulkSupportedVIDs.push_back(vid);
                        bulkSupportedRIDs.push_back(rid);
                    }
                    else if (!double_confirm_supported_counters || collectData(rid, it.first, effective_stats_mode, false, stats))
                    {
                        SWSS_LOG_INFO("Fallback to single call for object 0x%" PRIx64, vid);

                        size_t groupIndex = m_objectSupportedCountersGroupMap[vid];
                        std::vector<StatType> objCounterIds(m_supportedCounterGroups[groupIndex].begin(),
                                                            m_supportedCounterGroups[groupIndex].end());
                        m_objectIdsMap[vid] = std::make_shared<CounterIds<StatType>>(rid, objCounterIds);
                    }
                    else
                    {
                        SWSS_LOG_WARN("%s RID %s can't provide the statistic",  m_name.c_str(), sai_serialize_object_id(rid).c_str());
                    }
                }

                if (!bulkSupportedVIDs.empty() && !bulkSupportedRIDs.empty())
                {
                    auto bulkContext = getBulkStatsContext(it.first, get<0>(it.second), get<1>(it.second));
                    addBulkStatsContext(bulkSupportedVIDs, bulkSupportedRIDs, it.first, *bulkContext.get());
                }
            }
        }
    }

    virtual void bulkAddObject(
                _In_ const std::vector<sai_object_id_t>& vids,
                _In_ const std::vector<sai_object_id_t>& rids,
                _In_ const std::vector<std::string>& idStrings,
                _In_ const std::string &per_object_stats_mode)
    {
        SWSS_LOG_ENTER();
        sai_stats_mode_t effective_stats_mode;
        // TODO: use if const expression when c++17 is supported
        if (HasStatsMode<CounterIdsType>::value)
        {
            // Bulk operation is not supported by the counter group.
            SWSS_LOG_INFO("Counter group %s %s does not support bulk. Fallback to single call", m_name.c_str(), m_instanceId.c_str());

            // Fall back to old way
            for (size_t i = 0; i < vids.size(); i++)
            {
                auto rid = rids[i];
                auto vid = vids[i];
                addObject(vid, rid, idStrings, per_object_stats_mode);
            }

            return;
        }
        else
        {
            effective_stats_mode = m_pollingState->statsMode;
        }

        std::vector<StatType> allCounterIds, supportedIds;
        for (const auto &str : idStrings)
        {
            StatType stat;
            deserializeStat(str.c_str(), &stat);
            allCounterIds.push_back(stat);
        }

        updateSupportedCounters(rids[0]/*it is not really used*/, allCounterIds, effective_stats_mode);
        for (auto stat : allCounterIds)
        {
            if (isCounterSupported(stat))
            {
                supportedIds.push_back(stat);
            }
        }

        if (supportedIds.empty())
        {
            SWSS_LOG_NOTICE("%s %s does not have supported counters", m_name.c_str(), m_instanceId.c_str());
            return;
        }

        std::map<std::vector<StatType>, std::tuple<const std::string, uint32_t>> bulkUnsupportedCounters;
        auto statsMode = m_pollingState->statsMode == SAI_STATS_MODE_READ ? SAI_STATS_MODE_BULK_READ : SAI_STATS_MODE_BULK_READ_AND_CLEAR;
        auto checkAndUpdateBulkCapability = [&](const std::vector<StatType> &counter_ids, const std::string &prefix, uint32_t bulk_chunk_size)
        {
            BulkContextType ctx;
            // Check bulk capabilities again
            std::vector<StatType> supportedBulkIds;
            sai_status_t status = SAI_STATUS_SUCCESS;
            if (m_supportedBulkCounters.empty())
            {
                status = querySupportedCounters(rids[0], statsMode, m_supportedBulkCounters);
            }
            if (status == SAI_STATUS_SUCCESS && !m_supportedBulkCounters.empty())
            {
                for (auto stat : counter_ids)
                {
                    if (m_supportedBulkCounters.count(stat) != 0)
                    {
                        supportedBulkIds.push_back(stat);
                    }
                }
            }

            if (supportedBulkIds.size() < counter_ids.size())
            {
                // Bulk polling is unsupported for the whole group but single polling is supported
                // Add all objects to m_objectIdsMap so that they will be polled using single API
                for (size_t i = 0; i < vids.size(); i++)
                {
                    auto rid = rids[i];
                    auto vid = vids[i];
                    std::vector<uint64_t> stats(counter_ids.size());
                    if (collectData(rid, counter_ids, effective_stats_mode, false, stats)) {
                        m_objectIdsMap[vid] = std::make_shared<CounterIds<StatType>>(rid, counter_ids);
                        SWSS_LOG_INFO("Fallback to single call for object 0x%" PRIx64, vid);
                    } else {
                        SWSS_LOG_WARN("%s RID %s can't provide the statistic",  m_name.c_str(), sai_serialize_object_id(rid).c_str());
                    }
                }
                return;
            }

            ctx.counter_ids = counter_ids;
            addBulkStatsContext(vids, rids, counter_ids, ctx);
            status = m_vendorSai->bulkGetStats(
                SAI_NULL_OBJECT_ID,
                m_objectType,
                static_cast<uint32_t>(ctx.object_keys.size()),
                ctx.object_keys.data(),
                static_cast<uint32_t>(ctx.counter_ids.size()),
                reinterpret_cast<const sai_stat_id_t *>(ctx.counter_ids.data()),
                statsMode,
                ctx.object_statuses.data(),
                ctx.counters.data());
            if (status == SAI_STATUS_SUCCESS)
            {
                auto bulkContext = getBulkStatsContext(counter_ids, prefix, bulk_chunk_size);
                addBulkStatsContext(vids, rids, counter_ids, *bulkContext.get());
            }
            else
            {
                // Bulk is not supported for this counter prefix
                // Append it to bulkUnsupportedCounters
                std::tuple<const std::string, uint32_t> value(prefix, bulk_chunk_size);
                bulkUnsupportedCounters.emplace(counter_ids, value);
                SWSS_LOG_INFO("Counters starting with %s do not support bulk. Fallback to single call for these counters", prefix.c_str());
            }
        };

        if (m_counterChunkSizeMapFromPrefix.empty())
        {
            std::sort(supportedIds.begin(), supportedIds.end());
            checkAndUpdateBulkCapability(supportedIds, "default", default_bulk_chunk_size);
        }
        else
        {
            std::map<std::string, vector<StatType>> counter_prefix_map;
            std::vector<StatType> default_partition;
            createCounterBulkChunkSizePerPrefixPartition(supportedIds, counter_prefix_map, default_partition);

            for (auto &counterPrefix : counter_prefix_map)
            {
                std::sort(counterPrefix.second.begin(), counterPrefix.second.end());
            }

            std::sort(default_partition.begin(), default_partition.end());

            for (auto &counterPrefix : counter_prefix_map)
            {
                checkAndUpdateBulkCapability(counterPrefix.second, counterPrefix.first, m_counterChunkSizeMapFromPrefix[counterPrefix.first]);
            }

            checkAndUpdateBulkCapability(default_partition, "default", default_bulk_chunk_size);
        }

        if (!bulkUnsupportedCounters.empty())
        {
            SWSS_LOG_NOTICE("Partial counters do not support bulk. Re-check bulk capability for each object");

            for (auto &it : bulkUnsupportedCounters)
            {
                std::vector<sai_object_id_t> bulkSupportedRIDs;
                std::vector<sai_object_id_t> bulkSupportedVIDs;
                for (size_t i = 0; i < vids.size(); i++)
                {
                    auto rid = rids[i];
                    auto vid = vids[i];
                    std::vector<uint64_t> stats(it.first.size());
                    if (checkBulkCapability(vid, rid, it.first))
                    {
                        bulkSupportedVIDs.push_back(vid);
                        bulkSupportedRIDs.push_back(rid);
                    }
                    else if (!double_confirm_supported_counters || collectData(rid, it.first, effective_stats_mode, false, stats))
                    {
                        SWSS_LOG_INFO("Fallback to single call for object 0x%" PRIx64, vid);
                        m_objectIdsMap[vid] = std::make_shared<CounterIds<StatType>>(rid, supportedIds);
                    }
                    else
                    {
                        SWSS_LOG_WARN("%s RID %s can't provide the statistic",  m_name.c_str(), sai_serialize_object_id(rid).c_str());
                    }
                }

                if (!bulkSupportedVIDs.empty() && !bulkSupportedRIDs.empty())
                {
                    auto bulkContext = getBulkStatsContext(it.first, get<0>(it.second), get<1>(it.second));
                    addBulkStatsContext(bulkSupportedVIDs, bulkSupportedRIDs, it.first, *bulkContext.get());
                }
            }
        }
    }

    void removeObject(
            _In_ sai_object_id_t vid) override
    {
        SWSS_LOG_ENTER();

        removeObject(vid, true);
    }

    size_t addGroup(std::set<StatType> group)
    {
        SWSS_LOG_ENTER();
        size_t idx;
        if (!m_freeGroupIndices.empty())
        {
            idx = m_freeGroupIndices.back();
            m_freeGroupIndices.pop_back();
            m_supportedCounterGroups[idx] = std::move(group);
        }
        else
        {
            idx = m_supportedCounterGroups.size();
            m_supportedCounterGroups.push_back(std::move(group));
        }
        m_counterGroupsSorted.push_back(makeCounterGroupRef(idx, m_supportedCounterGroups[idx].size()));

        // Must adhere to strict weak ordering
        // Use lambda instead of a static function to avoid SWSS_LOG_ENTER CI build requirement for better performance
        std::sort(m_counterGroupsSorted.begin(), m_counterGroupsSorted.end(),
                [](CounterGroupRef const& lhs, CounterGroupRef const& rhs)
            {
                if (lhs.idx == rhs.idx)
                {
                    return false; // The sets are equivalent
                }
                else if (lhs.size == rhs.size)
                {
                    return lhs.idx < rhs.idx; // order by earliest creation when size is same
                }
                else
                {
                    return lhs.size > rhs.size;
                }
            });

        return idx;
    }

    void cleanupCounterGroupMapping(
            _In_ sai_object_id_t vid)
    {
        SWSS_LOG_ENTER();

        auto groupIter = m_objectSupportedCountersGroupMap.find(vid);
        if (groupIter == m_objectSupportedCountersGroupMap.end())
        {
            return;
        }

        size_t removedGroupIdx = groupIter->second;
        m_objectSupportedCountersGroupMap.erase(groupIter);

        // Check if any other vid still references this group
        bool referenced = false;
        for (const auto& pair: m_objectSupportedCountersGroupMap)
        {
            if (pair.second == removedGroupIdx)
            {
                referenced = true;
                break;
            }
        }

        if (!referenced)
        {
            // Remove from sorted list so updateSupportedCounterGroups won't match
            m_counterGroupsSorted.erase(
                std::remove_if(m_counterGroupsSorted.begin(), m_counterGroupsSorted.end(),
                    [removedGroupIdx](const CounterGroupRef& ref) { return ref.idx == removedGroupIdx; }),
                m_counterGroupsSorted.end());

            // Clear the group data (can't erase from vector without invalidating other indices)
            m_supportedCounterGroups[removedGroupIdx].clear();
            m_freeGroupIndices.push_back(removedGroupIdx);
        }
    }


    void removeObject(
            _In_ sai_object_id_t vid,
            _In_ bool log)
    {
        SWSS_LOG_ENTER();

        auto iter = m_objectIdsMap.find(vid);
        const bool removedFromObjectMap = iter != m_objectIdsMap.end();
        if (removedFromObjectMap)
        {
            auto rid = iter->second->rid;
            m_failedPolls.erase({rid, vid});
            m_objectIdsMap.erase(iter);
        }

        // An object can be in both m_objectIdsMap and the bulk context
        // when bulk polling is supported by some counter prefixes but unsupported by some others
        const bool removedFromBulkContext = removeBulkStatsContext(vid);

        if (!removedFromObjectMap && !removedFromBulkContext && log)
        {
            SWSS_LOG_NOTICE("Trying to remove nonexisting %s %s",
                            sai_serialize_object_type(m_objectType).c_str(),
                            sai_serialize_object_id(vid).c_str());
        }
        cleanupCounterGroupMapping(vid);
    }


    virtual void collectData(
            _In_ swss::Table &countersTable,
            _In_ const PollCheckpoint& checkpoint) override
    {
        SWSS_LOG_ENTER();

        // Snapshot scalar and every bulk prefix before yielding. Prefix updates
        // may rebuild the live bulk contexts, so finish the old admitted plan
        // before using the new configuration next sweep. Copy cached bulk result
        // rows only for the admitted objects.
        std::vector<std::pair<sai_object_id_t, CounterIdsType>> scalarPlan;
        scalarPlan.reserve(m_objectIdsMap.size());

        for (const auto& object : m_objectIdsMap)
        {
            if (isPollRegistrationCurrent(object.first))
            {
                scalarPlan.emplace_back(object.first, *object.second);
            }
        }

        std::vector<BulkPollPlan> bulkPlans;
        bulkPlans.reserve(m_bulkContexts.size());

        for (const auto& context : m_bulkContexts)
        {
            const auto& ctx = *context.second;

            if (ctx.counter_ids.empty())
            {
                // A zero-stat no-op cannot establish a valid sampled object.
                continue;
            }

            BulkPollPlan plan;
            plan.counter_ids = ctx.counter_ids;
            plan.result_context = context.second;
            plan.name = ctx.name;
            plan.default_bulk_chunk_size = ctx.default_bulk_chunk_size;
            plan.object_vids.reserve(ctx.object_vids.size());
            plan.object_keys.reserve(ctx.object_keys.size());
            plan.object_statuses.reserve(ctx.object_statuses.size());
            plan.counters.reserve(ctx.counters.size());

            for (size_t i = 0; i < ctx.object_vids.size(); ++i)
            {
                if (isPollRegistrationCurrent(ctx.object_vids[i]))
                {
                    plan.object_vids.push_back(ctx.object_vids[i]);
                    plan.object_keys.push_back(ctx.object_keys[i]);
                    plan.object_statuses.push_back(ctx.object_statuses[i]);
                    const auto offset = i * ctx.counter_ids.size();
                    plan.counters.insert(plan.counters.end(),
                            ctx.counters.begin() + offset,
                            ctx.counters.begin() + offset + ctx.counter_ids.size());
                }
            }

            bulkPlans.push_back(std::move(plan));
        }

        for (const auto& object : scalarPlan)
        {
            const auto vid = object.first;

            if (!checkpoint(countersTable))
            {
                return;
            }

            if (!isPollRegistrationCurrent(vid))
            {
                continue;
            }

            const auto &rid = object.second.rid;
            const auto &statIds = object.second.counter_ids;
            auto effective_stats_mode = m_pollStatsMode;

            // TODO: use if const expression when cpp17 is supported
            if (HasStatsMode<CounterIdsType>::value)
            {
                effective_stats_mode = (m_pollStatsMode == SAI_STATS_MODE_READ_AND_CLEAR ||
                                        object.second.getStatsMode() == SAI_STATS_MODE_READ_AND_CLEAR) ? SAI_STATS_MODE_READ_AND_CLEAR : SAI_STATS_MODE_READ;
            }

            std::vector<uint64_t> stats(statIds.size(), 0);
            if (!collectData(rid, statIds, effective_stats_mode, true, stats))
            {
                uint32_t n = ++m_failedPolls[{rid, vid}];
                if (n == 1)
                {
                    SWSS_LOG_DEBUG("counter read failed 1 time on RID 0x%" PRIx64 " on intf 0x%" PRIx64, rid, vid);
                }
                else if (n <= 3)
                {
                    SWSS_LOG_DEBUG("counter read failed %u times on RID 0x%" PRIx64 " on intf 0x%" PRIx64, n, rid, vid);
                }
                else if (n == 4)
                {
                    SWSS_LOG_ERROR("counter read failed more than 3 times on RID 0x%" PRIx64 " on intf 0x%" PRIx64, rid, vid);
                }
                continue;
            }

            std::vector<swss::FieldValueTuple> values;
            for (size_t i = 0; i != statIds.size(); i++)
            {
                values.emplace_back(serializeStatCached(statIds[i]), std::to_string(stats[i]));
            }
            countersTable.set(sai_serialize_object_id(vid), values, "");
            markSampled(vid);
        }

        for (auto& plan : bulkPlans)
        {
            if (!checkpoint(countersTable))
            {
                return;
            }

            bulkCollectData(countersTable, plan, checkpoint);
        }
    }

    void runPlugin(
            _In_ swss::DBConnector& counters_db,
            _In_ const std::vector<std::string>& argv) override
    {
        SWSS_LOG_ENTER();

        if (!hasObject())
        {
            return;
        }

        SWSS_LOG_DEBUG("Before running plugin %s %s", m_instanceId.c_str(), m_name.c_str());

        std::vector<std::string> idStrings;
        idStrings.reserve(m_objectIdsMap.size());
        for (const auto& object : m_objectIdsMap)
        {
            if (isSampleReady(object.first))
            {
                idStrings.push_back(sai_serialize_object_id(object.first));
            }
        }

        for (auto &kv : m_bulkContexts)
        {
            for (const auto vid : kv.second->object_vids)
            {
                if (isSampleReady(vid))
                {
                    idStrings.push_back(sai_serialize_object_id(vid));
                }
            }
        }

        if (idStrings.empty())
        {
            return;
        }

        std::for_each(m_plugins.begin(),
                      m_plugins.end(),
                      [&] (auto &sha) { runRedisScript(counters_db, sha, idStrings, argv); });

        SWSS_LOG_DEBUG("After running plugin %s %s", m_instanceId.c_str(), m_name.c_str());
    }

    bool hasObject() const override
    {
        SWSS_LOG_ENTER();
        return !m_objectIdsMap.empty() || !m_bulkContexts.empty();
    }

    void getObjectVids(
            _Out_ std::set<sai_object_id_t> &vids) const override
    {
        SWSS_LOG_ENTER();

        for (const auto &kv : m_objectIdsMap)
        {
            vids.insert(kv.first);
        }

        for (const auto &kv : m_bulkContexts)
        {
            vids.insert(kv.second->object_vids.begin(), kv.second->object_vids.end());
        }
    }

private:
    std::set<StatType> setupBaseCounterGroup(
            _In_ sai_object_id_t rid,
            _In_ const std::vector<StatType>& counter_ids,
            _In_ sai_stats_mode_t &stats_mode)
    {
        SWSS_LOG_ENTER();
        // Query supported counters if flag set
        std::set<StatType> counter_ids_set;
        if (!use_sai_stats_capa_query || querySupportedCounters(rid, stats_mode, counter_ids_set) != SAI_STATUS_SUCCESS)
        {
            // Query disabled/failed, use supplied set
            counter_ids_set = std::set<StatType>(counter_ids.begin(), counter_ids.end());
        }
        else
        {
            // Query succeeded, intersect with supplied set to not query unintended counters
            std::set<StatType> originalSet(counter_ids.begin(), counter_ids.end());
            std::set<StatType> intersected;
            std::set_intersection(counter_ids_set.begin(), counter_ids_set.end(),
                                  originalSet.begin(), originalSet.end(),
                                  std::inserter(intersected, intersected.begin()));
            counter_ids_set = intersected;
        }

        // Create base counter group if not yet instantiated
        if (m_supportedCounterGroups.empty())
        {
            addGroup(counter_ids_set);
        }
        // Replace base counter group if full counter set differs
        else
        {
            bool groupExists = false;
            for (size_t i = 0; i < m_supportedCounterGroups.size(); i++)
            {
                if (!m_supportedCounterGroups[i].empty() && m_supportedCounterGroups[i] == counter_ids_set)
                {
                    groupExists = true;
                    break;
                }
            }
            if (!groupExists)
            {
                addGroup(counter_ids_set);
            }
        }
        return counter_ids_set;
    }


    bool isCounterSupported(
            _In_ StatType counter) const
    {
        SWSS_LOG_ENTER();
        return m_supportedCounters.count(counter) != 0;
    }

    bool collectData(
            _In_ sai_object_id_t rid,
            _In_ const std::vector<StatType> &counter_ids,
            _In_ sai_stats_mode_t stats_mode,
            _In_ bool log_err,
            _Out_ std::vector<uint64_t> &stats)
    {
        SWSS_LOG_ENTER();
        sai_status_t status;
        if (!use_sai_stats_ext)
        {
            status = m_vendorSai->getStats(
                    m_objectType,
                    rid,
                    static_cast<uint32_t>(counter_ids.size()),
                    (const sai_stat_id_t *)counter_ids.data(),
                    stats.data());

            if (status != SAI_STATUS_SUCCESS)
            {
                if (log_err)
                    SWSS_LOG_ERROR("Failed to get stats of %s 0x%" PRIx64 ": %d", m_name.c_str(), rid, status);
                else
                    SWSS_LOG_INFO("Failed to get stats of %s 0x%" PRIx64 ": %d", m_name.c_str(), rid, status);
                return false;
            }

            if (stats_mode == SAI_STATS_MODE_READ_AND_CLEAR)
            {
                status = m_vendorSai->clearStats(
                        m_objectType,
                        rid,
                        static_cast<uint32_t>(counter_ids.size()),
                        reinterpret_cast<const sai_stat_id_t *>(counter_ids.data()));
                if (status != SAI_STATUS_SUCCESS)
                {
                    if (log_err)
                    {
                        SWSS_LOG_ERROR("%s: failed to clear stats %s, rv: %s",
                                m_name.c_str(),
                                sai_serialize_object_id(rid).c_str(),
                                sai_serialize_status(status).c_str());
                    }
                    else
                    {
                            SWSS_LOG_INFO("%s: failed to clear stats %s, rv: %s",
                                m_name.c_str(),
                                sai_serialize_object_id(rid).c_str(),
                                sai_serialize_status(status).c_str());
                    }
                    return false;
                }
            }
        }
        else
        {
            status = m_vendorSai->getStatsExt(
                    m_objectType,
                    rid,
                    static_cast<uint32_t>(counter_ids.size()),
                    reinterpret_cast<const sai_stat_id_t *>(counter_ids.data()),
                    stats_mode,
                    stats.data());
            if (status != SAI_STATUS_SUCCESS)
            {
                if (log_err)
                {
                    SWSS_LOG_ERROR("Failed to get stats of %s 0x%" PRIx64 ": %d", m_name.c_str(), rid, status);
                }
                else
                {
                    SWSS_LOG_INFO("Failed to get stats of %s 0x%" PRIx64 ": %d", m_name.c_str(), rid, status);
                }
                return false;
            }
        }

        return true;
    }

    void bulkCollectData(
        _In_ swss::Table &countersTable,
        _Inout_ BulkPollPlan &ctx,
        _In_ const PollCheckpoint& checkpoint)
    {
        SWSS_LOG_ENTER();

        // Snapshot identities are independent of live prefix-context replacement.
        // Registration epoch checks still reject removed or replaced objects.
        const auto& objectVids = ctx.object_vids;
        const auto& objectKeys = ctx.object_keys;
        const auto& counterIds = ctx.counter_ids;
        const auto& name = ctx.name;
        uint32_t bulk_chunk_size = ctx.default_bulk_chunk_size;
        const auto size = static_cast<uint32_t>(objectVids.size());

        if (bulk_chunk_size > size || bulk_chunk_size == 0)
        {
            bulk_chunk_size = size;
        }

        uint32_t current = 0;
        struct CompletedResult
        {
            sai_object_id_t rid;
            sai_status_t status;
            size_t index;
        };
        std::unordered_map<sai_object_id_t, CompletedResult> completedResults;
        completedResults.reserve(size);

        // Baseline status and payload slots survive polling passes, including
        // SDK failures that leave output buffers untouched. Preserve that behavior
        // without retaining references into vectors that updates can resize.
        const auto saveResults = [&]
        {
            const auto live = m_bulkContexts.find(counterIds);

            if (live == m_bulkContexts.end() || live->second != ctx.result_context)
            {
                return;
            }

            auto& destination = *live->second;

            for (size_t i = 0; i < destination.object_vids.size(); ++i)
            {
                const auto vid = destination.object_vids[i];
                const auto result = completedResults.find(vid);

                if (result != completedResults.end() && isPollRegistrationCurrent(vid) &&
                        result->second.rid == destination.object_keys[i].key.object_id)
                {
                    destination.object_statuses[i] = result->second.status;
                    std::copy_n(ctx.counters.begin() + result->second.index * counterIds.size(),
                            counterIds.size(), destination.counters.begin() + i * counterIds.size());
                }
            }
        };

        SWSS_LOG_INFO("Before getting bulk %s %s %s size %u bulk chunk size %u current %u", m_instanceId.c_str(), m_name.c_str(), name.c_str(), size, bulk_chunk_size, current);

        try
        {
            while (current < size)
            {
                if (!checkpoint(countersTable))
                {
                    saveResults();
                    return;
                }

                const auto count = std::min(bulk_chunk_size, size - current);
                std::vector<sai_object_id_t> vids;
                std::vector<sai_object_key_t> keys;
                std::vector<sai_status_t> statuses;
                std::vector<size_t> indexes;
                std::vector<uint64_t> counters;
                vids.reserve(count);
                keys.reserve(count);
                statuses.reserve(count);
                indexes.reserve(count);
                counters.reserve(count * counterIds.size());

                for (uint32_t i = current; i < current + count; ++i)
                {
                    if (isPollRegistrationCurrent(objectVids[i]))
                    {
                        vids.push_back(objectVids[i]);
                        keys.push_back(objectKeys[i]);
                        statuses.push_back(ctx.object_statuses[i]);
                        indexes.push_back(i);
                        const auto offset = i * counterIds.size();
                        counters.insert(counters.end(), ctx.counters.begin() + offset,
                                ctx.counters.begin() + offset + counterIds.size());
                    }
                }

                current += count;

                if (keys.empty())
                {
                    continue;
                }

                const auto statsMode = m_pollStatsMode == SAI_STATS_MODE_READ ? SAI_STATS_MODE_BULK_READ : SAI_STATS_MODE_BULK_READ_AND_CLEAR;
                sai_status_t status = m_vendorSai->bulkGetStats(
                    SAI_NULL_OBJECT_ID,
                    m_objectType,
                    static_cast<uint32_t>(keys.size()),
                    keys.data(),
                    static_cast<uint32_t>(counterIds.size()),
                    reinterpret_cast<const sai_stat_id_t *>(counterIds.data()),
                    statsMode,
                    statuses.data(),
                    counters.data());

                if (SAI_STATUS_SUCCESS != status)
                {
                    SWSS_LOG_WARN("Failed to bulk get stats for %s %s %s %s starting object %u bulk chunk size %u: %d",
                                  m_instanceId.c_str(), m_name.c_str(), name.c_str(), sai_serialize_object_type(m_objectType).c_str(), current - count, count, status);
                }

                for (size_t i = 0; i < keys.size(); ++i)
                {
                    completedResults[vids[i]] = {keys[i].key.object_id, statuses[i], indexes[i]};
                    std::copy_n(counters.begin() + i * counterIds.size(), counterIds.size(),
                            ctx.counters.begin() + indexes[i] * counterIds.size());
                }

                // Publish each completed chunk before the next checkpoint. In
                // READ_AND_CLEAR mode these samples must not be lost or overwritten
                // while waiting updates run; plugins still run once after the sweep.
                for (size_t i = 0; i < keys.size(); ++i)
                {
                    if (statuses[i] != SAI_STATUS_SUCCESS)
                    {
                        SWSS_LOG_ERROR("Failed to get stats of %s 0x%" PRIx64 " 0x%" PRIx64 ": %d", m_name.c_str(), vids[i], keys[i].key.object_id, statuses[i]);
                        continue;
                    }

                    std::vector<swss::FieldValueTuple> values;

                    for (size_t j = 0; j < counterIds.size(); ++j)
                    {
                        values.emplace_back(serializeStatCached(counterIds[j]), std::to_string(counters[i * counterIds.size() + j]));
                    }

                    countersTable.set(sai_serialize_object_id(vids[i]), values, "");
                    markSampled(vids[i]);
                }
            }
        }
        catch (...)
        {
            saveResults();
            throw;
        }

        saveResults();

        SWSS_LOG_INFO("After getting bulk %s %s %s total %u objects", m_instanceId.c_str(), m_name.c_str(), name.c_str(), size);

        auto time_stamp = std::chrono::steady_clock::now().time_since_epoch().count();

        std::vector<swss::FieldValueTuple> values;
        // First generate the key, then replace spaces with underscores to avoid issues when Lua plugins handle the timestamp
        std::string timestamp_key = m_instanceId + "_" + m_name + "_time_stamp";
        std::replace(timestamp_key.begin(), timestamp_key.end(), ' ', '_');

        values.emplace_back(timestamp_key, std::to_string(time_stamp));
        countersTable.set("TIME_STAMP", values, "");

        SWSS_LOG_DEBUG("After pushing db %s %s %s", m_instanceId.c_str(), m_name.c_str(), name.c_str());
    }

    auto getBulkStatsContext(
        _In_ const std::vector<StatType>& counterIds,
        _In_ const std::string& name,
        _In_ uint32_t bulk_chunk_size=0)
    {
        SWSS_LOG_ENTER();
        auto iter = m_bulkContexts.find(counterIds);
        if (iter != m_bulkContexts.end())
        {
            return iter->second;
        }

        SWSS_LOG_NOTICE("Create bulk stat context %s %s %s", m_instanceId.c_str(), m_name.c_str(), name.c_str());
        auto ret = m_bulkContexts.emplace(counterIds, std::make_shared<BulkContextType>());
        ret.first->second.get()->name = name;
        ret.first->second.get()->default_bulk_chunk_size = bulk_chunk_size;
        ret.first->second.get()->counter_ids = counterIds;
        return ret.first->second;
    }

    void setBulkStatsContext(
        _In_ const std::vector<StatType>& counterIds,
        _In_ const std::shared_ptr<BulkContextType> ptr)
    {
        SWSS_LOG_ENTER();
        m_bulkContexts.emplace(counterIds, ptr);
        ptr.get()->counter_ids = counterIds;
    }

    void addBulkStatsContext(
            _In_    sai_object_id_t vid,
            _In_    sai_object_id_t rid,
            _In_    const std::vector<StatType>& counterIds,
            _Inout_ BulkContextType &ctx)
    {
        SWSS_LOG_ENTER();

        if (ctx.object_vids_set.find(vid) != ctx.object_vids_set.end())
        {
            SWSS_LOG_INFO("VID 0x%" PRIx64 " already exists in bulk context, skipping", vid);
            return;
        }

        ctx.object_vids.push_back(vid);
        ctx.object_vids_set.insert(vid);
        sai_object_key_t object_key;
        object_key.key.object_id = rid;
        ctx.object_keys.push_back(object_key);
        ctx.object_statuses.push_back(SAI_STATUS_SUCCESS);
        ctx.counters.resize(counterIds.size() * ctx.object_keys.size());
    }

    void addBulkStatsContext(
            _In_    const std::vector<sai_object_id_t> &vids,
            _In_    const std::vector<sai_object_id_t> &rids,
            _In_    const std::vector<StatType>& counterIds,
            _Inout_ BulkContextType &ctx)
    {
        SWSS_LOG_ENTER();
        // Add objects only if they don't already exist to avoid duplicates
        for (size_t i = 0; i < vids.size(); i++)
        {
            auto vid = vids[i];
            auto rid = rids[i];

            if (ctx.object_vids_set.find(vid) != ctx.object_vids_set.end())
            {
                SWSS_LOG_INFO("VID 0x%" PRIx64 " already exists in bulk context, skipping", vid);
                continue;
            }

            ctx.object_vids.push_back(vid);
            ctx.object_vids_set.insert(vid);
            sai_object_key_t key;
            key.key.object_id = rid;
            ctx.object_keys.push_back(key);
            ctx.object_statuses.push_back(SAI_STATUS_SUCCESS);
        }
        ctx.counters.resize(counterIds.size() * ctx.object_keys.size());
    }

    bool removeBulkStatsContext(
        _In_  sai_object_id_t vid)
    {
        SWSS_LOG_ENTER();
        std::set<std::vector<StatType>> bulkContextsToBeRemoved;
        bool found = false;
        for (auto iter = m_bulkContexts.begin(); iter != m_bulkContexts.end(); iter++)
        {
            auto &ctx = *iter->second.get();
            auto vid_iter = std::find(ctx.object_vids.begin(), ctx.object_vids.end(), vid);
            if (vid_iter == ctx.object_vids.end())
            {
                continue;
            }
            found = true;
            auto index = std::distance(ctx.object_vids.begin(), vid_iter);
            ctx.object_vids.erase(vid_iter);
            ctx.object_vids_set.erase(vid);
            if (ctx.object_vids.empty())
            {
                // It can change the order of the map to erase an element in a loop iterating the map
                // which can cause some elements to be skipped or iterated for multiple times
                bulkContextsToBeRemoved.insert(iter->first);
            }
            else
            {
                auto key_iter = ctx.object_keys.begin();
                std::advance(key_iter, index);
                ctx.object_keys.erase(key_iter);
                const auto first = ctx.counters.begin() + index * ctx.counter_ids.size();
                ctx.counters.erase(first, first + ctx.counter_ids.size());
                ctx.object_statuses.erase(ctx.object_statuses.begin() + index);
            }
            // Repeated enrollment may leave a VID in several counter-ID sets,
            // even without a per-prefix chunk configuration. Retire them all.
        }

        for (auto iter : bulkContextsToBeRemoved)
        {
            m_bulkContexts.erase(iter);
        }

        return found;
    }

    bool checkBulkCapability(
            _In_ sai_object_id_t vid,
            _In_ sai_object_id_t rid,
            _In_ const std::vector<StatType>& counter_ids)
    {
        SWSS_LOG_ENTER();
        BulkContextType ctx;
        ctx.counter_ids = counter_ids;
        addBulkStatsContext(vid, rid, counter_ids, ctx);
        auto statsMode = m_pollingState->statsMode == SAI_STATS_MODE_READ ? SAI_STATS_MODE_BULK_READ : SAI_STATS_MODE_BULK_READ_AND_CLEAR;
        sai_status_t status = m_vendorSai->bulkGetStats(
                            SAI_NULL_OBJECT_ID,
                            m_objectType,
                            static_cast<uint32_t>(ctx.object_keys.size()),
                            ctx.object_keys.data(),
                            static_cast<uint32_t>(ctx.counter_ids.size()),
                            reinterpret_cast<const sai_stat_id_t *>(ctx.counter_ids.data()),
                            statsMode,
                            ctx.object_statuses.data(),
                            ctx.counters.data());
        return status == SAI_STATUS_SUCCESS;
    }

    void updateSupportedCounterGroups(
            _In_ sai_object_id_t rid,
            _In_ sai_object_id_t vid,
            _In_ const std::vector<StatType>& counter_ids,
            _In_ sai_stats_mode_t stats_mode)
    {
        SWSS_LOG_ENTER();
        if (m_objectSupportedCountersGroupMap.count(vid))
        {
            if (!always_check_supported_counters)
            {
                SWSS_LOG_NOTICE("Ignore checking of supported counters");
                return;
            }
            // If there is already a counter group for this vid, and that counter group contains a counter that is not
            // included in counter_ids, then it means we are handling a different set of counters.
            // Remove the previous group and mappings to this vid
            const std::set<StatType>& existingGroup = m_supportedCounterGroups[m_objectSupportedCountersGroupMap[vid]];
            for (auto &counter : existingGroup)
            {
                if (std::find(counter_ids.begin(), counter_ids.end(), counter) == counter_ids.end())
                {
                    removeObject(vid, false);
                    break;
                }
            }
        }

        // Check if a matching counter group already exists
        for (size_t i = 0; i < m_counterGroupsSorted.size(); i++)
        {
            // Try match, if the counter group is not a subset of the requested counters, skip it
            const std::set<StatType>& counterSet = m_supportedCounterGroups[m_counterGroupsSorted[i].idx];
            if (!std::includes(counter_ids.begin(), counter_ids.end(), counterSet.begin(), counterSet.end()))
            {
                continue;
            }
            std::vector<uint64_t> values(counterSet.size(), 0);
            std::vector<StatType> countersToPoll(counterSet.begin(), counterSet.end());
            if (collectData(rid, countersToPoll, stats_mode, false, values))
            {
                // Success - Check support for counters not in counter group (extra counters)
                std::vector<StatType> extraCounters;
                std::set<StatType> newCounters;
                std::set<StatType> intersectedCounters;
                bool newGroup = false;

                // Make it such that the counter group is a subset of counter_ids
                std::set_intersection(counter_ids.begin(), counter_ids.end(), countersToPoll.begin(), countersToPoll.end(),
                                      std::inserter(intersectedCounters, intersectedCounters.begin()));
                newGroup = intersectedCounters.size() < countersToPoll.size();

                // Vectors need to be sorted for set_difference for defined behavior - sets are sorted in C++
                std::set_difference(counter_ids.begin(), counter_ids.end(), intersectedCounters.begin(), intersectedCounters.end(),
                                    std::back_inserter(extraCounters));

                for (const StatType &counter : extraCounters)
                {
                    std::vector<StatType> singleCounter {counter};
                    std::vector<uint64_t> singleValue(1);
                    if (collectData(rid, singleCounter, stats_mode, false, singleValue))
                    {
                        newCounters.insert(counter);
                        newGroup = true;
                    }
                    else
                    {
                        SWSS_LOG_DEBUG("Counter %s not supported with rid %s, vid %s",
                                       serializeStat(counter).c_str(), sai_serialize_object_id(rid).c_str(),
                                       sai_serialize_object_id(vid).c_str());
                    }
                }
                if (newGroup)
                {
                    // New counters discovered, create new counter group
                    newCounters.insert(intersectedCounters.begin(), intersectedCounters.end());

                    // If vid already has assigned counter group, merge the two groups if dont_clear flag is set
                    if (m_objectSupportedCountersGroupMap.count(vid) && dont_clear_support_counter)
                    {
                        const std::set<StatType>& oldGroup = m_supportedCounterGroups[m_objectSupportedCountersGroupMap[vid]];
                        newCounters.insert(oldGroup.begin(), oldGroup.end());
                    }
                    // References to oldGroup and newCounters must be consumed before this call
                    m_objectSupportedCountersGroupMap[vid] = addGroup(newCounters);
                }
                else
                {
                    // Use existing counter group
                    // If vid already has assigned counter group, merge the two groups if dont_clear flag is set
                    if (m_objectSupportedCountersGroupMap.count(vid) && dont_clear_support_counter &&
                        m_supportedCounterGroups[m_objectSupportedCountersGroupMap[vid]] != m_supportedCounterGroups[m_counterGroupsSorted[i].idx])
                    {
                        const std::set<StatType>& prevGroup = m_supportedCounterGroups[m_objectSupportedCountersGroupMap[vid]];
                        newCounters.insert(prevGroup.begin(), prevGroup.end());
                        const std::set<StatType>& currGroup = m_supportedCounterGroups[m_counterGroupsSorted[i].idx];
                        newCounters.insert(currGroup.begin(), currGroup.end());
                        // References to prevGroup, currGroup, and newCounters must be consumed before this call
                        m_objectSupportedCountersGroupMap[vid] = addGroup(newCounters);
                    }
                    else
                    {
                        m_objectSupportedCountersGroupMap[vid] = m_counterGroupsSorted[i].idx;
                    }
                }
                return;
            }
        }

        // No counter groups matched, check counter support individually
        std::set<StatType> supportedIds;
        std::vector<uint64_t> values(1);
        for (const auto &counter : counter_ids)
        {
            std::vector<StatType> tmp_counter_ids {counter};
            if (collectData(rid, tmp_counter_ids, stats_mode, false, values))
            {
                supportedIds.insert(counter);
            }
        }

        if (supportedIds.empty())
        {
            return;
        }

        // Make new counter group and assign the index if not assigned
        m_objectSupportedCountersGroupMap[vid] = addGroup(supportedIds);
    }

    void updateSupportedCounters(
            _In_ sai_object_id_t rid,
            _In_ const std::vector<StatType>& counter_ids,
            _In_ sai_stats_mode_t stats_mode)
    {
        SWSS_LOG_ENTER();
        if (!m_supportedCounters.empty() && !always_check_supported_counters)
        {
            SWSS_LOG_NOTICE("Ignore checking of supported counters");
            return;
        }

        if (always_check_supported_counters && !dont_clear_support_counter)
        {
            m_supportedCounters.clear();
        }

        if (!use_sai_stats_capa_query || querySupportedCounters(rid, stats_mode, m_supportedCounters) != SAI_STATUS_SUCCESS)
        {
            /* Fallback to legacy approach */
            getSupportedCounters(rid, counter_ids, stats_mode);
        }
    }

    sai_status_t querySupportedCounters(
            _In_ sai_object_id_t rid,
            _In_ sai_stats_mode_t stats_mode,
            _Out_ std::set<StatType> &supportedCounters)
    {
        SWSS_LOG_ENTER();
        sai_stat_capability_list_t stats_capability;
        stats_capability.count = 0;
        stats_capability.list = nullptr;

        if (m_switchId == SAI_NULL_OBJECT_ID)
        {
            m_switchId = m_vendorSai->switchIdQuery(rid);
        }

        /* First call is to check the size needed to allocate */
        sai_status_t status = m_vendorSai->queryStatsCapability(
            m_switchId,
            m_objectType,
            &stats_capability);

        /* Second call is for query statistics capability */
        if (status == SAI_STATUS_BUFFER_OVERFLOW)
        {
            std::vector<sai_stat_capability_t> statCapabilityList(stats_capability.count);
            stats_capability.list = statCapabilityList.data();
            status = m_vendorSai->queryStatsCapability(
                m_switchId,
                m_objectType,
                &stats_capability);

            if (status != SAI_STATUS_SUCCESS)
            {
                SWSS_LOG_INFO("Unable to get %s supported counters for %s",
                    m_name.c_str(),
                    sai_serialize_object_id(rid).c_str());
            }
            else
            {
                for (auto statCapability: statCapabilityList)
                {
                    auto currentStatModes = statCapability.stat_modes;
                    if (!(currentStatModes & stats_mode))
                    {
                        continue;
                    }

                    StatType counter = static_cast<StatType>(statCapability.stat_enum);
                    supportedCounters.insert(counter);
                }
            }
        }
        return status;
    }

    void getSupportedCounters(
            _In_ sai_object_id_t rid,
            _In_ const std::vector<StatType>& counter_ids,
            _In_ sai_stats_mode_t stats_mode)
    {
        SWSS_LOG_ENTER();
        std::vector<uint64_t> values(1);

        for (const auto &counter : counter_ids)
        {
            if (isCounterSupported(counter))
            {
                continue;
            }

            std::vector<StatType> tmp_counter_ids {counter};
            if (!collectData(rid, tmp_counter_ids, stats_mode, false, values))
            {
                continue;
            }

            m_supportedCounters.insert(counter);
        }
    }

protected:
    sai_object_type_t m_objectType;
    sairedis::SaiInterface *m_vendorSai;
    std::set<StatType> m_supportedCounters;
    std::set<StatType> m_supportedBulkCounters;

    std::map<sai_object_id_t, size_t> m_objectSupportedCountersGroupMap;
    std::vector<std::set<StatType>> m_supportedCounterGroups;
    std::vector<CounterGroupRef> m_counterGroupsSorted;
    std::vector<size_t> m_freeGroupIndices;

    std::map<sai_object_id_t, std::shared_ptr<CounterIdsType>> m_objectIdsMap;
    std::map<std::vector<StatType>, std::shared_ptr<BulkContextType>> m_bulkContexts;
};

/**
 * @brief Generic attribute context supporting both simple and complex attribute types
 *
 * @tparam AttrType     SAI attribute enum type (e.g., sai_port_attr_t, sai_queue_attr_t)
 * @tparam AttrDataType Optional data storage type for attributes requiring memory allocation.
 *                      Default is NoAttrData for simple attributes not needing special data storage.
 */
template <typename AttrType, typename AttrDataType = NoAttrData>
class AttrContext : public CounterContext<AttrType>
{
public:
    using PollCheckpoint = BaseCounterContext::PollCheckpoint;

    typedef CounterIds<AttrType> AttrIdsType;
    typedef CounterContext<AttrType> Base;
    AttrContext(
            _In_ const std::string &name,
            _In_ const std::string &instance,
            _In_ sai_object_type_t object_type,
            _In_ sairedis::SaiInterface *vendor_sai,
            _In_ std::shared_ptr<const BaseCounterContext::PollingState> pollingState):
    CounterContext<AttrType>(name, instance, object_type, vendor_sai, std::move(pollingState))
    {
        SWSS_LOG_ENTER();
    }

    // Wrapper to addObject
    void addObjectWithCounterGroups(
            _In_ sai_object_id_t vid,
            _In_ sai_object_id_t rid,
            _In_ const std::vector<std::string> &idStrings,
            _In_ const std::string &per_object_stats_mode) override
    {
        addObject(vid, rid, idStrings, per_object_stats_mode);
    }

    void addObject(
            _In_ sai_object_id_t vid,
            _In_ sai_object_id_t rid,
            _In_ const std::vector<std::string> &idStrings,
            _In_ const std::string &per_object_stats_mode) override
    {
        SWSS_LOG_ENTER();

        std::vector<AttrType> attrIds;

        for (const auto &str : idStrings)
        {
            AttrType attr;
            deserializeAttr(str, attr);
            attrIds.push_back(attr);
        }

        auto it = Base::m_objectIdsMap.find(vid);
        if (it != Base::m_objectIdsMap.end())
        {
            it->second->counter_ids = attrIds;
            return;
        }

        auto attr_ids = std::make_shared<AttrIdsType>(rid, attrIds);
        Base::m_objectIdsMap.emplace(vid, attr_ids);
    }

    // Wrapper to bulkAddObject
    void bulkAddObjectWithCounterGroups(
            _In_ const std::vector<sai_object_id_t>& vids,
            _In_ const std::vector<sai_object_id_t>& rids,
            _In_ const std::vector<std::string>& idStrings,
            _In_ const std::string &per_object_stats_mode) override
    {
        bulkAddObject(vids, rids, idStrings, per_object_stats_mode);
    }

    void bulkAddObject(
            _In_ const std::vector<sai_object_id_t>& vids,
            _In_ const std::vector<sai_object_id_t>& rids,
            _In_ const std::vector<std::string>& idStrings,
            _In_ const std::string &per_object_stats_mode) override
    {
        SWSS_LOG_ENTER();

        for (auto i = 0uL; i < vids.size(); i++)
        {
            addObject(vids[i], rids[i], idStrings, per_object_stats_mode);
        }
    }

    void collectData(
            _In_ swss::Table &countersTable,
            _In_ const PollCheckpoint& checkpoint) override
    {
        SWSS_LOG_ENTER();

        if (m_bulkGetSupported)
        {
            if (!checkpoint(countersTable))
            {
                return;
            }

            if (collectDataBulk(countersTable))
            {
                return;
            }
        }

        for (const auto vid : snapshotKeys(Base::m_objectIdsMap))
        {
            if (!checkpoint(countersTable))
            {
                return;
            }

            const auto iter = Base::m_objectIdsMap.find(vid);

            if (iter == Base::m_objectIdsMap.end() || !Base::isPollRegistrationCurrent(vid))
            {
                continue;
            }

            const auto &rid = iter->second->rid;
            const auto &attrIds = iter->second->counter_ids;

            std::vector<sai_attribute_t> attrs(attrIds.size());
            for (size_t i = 0; i < attrIds.size(); i++)
            {
                attrs[i].id = attrIds[i];
            }

            // Get attr
            sai_status_t status = Base::m_vendorSai->get(
                    Base::m_objectType,
                    rid,
                    static_cast<uint32_t>(attrIds.size()),
                    attrs.data());

            if (status != SAI_STATUS_SUCCESS)
            {
                SWSS_LOG_ERROR("Failed to get attr of %s 0x%" PRIx64 ": %d",
                        sai_serialize_object_type(Base::m_objectType).c_str(), vid, status);
                continue;
            }

            publishAttrs(countersTable, vid, attrIds, attrs.data());
        }
    }

private:

    // Whether the vendor SAI implements a bulk get for this object type.  Latched
    // off on the first NOT_IMPLEMENTED / NOT_SUPPORTED so a vendor without it is
    // not asked again on every poll.
    bool m_bulkGetSupported = true;

    void publishAttrs(
            _In_ swss::Table &countersTable,
            _In_ sai_object_id_t vid,
            _In_ const std::vector<AttrType>& attrIds,
            _In_ const sai_attribute_t* attrs)
    {
        SWSS_LOG_ENTER();

        std::vector<swss::FieldValueTuple> values;

        for (size_t i = 0; i < attrIds.size(); ++i)
        {
            auto meta = sai_metadata_get_attr_metadata(Base::m_objectType, attrs[i].id);

            if (!meta)
            {
                SWSS_LOG_THROW("Failed to get metadata for %s", sai_serialize_object_type(Base::m_objectType).c_str());
            }

            values.emplace_back(meta->attridname, sai_serialize_attr_value(*meta, attrs[i]));
        }

        countersTable.set(sai_serialize_object_id(vid), values, "");
        Base::markSampled(vid);
    }

    // Read every object's attributes in one SAI call.
    //
    // The per-object loop above calls VendorSai::get() once per object, and that
    // takes the process-wide m_apimutex each time.  One bulk call takes the lock
    // once, which bounds the wait at a single in-flight get rather than a whole
    // foreign sweep.
    //
    // Returns false if the caller should fall back to the per-object loop.
    bool collectDataBulk(
            _In_ swss::Table &countersTable)
    {
        SWSS_LOG_ENTER();

        const size_t capacity = Base::m_objectIdsMap.size();

        if (capacity == 0)
        {
            return true;
        }

        std::vector<sai_object_id_t> vids;
        std::vector<sai_object_id_t> rids;
        std::vector<uint32_t> attrCounts;
        std::vector<std::vector<AttrType>> attrIdStorage;
        std::vector<std::vector<sai_attribute_t>> attrStorage;

        vids.reserve(capacity);
        rids.reserve(capacity);
        attrCounts.reserve(capacity);
        attrIdStorage.reserve(capacity);
        attrStorage.reserve(capacity);

        for (const auto &kv : Base::m_objectIdsMap)
        {
            // Another context may have yielded earlier in this logical sweep.
            // Only registrations admitted to this pass may enter the bulk call.
            if (!Base::isPollRegistrationCurrent(kv.first))
            {
                continue;
            }

            const auto &attrIds = kv.second->counter_ids;

            std::vector<sai_attribute_t> attrs(attrIds.size());
            for (size_t i = 0; i < attrIds.size(); i++)
            {
                attrs[i].id = attrIds[i];
            }

            vids.push_back(kv.first);
            rids.push_back(kv.second->rid);
            attrCounts.push_back(static_cast<uint32_t>(attrIds.size()));
            attrIdStorage.push_back(attrIds);
            attrStorage.push_back(std::move(attrs));
        }

        const size_t count = vids.size();

        if (count == 0)
        {
            return true;
        }

        std::vector<sai_attribute_t*> attrList;
        attrList.reserve(count);
        for (auto &attrs : attrStorage)
        {
            attrList.push_back(attrs.data());
        }

        std::vector<sai_status_t> statuses(count, SAI_STATUS_SUCCESS);

        sai_status_t status = Base::m_vendorSai->bulkGet(
                Base::m_objectType,
                static_cast<uint32_t>(count),
                rids.data(),
                attrCounts.data(),
                attrList.data(),
                SAI_BULK_OP_ERROR_MODE_IGNORE_ERROR,
                statuses.data());

        if (status == SAI_STATUS_NOT_IMPLEMENTED || status == SAI_STATUS_NOT_SUPPORTED)
        {
            m_bulkGetSupported = false;

            SWSS_LOG_NOTICE("Bulk get not available for %s, using per object get",
                    sai_serialize_object_type(Base::m_objectType).c_str());

            return false;
        }

        if (status != SAI_STATUS_SUCCESS)
        {
            SWSS_LOG_WARN("Failed to bulk get attr of %s: %d",
                    sai_serialize_object_type(Base::m_objectType).c_str(), status);

            return false;
        }

        // Keep the batch and its publication under the group mutex. All arrays
        // use the same admitted VID order, including after a prior checkpoint.
        for (size_t n = 0; n < count; n++)
        {
            if (statuses[n] != SAI_STATUS_SUCCESS)
            {
                SWSS_LOG_ERROR("Failed to get attr of %s 0x%" PRIx64 ": %d",
                        sai_serialize_object_type(Base::m_objectType).c_str(),
                        vids[n], statuses[n]);
                continue;
            }

            publishAttrs(countersTable, vids[n], attrIdStorage[n], attrStorage[n].data());
        }

        return true;
    }
};

// Specialized context for PORT_PHY_ATTR that writes to dedicated table with port name as key
class PortPhyAttrContext : public AttrContext<sai_port_attr_t, PortPhyAttributeData>
{
public:
    using Base = AttrContext<sai_port_attr_t, PortPhyAttributeData>;

    typedef CounterIds<sai_port_attr_t> AttrIdsType;

    static const std::unordered_map<sai_port_attr_t, std::string> m_attrAliases;

    PortPhyAttrContext(
            _In_ const std::string &name,
            _In_ const std::string &instance,
            _In_ sai_object_type_t object_type,
            _In_ sairedis::SaiInterface *vendor_sai,
            _In_ std::shared_ptr<const BaseCounterContext::PollingState> pollingState,
            _In_ const std::string &dbCounters,
            _In_ bool isTcpConn):
        Base(name, instance, object_type, vendor_sai, std::move(pollingState)),
        m_dbCounters(dbCounters),
        m_isTcpConn(isTcpConn)
    {
        SWSS_LOG_ENTER();
    }

    bool initAttrForLaneCountQuery(sai_attribute_t& attr)
    {
        SWSS_LOG_ENTER();

        switch (attr.id) {
            case SAI_PORT_ATTR_RX_SIGNAL_DETECT:
            case SAI_PORT_ATTR_FEC_ALIGNMENT_LOCK:
                attr.value.portlanelatchstatuslist.count = 0;
                attr.value.portlanelatchstatuslist.list = nullptr;
                return true;

            case SAI_PORT_ATTR_RX_SNR:
                attr.value.portsnrlist.count = 0;
                attr.value.portsnrlist.list = nullptr;
                return true;

            default:
                return false;  // Not a PORT attribute
        }
    }

    uint32_t extractLaneCount(const sai_attribute_t& attr)
    {
        SWSS_LOG_ENTER();

        switch (attr.id) {
            case SAI_PORT_ATTR_RX_SIGNAL_DETECT:
            case SAI_PORT_ATTR_FEC_ALIGNMENT_LOCK:
                return attr.value.portlanelatchstatuslist.count;

            case SAI_PORT_ATTR_RX_SNR:
                return attr.value.portsnrlist.count;

            default:
                return 0;
        }
    }

    void updatePortLaneCountMap(const std::shared_ptr<AttrIdsType>& attrIdsPtr)
    {
        SWSS_LOG_ENTER();

        auto counter_ids = attrIdsPtr->counter_ids;
        auto rid = attrIdsPtr->rid;

        for (size_t i = 0; i < counter_ids.size(); i++)
        {
            sai_attribute_t attr = {};
            attr.id = static_cast<sai_port_attr_t>(counter_ids[i]);

            if (!initAttrForLaneCountQuery(attr))
            {
                SWSS_LOG_DEBUG("PORT_PHY_ATTR: initAttrForLaneCountQuery failed for attribute %d", attr.id);
                continue;
            }

            // Query SAI for lane count (expecting BUFFER_OVERFLOW)
            sai_status_t status = Base::m_vendorSai->get(
                    Base::m_objectType,
                    rid,
                    1,
                    &attr);
            if (status != SAI_STATUS_BUFFER_OVERFLOW)
            {
                SWSS_LOG_ERROR("PORT_PHY_ATTR: Failed to get supported lane count for attr_id=%d Rid:0x%" PRIx64 ", status=%d",
                        attr.id, rid, status);
                continue;
            }

            uint32_t laneCount = extractLaneCount(attr);
            m_portLaneCountMap[rid][static_cast<sai_port_attr_t>(attr.id)] = laneCount;
            SWSS_LOG_DEBUG("PORT_PHY_ATTR: m_portLaneCountMap[rid:0x%" PRIx64 "][%d] = %u", rid, attr.id, laneCount);
        }
    }

    bool initAttrData(
        sai_object_id_t rid,
        sai_attribute_t *attr,
        PortPhyAttributeData* data)
    {
        SWSS_LOG_ENTER();

        if (!attr || !data)
        {
            SWSS_LOG_ERROR("PORT_PHY_ATTR: Invalid input params : attr : %p, data : %p", attr, data);
            return false;
        }

        auto outer_it = m_portLaneCountMap.find(rid);
        if (outer_it == m_portLaneCountMap.end())
        {
          SWSS_LOG_ERROR("PORT_PHY_ATTR: Rid:0x%" PRIx64 " not found in m_portLaneCountMap, attr->id : %d",
                         rid, attr->id);
          return false;
        }

        const auto &attrLaneCountMap = outer_it->second;
        auto inner_it = attrLaneCountMap.find(static_cast<sai_port_attr_t>(attr->id));
        if (inner_it == attrLaneCountMap.end())
        {
          SWSS_LOG_ERROR("PORT_PHY_ATTR: Attr Id(%d) not found in m_portLaneCountMap[Rid:0x%" PRIx64 "]",
                         attr->id, rid);
          return false;
        }

        auto portLaneCount = inner_it->second;
        SWSS_LOG_DEBUG("PORT_PHY_ATTR: Found m_portLaneCountMap[Rid:0x%" PRIx64 "][attr->id:%d] = %d",
                     rid, attr->id, portLaneCount);

        switch (attr->id) {
            case SAI_PORT_ATTR_RX_SIGNAL_DETECT:
                data->rxSignalDetectData.resize(portLaneCount);
                attr->value.portlanelatchstatuslist.count = portLaneCount;
                attr->value.portlanelatchstatuslist.list = data->rxSignalDetectData.data();
                return true;

            case SAI_PORT_ATTR_FEC_ALIGNMENT_LOCK:
                data->fecAlignmentLockData.resize(portLaneCount);
                attr->value.portlanelatchstatuslist.count = portLaneCount;
                attr->value.portlanelatchstatuslist.list = data->fecAlignmentLockData.data();
                return true;

            case SAI_PORT_ATTR_RX_SNR:
                data->rxSnrData.resize(portLaneCount);
                attr->value.portsnrlist.count = portLaneCount;
                attr->value.portsnrlist.list = data->rxSnrData.data();
                return true;

            default:
                SWSS_LOG_ERROR("PORT_PHY_ATTR: initAttrData: Unsupported attr-id : %d", attr->id);
                return false;
        }
    }

    void addObject(
            _In_ sai_object_id_t vid,
            _In_ sai_object_id_t rid,
            _In_ const std::vector<std::string> &idStrings,
            _In_ const std::string &per_object_stats_mode) override
    {
        SWSS_LOG_ENTER();

        std::vector<sai_port_attr_t> attrIds;

        for (const auto &str : idStrings)
        {
            sai_port_attr_t attr;
            sai_deserialize_port_attr(str, attr);
            attrIds.push_back(attr);
        }

        auto attr_ids = std::make_shared<AttrIdsType>(rid, attrIds);
        auto it = Base::m_objectIdsMap.find(vid);
        if (it != Base::m_objectIdsMap.end())
        {
            it->second->counter_ids = attrIds;
        }
        else
        {
            Base::m_objectIdsMap.emplace(vid, attr_ids);
        }
        updatePortLaneCountMap(attr_ids);
    }

    void removeObject(_In_ sai_object_id_t vid) override
    {
        SWSS_LOG_ENTER();

        auto it = Base::m_objectIdsMap.find(vid);
        if (it != Base::m_objectIdsMap.end())
        {
            auto lane_it = m_portLaneCountMap.find(it->second->rid);
            if (lane_it != m_portLaneCountMap.end())
            {
                SWSS_LOG_DEBUG("PORT_PHY_ATTR: Removing RID 0x%" PRIx64 " from m_portLaneCountMap", it->second->rid);
                m_portLaneCountMap.erase(lane_it);
            }
        }

        // Clean up lane metadata for this VID
        auto metadata_it = m_laneMetadata.find(vid);
        if (metadata_it != m_laneMetadata.end())
        {
            SWSS_LOG_DEBUG("PORT_PHY_ATTR: Removing VID 0x%" PRIx64 " from m_laneMetadata", vid);
            m_laneMetadata.erase(metadata_it);
        }

        // Call base class to remove from m_objectIdsMap
        Base::removeObject(vid);
    }

    void collectData(
            _In_ swss::Table &countersTable,
            _In_ const PollCheckpoint& checkpoint) override
    {
        SWSS_LOG_ENTER();

        // Create dedicated PORT_PHY_ATTR table
        swss::DBConnector db(m_dbCounters, 0, m_isTcpConn);
        swss::RedisPipeline pipeline(&db);
        swss::Table portPhyAttrTable(&pipeline, PORT_PHY_ATTR_TABLE, true);

        for (const auto vid : snapshotKeys(Base::m_objectIdsMap))
        {
            if (!checkpoint(portPhyAttrTable))
            {
                break;
            }

            const auto iter = Base::m_objectIdsMap.find(vid);

            if (iter == Base::m_objectIdsMap.end() || !Base::isPollRegistrationCurrent(vid))
            {
                continue;
            }

            const auto &rid = iter->second->rid;
            const auto &attrIds = iter->second->counter_ids;

            std::vector<sai_attribute_t> attrs = {};
            PortPhyAttributeData attrData;

            SWSS_LOG_DEBUG("Collecting %zu port attributes for VID 0x%" PRIx64 ", RID:0x%" PRIx64,
                           attrIds.size(), vid, rid);

            auto initializeAttrData = [&]()
            {
                attrs.clear();
                for (size_t i = 0; i < attrIds.size(); i++)
                {
                    sai_attribute_t attr = {};
                    attr.id = attrIds[i];
                    if (!initAttrData(rid, &attr, &attrData))
                    {
                        SWSS_LOG_WARN(
                            "PORT_PHY_ATTR: Failed to initialize attribute"
                            " %d for RID:0x%" PRIx64 ", "
                            "skipping this attribute only",
                            attrIds[i], rid);
                        continue;
                    }
                    attrs.push_back(attr);
                }
                return !attrs.empty();
            };

            if (!initializeAttrData())
            {
                SWSS_LOG_WARN(
                    "PORT_PHY_ATTR: No attributes could be initialized"
                    " for RID:0x%" PRIx64 ", skipping object", rid);
                continue;
            }

            // Collect attributes from SAI
            sai_status_t status = Base::m_vendorSai->get(
                    Base::m_objectType,
                    rid,
                    static_cast<uint32_t>(attrs.size()),
                    attrs.data());

            if (status == SAI_STATUS_BUFFER_OVERFLOW)
            {
                bool laneCountUpdated = false;

                // Retry if SAI reports a larger PHY list. The FEC alignment lock list size is
                // physical lane count * logical FEC lanes per physical lane. The multiplier
                // can be 1 while the port is down and depends on speed when active. Cache the
                // required size as high-water capacity. On a decrease, SAI returns the actual
                // count and only those lanes are serialized.
                for (size_t i = 0; i < attrs.size(); i++)
                {
                    auto attrId = static_cast<sai_port_attr_t>(attrs[i].id);
                    auto &cachedLaneCount = m_portLaneCountMap.at(rid).at(attrId);
                    auto laneCount = extractLaneCount(attrs[i]);

                    if (laneCount > cachedLaneCount)
                    {
                        SWSS_LOG_NOTICE(
                                "PORT_PHY_ATTR: Updating m_portLaneCountMap[rid:0x%" PRIx64
                                "][%d] from %u to %u",
                                rid, attrs[i].id, cachedLaneCount, laneCount);

                        cachedLaneCount = laneCount;
                        laneCountUpdated = true;
                    }
                }

                if (laneCountUpdated)
                {
                    if (!initializeAttrData())
                    {
                        SWSS_LOG_WARN(
                            "PORT_PHY_ATTR: No attributes could be initialized"
                            " for RID:0x%" PRIx64 ", skipping object", rid);
                        continue;
                    }

                    status = Base::m_vendorSai->get(
                            Base::m_objectType,
                            rid,
                            static_cast<uint32_t>(attrs.size()),
                            attrs.data());

                    if (status == SAI_STATUS_SUCCESS)
                    {
                        SWSS_LOG_NOTICE(
                                "PORT_PHY_ATTR: Retry succeeded for VID 0x%" PRIx64 ", RID 0x%" PRIx64,
                                vid, rid);
                    }
                }
            }

            if (status != SAI_STATUS_SUCCESS)
            {
                SWSS_LOG_ERROR("Failed to get port attr for VID 0x%" PRIx64 ", RID:0x%" PRIx64 ": %d",
                        vid, rid, status);
                continue;
            }

            // Store in PORT_PHY_ATTR table using VID as key
            std::string vid_str = sai_serialize_object_id(vid);

            for (size_t i = 0; i != attrs.size(); i++)
            {
                auto meta = sai_metadata_get_attr_metadata(Base::m_objectType, attrs[i].id);
                if (!meta)
                {
                    SWSS_LOG_ERROR("Failed to get metadata for port attr");
                    continue;
                }

                auto it = m_attrAliases.find(static_cast<sai_port_attr_t>(attrs[i].id));
                if (it == m_attrAliases.end())
                {
                    SWSS_LOG_ERROR("Unsupported PORT_PHY_ATTR: %d", attrs[i].id);
                    continue;
                }

                std::string attr_value;

                // Latch attributes: Track changes, add timestamp/count per lane
                if (meta->attrvaluetype == SAI_ATTR_VALUE_TYPE_PORT_LANE_LATCH_STATUS_LIST)
                {
                    // Compare current lane values with previous and update metadata
                    updateLatchedLaneMetadata(vid, static_cast<sai_port_attr_t>(attrs[i].id), attrs[i]);

                    // Serialize with timestamp and count per lane
                    attr_value = buildLatchStatusWithMetadata(vid, static_cast<sai_port_attr_t>(attrs[i].id), attrs[i]);
                }
                else
                {
                    // Standard serialization for SNR and any other attributes
                    attr_value = sai_serialize_attr_value(*meta, attrs[i]);
                }
                // Use hset to set each field individually to avoid race conditions
                // with PortSerdesAttrContext writing to the same table
                portPhyAttrTable.hset(vid_str, it->second, attr_value, "");
            }

            Base::markSampled(vid);
        }

        portPhyAttrTable.flush();
    }

private:
    /**
     * @brief Update metadata when SAI reports lane latch status change
     *
     * Updates timestamp and count when SAI indicates the latch status changed
     * via the 'changed' flag in sai_latch_status_t.
     * Only applicable for discrete latch attributes (signal detect, FEC lock).
     *
     * @param vid Virtual object ID
     * @param attr_id Attribute ID (must be latch type)
     * @param attr Current attribute containing lane latch status list
     */
    void updateLatchedLaneMetadata(
        _In_ sai_object_id_t vid,
        _In_ sai_port_attr_t attr_id,
        _In_ const sai_attribute_t& attr)
    {
        SWSS_LOG_ENTER();

        auto& list = attr.value.portlanelatchstatuslist;

        // Get current timestamp in milliseconds since epoch
        auto current_time = std::chrono::system_clock::now();
        uint64_t timestamp_ms = std::chrono::duration_cast<std::chrono::milliseconds>(
            current_time.time_since_epoch()).count();

        for (uint32_t i = 0; i < list.count; ++i)
        {
            uint32_t lane = list.list[i].lane;
            auto& current_latch = list.list[i].value;

            // Get or initialize metadata for this lane
            auto& metadata = m_laneMetadata[vid][attr_id][lane];

            // Check if SAI reports status changed
            if (current_latch.changed)
            {
                // SAI reported change - update timestamp and counter
                metadata.timestamp_ms = timestamp_ms;
                metadata.count++;

                SWSS_LOG_DEBUG("PORT_PHY_ATTR: VID 0x%" PRIx64 " attr %d lane %u changed to %s%s, count=%lu",
                              vid, attr_id, lane,
                              current_latch.current_status ? "T" : "F",
                              current_latch.changed ? "*" : "",
                              metadata.count);
            }
            // else: keep existing timestamp/count unchanged
        }
    }

    /**
     * @brief Serialize lane latch status with timestamp and count metadata
     *
     * Builds JSON format: {"0":["F*",<timestamp>,<count>], "1":["T*",<timestamp>,<count>], ...}
     *
     * @param vid Virtual object ID
     * @param attr_id Attribute ID
     * @param attr Current attribute containing lane latch status list
     * @return JSON string with enhanced format
     */
    std::string buildLatchStatusWithMetadata(
        _In_ sai_object_id_t vid,
        _In_ sai_port_attr_t attr_id,
        _In_ const sai_attribute_t& attr)
    {
        SWSS_LOG_ENTER();

        json j = json::object();

        auto& list = attr.value.portlanelatchstatuslist;

        for (uint32_t i = 0; i < list.count; ++i)
        {
            uint32_t lane = list.list[i].lane;
            auto& latch_value = list.list[i].value;

            // Serialize to "T*"/"F*"/"T"/"F" (same logic as sai_serialize_port_lane_latch_status_list)
            std::string status_str = latch_value.current_status ? "T" : "F";
            if (latch_value.changed)
            {
                status_str += "*";
            }

            // Get metadata for this lane
            auto& metadata = m_laneMetadata[vid][attr_id][lane];

            // Build JSON array: ["status", timestamp, count]
            json lane_data = json::array();
            lane_data.push_back(status_str);
            lane_data.push_back(metadata.timestamp_ms);
            lane_data.push_back(metadata.count);

            j[std::to_string(lane)] = lane_data;
        }

        return j.dump();
    }

    struct LaneMetadata
    {
        uint64_t timestamp_ms;
        uint64_t count;

        LaneMetadata() : timestamp_ms(0), count(0) {}
    };

    std::string m_dbCounters;
    bool m_isTcpConn;
    std::map<sai_object_id_t, std::map<sai_port_attr_t, uint32_t>> m_portLaneCountMap;
    // Map: [VID][attr_id][lane_number] -> metadata
    std::map<sai_object_id_t, std::map<sai_port_attr_t, std::map<uint32_t, LaneMetadata>>> m_laneMetadata;
};

const std::unordered_map<sai_port_attr_t, std::string> PortPhyAttrContext::m_attrAliases = {
    {SAI_PORT_ATTR_RX_SNR, "rx_snr"},
    {SAI_PORT_ATTR_FEC_ALIGNMENT_LOCK, "pcs_fec_lane_alignment_lock"},
    {SAI_PORT_ATTR_RX_SIGNAL_DETECT, "phy_rx_signal_detect"}
};



// Specialized context for PORT_SERDES_ATTR that writes to PORT_PHY_ATTR_TABLE table
class PortPhySerdesAttrContext : public AttrContext<sai_port_serdes_attr_t, PortPhySerdesAttributeData>
{
public:
    using Base = AttrContext<sai_port_serdes_attr_t, PortPhySerdesAttributeData>;

    typedef CounterIds<sai_port_serdes_attr_t> AttrIdsType;

    PortPhySerdesAttrContext(
            _In_ const std::string &name,
            _In_ const std::string &instance,
            _In_ sai_object_type_t object_type,
            _In_ sairedis::SaiInterface *vendor_sai,
            _In_ std::shared_ptr<const BaseCounterContext::PollingState> pollingState,
            _In_ const std::string &dbCounters,
            _In_ bool isTcpConn,
            _In_ const std::shared_ptr<VirtualOidTranslator> &translator):
        Base(name, instance, object_type, vendor_sai, std::move(pollingState)),
        m_dbCounters(dbCounters),
        m_translator(translator),
        m_isTcpConn(isTcpConn)
    {
        SWSS_LOG_ENTER();
    }

    /*
     * Resolve port_vid -> port_rid by using syncd's translator
     *
     * This mapping is maintained by syncd itself at object create time
     * and is authoritative for any port whose VID we already know.
     *
     * Use syncd's translator so it can handle both Redis mapping or cached
     * mappings when ASIC Redis persistence is disabled.
     */
    bool getPortRidFromPortVid(sai_object_id_t port_vid, sai_object_id_t &port_rid)
    {
        SWSS_LOG_ENTER();

        try
        {
            if (!m_translator)
            {
                SWSS_LOG_ERROR("PORT_PHY_SERDES_ATTR: syncd translator is not set for PortPhySerdesAttrContext");
                return false;
            }
            if (port_vid == SAI_NULL_OBJECT_ID)
            {
                SWSS_LOG_WARN("PORT_PHY_SERDES_ATTR: NULL VID mapping read attempted");
                return false;
            }
            if (m_translator->tryTranslateVidToRid(port_vid, port_rid))
            {
                return true;
            }

            SWSS_LOG_WARN("PORT_PHY_SERDES_ATTR: Cannot translate port_vid:0x%" PRIx64
                          " to RID", port_vid);
        }
        catch (const std::exception &e)
        {
            SWSS_LOG_ERROR("PORT_PHY_SERDES_ATTR: Exception while translating "
                          "port VID to RID: %s", e.what());
        }

        return false;
    }

    bool getPortVidFromPortSerdesVid(sai_object_id_t port_serdes_vid, sai_object_id_t &port_vid)
    {
        SWSS_LOG_ENTER();

        try
        {
            swss::DBConnector db(m_dbCounters, 0, m_isTcpConn);
            swss::Table portSerdesIdToPortIdTable(&db, "COUNTERS_PORT_SERDES_ID_TO_PORT_ID_MAP");

            std::string port_serdes_vid_str = sai_serialize_object_id(port_serdes_vid);
            std::string port_vid_str;

            if (portSerdesIdToPortIdTable.hget("", port_serdes_vid_str, port_vid_str))
            {
                sai_deserialize_object_id(port_vid_str, port_vid);
                return true;
            }

            SWSS_LOG_WARN("PORT_PHY_SERDES_ATTR: port_serdes_vid:0x%" PRIx64 " not found in COUNTERS_PORT_SERDES_ID_TO_PORT_ID_MAP",
                         port_serdes_vid);
        }
        catch (const std::exception& e)
        {
            SWSS_LOG_ERROR("PORT_PHY_SERDES_ATTR: Exception while querying COUNTERS_PORT_SERDES_ID_TO_PORT_ID_MAP: %s", e.what());
        }

        return false;
    }

    /*
     * Populate m_portSerdesIdToPortIdMap for a newly created/registered port_serdes.
     *
     * The lookup goes:
     *   port_serdes_vid --(COUNTERS_DB COUNTERS_PORT_SERDES_ID_TO_PORT_ID_MAP,
     *                      written by orchagent as part of the same enrollment)--> port_vid
     *   port_vid        --(syncd's VID/RID translator)--> port_rid
     *
     */
    void updatePortSerdesIdToPortIdMap(sai_object_id_t port_serdes_rid,
                                       sai_object_id_t port_serdes_vid)
    {
        SWSS_LOG_ENTER();

        sai_object_id_t port_rid = SAI_NULL_OBJECT_ID;
        sai_object_id_t port_vid = SAI_NULL_OBJECT_ID;

        if (!getPortVidFromPortSerdesVid(port_serdes_vid, port_vid) ||
            !getPortRidFromPortVid(port_vid, port_rid))
        {
            SWSS_LOG_ERROR("PORT_PHY_SERDES_ATTR: Failed to resolve port for "
                           "port_serdes_vid:0x%" PRIx64, port_serdes_vid);
            return;
        }

        SWSS_LOG_DEBUG("PORT_PHY_SERDES_ATTR: Mapped port_serdes_rid:0x%" PRIx64
                       " -> port_rid:0x%" PRIx64 ", port_vid:0x%" PRIx64,
                       port_serdes_rid, port_rid, port_vid);

        m_portSerdesIdToPortIdMap[port_serdes_rid] = PortIdInfo(port_rid, port_vid);
    }

    void updatePortSerdesIdToLaneCountMap(sai_object_id_t port_serdes_rid)
    {
        SWSS_LOG_ENTER();

        sai_object_id_t port_rid;
        uint32_t laneCount;
        sai_attribute_t attr = {};

        auto it = m_portSerdesIdToPortIdMap.find(port_serdes_rid);
        if (it == m_portSerdesIdToPortIdMap.end())
        {
            SWSS_LOG_ERROR("PORT_PHY_SERDES_ATTR: Port serdes RID:0x%" PRIx64 " has no associated port rid/vid mapping", port_serdes_rid);
            return;
        }
        port_rid = it->second.port_rid;

        attr.id = SAI_PORT_ATTR_HW_LANE_LIST;
        attr.value.u32list.count = 0;        // Query with count=0 to get the actual lane count
        attr.value.u32list.list = nullptr;
        sai_status_t status = Base::m_vendorSai->get(SAI_OBJECT_TYPE_PORT, port_rid, 1, &attr);

        if (status != SAI_STATUS_BUFFER_OVERFLOW)
        {
            SWSS_LOG_ERROR("PORT_PHY_SERDES_ATTR: Failed to get hardware lane count for port RID:0x%" PRIx64 ", status:%d",
                          port_rid, status);
            return;
        }

        laneCount = attr.value.u32list.count;

        if (laneCount > kMaxSaneLaneCount)
        {
            SWSS_LOG_ERROR(
                "PORT_PHY_SERDES_ATTR: HW_LANE_LIST count %u for "
                "RID:0x%" PRIx64 " exceeds sanity limit %u; ignoring",
                laneCount, port_serdes_rid, kMaxSaneLaneCount);
            return;
        }

        // Defensive high-water mark; the lane count is CREATE_ONLY and
        // should not change, but retain the largest value observed in
        // case of an unexpected query result.
        auto &cachedLaneCount = m_portSerdesIdToLaneCountMap[port_serdes_rid];
        cachedLaneCount = std::max(cachedLaneCount, laneCount);
        SWSS_LOG_DEBUG("PORT_PHY_SERDES_ATTR: Stored lane count for port_serdes_rid:0x%" PRIx64 " = %u lanes",
                      port_serdes_rid, cachedLaneCount);
    }

    void updatePortSerdesTapsCountMap(sai_object_id_t port_serdes_rid)
    {
        SWSS_LOG_ENTER();

        std::vector<sai_port_serdes_attr_t> countAttrs = {
            SAI_PORT_SERDES_ATTR_TX_FIR_COUNT
            // enable the below attrs when implemented.
            //SAI_PORT_SERDES_ATTR_RX_FFE_COUNT,
            //SAI_PORT_SERDES_ATTR_RX_DFE_COUNT
        };

        for (const auto& attrId : countAttrs)
        {
            uint32_t count;
            sai_attribute_t attr = {};
            attr.id = attrId;

            sai_status_t status = Base::m_vendorSai->get(
                Base::m_objectType,
                port_serdes_rid,
                1,
                &attr);

            if (status != SAI_STATUS_SUCCESS)
            {
                SWSS_LOG_ERROR("PORT_PHY_SERDES_ATTR: Failed to get port serdes count attr %s for port_serdes RID:0x%" PRIx64 ", status:%d",
                              sai_serialize_port_serdes_attr(attrId).c_str(), port_serdes_rid, status);
                continue;
            }

            count = attr.value.u32;

            if (count > kMaxSaneTapCount)
            {
                SWSS_LOG_ERROR(
                    "PORT_PHY_SERDES_ATTR: %s count %u for "
                    "RID:0x%" PRIx64 " exceeds sanity limit %u; ignoring",
                    sai_serialize_port_serdes_attr(attrId).c_str(),
                    count, port_serdes_rid, kMaxSaneTapCount);
                continue;
            }

            // A larger buffer is valid when the active tap mode later uses
            // fewer taps, so retain the largest count observed.
            auto &cachedCount = m_portSerdesTapsCountMap[port_serdes_rid][attrId];
            cachedCount = std::max(cachedCount, count);
            SWSS_LOG_DEBUG("PORT_PHY_SERDES_ATTR: Stored %s for port_serdes_rid:0x%" PRIx64 " = %u",
                          sai_serialize_port_serdes_attr(attrId).c_str(), port_serdes_rid, cachedCount);
        }
    }

    bool initAttrData(
        sai_object_id_t rid,
        sai_attribute_t *attr,
        PortPhySerdesAttributeData* data)
    {
        SWSS_LOG_ENTER();

        if (!attr || !data)
        {
            SWSS_LOG_ERROR("PORT_PHY_SERDES_ATTR: Invalid input params : attr : %p, data : %p", attr, data);
            return false;
        }

        auto it = m_portSerdesIdToLaneCountMap.find(rid);
        if (it == m_portSerdesIdToLaneCountMap.end())
        {
            SWSS_LOG_ERROR("PORT_PHY_SERDES_ATTR: port_serdes_rid:0x%" PRIx64 " has no lane count information", rid);
            return false;
        }

        uint32_t laneCount = it->second;
        SWSS_LOG_DEBUG("PORT_PHY_SERDES_ATTR: Found lane count for port_serdes_rid:0x%" PRIx64 " = %u", rid, laneCount);

        switch (attr->id) {
            case SAI_PORT_SERDES_ATTR_RX_VGA:
                data->rxVgaData.resize(laneCount);
                attr->value.u32list.count = laneCount;
                attr->value.u32list.list = data->rxVgaData.data();
                return true;

            case SAI_PORT_SERDES_ATTR_TX_FIR_TAPS_LIST:
            {
                auto count_it = m_portSerdesTapsCountMap.find(rid);
                if (count_it == m_portSerdesTapsCountMap.end())
                {
                 SWSS_LOG_DEBUG("PORT_PHY_SERDES_ATTR: port_serdes_rid:0x%" PRIx64 " has no serdes count attribute information", rid);
                 return false;
                }

                auto& attrCountMap = count_it->second;
                auto tap_it = attrCountMap.find(SAI_PORT_SERDES_ATTR_TX_FIR_COUNT);
                if (tap_it == attrCountMap.end())
                {
                    SWSS_LOG_ERROR("PORT_PHY_SERDES_ATTR: TX_FIR_COUNT not found for port_serdes_rid:0x%" PRIx64, rid);
                    return false;
                }
                uint32_t tapCount = tap_it->second;

                // Resize the memory as per the taps and lane count.
                // Structure: outer dimension = tapCount, inner dimension = laneCount
                // sai_taps_list_t.count = number of taps
                // sai_taps_list_t.list[i] = sai_s32_list_t for tap i
                // sai_s32_list_t.count = number of lanes
                // sai_s32_list_t.list[j] = value for lane j
                data->txFirTapsData.resize(tapCount);
                data->txFirTapsList.resize(tapCount);

                for (uint32_t i = 0; i < tapCount; i++)
                {
                    data->txFirTapsData[i].resize(laneCount);
                    data->txFirTapsList[i].count = laneCount;
                    data->txFirTapsList[i].list = data->txFirTapsData[i].data();
                }

                // Set up the top-level attribute pointer
                attr->value.portserdestaps.count = tapCount;
                attr->value.portserdestaps.list = data->txFirTapsList.data();
                return true;
            }

            default:
                SWSS_LOG_ERROR("PORT_PHY_SERDES_ATTR: initAttrData: Unsupported attr-id : %d", attr->id);
                return false;
        }
    }

    void addObject(
            _In_ sai_object_id_t vid,
            _In_ sai_object_id_t rid,
            _In_ const std::vector<std::string> &idStrings,
            _In_ const std::string &per_object_stats_mode) override
    {
        SWSS_LOG_ENTER();

        SWSS_LOG_DEBUG("PORT_PHY_SERDES_ATTR: Adding port serdes object VID 0x%" PRIx64 ", RID 0x%" PRIx64 " with %zu attributes",
                       vid, rid, idStrings.size());

        std::vector<sai_port_serdes_attr_t> attrIds;

        for (const auto &str : idStrings)
        {
            sai_port_serdes_attr_t attr;
            sai_deserialize_port_serdes_attr(str, attr);
            attrIds.push_back(attr);
        }

        auto attr_ids = std::make_shared<AttrIdsType>(rid, attrIds);
        auto it = Base::m_objectIdsMap.find(vid);
        if (it != Base::m_objectIdsMap.end())
        {
            it->second->counter_ids = attrIds;
        }
        else
        {
            Base::m_objectIdsMap.emplace(vid, attr_ids);
        }

        // update member maps
        updatePortSerdesIdToPortIdMap(rid, vid);
        updatePortSerdesIdToLaneCountMap(rid);
        updatePortSerdesTapsCountMap(rid);
    }

    void removeObject(_In_ sai_object_id_t vid) override
    {
        SWSS_LOG_ENTER();

        auto it = Base::m_objectIdsMap.find(vid);
        if (it != Base::m_objectIdsMap.end())
        {
            sai_object_id_t port_serdes_rid = it->second->rid;

            // Clean up m_portSerdesIdToLaneCountMap
            auto lane_it = m_portSerdesIdToLaneCountMap.find(port_serdes_rid);
            if (lane_it != m_portSerdesIdToLaneCountMap.end())
            {
                SWSS_LOG_DEBUG("PORT_PHY_SERDES_ATTR: Removing port_serdes RID:0x%" PRIx64 " from m_portSerdesIdToLaneCountMap", port_serdes_rid);
                m_portSerdesIdToLaneCountMap.erase(lane_it);
            }

            // Clean up m_portSerdesIdToPortIdMap
            auto serdes_it = m_portSerdesIdToPortIdMap.find(port_serdes_rid);
            if (serdes_it != m_portSerdesIdToPortIdMap.end())
            {
                SWSS_LOG_DEBUG("PORT_PHY_SERDES_ATTR: Removing port_serdes RID:0x%" PRIx64 " from m_portSerdesIdToPortIdMap", port_serdes_rid);
                m_portSerdesIdToPortIdMap.erase(serdes_it);
            }

            // Clean up m_portSerdesTapsCountMap
            auto count_it = m_portSerdesTapsCountMap.find(port_serdes_rid);
            if (count_it != m_portSerdesTapsCountMap.end())
            {
                SWSS_LOG_DEBUG("PORT_PHY_SERDES_ATTR: Removing port_serdes RID:0x%" PRIx64 " from m_portSerdesTapsCountMap", port_serdes_rid);
                m_portSerdesTapsCountMap.erase(count_it);
            }

            m_fallbackExhausted.erase(port_serdes_rid);
        }

        // Call base class to remove from m_objectIdsMap
        Base::removeObject(vid);
    }

    uint32_t getCachedLaneCount(sai_object_id_t rid) const
    {
        SWSS_LOG_ENTER();

        auto it = m_portSerdesIdToLaneCountMap.find(rid);
        return it == m_portSerdesIdToLaneCountMap.end() ? 0 : it->second;
    }

    uint32_t getCachedTapCount(sai_object_id_t rid) const
    {
        SWSS_LOG_ENTER();

        auto countIt = m_portSerdesTapsCountMap.find(rid);
        if (countIt == m_portSerdesTapsCountMap.end())
        {
            return 0;
        }

        auto tapIt = countIt->second.find(SAI_PORT_SERDES_ATTR_TX_FIR_COUNT);
        return tapIt == countIt->second.end() ? 0 : tapIt->second;
    }

    bool updateCachedBufferRequirementsAfterOverflow(
            sai_object_id_t vid,
            sai_object_id_t rid,
            const std::vector<sai_attribute_t> &attrs,
            const PortPhySerdesAttributeData &data)
    {
        SWSS_LOG_ENTER();

        const uint32_t oldLaneCount = getCachedLaneCount(rid);
        const uint32_t oldTapCount = getCachedTapCount(rid);
        uint32_t requiredLaneCount = oldLaneCount;
        uint32_t requiredTapCount = oldTapCount;

        bool hasLaneAttr = false;
        bool hasTapAttr = false;

        for (const auto &attr : attrs)
        {
            switch (attr.id)
            {
                case SAI_PORT_SERDES_ATTR_RX_VGA:
                    hasLaneAttr = true;
                    // SAI returns the required size when the list is too small.
                    requiredLaneCount = std::max(requiredLaneCount, attr.value.u32list.count);
                    break;

                case SAI_PORT_SERDES_ATTR_TX_FIR_TAPS_LIST:
                    hasLaneAttr = true;
                    hasTapAttr = true;
                    // The outer count is the required number of taps.
                    requiredTapCount = std::max(requiredTapCount, attr.value.portserdestaps.count);

                    // An inner lane list can overflow independently. Inspect
                    // only allocated entries since the returned outer count
                    // can be greater than txFirTapsList.size().
                    for (const auto &tapList : data.txFirTapsList)
                    {
                        requiredLaneCount = std::max(requiredLaneCount, tapList.count);
                    }
                    break;

                default:
                    break;
            }
        }

        // Check each dimension independently so a bad count in one
        // does not block a valid resize in the other.
        if (requiredLaneCount > kMaxSaneLaneCount)
        {
            SWSS_LOG_ERROR(
                "PORT_PHY_SERDES_ATTR: BUFFER_OVERFLOW lane count %u for "
                "VID 0x%" PRIx64 ", RID:0x%" PRIx64
                " exceeds sanity limit %u; ignoring lane resize",
                requiredLaneCount, vid, rid, kMaxSaneLaneCount);
            requiredLaneCount = oldLaneCount;
        }

        if (requiredTapCount > kMaxSaneTapCount)
        {
            SWSS_LOG_ERROR(
                "PORT_PHY_SERDES_ATTR: BUFFER_OVERFLOW tap count %u for "
                "VID 0x%" PRIx64 ", RID:0x%" PRIx64
                " exceeds sanity limit %u; ignoring tap resize",
                requiredTapCount, vid, rid, kMaxSaneTapCount);
            requiredTapCount = oldTapCount;
        }

        if (requiredLaneCount > oldLaneCount)
        {
            m_portSerdesIdToLaneCountMap[rid] = requiredLaneCount;
        }

        if (requiredTapCount > oldTapCount)
        {
            m_portSerdesTapsCountMap[rid][SAI_PORT_SERDES_ATTR_TX_FIR_COUNT] = requiredTapCount;
        }

        bool requirementsUpdated =
                (hasLaneAttr && requiredLaneCount > oldLaneCount) ||
                (hasTapAttr && requiredTapCount > oldTapCount);
        const char *sizeSource = "BUFFER_OVERFLOW list counts";

        if (!requirementsUpdated && hasTapAttr)
        {
            if (m_fallbackExhausted.count(rid) == 0)
            {
                SWSS_LOG_NOTICE(
                    "PORT_PHY_SERDES_ATTR: BUFFER_OVERFLOW did not report larger "
                    "list counts for VID 0x%" PRIx64 ", RID:0x%" PRIx64
                    "; querying current tap count",
                    vid, rid);
            }

            // Compatibility fallback for a vendor implementation that returns
            // BUFFER_OVERFLOW without updating the required list counts.
            // Always query -- the tap count may change between polls.
            updatePortSerdesTapsCountMap(rid);
            requiredTapCount = getCachedTapCount(rid);

            requirementsUpdated = requiredTapCount > oldTapCount;
            sizeSource = "explicit count queries";
        }

        if (!requirementsUpdated)
        {
            if (m_fallbackExhausted.insert(rid).second)
            {
                SWSS_LOG_ERROR(
                    "PORT_PHY_SERDES_ATTR: SAI returned BUFFER_OVERFLOW for VID 0x%" PRIx64
                    ", RID:0x%" PRIx64 " but neither the returned list counts nor "
                    "explicit count queries reported larger buffer requirements; "
                    "suppressing further logs until a poll succeeds",
                    vid, rid);
            }
            return false;
        }

        m_fallbackExhausted.erase(rid);

        SWSS_LOG_NOTICE(
            "PORT_PHY_SERDES_ATTR: Updated cached buffer requirements for "
            "VID 0x%" PRIx64 ", RID:0x%" PRIx64
            ": lanes %u->%u, taps %u->%u using %s; buffers will be rebuilt "
            "before the next GET",
            vid, rid,
            oldLaneCount, requiredLaneCount,
            oldTapCount, requiredTapCount,
            sizeSource);

        return true;
    }

    void collectData(
            _In_ swss::Table &countersTable,
            _In_ const PollCheckpoint& checkpoint) override
    {
        SWSS_LOG_ENTER();

        // Collected port phy serdes attrs data will be written to PORT_PHY_ATTR_TABLE (shared with port phy attrs)
        swss::DBConnector db(m_dbCounters, 0, m_isTcpConn);
        swss::RedisPipeline pipeline(&db);
        swss::Table portPhyAttrTable(&pipeline, PORT_PHY_ATTR_TABLE, true);

        for (const auto vid : snapshotKeys(Base::m_objectIdsMap))
        {
            if (!checkpoint(portPhyAttrTable))
            {
                break;
            }

            const auto iter = Base::m_objectIdsMap.find(vid);

            if (iter == Base::m_objectIdsMap.end() || !Base::isPollRegistrationCurrent(vid))
            {
                continue;
            }

            const auto &rid = iter->second->rid;
            const auto &attrIds = iter->second->counter_ids;

            std::vector<sai_attribute_t> attrs;
            PortPhySerdesAttributeData attrData;

            SWSS_LOG_DEBUG(
                "PORT_PHY_SERDES_ATTR: Collecting %zu port serdes attributes "
                "with VID 0x%" PRIx64 ", RID:0x%" PRIx64,
                attrIds.size(), vid, rid);

            auto port_it = m_portSerdesIdToPortIdMap.find(rid);
            if (port_it == m_portSerdesIdToPortIdMap.end())
            {
                // addObject() logged the failure, and the port mapping is not retried
                continue;
            }

            // Refresh lane count or tap count once per object if it is missing
            // SAI may still be busy when the SerDes object is registered, causing a missing mapping
            // See: https://github.com/sonic-net/sonic-sairedis/issues/1946
            // All supported attributes need a lane count. A missing tap count
            // must only prevent TX FIR taps collection, allowing RX VGA to proceed
            auto lane_it = m_portSerdesIdToLaneCountMap.find(rid);
            if (lane_it == m_portSerdesIdToLaneCountMap.end())
            {
                updatePortSerdesIdToLaneCountMap(rid);
                lane_it = m_portSerdesIdToLaneCountMap.find(rid);
                if (lane_it == m_portSerdesIdToLaneCountMap.end())
                {
                    SWSS_LOG_WARN("PORT_PHY_SERDES_ATTR: port_serdes_rid:0x%" PRIx64 " has no lane count information, retry on next poll", rid);
                    continue;
                }
            }
            const bool needsTapCount = std::find(
                    attrIds.begin(), attrIds.end(),
                    SAI_PORT_SERDES_ATTR_TX_FIR_TAPS_LIST) != attrIds.end();
            if (needsTapCount &&
                m_portSerdesTapsCountMap.find(rid) == m_portSerdesTapsCountMap.end())
            {
                // If unavailable even after update, initAttrData() skips TX FIR taps only
                updatePortSerdesTapsCountMap(rid);
            }

            // sai_taps_list_t has two independently sized levels: the outer
            // tap list and each inner lane list. A vendor may report them in
            // separate BUFFER_OVERFLOW responses, so allow one retry for each
            // level in addition to the initial GET.
            constexpr uint32_t maxBufferResizeRetries = 2;
            constexpr uint32_t maxGetAttempts = maxBufferResizeRetries + 1;
            bool getSucceeded = false;

            for (uint32_t attempt = 1; attempt <= maxGetAttempts; ++attempt)
            {
                // attrs contains pointers into attrData. Release the
                // attributes before resetting their backing storage. On a
                // retry, initAttrData() rebuilds the buffers using the updated
                // cached requirements.
                attrs.clear();
                attrData = PortPhySerdesAttributeData{};

                // Initialize attributes - only collect successfully initialized ones.
                for (const auto attrId : attrIds)
                {
                    sai_attribute_t attr = {};
                    attr.id = attrId;
                    if (!initAttrData(rid, &attr, &attrData))
                    {
                        SWSS_LOG_WARN(
                            "PORT_PHY_SERDES_ATTR: Failed to initialize "
                            "attribute %s for RID:0x%" PRIx64 ", "
                            "skipping this attribute only",
                            sai_serialize_port_serdes_attr(attrId).c_str(),
                            rid);
                        continue;
                    }
                    attrs.push_back(attr);
                }

                if (attrs.empty())
                {
                    SWSS_LOG_WARN(
                        "PORT_PHY_SERDES_ATTR: No attributes could be "
                        "initialized for RID:0x%" PRIx64 ", "
                        "skipping object", rid);
                    break;
                }

                sai_status_t status = Base::m_vendorSai->get(
                        Base::m_objectType,
                        rid,
                        static_cast<uint32_t>(attrs.size()),
                        attrs.data());

                if (status == SAI_STATUS_SUCCESS)
                {
                    getSucceeded = true;
                    break;
                }

                if (status != SAI_STATUS_BUFFER_OVERFLOW)
                {
                    SWSS_LOG_ERROR("PORT_PHY_SERDES_ATTR: Failed to get port serdes attr for VID 0x%" PRIx64 ", status: %d",
                            vid, status);
                    break;
                }

                if (!updateCachedBufferRequirementsAfterOverflow(
                            vid, rid, attrs, attrData))
                {
                    break;
                }

                if (attempt == maxGetAttempts)
                {
                    SWSS_LOG_ERROR(
                        "PORT_PHY_SERDES_ATTR: BUFFER_OVERFLOW persisted for "
                        "VID 0x%" PRIx64 " after %u GET attempts",
                        vid, maxGetAttempts);
                    break;
                }

                SWSS_LOG_NOTICE(
                    "PORT_PHY_SERDES_ATTR: Rebuilding buffers and retrying GET "
                    "for VID 0x%" PRIx64 ", attempt %u/%u",
                    vid, attempt + 1, maxGetAttempts);
            }

            if (!getSucceeded)
            {
                continue;
            }

            m_fallbackExhausted.erase(rid);

            std::string port_vid_str = sai_serialize_object_id(port_it->second.port_vid);

            for (size_t i = 0; i != attrs.size(); i++)
            {
                auto meta = sai_metadata_get_attr_metadata(Base::m_objectType, attrs[i].id);
                if (!meta)
                {
                    SWSS_LOG_ERROR("PORT_PHY_SERDES_ATTR: Failed to get metadata for port serdes attr");
                    continue;
                }

                auto it = m_attrAliases.find(static_cast<sai_port_serdes_attr_t>(attrs[i].id));
                if (it == m_attrAliases.end())
                {
                    SWSS_LOG_ERROR("PORT_PHY_SERDES_ATTR: Unsupported PORT_SERDES_ATTR: %d", attrs[i].id);
                    continue;
                }

                std::string attr_value = sai_serialize_attr_value(*meta, attrs[i]);

                // Special formatting for RX_VGA
                if (attrs[i].id == SAI_PORT_SERDES_ATTR_RX_VGA)
                {
                    attr_value = sai_serialize_uint32_list_to_json_dict(attr_value);
                }

                // Use hset to set each field individually to avoid race conditions
                // with PortPhyAttrContext writing to the same table
                portPhyAttrTable.hset(port_vid_str, it->second, attr_value, "");
            }

            Base::markSampled(vid);
        }

        portPhyAttrTable.flush();
    }

private:
    // Struct to hold both RID and VID for a port
    struct PortIdInfo
    {
        sai_object_id_t port_rid;
        sai_object_id_t port_vid;

        PortIdInfo() : port_rid(SAI_NULL_OBJECT_ID), port_vid(SAI_NULL_OBJECT_ID) {}
        PortIdInfo(sai_object_id_t rid, sai_object_id_t vid) : port_rid(rid), port_vid(vid) {}
    };

    static const std::unordered_map<sai_port_serdes_attr_t, std::string> m_attrAliases;

    std::string m_dbCounters;
    std::shared_ptr<VirtualOidTranslator> m_translator;
    bool m_isTcpConn;
    std::map<sai_object_id_t, PortIdInfo> m_portSerdesIdToPortIdMap;
    std::map<sai_object_id_t, uint32_t> m_portSerdesIdToLaneCountMap;
    std::map<sai_object_id_t, std::map<sai_port_serdes_attr_t, uint32_t>> m_portSerdesTapsCountMap;
    std::set<sai_object_id_t> m_fallbackExhausted;
    static constexpr uint32_t kMaxSaneLaneCount = 64;
    static constexpr uint32_t kMaxSaneTapCount = 64;
};

const std::unordered_map<sai_port_serdes_attr_t, std::string> PortPhySerdesAttrContext::m_attrAliases = {
    {SAI_PORT_SERDES_ATTR_RX_VGA, "rx_vga"},
    {SAI_PORT_SERDES_ATTR_TX_FIR_TAPS_LIST, "tx_fir_taps_list"}
};


class DashMeterCounterContext : public BaseCounterContext
{
public:
    std::set<sai_object_id_t> getRegisteredObjectVids(
            _In_ const std::vector<sai_object_id_t>& vids) const override
    {
        SWSS_LOG_ENTER();

        std::set<sai_object_id_t> result;

        for (const auto vid : vids)
        {
            const auto object = m_bulkMeterContexts.find(vid);

            if (object == m_bulkMeterContexts.end() || object->second.object_keys.empty())
            {
                continue;
            }

            result.insert(vid);
        }

        return result;
    }

    DashMeterCounterContext(
            _In_ const std::string &name,
            _In_ const std::string &instance,
            _In_ sairedis::SaiInterface *vendor_sai,
            _In_ std::shared_ptr<const PollingState> pollingState,
            _In_ std::string dbCounters,
            _In_ bool isTcpConn):
    BaseCounterContext(name, instance, std::move(pollingState)),
    m_dbCounters(dbCounters),
    m_isTcpConn(isTcpConn),
    m_vendorSai(vendor_sai)
    {
        SWSS_LOG_ENTER();
    }

    // Wrapper to addObject
    void addObjectWithCounterGroups(
            _In_ sai_object_id_t vid,
            _In_ sai_object_id_t rid,
            _In_ const std::vector<std::string> &idStrings,
            _In_ const std::string &per_object_stats_mode) override
    {
        addObject(vid, rid, idStrings, per_object_stats_mode);
    }

    void addObject(
            _In_ sai_object_id_t vid,
            _In_ sai_object_id_t rid,
            _In_ const std::vector<std::string> &idStrings,
            _In_ const std::string &per_object_stats_mode) override
    {
        SWSS_LOG_ENTER();

        if (m_switchId == 0UL)
        {
            m_switchId = m_vendorSai->switchIdQuery(rid);
            m_switchVid = VidManager::switchIdQuery(vid);
        }

        if (m_meterBucketsPerEni == 0)
        {
            if (m_initalized) {
                // need not repeat these global checks for each object
                return;
            }
            sai_attribute_t attr = {};
            attr.id = SAI_SWITCH_ATTR_DASH_CAPS_MAX_METER_BUCKET_COUNT_PER_ENI;
            auto status = m_vendorSai->get(SAI_OBJECT_TYPE_SWITCH, m_switchId,
                                           1, &attr);
            if ((status != SAI_STATUS_SUCCESS) ||
                (attr.value.u32 == 0))
            {
                m_initalized = true;
                SWSS_LOG_NOTICE("No meter buckets supported per ENI for %s %s",
                                m_name.c_str(), sai_serialize_object_id(rid).c_str());
                return;
            }
            m_meterBucketsPerEni = attr.value.u32;
        }

        if (m_supportedMeterCounters.empty())
        {
            if (m_initalized) {
                // need not repeat these global checks for each object
                return;
            }
            getSupportedMeterCounters(rid, idStrings);
            if (m_supportedMeterCounters.empty())
            {
                m_initalized = true;
                SWSS_LOG_NOTICE("%s %s does not have supported counters",
                                m_name.c_str(), sai_serialize_object_id(rid).c_str());
                return;
            }
            if (!checkBulkCapability(vid, rid, m_supportedMeterCounters, m_groupStatsMode)) {
                m_initalized = true;
                SWSS_LOG_NOTICE("%s %s does not have bulk get support for Dash meter counters",
                                m_name.c_str(), sai_serialize_object_id(rid).c_str());
                return;
            }
        }
        // add object to flex counter poll
        addBulkMeterContext(vid, rid);
        m_initalized = true;
    }

    void removeObject(_In_ sai_object_id_t vid) override
    {
        SWSS_LOG_ENTER();
        auto it = m_bulkMeterContexts.find(vid);
        if (it == m_bulkMeterContexts.end()) {
            return;
        }
        // delete all meter bucket stats for this object from counters DB
        swss::DBConnector db(m_dbCounters, 0, m_isTcpConn);
        swss::RedisPipeline pipeline(&db);
        swss::Table countersTable(&pipeline, COUNTERS_TABLE, true);
        for (const auto& object_key: it->second.object_keys) {
            auto meter_bucket_entry =
                meterBucketRidToVid(object_key.key.meter_bucket_entry, vid);
            countersTable.del(sai_serialize_meter_bucket_entry(meter_bucket_entry));
        }
        // remove from flex counter poll
        m_bulkMeterContexts.erase(it);
    }

    void collectData(
            _In_ swss::Table &countersTable,
            _In_ const PollCheckpoint& checkpoint) override
    {
        SWSS_LOG_ENTER();

        for (const auto vid : snapshotKeys(m_bulkMeterContexts))
        {
            if (!checkpoint(countersTable))
            {
                break;
            }

            const auto iter = m_bulkMeterContexts.find(vid);

            if (iter != m_bulkMeterContexts.end() && isPollRegistrationCurrent(vid))
            {
                if (bulkCollectData(countersTable, iter->second))
                {
                    markSampled(vid);
                }
            }
        }
    }

    void runPlugin(
            _In_ swss::DBConnector& counters_db,
            _In_ const std::vector<std::string>& argv) override
    {
        SWSS_LOG_ENTER();

        if (!hasObject())
        {
            return;
        }

        for (auto &kv : m_bulkMeterContexts)
        {
            if (!isSampleReady(kv.first))
            {
                continue;
            }

            auto& ctx = kv.second;
            std::vector<std::string> idStrings;
            idStrings.reserve(m_meterBucketsPerEni);

            for (uint32_t i = 0; i < m_meterBucketsPerEni; ++i) {
                auto meter_bucket_entry =
                    meterBucketRidToVid(ctx.object_keys[i].key.meter_bucket_entry,
                                        ctx.eni_vid);
                idStrings.push_back(sai_serialize_meter_bucket_entry(meter_bucket_entry));
            }
            std::for_each(m_plugins.begin(),
                          m_plugins.end(),
                          [&] (auto &sha) { runRedisScript(counters_db, sha, idStrings, argv); });
        }
    }

    // Wrapper to bulkAddObject
    void bulkAddObjectWithCounterGroups(
            _In_ const std::vector<sai_object_id_t>& vids,
            _In_ const std::vector<sai_object_id_t>& rids,
            _In_ const std::vector<std::string>& idStrings,
            _In_ const std::string &per_object_stats_mode) override
    {
        bulkAddObject(vids, rids, idStrings, per_object_stats_mode);
    }

    void bulkAddObject(
            _In_ const std::vector<sai_object_id_t>& vids,
            _In_ const std::vector<sai_object_id_t>& rids,
            _In_ const std::vector<std::string>& idStrings,
            _In_ const std::string &per_object_stats_mode) override
    {
        SWSS_LOG_ENTER();

        for (auto i = 0uL; i < vids.size(); i++)
        {
            addObject(vids[i], rids[i], idStrings, per_object_stats_mode);
        }
    }

    bool hasObject() const override
    {
        SWSS_LOG_ENTER();
        return !m_bulkMeterContexts.empty();
    }

    void getObjectVids(
            _Out_ std::set<sai_object_id_t> &vids) const override
    {
        SWSS_LOG_ENTER();

        for (const auto &kv : m_bulkMeterContexts)
        {
            vids.insert(kv.first);
        }
    }

private:
    struct BulkMeterStatsContext
    {
        sai_object_id_t eni_vid;
        std::vector<sai_object_key_t> object_keys;
        std::vector<sai_status_t> object_statuses;
        std::vector<sai_meter_bucket_entry_stat_t> counter_ids;
        std::vector<uint64_t> counters;
    };
    bool bulkCollectData(
        _In_ swss::Table &countersTable,
        _Inout_ BulkMeterStatsContext &ctx)
    {
        SWSS_LOG_ENTER();

        if (ctx.object_keys.size() == 0)
        {
            return false;
        }

        auto statsMode = m_groupStatsMode == SAI_STATS_MODE_READ ? SAI_STATS_MODE_BULK_READ : SAI_STATS_MODE_BULK_READ_AND_CLEAR;

        sai_status_t status = m_vendorSai->bulkGetStats(
            SAI_NULL_OBJECT_ID,
            m_objectType,
            static_cast<uint32_t>(ctx.object_keys.size()),
            ctx.object_keys.data(),
            static_cast<uint32_t>(ctx.counter_ids.size()),
            reinterpret_cast<const sai_stat_id_t *>(ctx.counter_ids.data()),
            statsMode,
            ctx.object_statuses.data(),
            ctx.counters.data());

        if (SAI_STATUS_SUCCESS != status)
        {
            SWSS_LOG_WARN("Failed to get meter bulk stats for %s: ENI 0x%" PRIx64 ": %u", m_name.c_str(), ctx.eni_vid, status);
            return false;
        }

        bool meter_class_hit = false;
        std::vector<swss::FieldValueTuple> values;
        for (size_t i = 0; i < ctx.object_keys.size(); i++)
        {
            if (SAI_STATUS_SUCCESS != ctx.object_statuses[i])
            {
                SWSS_LOG_ERROR("Failed to get meter bulk stats of %s for ENI 0x%" PRIx64 " meter-class %d : %d",
                               m_name.c_str(), ctx.object_keys[i].key.meter_bucket_entry.eni_id,
                               ctx.object_keys[i].key.meter_bucket_entry.meter_class,
                               ctx.object_statuses[i]);
                continue;
            }
            for (size_t j = 0; j < ctx.counter_ids.size(); ++j) {
                if (ctx.counters[i * ctx.counter_ids.size() + j] != 0UL) {
                    meter_class_hit = true;
                    break;
                }
            }
            // write only non-zero meter classes to COUNTERS_DB
            if (!meter_class_hit) {
                continue;
            }
            meter_class_hit = false;
            for (size_t j = 0; j < ctx.counter_ids.size(); j++)
            {
                values.emplace_back(serializeStatCached(ctx.counter_ids[j]), std::to_string(ctx.counters[i * ctx.counter_ids.size() + j]));
            }
            auto meter_bucket_entry =
                meterBucketRidToVid(ctx.object_keys[i].key.meter_bucket_entry,
                                    ctx.eni_vid);
            countersTable.set(sai_serialize_meter_bucket_entry(meter_bucket_entry), values, "");
            values.clear();
        }
        return true;
    }

    bool checkBulkCapability(
            _In_ sai_object_id_t vid,
            _In_ sai_object_id_t rid,
            _In_ const std::vector<sai_meter_bucket_entry_stat_t>& counter_ids,
            _In_ sai_stats_mode_t stats_mode)
    {
        SWSS_LOG_ENTER();

        auto ctx = makeBulkMeterContext(vid, rid);
        auto statsMode = stats_mode == SAI_STATS_MODE_READ ? SAI_STATS_MODE_BULK_READ : SAI_STATS_MODE_BULK_READ_AND_CLEAR;
        sai_status_t status = m_vendorSai->bulkGetStats(
                            SAI_NULL_OBJECT_ID,
                            m_objectType,
                            static_cast<uint32_t>(ctx.object_keys.size()),
                            ctx.object_keys.data(),
                            static_cast<uint32_t>(ctx.counter_ids.size()),
                            reinterpret_cast<const sai_stat_id_t *>(ctx.counter_ids.data()),
                            statsMode,
                            ctx.object_statuses.data(),
                            ctx.counters.data());
        return status == SAI_STATUS_SUCCESS;
    }

    void updateSupportedMeterCounters(
            _In_ sai_object_id_t rid,
            _In_ const std::vector<sai_meter_bucket_entry_stat_t>& counter_ids,
            _In_ sai_stats_mode_t stats_mode)
    {
        SWSS_LOG_ENTER();

        if (!m_supportedMeterCounters.empty() && !always_check_supported_counters)
        {
            SWSS_LOG_NOTICE("Ignore checking of supported counters");
            return;
        }
        querySupportedMeterCounters(rid, counter_ids, stats_mode);
    }

    sai_status_t querySupportedMeterCounters(
            _In_ sai_object_id_t rid,
            _In_ const std::vector<sai_meter_bucket_entry_stat_t>& counter_ids,
            _In_ sai_stats_mode_t stats_mode)
    {
        SWSS_LOG_ENTER();
        sai_stat_capability_list_t stats_capability;
        stats_capability.count = 0;
        stats_capability.list = nullptr;

        /* First call is to check the size needed to allocate */
        sai_status_t status = m_vendorSai->queryStatsCapability(m_switchId,
                                                                m_objectType,
                                                                &stats_capability);

        /* Second call is for query statistics capability */
        if (status == SAI_STATUS_BUFFER_OVERFLOW)
        {
            std::vector<sai_stat_capability_t> statCapabilityList(stats_capability.count);
            stats_capability.list = statCapabilityList.data();
            status = m_vendorSai->queryStatsCapability(m_switchId,
                                                       m_objectType,
                                                       &stats_capability);

            if (status != SAI_STATUS_SUCCESS)
            {
                SWSS_LOG_INFO("Unable to get %s supported meter counters for %s",
                    m_name.c_str(),
                    sai_serialize_object_id(rid).c_str());
            }
            else
            {
                for (auto counter: counter_ids) {
                    for (auto statCapability: statCapabilityList)
                    {
                        auto currentStatModes = statCapability.stat_modes;
                        if (!(currentStatModes & stats_mode))
                        {
                            continue;
                        }

                        if (counter == static_cast<sai_meter_bucket_entry_stat_t>(statCapability.stat_enum)) {
                            m_supportedMeterCounters.push_back(counter);
                        }
                    }
                }
            }
        }
        return status;
    }

    void getSupportedMeterCounters(sai_object_id_t rid,
                                   const std::vector<std::string> &idStrings)
    {
        SWSS_LOG_ENTER();
        std::vector<sai_meter_bucket_entry_stat_t> counter_ids;

        for (const auto &str : idStrings)
        {
            SWSS_LOG_INFO("id string %s", str.c_str());
            sai_meter_bucket_entry_stat_t stat;
            deserializeStat(str.c_str(), &stat);
            counter_ids.push_back(stat);
        }
        updateSupportedMeterCounters(rid, counter_ids, m_groupStatsMode);
    }

    BulkMeterStatsContext makeBulkMeterContext(sai_object_id_t vid, sai_object_id_t rid)
    {
        SWSS_LOG_ENTER();
        BulkMeterStatsContext ctx;

        ctx.eni_vid = vid;
        sai_object_key_t object_key;
        object_key.key.meter_bucket_entry.eni_id = rid;
        object_key.key.meter_bucket_entry.switch_id = m_switchId;
        // Populate object keys for ENI meter classes: 1 - max-capable.
        // 0 is not a valid meter class since its used to denote traffic that is not metered
        for (uint32_t i = 1; i <= m_meterBucketsPerEni; ++i) {
            object_key.key.meter_bucket_entry.meter_class = i;
            ctx.object_keys.push_back(object_key);
        }
        ctx.object_statuses.resize(ctx.object_keys.size());
        ctx.counter_ids = m_supportedMeterCounters;
        ctx.counters.resize(m_supportedMeterCounters.size() * ctx.object_keys.size());

        return ctx;
    }
    void addBulkMeterContext(sai_object_id_t vid, sai_object_id_t rid)
    {
        SWSS_LOG_ENTER();
        auto it = m_bulkMeterContexts.find(vid);
        if (it != m_bulkMeterContexts.end()) {
            return;
        }
        m_bulkMeterContexts.emplace(vid, makeBulkMeterContext(vid, rid));
    }

    sai_meter_bucket_entry_t meterBucketRidToVid(
        const sai_meter_bucket_entry_t& in_entry, sai_object_id_t eniVid)
    {
        SWSS_LOG_ENTER();
        auto out_entry = in_entry;
        out_entry.eni_id = eniVid;
        out_entry.switch_id = m_switchVid;
        return out_entry;
    }

    std::map<sai_object_id_t, BulkMeterStatsContext> m_bulkMeterContexts;
    std::vector<sai_meter_bucket_entry_stat_t> m_supportedMeterCounters;
    sai_object_type_t m_objectType = (sai_object_type_t) SAI_OBJECT_TYPE_METER_BUCKET_ENTRY;
    std::string m_dbCounters;
    bool m_isTcpConn;
    sairedis::SaiInterface *m_vendorSai;
    sai_stats_mode_t m_groupStatsMode = SAI_STATS_MODE_READ;
    sai_object_id_t m_switchId = 0UL;
    sai_object_id_t m_switchVid = 0UL;
    uint32_t m_meterBucketsPerEni = 0;
    bool m_initalized = false;
};

FlexCounter::FlexCounter(
        _In_ const std::string& instanceId,
        _In_ std::shared_ptr<sairedis::SaiInterface> vendorSai,
        _In_ const std::string& dbCounters,
        _In_ const bool noDoubleCheckBulkCapability,
        _In_ const std::shared_ptr<VirtualOidTranslator>& translator):
    m_readyToPoll(false),
    m_pollInterval(0),
    m_secondaryPollFactor(0),
    m_instanceId(instanceId),
    m_vendorSai(vendorSai),
    m_dbCounters(dbCounters),
    m_translator(translator),
    m_noDoubleCheckBulkCapability(noDoubleCheckBulkCapability)
{
    SWSS_LOG_ENTER();

    m_enable = false;
    m_isDiscarded = false;

    m_isTcpConn = swss::SonicDBConfig::getDbSock(dbCounters).empty();

    startFlexCounterThread();
}

FlexCounter::~FlexCounter(void)
{
    SWSS_LOG_ENTER();

    endFlexCounterThread();
}

void FlexCounter::setPollInterval(
        _In_ uint32_t pollInterval)
{
    SWSS_LOG_ENTER();

    if (m_pollInterval != pollInterval)
    {
        m_pollInterval = pollInterval;
        notifySleep();

        SWSS_LOG_INFO("Set POLL INTERVAL %d for FC %s", pollInterval, m_instanceId.c_str());
    }
}

void FlexCounter::setSecondaryPollFactor(
        _In_ uint32_t secondaryPollFactor)
{
    SWSS_LOG_ENTER();

    if (m_secondaryPollFactor != secondaryPollFactor)
    {
        m_secondaryPollFactor = secondaryPollFactor;
        notifySleep();

        SWSS_LOG_INFO("Set SECONDARY POLL FACTOR %u for FC %s", secondaryPollFactor, m_instanceId.c_str());
    }
}

void FlexCounter::setStatus(
        _In_ const std::string& status)
{
    SWSS_LOG_ENTER();

    const auto &cit = statusMap.find(status);
    if (cit == statusMap.cend())
    {
        SWSS_LOG_WARN("Input value %s is not supported for Flex counter status, enter enable or disable", status.c_str());
        return;
    }

    if (m_enable != cit->second)
    {
        m_enable = cit->second;
        notifySleep();

        SWSS_LOG_INFO("Set STATUS %s for FC %s", status.c_str(), m_instanceId.c_str());
    }
}

void FlexCounter::setStatsMode(
        _In_ const std::string& mode)
{
    SWSS_LOG_ENTER();

    const auto &cit = statsModeMap.find(mode);
    if (cit == statsModeMap.cend())
    {
        SWSS_LOG_WARN("Input value %s is not supported for Flex counter stats mode, enter STATS_MODE_READ or STATS_MODE_READ_AND_CLEAR", mode.c_str());
        return;
    }

    if (m_pollingState->statsMode != cit->second)
    {
        m_pollingState->statsMode = cit->second;
        notifySleep();

        SWSS_LOG_INFO("Set STATS MODE %s for FC %s", mode.c_str(), m_instanceId.c_str());
    }
}

void FlexCounter::removeDataFromCountersDB(
        _In_ sai_object_id_t vid,
        _In_ const std::string &ratePrefix)
{
    SWSS_LOG_ENTER();
    swss::DBConnector db(m_dbCounters, 0, m_isTcpConn);
    swss::RedisPipeline pipeline(&db);
    swss::Table countersTable(&pipeline, COUNTERS_TABLE, false);

    std::string vidStr = sai_serialize_object_id(vid);
    countersTable.del(vidStr);
    if (!ratePrefix.empty())
    {
        swss::Table ratesTable(&pipeline, RATES_TABLE, false);
        ratesTable.del(vidStr);
        ratesTable.del(vidStr + ratePrefix);
    }
}

void FlexCounter::removeCounterPlugins()
{
    SWSS_LOG_ENTER();

    UPDATE_LOCK;

    // Preserve aggregation of already-cleared samples before removing scripts.
    _lock.waitForPollEnd(m_runFlexCounterThread);

    for (const auto &kv : m_counterContext)
    {
        kv.second->removePlugins();
    }

    m_isDiscarded = true;
}

void FlexCounter::addCounterPlugin(
        _In_ const std::vector<swss::FieldValueTuple>& values)
{
    SWSS_LOG_ENTER();

    UPDATE_LOCK;

    for (const auto& value : values)
    {
        if (m_plugIn2CounterType.count(fvField(value)) != 0 ||
                fvField(value) == BULK_CHUNK_SIZE_PER_PREFIX_FIELD)
        {
            // Plugins and changes to prefix partitions must preserve the completed pass's
            // samples and status slots. Other polling settings remain prompt.
            _lock.waitForPollEnd(m_runFlexCounterThread);
            break;
        }
    }

    m_isDiscarded = false;
    uint32_t bulkChunkSize = 0;
    std::string bulkChunkSizePerPrefix;

    for (auto& fvt: values)
    {
        auto& field = fvField(fvt);
        auto& value = fvValue(fvt);

        auto shaStrings = swss::tokenize(value, ',');

        if (field == POLL_INTERVAL_FIELD)
        {
            setPollInterval(stoi(value));
        }
        else if (field == SECONDARY_POLL_FACTOR_FIELD)
        {
            setSecondaryPollFactor(stoi(value));
        }
        else if (field == BULK_CHUNK_SIZE_FIELD)
        {
            if (value != "NULL")
            {
                try
                {
                    bulkChunkSize = stoi(value);
                }
                catch (...)
                {
                    SWSS_LOG_ERROR("Invalid bulk chunk size %s", value.c_str());
                }
            }
            for (auto &context : m_counterContext)
            {
                SWSS_LOG_NOTICE("Set counter context %s %s bulk size %u", m_instanceId.c_str(), COUNTER_TYPE_PORT.c_str(), bulkChunkSize);
                context.second->setBulkChunkSize(bulkChunkSize);
            }
        }
        else if (field == BULK_CHUNK_SIZE_PER_PREFIX_FIELD)
        {
            bulkChunkSizePerPrefix = value;
            for (auto &context : m_counterContext)
            {
                SWSS_LOG_NOTICE("Set counter context %s %s bulk chunk prefix map %s", m_instanceId.c_str(), COUNTER_TYPE_PORT.c_str(), bulkChunkSizePerPrefix.c_str());
                context.second->setBulkChunkSizePerPrefix(bulkChunkSizePerPrefix);
            }
        }
        else if (field == FLEX_COUNTER_STATUS_FIELD)
        {
            setStatus(value);
        }
        else if (field == STATS_MODE_FIELD)
        {
            setStatsMode(value);
        }
        else
        {
            auto counterTypeRef = m_plugIn2CounterType.find(field);

            if (counterTypeRef != m_plugIn2CounterType.end())
            {
                getCounterContext(counterTypeRef->second)->addPlugins(shaStrings);

                if (m_noDoubleCheckBulkCapability)
                {
                    getCounterContext(counterTypeRef->second)->setNoDoubleCheckBulkCapability(true);

                    SWSS_LOG_NOTICE("Do not double check bulk capability counter context %s %s", m_instanceId.c_str(), counterTypeRef->second.c_str());
                }

                if (bulkChunkSize > 0)
                {
                    getCounterContext(counterTypeRef->second)->setBulkChunkSize(bulkChunkSize);
                    SWSS_LOG_NOTICE("Create counter context %s %s with bulk size %u", m_instanceId.c_str(), counterTypeRef->second.c_str(), bulkChunkSize);
                }

                if (!bulkChunkSizePerPrefix.empty())
                {
                    getCounterContext(counterTypeRef->second)->setBulkChunkSizePerPrefix(bulkChunkSizePerPrefix);
                    SWSS_LOG_NOTICE("Create counter context %s %s with bulk prefix map %s", m_instanceId.c_str(), counterTypeRef->second.c_str(), bulkChunkSizePerPrefix.c_str());
                }
            }
            else
            {
                SWSS_LOG_ERROR("Field is not supported %s", field.c_str());
            }
        }
    }

    // notify thread to start polling
    notifyPoll();
}

std::set<sai_object_id_t> FlexCounter::getCounterVids()
{
    SWSS_LOG_ENTER();

    QUERY_LOCK;

    std::set<sai_object_id_t> vids;

    for (const auto &kv : m_counterContext)
    {
        kv.second->getObjectVids(vids);
    }

    return vids;
}

bool FlexCounter::isEmpty()
{
    SWSS_LOG_ENTER();

    QUERY_LOCK;

    return allIdsEmpty() && allPluginsEmpty();
}

bool FlexCounter::isDiscarded()
{
    SWSS_LOG_ENTER();

    QUERY_LOCK;

    return allIdsEmpty() && allPluginsEmpty() && m_isDiscarded;
}

bool FlexCounter::allIdsEmpty() const
{
    SWSS_LOG_ENTER();

    for (auto &kv : m_counterContext)
    {
        if (kv.second->hasObject())
        {
            return false;
        }
    }

    return true;
}

bool FlexCounter::allPluginsEmpty() const
{
    SWSS_LOG_ENTER();

    for (auto &kv : m_counterContext)
    {
        if (kv.second->hasPlugin())
        {
            return false;
        }
    }

    return true;
}

std::shared_ptr<BaseCounterContext> FlexCounter::createCounterContext(
        _In_ const std::string& context_name,
        _In_ const std::string& instance)
{
    SWSS_LOG_ENTER();
    if (context_name == COUNTER_TYPE_PORT)
    {
        auto context = std::make_shared<CounterContext<sai_port_stat_t>>(context_name, instance, SAI_OBJECT_TYPE_PORT, m_vendorSai.get(), m_pollingState);
        context->always_check_supported_counters = true;
        return context;
    }
    else if (context_name == COUNTER_TYPE_WRED_ECN_PORT)
    {
        auto context = std::make_shared<CounterContext<sai_port_stat_t>>(context_name, instance, SAI_OBJECT_TYPE_PORT, m_vendorSai.get(), m_pollingState);
        context->always_check_supported_counters = true;
        return context;
    }
    else if (context_name == COUNTER_TYPE_PORT_DEBUG)
    {
        auto context = std::make_shared<CounterContext<sai_port_stat_t>>(context_name, instance, SAI_OBJECT_TYPE_PORT, m_vendorSai.get(), m_pollingState);
        context->always_check_supported_counters = true;
        context->use_sai_stats_capa_query = false;
        context->use_sai_stats_ext = true;

        return context;
    }
    else if (context_name == COUNTER_TYPE_QUEUE)
    {
        auto context = std::make_shared<CounterContext<sai_queue_stat_t>>(context_name, instance, SAI_OBJECT_TYPE_QUEUE, m_vendorSai.get(), m_pollingState);
        context->always_check_supported_counters = true;
        context->double_confirm_supported_counters = true;
        return context;
    }
    else if (context_name == COUNTER_TYPE_WRED_ECN_QUEUE)
    {
        auto context = std::make_shared<CounterContext<sai_queue_stat_t>>(context_name, instance, SAI_OBJECT_TYPE_QUEUE, m_vendorSai.get(), m_pollingState);
        context->always_check_supported_counters = true;
        context->double_confirm_supported_counters = true;
        return context;
    }
    else if (context_name == COUNTER_TYPE_PG)
    {
        auto context = std::make_shared<CounterContext<sai_ingress_priority_group_stat_t>>(context_name, instance, SAI_OBJECT_TYPE_INGRESS_PRIORITY_GROUP, m_vendorSai.get(), m_pollingState);
        context->always_check_supported_counters = true;
        context->double_confirm_supported_counters = true;
        return context;
    }
    else if (context_name == COUNTER_TYPE_RIF)
    {
        return std::make_shared<CounterContext<sai_router_interface_stat_t>>(context_name, instance, SAI_OBJECT_TYPE_ROUTER_INTERFACE, m_vendorSai.get(), m_pollingState);
    }
    else if (context_name == COUNTER_TYPE_SWITCH_DEBUG)
    {
        auto context = std::make_shared<CounterContext<sai_switch_stat_t>>(context_name, instance, SAI_OBJECT_TYPE_SWITCH, m_vendorSai.get(), m_pollingState);
        context->always_check_supported_counters = true;
        context->use_sai_stats_capa_query = false;
        context->use_sai_stats_ext = true;

        return context;
    }
    else if (context_name == COUNTER_TYPE_MACSEC_FLOW)
    {
        auto context = std::make_shared<CounterContext<sai_macsec_flow_stat_t>>(context_name, instance, SAI_OBJECT_TYPE_MACSEC_FLOW, m_vendorSai.get(), m_pollingState);
        context->use_sai_stats_capa_query = false;
        return context;
    }
    else if (context_name == COUNTER_TYPE_MACSEC_SA)
    {
        auto context = std::make_shared<CounterContext<sai_macsec_sa_stat_t>>(context_name, instance, SAI_OBJECT_TYPE_MACSEC_SA, m_vendorSai.get(), m_pollingState);
        context->always_check_supported_counters = true;
        context->use_sai_stats_capa_query = false;
        context->dont_clear_support_counter = true;
        return context;
    }
    else if (context_name == COUNTER_TYPE_FLOW)
    {
        auto context = std::make_shared<CounterContext<sai_counter_stat_t>>(context_name, instance, SAI_OBJECT_TYPE_COUNTER, m_vendorSai.get(), m_pollingState);
        context->use_sai_stats_capa_query = false;
        context->use_sai_stats_ext = true;

        return context;
    }
    else if (context_name == COUNTER_TYPE_TUNNEL)
    {
        auto context = std::make_shared<CounterContext<sai_tunnel_stat_t>>(context_name, instance, SAI_OBJECT_TYPE_TUNNEL, m_vendorSai.get(), m_pollingState);
        context->use_sai_stats_capa_query = false;
        return context;
    }
    else if (context_name == COUNTER_TYPE_BUFFER_POOL)
    {
        auto context = std::make_shared<CounterContext<sai_buffer_pool_stat_t>>(context_name, instance, SAI_OBJECT_TYPE_BUFFER_POOL, m_vendorSai.get(), m_pollingState);
        context->always_check_supported_counters = true;
        return context;
    }
    else if (context_name == COUNTER_TYPE_ENI)
    {
        auto context = std::make_shared<CounterContext<sai_eni_stat_t>>(context_name, instance, (sai_object_type_t)SAI_OBJECT_TYPE_ENI, m_vendorSai.get(), m_pollingState);
        context->always_check_supported_counters = true;
        return context;
    }
    else if (context_name == COUNTER_TYPE_HA_SET)
    {
        auto context = std::make_shared<CounterContext<sai_ha_set_stat_t>>(context_name, instance, (sai_object_type_t)SAI_OBJECT_TYPE_HA_SET, m_vendorSai.get(), m_pollingState);
        context->always_check_supported_counters = true;
        return context;
    }
    else if (context_name == COUNTER_TYPE_METER_BUCKET)
    {
        return std::make_shared<DashMeterCounterContext>(context_name, instance, m_vendorSai.get(), m_pollingState, m_dbCounters, m_isTcpConn);
    }
    else if (context_name == ATTR_TYPE_PORT_PHY_ATTR)
    {
        return std::make_shared<PortPhyAttrContext>(context_name, instance, SAI_OBJECT_TYPE_PORT, m_vendorSai.get(), m_pollingState, m_dbCounters, m_isTcpConn);
    }
    else if (context_name == ATTR_TYPE_PORT_PHY_SERDES_ATTR)
    {
        return std::make_shared<PortPhySerdesAttrContext>(context_name, instance, SAI_OBJECT_TYPE_PORT_SERDES, m_vendorSai.get(), m_pollingState, m_dbCounters, m_isTcpConn, m_translator);
    }
    else if (context_name == ATTR_TYPE_QUEUE)
    {
        return std::make_shared<AttrContext<sai_queue_attr_t>>(context_name, instance, SAI_OBJECT_TYPE_QUEUE, m_vendorSai.get(), m_pollingState);
    }
    else if (context_name == ATTR_TYPE_PG)
    {
        return std::make_shared<AttrContext<sai_ingress_priority_group_attr_t>>(context_name, instance, SAI_OBJECT_TYPE_INGRESS_PRIORITY_GROUP, m_vendorSai.get(), m_pollingState);
    }
    else if (context_name == ATTR_TYPE_MACSEC_SA)
    {
        return std::make_shared<AttrContext<sai_macsec_sa_attr_t>>(context_name, instance, SAI_OBJECT_TYPE_MACSEC_SA, m_vendorSai.get(), m_pollingState);
    }
    else if (context_name == ATTR_TYPE_ACL_COUNTER)
    {
        return std::make_shared<AttrContext<sai_acl_counter_attr_t>>(context_name, instance, SAI_OBJECT_TYPE_ACL_COUNTER, m_vendorSai.get(), m_pollingState);
    }
    else if (context_name == COUNTER_TYPE_POLICER)
    {
        return std::make_shared<CounterContext<sai_policer_stat_t>>(context_name, instance, SAI_OBJECT_TYPE_POLICER, m_vendorSai.get(), m_pollingState);
    }
    else if (context_name == COUNTER_TYPE_SRV6)
    {
        return std::make_shared<CounterContext<sai_counter_stat_t>>(context_name, instance, SAI_OBJECT_TYPE_COUNTER, m_vendorSai.get(), m_pollingState);
    }
    else if (context_name == COUNTER_TYPE_SWITCH)
    {
        auto context = std::make_shared<CounterContext<sai_switch_stat_t>>(context_name, instance, SAI_OBJECT_TYPE_SWITCH, m_vendorSai.get(), m_pollingState);
        context->always_check_supported_counters = true;
        context->use_sai_stats_capa_query = true;
        // BROADCOM_LEGACY_SAI_COMPAT: sai_get_stats_ext crashes on some legacy ASICs for switch objects;
        // platform can set SAI_STATS_EXT_SWITCH_SUPPORTED=0 in sai.profile to disable.
        context->use_sai_stats_ext = m_vendorSai->isSwitchStatsExtSupported();
        return context;
    }
    else if (context_name == COUNTER_TYPE_ICMP_ECHO_SESSION)
    {
        // Native FlexCounter polling path for ICMP echo session stats: syncd polls
        // the SAI_OBJECT_TYPE_ICMP_ECHO_SESSION object directly via get_stats(_ext).
        // orchagent (sonic-swss #4613) selects this path by writing
        // ICMP_ECHO_SESSION_COUNTER_ID_LIST when the platform does not support the
        // preferred "selective counter" model (dedicated SAI counter objects attached
        // to the session); when it does, those counter objects are polled instead and
        // this context is never created.
        auto context = std::make_shared<CounterContext<sai_icmp_echo_session_stat_t>>(
                context_name, instance, SAI_OBJECT_TYPE_ICMP_ECHO_SESSION, m_vendorSai.get(), m_statsMode);
        context->always_check_supported_counters = true;
        // Prefer sai_get_stats_ext, but allow platforms whose SAI does not implement it
        // for ICMP echo sessions to fall back to sai_get_stats via sai.profile
        // (SAI_STATS_EXT_ICMP_ECHO_SUPPORTED=0), mirroring the switch context.
        context->use_sai_stats_ext = m_vendorSai->isIcmpEchoStatsExtSupported();
        return context;
    }
    else if (context_name == ATTR_TYPE_OTN_ATTENUATOR_ATTR)
    {
        return std::make_shared<AttrContext<sai_otn_attenuator_attr_t>>(context_name, instance, (sai_object_type_t)SAI_OBJECT_TYPE_OTN_ATTENUATOR, m_vendorSai.get(), m_pollingState);
    }
    else if (context_name == ATTR_TYPE_OTN_OA_ATTR)
    {
        return std::make_shared<AttrContext<sai_otn_oa_attr_t>>(context_name, instance, (sai_object_type_t)SAI_OBJECT_TYPE_OTN_OA, m_vendorSai.get(), m_pollingState);
    }

    SWSS_LOG_THROW("Invalid counter type %s", context_name.c_str());
    // GCC 8.3 requires a return value here
    return nullptr;
}

bool FlexCounter::hasRegistration(
        _In_ sai_object_id_t vid) const
{
    SWSS_LOG_ENTER();

    for (const auto& context : m_counterContext)
    {
        const auto registration = m_pollingState->registrations.find({context.first, vid});

        if (registration != m_pollingState->registrations.end())
        {
            return true;
        }
    }

    return false;
}

void FlexCounter::recordRegistration(
        _In_ const std::string& name,
        _In_ sai_object_id_t vid)
{
    SWSS_LOG_ENTER();

    const auto key = std::make_pair(name, vid);
    const auto existing = m_pollingState->registrations.find(key);

    // Existing-VID refreshes wait for the old pass and plugins. Epochs track
    // logical membership; each polling plan keeps its actual SDK keys.
    // Explicit removal erases the record, so re-enrollment gets a new epoch.
    if (existing == m_pollingState->registrations.end())
    {
        m_pollingState->registrations.emplace(key,
                BaseCounterContext::ObjectRegistration{++m_nextObjectEpoch});
    }
}

void FlexCounter::enrollCounterObjects(
        _In_ const std::string& name,
        _In_ const std::vector<sai_object_id_t>& vids,
        _In_ const std::vector<sai_object_id_t>& rids,
        _In_ const std::vector<std::string>& idStrings,
        _In_ const std::string& statsMode,
        _In_ bool bulk,
        _In_ bool perPortDiscovery)
{
    SWSS_LOG_ENTER();

    if (vids.empty())
    {
        return;
    }

    auto context = getCounterContext(name);

    auto reconcile = [&]
    {
        const auto actual = context->getRegisteredObjectVids(vids);

        for (const auto vid : vids)
        {
            if (actual.count(vid))
            {
                recordRegistration(name, vid);
            }
            else
            {
                m_pollingState->registrations.erase({name, vid});
            }
        }
    };

    try
    {
        if (bulk)
        {
            if (perPortDiscovery)
            {
                context->bulkAddObjectWithCounterGroups(vids, rids, idStrings, statsMode);
            }
            else
            {
                context->bulkAddObject(vids, rids, idStrings, statsMode);
            }
        }
        else if (perPortDiscovery)
        {
            context->addObjectWithCounterGroups(vids.front(), rids.front(), idStrings, statsMode);
        }
        else
        {
            context->addObject(vids.front(), rids.front(), idStrings, statsMode);
        }
    }
    catch (...)
    {
        // Enrollment APIs can retain, remove or partially accept objects before
        // throwing. Neither optimistic registration nor blanket rollback is safe.
        reconcile();
        notifyPoll();

        throw;
    }

    reconcile();
}

std::shared_ptr<BaseCounterContext> FlexCounter::getCounterContext(
        _In_ const std::string &name)
{
    SWSS_LOG_ENTER();

    auto iter = m_counterContext.find(name);
    if (iter != m_counterContext.end())
    {
        return iter->second;
    }

    auto counterContext = createCounterContext(name, m_instanceId);

    if (m_noDoubleCheckBulkCapability)
    {
        counterContext->setNoDoubleCheckBulkCapability(true);
        SWSS_LOG_NOTICE("Do not double check bulk capability counter context %s %s", m_instanceId.c_str(), name.c_str());
    }

    auto ret = m_counterContext.emplace(name, counterContext);
    return ret.first->second;
}

void FlexCounter::removeCounterContext(
        _In_ const std::string &name)
{
    SWSS_LOG_ENTER();

    auto iter = m_counterContext.find(name);
    if (iter != m_counterContext.end())
    {
        m_counterContext.erase(iter);
    }
    else
    {
        SWSS_LOG_ERROR("Try to remove non-exist counter context %s", name.c_str());
    }
}

bool FlexCounter::hasCounterContext(
    _In_ const std::string &name) const
{
    SWSS_LOG_ENTER();
    return m_counterContext.find(name) != m_counterContext.end();
}

void FlexCounter::collectCounters(
        _In_ swss::Table &countersTable,
        _Inout_ std::unique_lock<std::mutex>& lock)
{
    SWSS_LOG_ENTER();

    m_pollingState->yielded = false;

    for (const auto& context : m_counterContext)
    {
        context.second->clearSamples(m_pollingState->statsMode);
    }

    const BaseCounterContext::PollCheckpoint checkpoint = [&](swss::Table& table)
    {
        if (m_syncState.pendingUpdates != 0)
        {
            // Flush on the polling thread before releasing object protection:
            // buffered writes must not recreate entries after a removal.
            countersTable.flush();

            if (&table != &countersTable)
            {
                table.flush();
            }

            // Deliberately prioritize updates. A continuous update stream can
            // delay polling; this is not a fairness or hard latency guarantee.
            m_syncState.condition.wait(lock, [&]
            {
                return m_syncState.pendingUpdates == 0 || !m_runFlexCounterThread;
            });

            // Check after the drain: an updater can join while a query yields
            // the mutex, and only update guards change plugin eligibility.
            m_pollingState->yielded = m_syncState.pollHadUpdate;
        }

        return m_runFlexCounterThread.load();
    };

    for (const auto& name : snapshotKeys(m_counterContext))
    {
        if (!checkpoint(countersTable))
        {
            break;
        }

        const auto iter = m_counterContext.find(name);

        if (iter != m_counterContext.end())
        {
            const auto context = iter->second;
            context->collectData(countersTable, checkpoint);
        }
    }

    countersTable.flush();
}

void FlexCounter::runPlugins(
        _In_ swss::DBConnector& counters_db,
        _In_ uint32_t pollInterval,
        _In_ uint32_t secondaryPollFactor,
        _In_ int64_t cycleStartUs,
        _In_ int64_t collectUs)
{
    SWSS_LOG_ENTER();

    // Fixed positions so a plugin can index them:
    //   ARGV[4] secondary poll factor, 0 when unset
    //   ARGV[5] monotonic start of this cycle, us
    //   ARGV[6] time spent collecting this cycle, us
    const std::vector<std::string> argv =
    {
        std::to_string(counters_db.getDbId()),
        COUNTERS_TABLE,
        std::to_string(pollInterval),
        std::to_string(secondaryPollFactor),
        std::to_string(cycleStartUs),
        std::to_string(collectUs)
    };

    for (const auto &it : m_counterContext)
    {
        it.second->runPlugin(counters_db, argv);
    }
}

void FlexCounter::flexCounterThreadRunFunction()
{
    SWSS_LOG_ENTER();

    // The COUNTERS_DB handles are held in rebuildable storage rather than as plain
    // stack objects. Redis closes the connection after replying to a malformed
    // request (CLIENT_CLOSE_AFTER_REPLY), so once a protocol error is observed the
    // existing handles are unusable and have to be reconstructed, not merely reused.
    std::unique_ptr<swss::DBConnector> db;
    std::unique_ptr<swss::RedisPipeline> pipeline;
    std::unique_ptr<swss::Table> countersTable;

    auto connectCountersDb = [&]()
    {
        // Destroy in dependency order: Table refers to RedisPipeline, which refers
        // to DBConnector.
        countersTable.reset();
        pipeline.reset();
        db.reset();

        db.reset(new swss::DBConnector(m_dbCounters, 0, m_isTcpConn));
        pipeline.reset(new swss::RedisPipeline(db.get()));
        countersTable.reset(new swss::Table(pipeline.get(), COUNTERS_TABLE, true));
    };

    uint64_t consecutivePollFailures = 0;
    uint64_t consecutiveConnectFailures = 0;

    while (m_runFlexCounterThread)
    {
        if (!countersTable)
        {
            // Connect outside the counter mutex so that a slow or refused connect
            // never blocks addCounter()/removeCounter() on the calling thread.
            // That guarantee is deliberately narrow: it covers this connect and the
            // handle release further down, but not the poll itself, which still runs
            // with the counter mutex held. See the comment on the poll below.
            bool connectFailed = false;
            std::string failureReason;

            try
            {
                connectCountersDb();

                consecutiveConnectFailures = 0;

                SWSS_LOG_NOTICE("FC %s: COUNTERS_DB connection established",
                        m_instanceId.c_str());
            }
            catch (const std::exception& e)
            {
                connectFailed = true;

                failureReason = e.what();
            }
            catch (...)
            {
                // Not every exception reaching this thread is guaranteed to derive
                // from std::exception: a vendor SAI implementation may throw a type
                // of its own. Letting one escape would call std::terminate(), which
                // is precisely the abort this guard exists to prevent.
                connectFailed = true;

                failureReason = "unknown exception";
            }

            if (connectFailed)
            {
                // Rate limit exactly as the poll path does: a sustained
                // COUNTERS_DB outage would otherwise log once per backoff
                // interval, for every counter group, for as long as it lasts.
                if ((consecutiveConnectFailures++ % FLEX_COUNTER_POLL_FAILURE_LOG_INTERVAL) == 0)
                {
                    SWSS_LOG_ERROR("FC %s: failed to connect to COUNTERS_DB (%" PRIu64 " consecutive): %s",
                            m_instanceId.c_str(), consecutiveConnectFailures, failureReason.c_str());
                }

                // m_pollInterval is written with m_syncState.mutex held: setPollInterval() does
                // not take the lock itself, but its only caller, addCounterPlugin(),
                // does. Reading it here without the lock would therefore be a data
                // race. Take a snapshot rather than holding m_syncState.mutex across the wait
                // below: this path is deliberately outside the counter mutex so that
                // a slow or refused connect cannot block addCounter()/removeCounter().
                uint32_t pollInterval;
                uint64_t sleepGeneration;

                {
                    MUTEX;

                    pollInterval = m_pollInterval;
                    sleepGeneration = m_sleepGeneration;
                }

                // A constant wait with no jitter. Every counter group loses
                // COUNTERS_DB on the same cycle and so retries in lockstep, once per
                // interval each, for as long as the outage lasts. Replacing this with
                // a jittered, growing backoff is tracked in
                // https://github.com/sonic-net/sonic-sairedis/issues/2065.
                uint32_t backoff = (pollInterval > 0) ? pollInterval : FLEX_COUNTER_RECONNECT_BACKOFF_MS;

                std::unique_lock<std::mutex> lk(m_mtxSleep);

                m_cvSleep.wait_for(lk, std::chrono::milliseconds(backoff), [&]
                {
                    return !m_runFlexCounterThread || m_sleepGeneration != sleepGeneration;
                });

                continue;
            }
        }

        MUTEX;

        // Do not reacquire the polling lock ahead of registered control-plane
        // operations, including the manager's post-removal isDiscarded() query.
        // Same-object refreshes withdrawn at checkpoints must run before another
        // sweep, but they do not stop the previous sweep from completing.
        m_syncState.condition.wait(_lock, [&]
        {
            return (m_syncState.pendingUpdates == 0 && m_syncState.deferredUpdates == 0) || !m_runFlexCounterThread;
        });

        if (m_enable && !allIdsEmpty() && (m_pollInterval > 0))
        {
            auto start = std::chrono::steady_clock::now();
            // Membership updates take effect at checkpoints. Group polling
            // configuration stays consistent for this logical sweep and its
            // aggregation scripts; a changed mode/interval applies next cycle.
            const auto pollInterval = m_pollInterval;
            const auto secondaryPollFactor = m_secondaryPollFactor;
            const auto sleepGeneration = m_sleepGeneration.load();

            bool pollFailed = false;
            std::string failureReason;

            // A counter poll must never take down syncd. Any failure here is
            // transient by nature (Redis I/O, protocol desync, malformed reply), so
            // log it, drop the connection and retry on the next cycle.
            //
            // Object/chunk checkpoints let membership updates run between reads.
            // A vendor call, Redis flush/reply, snapshot construction or plugin
            // invocation remains serialized under the group mutex; those operations
            // cannot be interrupted by this change. Redis retry also does not bound
            // a peer that accepts the connection but stops answering.
            try
            {
                PollCycleGuard pollCycle(m_syncState);
                // start of this cycle; successive values differ by the true period
                auto cycleStartUs = std::chrono::duration_cast<std::chrono::microseconds>(
                        start.time_since_epoch()).count();

                collectCounters(*countersTable, _lock);

                // time spent collecting; the term that scales with object count
                auto collectUs = std::chrono::duration_cast<std::chrono::microseconds>(
                        std::chrono::steady_clock::now() - start).count();

                if (m_runFlexCounterThread)
                {
                    runPlugins(*db, pollInterval, secondaryPollFactor, cycleStartUs, collectUs);
                }
            }
            catch (const std::exception& e)
            {
                pollFailed = true;

                failureReason = e.what();
            }
            catch (...)
            {
                // See the connect path above: an exception that does not derive from
                // std::exception must not be allowed to reach the thread boundary.
                pollFailed = true;

                failureReason = "unknown exception";
            }

            if (pollFailed)
            {
                // Rate limit: a persistent failure would otherwise log every poll interval.
                if ((consecutivePollFailures++ % FLEX_COUNTER_POLL_FAILURE_LOG_INTERVAL) == 0)
                {
                    SWSS_LOG_ERROR("FC %s: poll cycle failed (%" PRIu64 " consecutive), reconnecting COUNTERS_DB: %s",
                            m_instanceId.c_str(), consecutivePollFailures, failureReason.c_str());
                }
            }
            else if (consecutivePollFailures != 0)
            {
                SWSS_LOG_NOTICE("FC %s: poll cycle recovered after %" PRIu64 " failure(s)",
                        m_instanceId.c_str(), consecutivePollFailures);

                consecutivePollFailures = 0;
            }

            auto finish = std::chrono::steady_clock::now();

            uint32_t delay = static_cast<uint32_t>(
                    std::chrono::duration_cast<std::chrono::milliseconds>(finish - start).count());

            // Group configuration may have changed while the sweep yielded.
            uint32_t correction = m_pollInterval == 0 ? 0 :
                m_pollInterval - delay % m_pollInterval;
            MUTEX_UNLOCK; // explicit unlock

            if (pollFailed)
            {
                // Release the handles outside the counter mutex; the next iteration
                // reconnects. The sleep below doubles as the retry backoff, so it is
                // the second site that issue 2065 above applies to.
                countersTable.reset();
                pipeline.reset();
                db.reset();
            }

            SWSS_LOG_DEBUG("End of flex counter thread FC %s, took %d ms", m_instanceId.c_str(), delay);

            std::unique_lock<std::mutex> lk(m_mtxSleep);

            m_cvSleep.wait_for(lk, std::chrono::milliseconds(correction), [&]
            {
                return !m_runFlexCounterThread || m_sleepGeneration != sleepGeneration;
            });

            continue;
        }

        MUTEX_UNLOCK; // explicit unlock

        // nothing to collect, wait until notified
        waitPoll();
    }
}

void FlexCounter::startFlexCounterThread()
{
    SWSS_LOG_ENTER();

    m_runFlexCounterThread = true;

    m_flexCounterThread = std::make_shared<std::thread>(&FlexCounter::flexCounterThreadRunFunction, this);

    SWSS_LOG_INFO("Flex Counter thread started");
}

void FlexCounter::endFlexCounterThread(void)
{
    SWSS_LOG_ENTER();

    UPDATE_LOCK;

    if (!m_runFlexCounterThread)
    {
        return;
    }

    m_runFlexCounterThread = false;

    notifyPoll();

    notifySleep();

    if (m_flexCounterThread != nullptr)
    {
        auto fcThread = std::move(m_flexCounterThread);

        MUTEX_UNLOCK; // NOTE: explicit unlock before join to not cause deadlock

        SWSS_LOG_INFO("Wait for Flex Counter thread to end");

        fcThread->join();
    }

    SWSS_LOG_INFO("Flex Counter thread ended");
}

void FlexCounter::removeCounter(
        _In_ sai_object_id_t vid)
{
    SWSS_LOG_ENTER();

    UPDATE_LOCK;

    try
    {
        removeCounterObjects(vid);
    }
    catch (...)
    {
        // Cleanup can throw after removing only some contexts. An old polling
        // plan must no longer admit those registrations, while untouched ones
        // retain their epochs and continue polling.
        for (const auto& context : m_counterContext)
        {
            if (context.second->getRegisteredObjectVids({vid}).empty())
            {
                m_pollingState->registrations.erase({context.first, vid});
            }
        }

        throw;
    }

    for (const auto& context : m_counterContext)
    {
        m_pollingState->registrations.erase({context.first, vid});
    }
}

void FlexCounter::removeCounterObjects(
        _In_ sai_object_id_t vid)
{
    SWSS_LOG_ENTER();

    auto objectType = VidManager::objectTypeQuery(vid);

    if (objectType == SAI_OBJECT_TYPE_PORT)
    {
        if (hasCounterContext(COUNTER_TYPE_PORT))
        {
            getCounterContext(COUNTER_TYPE_PORT)->removeObject(vid);
        }
        if (hasCounterContext(COUNTER_TYPE_PORT_DEBUG))
        {
            getCounterContext(COUNTER_TYPE_PORT_DEBUG)->removeObject(vid);
        }
        if (hasCounterContext(COUNTER_TYPE_WRED_ECN_PORT))
        {
            getCounterContext(COUNTER_TYPE_WRED_ECN_PORT)->removeObject(vid);
        }
        if (hasCounterContext(ATTR_TYPE_PORT_PHY_ATTR))
        {
            getCounterContext(ATTR_TYPE_PORT_PHY_ATTR)->removeObject(vid);
        }
    }
    else if (objectType == SAI_OBJECT_TYPE_QUEUE)
    {
        if (hasCounterContext(COUNTER_TYPE_QUEUE))
        {
            getCounterContext(COUNTER_TYPE_QUEUE)->removeObject(vid);
        }
        if (hasCounterContext(COUNTER_TYPE_WRED_ECN_QUEUE))
        {
            getCounterContext(COUNTER_TYPE_WRED_ECN_QUEUE)->removeObject(vid);
        }
        if (hasCounterContext(ATTR_TYPE_QUEUE))
        {
            getCounterContext(ATTR_TYPE_QUEUE)->removeObject(vid);
        }
    }
    else if (objectType == SAI_OBJECT_TYPE_INGRESS_PRIORITY_GROUP)
    {
        if (hasCounterContext(COUNTER_TYPE_PG))
        {
            getCounterContext(COUNTER_TYPE_PG)->removeObject(vid);
        }
        if (hasCounterContext(ATTR_TYPE_PG))
        {
            getCounterContext(ATTR_TYPE_PG)->removeObject(vid);
        }
    }
    else if (objectType == SAI_OBJECT_TYPE_ROUTER_INTERFACE)
    {
        if (hasCounterContext(COUNTER_TYPE_RIF))
        {
            removeDataFromCountersDB(vid, ":RIF");
            getCounterContext(COUNTER_TYPE_RIF)->removeObject(vid);
        }
    }
    else if (objectType == SAI_OBJECT_TYPE_BUFFER_POOL)
    {
        if (hasCounterContext(COUNTER_TYPE_BUFFER_POOL))
        {
            getCounterContext(COUNTER_TYPE_BUFFER_POOL)->removeObject(vid);
        }
    }
    else if (objectType == SAI_OBJECT_TYPE_SWITCH)
    {
        if (hasCounterContext(COUNTER_TYPE_SWITCH_DEBUG))
        {
            getCounterContext(COUNTER_TYPE_SWITCH_DEBUG)->removeObject(vid);
        }
        if (hasCounterContext(COUNTER_TYPE_SWITCH))
        {
            getCounterContext(COUNTER_TYPE_SWITCH)->removeObject(vid);
        }
    }
    else if (objectType == SAI_OBJECT_TYPE_MACSEC_FLOW)
    {
        if (hasCounterContext(COUNTER_TYPE_MACSEC_FLOW))
        {
            getCounterContext(COUNTER_TYPE_MACSEC_FLOW)->removeObject(vid);
        }
    }
    else if (objectType == SAI_OBJECT_TYPE_MACSEC_SA)
    {
        if (hasCounterContext(COUNTER_TYPE_MACSEC_SA))
        {
            getCounterContext(COUNTER_TYPE_MACSEC_SA)->removeObject(vid);
        }

        if (hasCounterContext(ATTR_TYPE_MACSEC_SA))
        {
            getCounterContext(ATTR_TYPE_MACSEC_SA)->removeObject(vid);
        }
    }
    else if (objectType == SAI_OBJECT_TYPE_ACL_COUNTER)
    {
        if (hasCounterContext(ATTR_TYPE_ACL_COUNTER))
        {
            removeDataFromCountersDB(vid, "");
            getCounterContext(ATTR_TYPE_ACL_COUNTER)->removeObject(vid);
        }
    }
    else if (objectType == SAI_OBJECT_TYPE_TUNNEL)
    {
        if (hasCounterContext(COUNTER_TYPE_TUNNEL))
        {
            getCounterContext(COUNTER_TYPE_TUNNEL)->removeObject(vid);
        }
    }
    else if (objectType == (sai_object_type_t)SAI_OBJECT_TYPE_ENI)
    {
        if (hasCounterContext(COUNTER_TYPE_ENI))
        {
            removeDataFromCountersDB(vid, "");
            getCounterContext(COUNTER_TYPE_ENI)->removeObject(vid);
        }
        if (hasCounterContext(COUNTER_TYPE_METER_BUCKET))
        {
            getCounterContext(COUNTER_TYPE_METER_BUCKET)->removeObject(vid);
        }
    }
    else if (objectType == (sai_object_type_t)SAI_OBJECT_TYPE_HA_SET)
    {
        if (hasCounterContext(COUNTER_TYPE_HA_SET))
        {
            getCounterContext(COUNTER_TYPE_HA_SET)->removeObject(vid);
        }
    }
    else if (objectType == SAI_OBJECT_TYPE_COUNTER)
    {
        if (hasCounterContext(COUNTER_TYPE_FLOW))
        {
            getCounterContext(COUNTER_TYPE_FLOW)->removeObject(vid);
            removeDataFromCountersDB(vid, ":TRAP");
        }

        if (hasCounterContext(COUNTER_TYPE_SRV6))
        {
            getCounterContext(COUNTER_TYPE_SRV6)->removeObject(vid);
        }
    }
    else if (objectType == SAI_OBJECT_TYPE_POLICER)
    {
        if (hasCounterContext(COUNTER_TYPE_POLICER))
        {
            getCounterContext(COUNTER_TYPE_POLICER)->removeObject(vid);
        }
    }
    else if (objectType == SAI_OBJECT_TYPE_PORT_SERDES)
    {
        if (hasCounterContext(ATTR_TYPE_PORT_PHY_SERDES_ATTR))
        {
            getCounterContext(ATTR_TYPE_PORT_PHY_SERDES_ATTR)->removeObject(vid);
        }
    }
    else if (objectType == SAI_OBJECT_TYPE_ICMP_ECHO_SESSION)
    {
        if (hasCounterContext(COUNTER_TYPE_ICMP_ECHO_SESSION))
        {
            getCounterContext(COUNTER_TYPE_ICMP_ECHO_SESSION)->removeObject(vid);
        }
    }
    else if (objectType == (sai_object_type_t)SAI_OBJECT_TYPE_OTN_ATTENUATOR)
    {
        if (hasCounterContext(ATTR_TYPE_OTN_ATTENUATOR_ATTR))
        {
            getCounterContext(ATTR_TYPE_OTN_ATTENUATOR_ATTR)->removeObject(vid);
        }
    }
    else if (objectType == (sai_object_type_t)SAI_OBJECT_TYPE_OTN_OA)
    {
        if (hasCounterContext(ATTR_TYPE_OTN_OA_ATTR))
        {
            getCounterContext(ATTR_TYPE_OTN_OA_ATTR)->removeObject(vid);
        }
    }
    else
    {
        SWSS_LOG_ERROR("Object type for removal not supported, %s",
                sai_serialize_object_type(objectType).c_str());
    }
}

void FlexCounter::addCounter(
        _In_ sai_object_id_t vid,
        _In_ sai_object_id_t rid,
        _In_ const std::vector<swss::FieldValueTuple>& values)
{
    SWSS_LOG_ENTER();

    UPDATE_LOCK;

    if (hasRegistration(vid))
    {
        _lock.waitForPollEnd(m_runFlexCounterThread);
    }

    sai_object_type_t objectType = VidManager::objectTypeQuery(vid); // VID and RID will have the same object type

    std::vector<std::string> counterIds;

    std::string statsMode;
    auto vso = std::dynamic_pointer_cast<VendorSaiOptions>(
            m_vendorSai->getOptions(VendorSaiOptions::OPTIONS_KEY));
    const bool enablePerPortCounterDiscovery =
            vso && vso->m_enablePerPortCounterDiscovery;

    for (const auto& valuePair: values)
    {
        const auto field = fvField(valuePair);
        const auto value = fvValue(valuePair);

        auto idStrings = swss::tokenize(value, ',');

        const auto &counterGroupRef = m_objectTypeField2CounterType.find({objectType, field});
        if (counterGroupRef != m_objectTypeField2CounterType.end())
        {
            enrollCounterObjects(counterGroupRef->second, {vid}, {rid}, idStrings,
                    "", false, enablePerPortCounterDiscovery);
        }
        else if (objectType == SAI_OBJECT_TYPE_BUFFER_POOL && field == BUFFER_POOL_COUNTER_ID_LIST)
        {
            counterIds = idStrings;
        }
        else if (objectType == SAI_OBJECT_TYPE_BUFFER_POOL && field == STATS_MODE_FIELD)
        {
            statsMode = value;
        }
        else
        {
            SWSS_LOG_ERROR("Object type and field combination is not supported, object type %s, field %s",
                    sai_serialize_object_type(objectType).c_str(),
                    field.c_str());
        }
    }

    // outside loop since required 2 fields BUFFER_POOL_COUNTER_ID_LIST and STATS_MODE_FIELD

    if (objectType == SAI_OBJECT_TYPE_BUFFER_POOL && counterIds.size())
    {
        enrollCounterObjects(COUNTER_TYPE_BUFFER_POOL, {vid}, {rid}, counterIds,
                statsMode, false, false);
    }

    // notify thread to start polling
    notifyPoll();
}

void FlexCounter::bulkAddCounter(
        _In_ sai_object_type_t objectType,
        _In_ const std::vector<sai_object_id_t>& vids,
        _In_ const std::vector<sai_object_id_t>& rids,
        _In_ const std::vector<swss::FieldValueTuple>& values)
{
    SWSS_LOG_ENTER();

    UPDATE_LOCK;

    if (vids.size() != rids.size())
    {
        SWSS_LOG_ERROR("Bulk counter VID/RID lists have different lengths");
        return;
    }

    for (size_t i = 0; i < vids.size(); ++i)
    {
        if (hasRegistration(vids[i]))
        {
            _lock.waitForPollEnd(m_runFlexCounterThread);
            break;
        }
    }

    std::vector<std::string> counterIds;

    std::string statsMode;
    auto vso = std::dynamic_pointer_cast<VendorSaiOptions>(
            m_vendorSai->getOptions(VendorSaiOptions::OPTIONS_KEY));
    const bool enablePerPortCounterDiscovery =
            vso && vso->m_enablePerPortCounterDiscovery;

    for (const auto& valuePair: values)
    {
        const auto field = fvField(valuePair);
        const auto value = fvValue(valuePair);

        auto idStrings = swss::tokenize(value, ',');

        const auto &counterGroupRef = m_objectTypeField2CounterType.find({objectType, field});
        if (counterGroupRef != m_objectTypeField2CounterType.end())
        {
            enrollCounterObjects(counterGroupRef->second, vids, rids, idStrings,
                    "", true, enablePerPortCounterDiscovery);
        }
        else if (objectType == SAI_OBJECT_TYPE_BUFFER_POOL && field == BUFFER_POOL_COUNTER_ID_LIST)
        {
            counterIds = idStrings;
        }
        else if (objectType == SAI_OBJECT_TYPE_BUFFER_POOL && field == STATS_MODE_FIELD)
        {
            statsMode = value;
        }
        else
        {
            SWSS_LOG_ERROR("Object type and field combination is not supported, object type %s, field %s",
                    sai_serialize_object_type(objectType).c_str(),
                    field.c_str());
        }
    }

    // outside loop since required 2 fields BUFFER_POOL_COUNTER_ID_LIST and STATS_MODE_FIELD

    if (objectType == SAI_OBJECT_TYPE_BUFFER_POOL && counterIds.size())
    {
        enrollCounterObjects(COUNTER_TYPE_BUFFER_POOL, vids, rids, counterIds,
                statsMode, true, enablePerPortCounterDiscovery);
    }

    // notify thread to start polling
    notifyPoll();
}

void FlexCounter::waitPoll()
{
    SWSS_LOG_ENTER();
    std::unique_lock<std::mutex> lk(m_mtxSleep);
    m_pollCond.wait(lk, [&](){return m_readyToPoll;});
    m_readyToPoll = false;
}

void FlexCounter::notifyPoll()
{
    SWSS_LOG_ENTER();
    std::unique_lock<std::mutex> lk(m_mtxSleep);
    m_readyToPoll = true;
    m_pollCond.notify_all();
}

void FlexCounter::notifySleep()
{
    SWSS_LOG_ENTER();

    std::lock_guard<std::mutex> lock(m_mtxSleep);
    ++m_sleepGeneration;
    m_cvSleep.notify_all();
}
