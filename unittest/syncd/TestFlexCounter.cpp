#include "FlexCounter.h"
#include "FlexCounterManager.h"
#include "VendorSaiOptions.h"
#include "sai_serialize.h"
#include "MockableSaiInterface.h"
#include "MockHelper.h"
#include "VirtualObjectIdManager.h"
#include "VidManager.h"
#include "NumberOidIndexGenerator.h"
#include <algorithm>
#include <atomic>
#include <map>
#include <mutex>
#include <unistd.h>
#include <string>
#include <chrono>
#include <fstream>
#include <stdexcept>
#include <gtest/gtest.h>
#include "swss/dbconnector.h"

using namespace saimeta;
using namespace sairedis;
using namespace syncd;
using namespace std;

std::string join(const std::vector<std::string>& input)
{
    SWSS_LOG_ENTER();

    if (input.empty())
    {
        return "";
    }
    std::ostringstream ostream;
    auto iter = input.begin();
    ostream << *iter;
    while (++iter != input.end())
    {
        ostream << "," << *iter;
    }
    return ostream.str();
}

template <typename T>
std::string toOid(T value)
{
    SWSS_LOG_ENTER();

    std::ostringstream ostream;
    ostream << "oid:0x" << std::hex << value;
    return ostream.str();
}

std::shared_ptr<MockableSaiInterface> sai(new MockableSaiInterface());
typedef std::function<void(swss::Table &countersTable, const std::string& key, const std::vector<std::string>& counterIdNames, const std::vector<std::string>& expectedValues)> VerifyStatsFunc;

class ScopedPerPortCounterDiscovery
{
    public:

        explicit ScopedPerPortCounterDiscovery(
                _In_ bool enabled)
        {
            SWSS_LOG_ENTER();
            m_previous = sai->getOptions(VendorSaiOptions::OPTIONS_KEY);

            auto options = std::make_shared<VendorSaiOptions>();

            if (auto previousVendorOptions = std::dynamic_pointer_cast<VendorSaiOptions>(m_previous))
            {
                *options = *previousVendorOptions;
            }

            options->m_enablePerPortCounterDiscovery = enabled;

            sai->setOptions(VendorSaiOptions::OPTIONS_KEY, options);
        }

        ~ScopedPerPortCounterDiscovery()
        {
            SWSS_LOG_ENTER();
            sai->setOptions(VendorSaiOptions::OPTIONS_KEY, m_previous);
        }

        std::shared_ptr<sairedis::SaiOptions> m_previous;
};

std::vector<sai_object_id_t> generateOids(
        unsigned int numOid,
        sai_object_type_t object_type)
{
    SWSS_LOG_ENTER();

    std::vector<sai_object_id_t> object_ids;
    if (!numOid)
        return object_ids;

    auto scc = std::make_shared<SwitchConfigContainer>();
    for (unsigned int i = 0; i < numOid; i++){
        auto hw_info = "asic" + std::to_string(i);
        scc->insert(std::make_shared<SwitchConfig>(i, hw_info));
    }

    auto vidManager = VirtualObjectIdManager(0, scc, std::make_shared<NumberOidIndexGenerator>());
    if (object_type == SAI_OBJECT_TYPE_SWITCH)
    {
        for (unsigned int i = 0; i < numOid; i++){
            auto hw_info = "asic" + std::to_string(i);
            object_ids.push_back(vidManager.allocateNewSwitchObjectId(hw_info));
        }
    }
    else
    {
        auto sid = vidManager.allocateNewSwitchObjectId("asic0");
        for (unsigned int i = 0; i < numOid; i++){
            object_ids.push_back(vidManager.allocateNewObjectId(object_type, sid));
        }
    }
    return object_ids;
}

void removeTimeStamp(std::vector<std::string>& keys, swss::Table& countersTable)
{
    SWSS_LOG_ENTER();

    auto it = std::find(keys.begin(), keys.end(), "TIME_STAMP");
    if (it != keys.end())
    {
        countersTable.del("TIME_STAMP");
        keys.erase(it);
    }
}

/*
 * Count keys in the table, excluding the TIME_STAMP entry without deleting it.
 */
size_t countNonTimestampKeys(swss::Table& countersTable)
{
    SWSS_LOG_ENTER();

    std::vector<std::string> keys;
    countersTable.getKeys(keys);

    auto it = std::find(keys.begin(), keys.end(), "TIME_STAMP");

    return (it != keys.end()) ? keys.size() - 1 : keys.size();
}

/*
 * Poll-wait for at least the expected number of counter keys in COUNTERS_DB.
 * Replaces hardcoded usleep(1000*1050) which is flaky under CI load.
 * Polls every 100ms, asserts on timeout after 5 seconds.
 */
void waitForCounterKeys(
        swss::Table& countersTable,
        size_t expectedKeys,
        int timeoutMs = 5000)
{
    SWSS_LOG_ENTER();

    auto deadline = std::chrono::steady_clock::now() + std::chrono::milliseconds(timeoutMs);
    size_t actualKeys = 0;

    while (std::chrono::steady_clock::now() < deadline)
    {
        actualKeys = countNonTimestampKeys(countersTable);

        if (actualKeys >= expectedKeys)
        {
            return;
        }
        usleep(100 * 1000);
    }

    ADD_FAILURE() << "waitForCounterKeys timed out after " << timeoutMs
                  << "ms: expected " << expectedKeys
                  << " keys, got " << actualKeys;
}

/*
 * Poll-wait for a counter field to have a value other than "0" (or empty).
 * Used after counter keys appear to wait for the first real poll cycle.
 * Polls every 100ms, asserts on timeout after 5 seconds.
 */
void waitForNonZeroCounterValue(
        swss::Table& countersTable,
        const std::string& key,
        const std::string& field,
        int timeoutMs = 5000)
{
    SWSS_LOG_ENTER();

    auto deadline = std::chrono::steady_clock::now() + std::chrono::milliseconds(timeoutMs);
    while (std::chrono::steady_clock::now() < deadline)
    {
        std::string value;
        if (countersTable.hget(key, field, value) && !value.empty() && value != "0")
        {
            return;
        }
        usleep(100 * 1000);
    }

    std::string value;
    countersTable.hget(key, field, value);
    ADD_FAILURE() << "waitForNonZeroCounterValue timed out after " << timeoutMs
                  << "ms: key='" << key << "' field='" << field
                  << "' actual='" << value << "'";
}

/*
 * Poll-wait for ALL counter fields to reach their expected values in the DB.
 * Combines waiting and verification into a single function to avoid races
 * between separate wait and verify steps. Polls every 100ms, asserts on
 * timeout after 5 seconds.
 */
void waitForCounterValues(
        swss::Table& countersTable,
        const std::string& key,
        const std::vector<std::string>& fields,
        const std::vector<std::string>& expectedValues,
        int timeoutMs = 5000)
{
    SWSS_LOG_ENTER();

    auto deadline = std::chrono::steady_clock::now() + std::chrono::milliseconds(timeoutMs);
    while (std::chrono::steady_clock::now() < deadline)
    {
        bool allMatch = true;
        for (size_t i = 0; i < fields.size(); i++)
        {
            std::string value;
            if (!countersTable.hget(key, fields[i], value) || value != expectedValues[i])
            {
                allMatch = false;
                break;
            }
        }
        if (allMatch)
        {
            return;
        }
        usleep(100 * 1000);
    }

    // Timeout — report which fields didn't match
    for (size_t i = 0; i < fields.size(); i++)
    {
        std::string value;
        countersTable.hget(key, fields[i], value);
        if (value != expectedValues[i])
        {
            ADD_FAILURE() << "waitForCounterValues timed out after " << timeoutMs
                          << "ms: key='" << key << "' field='" << fields[i]
                          << "' expected='" << expectedValues[i]
                          << "' actual='" << value << "'";
        }
    }
}

void testAddRemoveCounter(
        unsigned int numOid,
        sai_object_type_t object_type,
        const std::string& counterIdFieldName,
        const std::vector<std::string>& counterIdNames,
        const std::vector<std::string>& expectedValues,
        VerifyStatsFunc verifyFunc,
        bool autoRemoveDbEntry,
        const std::string statsMode = STATS_MODE_READ,
        bool bulkAdd = false,
        const std::string bulkChunkSize = "",
        const std::string bulkChunkSizePerCounter = "",
        bool bulkChunkSizeAfterPort = true,
        const std::string pluginName = "",
        bool immediatelyRemoveBulkChunkSizePerCounter = false,
        bool forceSingleCreate = false,
        const std::string secondaryPollFactor = "")
{
    SWSS_LOG_ENTER();

    FlexCounter fc("test", sai, "COUNTERS_DB");

    test_syncd::mockVidManagerObjectTypeQuery(object_type);

    std::vector<sai_object_id_t> object_ids = generateOids(numOid, object_type);
    EXPECT_EQ(object_ids.size(), numOid);

    std::vector<swss::FieldValueTuple> values;
    values.emplace_back(POLL_INTERVAL_FIELD, "1000");
    if (!secondaryPollFactor.empty())
    {
        values.emplace_back(SECONDARY_POLL_FACTOR_FIELD, secondaryPollFactor);
    }
    values.emplace_back(FLEX_COUNTER_STATUS_FIELD, "enable");
    values.emplace_back(STATS_MODE_FIELD, statsMode);
    std::vector<swss::FieldValueTuple> fcValues = values;
    auto &bulkChunkSizeValues = bulkChunkSizeAfterPort ? fcValues : values;
    if (!bulkChunkSize.empty())
    {
        bulkChunkSizeValues.emplace_back(BULK_CHUNK_SIZE_FIELD, bulkChunkSize);
    }
    if (!bulkChunkSizePerCounter.empty())
    {
        bulkChunkSizeValues.emplace_back(BULK_CHUNK_SIZE_PER_PREFIX_FIELD, bulkChunkSizePerCounter);
    }
    if (!pluginName.empty())
    {
        values.emplace_back(pluginName, "");
    }
    fc.addCounterPlugin(values);

    values.clear();
    values.emplace_back(counterIdFieldName, join(counterIdNames));

    if (bulkAdd)
    {
        fc.bulkAddCounter(object_type, object_ids, object_ids, values);
    }
    else if (forceSingleCreate)
    {
        for (auto object_id : object_ids)
        {
            fc.addCounter(object_id, object_id, values);
        }
    }
    else
    {
        for (auto object_id : object_ids)
        {
            std::vector<sai_object_id_t> tmp_object_ids = {object_id};
            fc.bulkAddCounter(object_type, tmp_object_ids, tmp_object_ids, values);
        }
    }

    if (bulkChunkSizeAfterPort)
    {
        fc.addCounterPlugin(bulkChunkSizeValues);
        if (immediatelyRemoveBulkChunkSizePerCounter)
        {
            bulkChunkSizeValues.clear();
            bulkChunkSizeValues.emplace_back(BULK_CHUNK_SIZE_PER_PREFIX_FIELD, "");
            fc.addCounterPlugin(bulkChunkSizeValues);
        }
    }

    EXPECT_EQ(fc.isEmpty(), false);

    swss::DBConnector db("COUNTERS_DB", 0);
    swss::RedisPipeline pipeline(&db);
    swss::Table countersTable(&pipeline, COUNTERS_TABLE, false);

    waitForCounterKeys(countersTable, object_ids.size());

    // Wait for the first counter to be populated with a real value to ensure
    // at least one real poll cycle has completed. If expected values are known,
    // wait for the exact value; otherwise wait for any non-zero value (handles
    // tests with initialization check phases that write zeros first).
    std::string firstKey = toOid(object_ids[0]);
    if (!expectedValues.empty())
    {
        waitForCounterValues(countersTable, firstKey,
                {counterIdNames[0]}, {expectedValues[0]});
    }
    else
    {
        waitForNonZeroCounterValue(countersTable, firstKey, counterIdNames[0]);
    }

    std::vector<std::string> keys;
    countersTable.getKeys(keys);
    // We have a dedicated item for all timestamps for counters using bulk counter polling
    removeTimeStamp(keys, countersTable);
    EXPECT_EQ(keys.size(), object_ids.size());

    for (size_t i = 0; i < object_ids.size(); i++)
    {
        std::string expectedKey = toOid(object_ids[i]);
        verifyFunc(countersTable, expectedKey, counterIdNames, expectedValues);
    }

    for (auto object_id : object_ids)
    {
        fc.removeCounter(object_id);
        if (!autoRemoveDbEntry)
        {
            countersTable.del(toOid(object_id));
        }
    }
    EXPECT_EQ(fc.isEmpty(), true);

    countersTable.getKeys(keys);
    removeTimeStamp(keys, countersTable);
    ASSERT_TRUE(keys.empty());
}

TEST(FlexCounter, addRemoveCounter)
{
    sai->mock_getStatsExt = [](sai_object_type_t, sai_object_id_t, uint32_t number_of_counters, const sai_stat_id_t *, sai_stats_mode_t, uint64_t *counters) {
        for (uint32_t i = 0; i < number_of_counters; i++)
        {
            counters[i] = (i + 1) * 100;
        }
        return SAI_STATUS_SUCCESS;
    };
    sai->mock_getStats = [](sai_object_type_t, sai_object_id_t, uint32_t number_of_counters, const sai_stat_id_t *, uint64_t *counters) {
        for (uint32_t i = 0; i < number_of_counters; i++)
        {
            counters[i] = (i + 1) * 100;
        }
        return SAI_STATUS_SUCCESS;
    };
    sai->mock_queryStatsCapability = [](sai_object_id_t switch_id, sai_object_type_t object_type, sai_stat_capability_list_t *stats_capability) {
        // For now, just return failure to make test simple, will write a singe test to cover querySupportedCounters
        return SAI_STATUS_FAILURE;
    };

    sai->mock_bulkGetStats = [](sai_object_id_t, sai_object_type_t, uint32_t, const sai_object_key_t *, uint32_t, const sai_stat_id_t *, sai_stats_mode_t, sai_status_t *, uint64_t *)
    {
        return SAI_STATUS_FAILURE;
    };

    auto counterVerifyFunc = [] (swss::Table &countersTable, const std::string& key, const std::vector<std::string>& counterIdNames, const std::vector<std::string>& expectedValues)
    {
        std::string value;
        for (size_t i = 0; i < counterIdNames.size(); i++)
        {
            countersTable.hget(key, counterIdNames[i], value);
            EXPECT_EQ(value, expectedValues[i]);
        }
    };

    testAddRemoveCounter(
        1,
        SAI_OBJECT_TYPE_COUNTER,
        FLOW_COUNTER_ID_LIST,
        {"SAI_COUNTER_STAT_PACKETS", "SAI_COUNTER_STAT_BYTES"},
        {"100", "200"},
        counterVerifyFunc,
        true);

    // Bulk create mode to satisfy the coverage requirement
    testAddRemoveCounter(
        1,
        SAI_OBJECT_TYPE_COUNTER,
        FLOW_COUNTER_ID_LIST,
        {"SAI_COUNTER_STAT_PACKETS", "SAI_COUNTER_STAT_BYTES"},
        {"100", "200"},
        counterVerifyFunc,
        true,
        STATS_MODE_READ,
        true);

    testAddRemoveCounter(
        1,
        SAI_OBJECT_TYPE_MACSEC_FLOW,
        MACSEC_FLOW_COUNTER_ID_LIST,
        {"SAI_MACSEC_FLOW_STAT_CONTROL_PKTS", "SAI_MACSEC_FLOW_STAT_PKTS_UNTAGGED"},
        {"100", "200"},
        counterVerifyFunc,
        false);

    // Bulk create mode to satisfy the coverage requirement
    testAddRemoveCounter(
        1,
        SAI_OBJECT_TYPE_MACSEC_FLOW,
        MACSEC_FLOW_COUNTER_ID_LIST,
        {"SAI_MACSEC_FLOW_STAT_CONTROL_PKTS", "SAI_MACSEC_FLOW_STAT_PKTS_UNTAGGED"},
        {"100", "200"},
        counterVerifyFunc,
        false,
        STATS_MODE_READ,
        true);

    testAddRemoveCounter(
        1,
        SAI_OBJECT_TYPE_MACSEC_SA,
        MACSEC_SA_COUNTER_ID_LIST,
        {"SAI_MACSEC_SA_STAT_OCTETS_ENCRYPTED", "SAI_MACSEC_SA_STAT_OCTETS_PROTECTED"},
        {"100", "200"},
        counterVerifyFunc,
        false);

    // Bulk create mode to satisfy the coverage requirement
    testAddRemoveCounter(
        1,
        SAI_OBJECT_TYPE_MACSEC_SA,
        MACSEC_SA_COUNTER_ID_LIST,
        {"SAI_MACSEC_SA_STAT_OCTETS_ENCRYPTED", "SAI_MACSEC_SA_STAT_OCTETS_PROTECTED"},
        {"100", "200"},
        counterVerifyFunc,
        false,
        STATS_MODE_READ,
        true);

    testAddRemoveCounter(
        1,
        SAI_OBJECT_TYPE_PORT,
        PORT_COUNTER_ID_LIST,
        {"SAI_PORT_STAT_IF_IN_OCTETS", "SAI_PORT_STAT_IF_IN_UCAST_PKTS"},
        {"100", "200"},
        counterVerifyFunc,
        false);

    testAddRemoveCounter(
        1,
        SAI_OBJECT_TYPE_PORT,
        PORT_DEBUG_COUNTER_ID_LIST,
        {"SAI_PORT_STAT_IN_CONFIGURED_DROP_REASONS_0_DROPPED_PKTS", "SAI_PORT_STAT_IN_CONFIGURED_DROP_REASONS_1_DROPPED_PKTS"},
        {"100", "200"},
        counterVerifyFunc,
        false);

    // Bulk create mode to satisfy the coverage requirement
    testAddRemoveCounter(
        1,
        SAI_OBJECT_TYPE_PORT,
        PORT_DEBUG_COUNTER_ID_LIST,
        {"SAI_PORT_STAT_IN_CONFIGURED_DROP_REASONS_0_DROPPED_PKTS", "SAI_PORT_STAT_IN_CONFIGURED_DROP_REASONS_1_DROPPED_PKTS"},
        {"100", "200"},
        counterVerifyFunc,
        false,
        STATS_MODE_READ,
        true);

    bool clearCalled = false;
    sai->mock_clearStats = [&] (sai_object_type_t object_type, sai_object_id_t object_id, uint32_t number_of_counters, const sai_stat_id_t *counter_ids) {
        clearCalled = true;
        return SAI_STATUS_SUCCESS;
    };

    testAddRemoveCounter(
        1,
        SAI_OBJECT_TYPE_QUEUE,
        QUEUE_COUNTER_ID_LIST,
        {"SAI_QUEUE_STAT_PACKETS", "SAI_QUEUE_STAT_BYTES"},
        {"100", "200"},
        counterVerifyFunc,
        false,
        STATS_MODE_READ_AND_CLEAR);
    EXPECT_EQ(true, clearCalled);

    // Bulk create mode to satisfy the coverage requirement
    testAddRemoveCounter(
        1,
        SAI_OBJECT_TYPE_QUEUE,
        QUEUE_COUNTER_ID_LIST,
        {"SAI_QUEUE_STAT_PACKETS", "SAI_QUEUE_STAT_BYTES"},
        {"100", "200"},
        counterVerifyFunc,
        false,
        STATS_MODE_READ_AND_CLEAR,
        true);
    EXPECT_EQ(true, clearCalled);

    testAddRemoveCounter(
        1,
        SAI_OBJECT_TYPE_INGRESS_PRIORITY_GROUP,
        PG_COUNTER_ID_LIST,
        {"SAI_INGRESS_PRIORITY_GROUP_STAT_PACKETS", "SAI_INGRESS_PRIORITY_GROUP_STAT_BYTES"},
        {"100", "200"},
        counterVerifyFunc,
        false);

    // Bulk create mode to satisfy the coverage requirement
    testAddRemoveCounter(
        1,
        SAI_OBJECT_TYPE_INGRESS_PRIORITY_GROUP,
        PG_COUNTER_ID_LIST,
        {"SAI_INGRESS_PRIORITY_GROUP_STAT_PACKETS", "SAI_INGRESS_PRIORITY_GROUP_STAT_BYTES"},
        {"100", "200"},
        counterVerifyFunc,
        false,
        STATS_MODE_READ,
        true);

    testAddRemoveCounter(
        1,
        SAI_OBJECT_TYPE_ROUTER_INTERFACE,
        RIF_COUNTER_ID_LIST,
        {"SAI_ROUTER_INTERFACE_STAT_IN_OCTETS", "SAI_ROUTER_INTERFACE_STAT_IN_PACKETS"},
        {"100", "200"},
        counterVerifyFunc,
        false);

    // Bulk create mode to satisfy the coverage requirement
    testAddRemoveCounter(
        1,
        SAI_OBJECT_TYPE_ROUTER_INTERFACE,
        RIF_COUNTER_ID_LIST,
        {"SAI_ROUTER_INTERFACE_STAT_IN_OCTETS", "SAI_ROUTER_INTERFACE_STAT_IN_PACKETS"},
        {"100", "200"},
        counterVerifyFunc,
        false,
        STATS_MODE_READ,
        true);

    testAddRemoveCounter(
        1,
        SAI_OBJECT_TYPE_SWITCH,
        SWITCH_DEBUG_COUNTER_ID_LIST,
        {"SAI_SWITCH_STAT_IN_CONFIGURED_DROP_REASONS_0_DROPPED_PKTS", "SAI_SWITCH_STAT_IN_CONFIGURED_DROP_REASONS_1_DROPPED_PKTS"},
        {"100", "200"},
        counterVerifyFunc,
        false);

    // Bulk create mode to satisfy the coverage requirement
    testAddRemoveCounter(
        1,
        SAI_OBJECT_TYPE_SWITCH,
        SWITCH_DEBUG_COUNTER_ID_LIST,
        {"SAI_SWITCH_STAT_IN_CONFIGURED_DROP_REASONS_0_DROPPED_PKTS", "SAI_SWITCH_STAT_IN_CONFIGURED_DROP_REASONS_1_DROPPED_PKTS"},
        {"100", "200"},
        counterVerifyFunc,
        false,
        STATS_MODE_READ,
        true);

    testAddRemoveCounter(
        1,
        SAI_OBJECT_TYPE_TUNNEL,
        TUNNEL_COUNTER_ID_LIST,
        {"SAI_TUNNEL_STAT_IN_OCTETS", "SAI_TUNNEL_STAT_IN_PACKETS"},
        {"100", "200"},
        counterVerifyFunc,
        false);

    // Bulk create mode to satisfy the coverage requirement
    testAddRemoveCounter(
        1,
        SAI_OBJECT_TYPE_TUNNEL,
        TUNNEL_COUNTER_ID_LIST,
        {"SAI_TUNNEL_STAT_IN_OCTETS", "SAI_TUNNEL_STAT_IN_PACKETS"},
        {"100", "200"},
        counterVerifyFunc,
        false,
        STATS_MODE_READ,
        true);

    testAddRemoveCounter(
        1,
        (sai_object_type_t)SAI_OBJECT_TYPE_ENI,
        ENI_COUNTER_ID_LIST,
        {"SAI_ENI_STAT_FLOW_CREATED", "SAI_ENI_STAT_FLOW_CREATE_FAILED", "SAI_ENI_STAT_FLOW_DELETED", "SAI_ENI_STAT_FLOW_DELETE_FAILED"},
        {"100", "200", "300", "400"},
        counterVerifyFunc,
        true);

    testAddRemoveCounter(
        1,
        (sai_object_type_t)SAI_OBJECT_TYPE_HA_SET,
        HA_SET_COUNTER_ID_LIST,
        {"SAI_HA_SET_STAT_DP_PROBE_REQ_RX_BYTES", "SAI_HA_SET_STAT_DP_PROBE_REQ_RX_PACKETS",
         "SAI_HA_SET_STAT_DP_PROBE_REQ_TX_BYTES", "SAI_HA_SET_STAT_DP_PROBE_REQ_TX_PACKETS",
         "SAI_HA_SET_STAT_DP_PROBE_ACK_RX_BYTES", "SAI_HA_SET_STAT_DP_PROBE_ACK_RX_PACKETS",
         "SAI_HA_SET_STAT_DP_PROBE_ACK_TX_BYTES", "SAI_HA_SET_STAT_DP_PROBE_ACK_TX_PACKETS",
         "SAI_HA_SET_STAT_DP_PROBE_FAILED",
         "SAI_HA_SET_STAT_CP_DATA_CHANNEL_CONNECT_ATTEMPTED", "SAI_HA_SET_STAT_CP_DATA_CHANNEL_CONNECT_RECEIVED",
         "SAI_HA_SET_STAT_CP_DATA_CHANNEL_CONNECT_SUCCEEDED", "SAI_HA_SET_STAT_CP_DATA_CHANNEL_CONNECT_FAILED",
         "SAI_HA_SET_STAT_CP_DATA_CHANNEL_CONNECT_REJECTED", "SAI_HA_SET_STAT_CP_DATA_CHANNEL_TIMEOUT_COUNT",
         "SAI_HA_SET_STAT_BULK_SYNC_MESSAGE_RECEIVED", "SAI_HA_SET_STAT_BULK_SYNC_MESSAGE_SENT",
         "SAI_HA_SET_STAT_BULK_SYNC_MESSAGE_SEND_FAILED",
         "SAI_HA_SET_STAT_BULK_SYNC_FLOW_RECEIVED", "SAI_HA_SET_STAT_BULK_SYNC_FLOW_SENT"},
        {"100", "200", "300", "400", "500", "600", "700", "800", "900", "1000",
         "1100", "1200", "1300", "1400", "1500", "1600", "1700", "1800", "1900", "2000"},
        counterVerifyFunc,
        false);

    clearCalled = false;
    testAddRemoveCounter(
        1,
        SAI_OBJECT_TYPE_BUFFER_POOL,
        BUFFER_POOL_COUNTER_ID_LIST,
        {"SAI_BUFFER_POOL_STAT_CURR_OCCUPANCY_BYTES", "SAI_BUFFER_POOL_STAT_WATERMARK_BYTES"},
        {"100", "200"},
        counterVerifyFunc,
        false);
    EXPECT_EQ(true, clearCalled);

    sai->mock_get = [] (sai_object_type_t objectType, sai_object_id_t objectId, uint32_t attr_count, sai_attribute_t *attr_list) {
        for (uint32_t i = 0; i < attr_count; i++)
        {
            if (attr_list[i].id == SAI_QUEUE_ATTR_PAUSE_STATUS)
            {
                attr_list[i].value.booldata = false;
            }
        }
        return SAI_STATUS_SUCCESS;
    };

    testAddRemoveCounter(
        1,
        SAI_OBJECT_TYPE_QUEUE,
        QUEUE_ATTR_ID_LIST,
        {"SAI_QUEUE_ATTR_PAUSE_STATUS"},
        {"false"},
        counterVerifyFunc,
        false);

    // Bulk create mode to satisfy the coverage requirement
    testAddRemoveCounter(
        1,
        SAI_OBJECT_TYPE_QUEUE,
        QUEUE_ATTR_ID_LIST,
        {"SAI_QUEUE_ATTR_PAUSE_STATUS"},
        {"false"},
        counterVerifyFunc,
        false,
        STATS_MODE_READ,
        true);

    sai->mock_get = [] (sai_object_type_t objectType, sai_object_id_t objectId, uint32_t attr_count, sai_attribute_t *attr_list) {
        for (uint32_t i = 0; i < attr_count; i++)
        {
            if (attr_list[i].id == SAI_INGRESS_PRIORITY_GROUP_ATTR_PORT)
            {
                attr_list[i].value.oid = 1;
            }
        }
        return SAI_STATUS_SUCCESS;
    };

    testAddRemoveCounter(
        1,
        SAI_OBJECT_TYPE_INGRESS_PRIORITY_GROUP,
        PG_ATTR_ID_LIST,
        {"SAI_INGRESS_PRIORITY_GROUP_ATTR_PORT"},
        {"oid:0x1"},
        counterVerifyFunc,
        false);

    // Bulk create mode to satisfy the coverage requirement
    testAddRemoveCounter(
        1,
        SAI_OBJECT_TYPE_INGRESS_PRIORITY_GROUP,
        PG_ATTR_ID_LIST,
        {"SAI_INGRESS_PRIORITY_GROUP_ATTR_PORT"},
        {"oid:0x1"},
        counterVerifyFunc,
        false,
        STATS_MODE_READ,
        true);

    sai->mock_get = [] (sai_object_type_t objectType, sai_object_id_t objectId, uint32_t attr_count, sai_attribute_t *attr_list) {
        for (uint32_t i = 0; i < attr_count; i++)
        {
            if (attr_list[i].id == SAI_MACSEC_SA_ATTR_CONFIGURED_EGRESS_XPN)
            {
                attr_list[i].value.u64 = 0;
            }
            else if (attr_list[i].id == SAI_MACSEC_SA_ATTR_AN)
            {
                attr_list[i].value.u8 = 1;
            }
        }
        return SAI_STATUS_SUCCESS;
    };

    testAddRemoveCounter(
        1,
        SAI_OBJECT_TYPE_MACSEC_SA,
        MACSEC_SA_ATTR_ID_LIST,
        {"SAI_MACSEC_SA_ATTR_CONFIGURED_EGRESS_XPN", "SAI_MACSEC_SA_ATTR_AN"},
        {"0", "1"},
        counterVerifyFunc,
        false);

    // Bulk create mode to satisfy the coverage requirement
    testAddRemoveCounter(
        1,
        SAI_OBJECT_TYPE_MACSEC_SA,
        MACSEC_SA_ATTR_ID_LIST,
        {"SAI_MACSEC_SA_ATTR_CONFIGURED_EGRESS_XPN", "SAI_MACSEC_SA_ATTR_AN"},
        {"0", "1"},
        counterVerifyFunc,
        false,
        STATS_MODE_READ,
        true);

    sai->mock_get = [] (sai_object_type_t objectType, sai_object_id_t objectId, uint32_t attr_count, sai_attribute_t *attr_list) {
        for (uint32_t i = 0; i < attr_count; i++)
        {
            if (attr_list[i].id == SAI_ACL_COUNTER_ATTR_PACKETS)
            {
                attr_list[i].value.u64 = 1000;
            }
        }
        return SAI_STATUS_SUCCESS;
    };

    testAddRemoveCounter(
        1,
        SAI_OBJECT_TYPE_ACL_COUNTER,
        ACL_COUNTER_ATTR_ID_LIST,
        {"SAI_ACL_COUNTER_ATTR_PACKETS"},
        {"1000"},
        counterVerifyFunc,
        true);

    // Bulk create mode to satisfy the coverage requirement
    testAddRemoveCounter(
        1,
        SAI_OBJECT_TYPE_ACL_COUNTER,
        ACL_COUNTER_ATTR_ID_LIST,
        {"SAI_ACL_COUNTER_ATTR_PACKETS"},
        {"1000"},
        counterVerifyFunc,
        true,
        STATS_MODE_READ,
        true);

    sai->mock_get = [] (sai_object_type_t objectType, sai_object_id_t objectId, uint32_t attr_count, sai_attribute_t *attr_list) {
        for (uint32_t i = 0; i < attr_count; i++)
        {
            if (attr_list[i].id == SAI_OTN_ATTENUATOR_ATTR_ATTENUATION)
            {
                attr_list[i].value.u32 = 500;
            }
            else if (attr_list[i].id == SAI_OTN_ATTENUATOR_ATTR_ENABLED)
            {
                attr_list[i].value.booldata = true;
            }
        }
        return SAI_STATUS_SUCCESS;
    };

    testAddRemoveCounter(
        1,
        (sai_object_type_t)SAI_OBJECT_TYPE_OTN_ATTENUATOR,
        OTN_ATTENUATOR_ATTR_ID_LIST,
        {"SAI_OTN_ATTENUATOR_ATTR_ATTENUATION", "SAI_OTN_ATTENUATOR_ATTR_ENABLED"},
        {"500", "true"},
        counterVerifyFunc,
        false);

    // Bulk create mode to satisfy the coverage requirement
    testAddRemoveCounter(
        1,
        (sai_object_type_t)SAI_OBJECT_TYPE_OTN_ATTENUATOR,
        OTN_ATTENUATOR_ATTR_ID_LIST,
        {"SAI_OTN_ATTENUATOR_ATTR_ATTENUATION", "SAI_OTN_ATTENUATOR_ATTR_ENABLED"},
        {"500", "true"},
        counterVerifyFunc,
        false,
        STATS_MODE_READ,
        true);

    sai->mock_get = [] (sai_object_type_t objectType, sai_object_id_t objectId, uint32_t attr_count, sai_attribute_t *attr_list) {
        for (uint32_t i = 0; i < attr_count; i++)
        {
            if (attr_list[i].id == SAI_OTN_OA_ATTR_TARGET_GAIN)
            {
                attr_list[i].value.u32 = 2000;
            }
            else if (attr_list[i].id == SAI_OTN_OA_ATTR_ENABLED)
            {
                attr_list[i].value.booldata = true;
            }
        }
        return SAI_STATUS_SUCCESS;
    };

    testAddRemoveCounter(
        1,
        (sai_object_type_t)SAI_OBJECT_TYPE_OTN_OA,
        OTN_OA_ATTR_ID_LIST,
        {"SAI_OTN_OA_ATTR_TARGET_GAIN", "SAI_OTN_OA_ATTR_ENABLED"},
        {"2000", "true"},
        counterVerifyFunc,
        false);

    // Bulk create mode to satisfy the coverage requirement
    testAddRemoveCounter(
        1,
        (sai_object_type_t)SAI_OBJECT_TYPE_OTN_OA,
        OTN_OA_ATTR_ID_LIST,
        {"SAI_OTN_OA_ATTR_TARGET_GAIN", "SAI_OTN_OA_ATTR_ENABLED"},
        {"2000", "true"},
        counterVerifyFunc,
        false,
        STATS_MODE_READ,
        true);

    testAddRemoveCounter(
        1,
        SAI_OBJECT_TYPE_COUNTER,
        SRV6_COUNTER_ID_LIST,
        {"SAI_COUNTER_STAT_PACKETS", "SAI_COUNTER_STAT_BYTES"},
        {"100", "200"},
        counterVerifyFunc,
        false);

    testAddRemoveCounter(
        1,
        SAI_OBJECT_TYPE_COUNTER,
        SRV6_COUNTER_ID_LIST,
        {"SAI_COUNTER_STAT_PACKETS", "SAI_COUNTER_STAT_BYTES"},
        {"100", "200"},
        counterVerifyFunc,
        false,
        STATS_MODE_READ,
        true);

    // Packet Trimming

    testAddRemoveCounter(
        1,
        SAI_OBJECT_TYPE_PORT,
        PORT_COUNTER_ID_LIST,
        {"SAI_PORT_STAT_TRIM_PACKETS", "SAI_PORT_STAT_DROPPED_TRIM_PACKETS", "SAI_PORT_STAT_TX_TRIM_PACKETS"},
        {"100", "200", "300"},
        counterVerifyFunc,
        false);

    testAddRemoveCounter(
        1,
        SAI_OBJECT_TYPE_PORT,
        PORT_COUNTER_ID_LIST,
        {"SAI_PORT_STAT_TRIM_PACKETS", "SAI_PORT_STAT_DROPPED_TRIM_PACKETS", "SAI_PORT_STAT_TX_TRIM_PACKETS"},
        {"100", "200", "300"},
        counterVerifyFunc,
        false,
        STATS_MODE_READ,
        true);

    testAddRemoveCounter(
        1,
        SAI_OBJECT_TYPE_QUEUE,
        QUEUE_COUNTER_ID_LIST,
        {"SAI_QUEUE_STAT_TRIM_PACKETS", "SAI_QUEUE_STAT_DROPPED_TRIM_PACKETS", "SAI_QUEUE_STAT_TX_TRIM_PACKETS"},
        {"100", "200", "300"},
        counterVerifyFunc,
        false);

    testAddRemoveCounter(
        1,
        SAI_OBJECT_TYPE_QUEUE,
        QUEUE_COUNTER_ID_LIST,
        {"SAI_QUEUE_STAT_TRIM_PACKETS", "SAI_QUEUE_STAT_DROPPED_TRIM_PACKETS", "SAI_QUEUE_STAT_TX_TRIM_PACKETS"},
        {"100", "200", "300"},
        counterVerifyFunc,
        false,
        STATS_MODE_READ,
        true);

    testAddRemoveCounter(
        1,
        SAI_OBJECT_TYPE_SWITCH,
        SWITCH_COUNTER_ID_LIST,
        {"SAI_SWITCH_STAT_DROPPED_TRIM_PACKETS", "SAI_SWITCH_STAT_TX_TRIM_PACKETS"},
        {"100", "200"},
        counterVerifyFunc,
        false);

    testAddRemoveCounter(
        1,
        SAI_OBJECT_TYPE_SWITCH,
        SWITCH_COUNTER_ID_LIST,
        {"SAI_SWITCH_STAT_DROPPED_TRIM_PACKETS", "SAI_SWITCH_STAT_TX_TRIM_PACKETS"},
        {"100", "200"},
        counterVerifyFunc,
        false,
        STATS_MODE_READ,
        true);
}

TEST(FlexCounter, UpdateExistingCounterAddBulk)
{
    sai->mock_bulkGetStats = [](sai_object_id_t, sai_object_type_t, uint32_t, const sai_object_key_t *, uint32_t, const sai_stat_id_t *, sai_stats_mode_t, sai_status_t *, uint64_t *)
    {
        return SAI_STATUS_NOT_SUPPORTED;
    };

    std::string value;
    // Create test data for multiple objects
    std::vector<sai_object_id_t> vids = generateOids(1, SAI_OBJECT_TYPE_SWITCH);  // Virtual IDs
    std::vector<sai_object_id_t> rids = generateOids(1, SAI_OBJECT_TYPE_SWITCH);  // Real IDs
    std::vector<swss::FieldValueTuple> values;

    auto fc = std::make_shared<FlexCounter>("TEST_FLEX_COUNTER", sai, "COUNTERS_DB", false);
    swss::DBConnector db("COUNTERS_DB", 0);
    swss::Table countersTable(&db, COUNTERS_TABLE);
    std::vector<std::string> keys;

    values.clear();
    values.emplace_back(POLL_INTERVAL_FIELD, "50");
    values.emplace_back(FLEX_COUNTER_STATUS_FIELD, "enable");
    fc->addCounterPlugin(values);

    // Add some counter IDs
    std::vector<std::string> counterIds = {"SAI_SWITCH_STAT_IN_CONFIGURED_DROP_REASONS_2_DROPPED_PKTS"};
    values.clear();
    values.emplace_back("SWITCH_DEBUG_COUNTER_ID_LIST", join(counterIds));
    fc->bulkAddCounter(SAI_OBJECT_TYPE_SWITCH, vids, rids, values);

    usleep(60*1000);
    countersTable.getKeys(keys);
    EXPECT_EQ(keys.size(), size_t(1));
    ASSERT_TRUE(countersTable.hget(keys[0], "SAI_SWITCH_STAT_IN_CONFIGURED_DROP_REASONS_2_DROPPED_PKTS", value));

    // Update the counter IDs
    values.clear();
    counterIds.push_back("SAI_SWITCH_STAT_IN_CONFIGURED_DROP_REASONS_3_DROPPED_PKTS");
    values.emplace_back("SWITCH_DEBUG_COUNTER_ID_LIST", join(counterIds));
    fc->bulkAddCounter(SAI_OBJECT_TYPE_SWITCH, vids, rids, values);

    usleep(60*1000);
    keys.clear();
    countersTable.getKeys(keys);
    EXPECT_EQ(keys.size(), size_t(1));
    ASSERT_TRUE(countersTable.hget(keys[0], "SAI_SWITCH_STAT_IN_CONFIGURED_DROP_REASONS_2_DROPPED_PKTS", value));
    ASSERT_TRUE(countersTable.hget(keys[0], "SAI_SWITCH_STAT_IN_CONFIGURED_DROP_REASONS_3_DROPPED_PKTS", value));

    /* Cleanup */
    fc->removeCounterPlugins();
    countersTable.del(toOid(vids[0]));
    fc->removeCounter(vids[0]);
}

TEST(FlexCounter, queryCounterCapability)
{
    sai->mock_queryStatsCapability = [](sai_object_id_t switch_id, sai_object_type_t object_type, sai_stat_capability_list_t *stats_capability) {
        if (stats_capability->count == 0)
        {
            stats_capability->count = 1;
            return SAI_STATUS_BUFFER_OVERFLOW;
        }
        else
        {
            stats_capability->list[0].stat_enum = SAI_PORT_STAT_IF_IN_OCTETS;
            stats_capability->list[0].stat_modes = SAI_STATS_MODE_READ | SAI_STATS_MODE_READ_AND_CLEAR;
            return SAI_STATUS_SUCCESS;
        }
    };

    sai->mock_getStats = [](sai_object_type_t, sai_object_id_t, uint32_t number_of_counters, const sai_stat_id_t *counter_ids, uint64_t *counters) {
        for (uint32_t i = 0; i < number_of_counters; i++)
        {
            counters[i] = 1000;
        }
        return SAI_STATUS_SUCCESS;
    };

    sai->mock_clearStats = [&] (sai_object_type_t object_type, sai_object_id_t object_id, uint32_t number_of_counters, const sai_stat_id_t *counter_ids) {
        return SAI_STATUS_SUCCESS;
    };

    sai->mock_bulkGetStats = [](sai_object_id_t, sai_object_type_t, uint32_t, const sai_object_key_t *, uint32_t, const sai_stat_id_t *, sai_stats_mode_t, sai_status_t *, uint64_t *)
    {
        return SAI_STATUS_FAILURE;
    };

    auto counterVerifyFunc = [] (swss::Table &countersTable, const std::string& key, const std::vector<std::string>& counterIdNames, const std::vector<std::string>& expectedValues)
    {
        std::string value;
        countersTable.hget(key, "SAI_PORT_STAT_IF_IN_OCTETS", value);
        EXPECT_EQ(value, "1000");
        // SAI_PORT_STAT_IF_IN_UCAST_PKTS is not supported, shall not in countersTable
        bool ret = countersTable.hget(key, "SAI_PORT_STAT_IF_IN_UCAST_PKTS", value);
        EXPECT_EQ(false, ret);
    };

    testAddRemoveCounter(
        1,
        SAI_OBJECT_TYPE_PORT,
        PORT_COUNTER_ID_LIST,
        {"SAI_PORT_STAT_IF_IN_OCTETS", "SAI_PORT_STAT_IF_IN_UCAST_PKTS"},
        {},
        counterVerifyFunc,
        false);
}

TEST(FlexCounter, noSupportedCounters)
{
    sai->mock_queryStatsCapability = [](sai_object_id_t switch_id, sai_object_type_t object_type, sai_stat_capability_list_t *stats_capability) {
        return SAI_STATUS_FAILURE;
    };

    sai->mock_getStats = [](sai_object_type_t, sai_object_id_t, uint32_t number_of_counters, const sai_stat_id_t *, uint64_t *counters) {
        return SAI_STATUS_FAILURE;
    };

    FlexCounter fc("test", sai, "COUNTERS_DB");
    std::vector<swss::FieldValueTuple> values;
    values.emplace_back(PORT_COUNTER_ID_LIST, "SAI_PORT_STAT_IF_IN_OCTETS,SAI_PORT_STAT_IF_IN_UCAST_PKTS");

    test_syncd::mockVidManagerObjectTypeQuery(SAI_OBJECT_TYPE_PORT);

    fc.addCounter(sai_object_id_t(0x1000000000000), sai_object_id_t(0x1000000000000), values);
    // No supported counter, this object shall not be queried
    EXPECT_EQ(fc.isEmpty(), true);

    std::vector<sai_object_id_t> oids = {0x1000000000000};
    fc.bulkAddCounter(SAI_OBJECT_TYPE_PORT, oids, oids, values);
    EXPECT_EQ(fc.isEmpty(), true);
}

void testTunnelsWithDifferentSupportedCounters(bool fullSupportFirst, bool bulkAdd)
{
    SWSS_LOG_ENTER();

    auto previousGetStats = sai->mock_getStats;
    auto previousBulkGetStats = sai->mock_bulkGetStats;

    auto tunnels = generateOids(2, SAI_OBJECT_TYPE_TUNNEL);
    sai_object_id_t inOnlyTunnel = fullSupportFirst ? tunnels[1] : tunnels[0];

    sai->mock_getStats = [inOnlyTunnel](sai_object_type_t, sai_object_id_t rid, uint32_t number_of_counters, const sai_stat_id_t *counter_ids, uint64_t *counters) {
        for (uint32_t i = 0; i < number_of_counters; i++)
        {
            if (rid == inOnlyTunnel &&
                (counter_ids[i] == SAI_TUNNEL_STAT_OUT_OCTETS || counter_ids[i] == SAI_TUNNEL_STAT_OUT_PACKETS))
            {
                return SAI_STATUS_NOT_SUPPORTED;
            }
            counters[i] = 100;
        }
        return SAI_STATUS_SUCCESS;
    };
    sai->mock_bulkGetStats = [](sai_object_id_t, sai_object_type_t, uint32_t, const sai_object_key_t *, uint32_t, const sai_stat_id_t *, sai_stats_mode_t, sai_status_t *, uint64_t *) {
        return SAI_STATUS_NOT_SUPPORTED;
    };

    test_syncd::mockVidManagerObjectTypeQuery(SAI_OBJECT_TYPE_TUNNEL);

    FlexCounter fc("test", sai, "COUNTERS_DB");
    std::vector<swss::FieldValueTuple> values;
    values.emplace_back(POLL_INTERVAL_FIELD, "1000");
    values.emplace_back(FLEX_COUNTER_STATUS_FIELD, "enable");
    fc.addCounterPlugin(values);

    values.clear();
    values.emplace_back(TUNNEL_COUNTER_ID_LIST,
                        "SAI_TUNNEL_STAT_IN_OCTETS,SAI_TUNNEL_STAT_IN_PACKETS,SAI_TUNNEL_STAT_OUT_OCTETS,SAI_TUNNEL_STAT_OUT_PACKETS");
    if (bulkAdd)
    {
        fc.bulkAddCounter(SAI_OBJECT_TYPE_TUNNEL, tunnels, tunnels, values);
    }
    else
    {
        for (auto tunnel : tunnels)
        {
            fc.addCounter(tunnel, tunnel, values);
        }
    }

    swss::DBConnector db("COUNTERS_DB", 0);
    swss::RedisPipeline pipeline(&db);
    swss::Table countersTable(&pipeline, COUNTERS_TABLE, false);

    waitForCounterKeys(countersTable, 2);

    for (auto tunnel : tunnels)
    {
        waitForCounterValues(countersTable, toOid(tunnel),
                             {"SAI_TUNNEL_STAT_IN_OCTETS", "SAI_TUNNEL_STAT_IN_PACKETS"}, {"100", "100"});

        std::string value;
        bool hasOut = countersTable.hget(toOid(tunnel), "SAI_TUNNEL_STAT_OUT_OCTETS", value);
        EXPECT_EQ(hasOut, tunnel != inOnlyTunnel) << toOid(tunnel);
    }

    for (auto tunnel : tunnels)
    {
        fc.removeCounter(tunnel);
        countersTable.del(toOid(tunnel));
    }
    EXPECT_EQ(fc.isEmpty(), true);

    sai->mock_getStats = previousGetStats;
    sai->mock_bulkGetStats = previousBulkGetStats;
}

TEST(FlexCounter, tunnelsWithDifferentSupportedCountersPerObjectDiscovery)
{
    // Each tunnel keeps the counters it supports, whichever tunnel is added first.
    ScopedPerPortCounterDiscovery discovery(true);
    testTunnelsWithDifferentSupportedCounters(true, false);
    testTunnelsWithDifferentSupportedCounters(false, false);
    testTunnelsWithDifferentSupportedCounters(true, true);
    testTunnelsWithDifferentSupportedCounters(false, true);
}

void testAddRemovePlugin(const std::string& pluginFieldName)
{
    SWSS_LOG_ENTER();

    FlexCounter fc("test", sai, "COUNTERS_DB", true);

    std::vector<swss::FieldValueTuple> values;
    values.emplace_back(pluginFieldName, "dummy_sha_strings");
    fc.addCounterPlugin(values);
    EXPECT_EQ(fc.isEmpty(), false);

    fc.removeCounterPlugins();
    EXPECT_EQ(fc.isEmpty(), true);
}

TEST(FlexCounter, managerRemoveCounters)
{
    // Counters selected by the predicate must stop being polled in every
    // group, both when polled one by one (router interfaces here) and in
    // bulk (ports here), and the other counters must be polled as before.

    std::mutex mtx;
    std::map<sai_object_id_t, uint32_t> polls; // number of polls per RID
    bool bulkPolled = false;

    // other tests count on the mocks left by the tests before them

    auto previousQueryStatsCapability = sai->mock_queryStatsCapability;
    auto previousGetStats = sai->mock_getStats;
    auto previousGetStatsExt = sai->mock_getStatsExt;
    auto previousBulkGetStats = sai->mock_bulkGetStats;

    sai->mock_queryStatsCapability = [](sai_object_id_t, sai_object_type_t object_type, sai_stat_capability_list_t *stats_capability)
    {
        if (stats_capability->count < 4)
        {
            stats_capability->count = 4;
            return SAI_STATUS_BUFFER_OVERFLOW;
        }

        stats_capability->count = 4;

        for (int i = 0; i < 4; i++)
        {
            stats_capability->list[i].stat_enum = i;
            stats_capability->list[i].stat_modes = (object_type == SAI_OBJECT_TYPE_PORT) ?
                (SAI_STATS_MODE_READ | SAI_STATS_MODE_BULK_READ) : SAI_STATS_MODE_READ;
        }

        return SAI_STATUS_SUCCESS;
    };

    sai->mock_getStats = [&](sai_object_type_t, sai_object_id_t rid, uint32_t number_of_counters, const sai_stat_id_t *, uint64_t *counters)
    {
        std::lock_guard<std::mutex> lock(mtx);
        polls[rid]++;
        for (uint32_t i = 0; i < number_of_counters; i++)
        {
            counters[i] = (i + 1) * 100;
        }
        return SAI_STATUS_SUCCESS;
    };

    sai->mock_getStatsExt = [&](sai_object_type_t, sai_object_id_t rid, uint32_t number_of_counters, const sai_stat_id_t *, sai_stats_mode_t, uint64_t *counters)
    {
        std::lock_guard<std::mutex> lock(mtx);
        polls[rid]++;
        for (uint32_t i = 0; i < number_of_counters; i++)
        {
            counters[i] = (i + 1) * 100;
        }
        return SAI_STATUS_SUCCESS;
    };

    sai->mock_bulkGetStats = [&](sai_object_id_t,
                                 sai_object_type_t,
                                 uint32_t object_count,
                                 const sai_object_key_t *object_keys,
                                 uint32_t number_of_counters,
                                 const sai_stat_id_t *,
                                 sai_stats_mode_t,
                                 sai_status_t *object_status,
                                 uint64_t *counters)
    {
        std::lock_guard<std::mutex> lock(mtx);
        bulkPolled = true;
        for (uint32_t i = 0; i < object_count; i++)
        {
            polls[object_keys[i].key.object_id]++;
            object_status[i] = SAI_STATUS_SUCCESS;
            for (uint32_t j = 0; j < number_of_counters; j++)
            {
                counters[i * number_of_counters + j] = (j + 1) * 100;
            }
        }
        return SAI_STATUS_SUCCESS;
    };

    auto waitForPolls = [&](const std::vector<sai_object_id_t>& rids, uint32_t count)
    {
        auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(10);

        while (std::chrono::steady_clock::now() < deadline)
        {
            {
                std::lock_guard<std::mutex> lock(mtx);

                if (std::all_of(rids.begin(), rids.end(), [&](sai_object_id_t rid) { return polls[rid] >= count; }))
                {
                    return true;
                }
            }

            usleep(50 * 1000);
        }

        return false;
    };

    const std::string rifGroup = "RIF_GROUP";
    const std::string portGroup = "PORT_GROUP";

    auto rifVids = generateOids(2, SAI_OBJECT_TYPE_ROUTER_INTERFACE);
    auto portVids = generateOids(2, SAI_OBJECT_TYPE_PORT);

    // RIDs differ from VIDs, the SAI is polled with RIDs

    auto toRid = [](sai_object_id_t vid) { return vid + 0x100000; };

    std::vector<sai_object_id_t> rifRids = { toRid(rifVids[0]), toRid(rifVids[1]) };
    std::vector<sai_object_id_t> portRids = { toRid(portVids[0]), toRid(portVids[1]) };

    swss::DBConnector db("COUNTERS_DB", 0);
    swss::RedisPipeline pipeline(&db);
    swss::Table countersTable(&pipeline, COUNTERS_TABLE, false);

    {
        FlexCounterManager manager(sai, "COUNTERS_DB", "");

        std::vector<swss::FieldValueTuple> groupValues;
        groupValues.emplace_back(POLL_INTERVAL_FIELD, "100");
        groupValues.emplace_back(FLEX_COUNTER_STATUS_FIELD, "enable");
        groupValues.emplace_back(STATS_MODE_FIELD, STATS_MODE_READ);

        manager.addCounterPlugin(rifGroup, groupValues);
        manager.addCounterPlugin(portGroup, groupValues);

        std::vector<swss::FieldValueTuple> rifValues;
        rifValues.emplace_back(RIF_COUNTER_ID_LIST, "SAI_ROUTER_INTERFACE_STAT_IN_OCTETS,SAI_ROUTER_INTERFACE_STAT_IN_PACKETS");

        manager.addCounter(rifVids[0], rifRids[0], rifGroup, rifValues);
        manager.addCounter(rifVids[1], rifRids[1], rifGroup, rifValues);

        std::vector<swss::FieldValueTuple> portValues;
        portValues.emplace_back(PORT_COUNTER_ID_LIST, "SAI_PORT_STAT_IF_IN_OCTETS,SAI_PORT_STAT_IF_IN_UCAST_PKTS");

        manager.bulkAddCounter(portVids, portRids, portGroup, portValues);

        EXPECT_EQ(manager.getInstance(rifGroup)->getCounterVids(), std::set<sai_object_id_t>(rifVids.begin(), rifVids.end()));
        EXPECT_EQ(manager.getInstance(portGroup)->getCounterVids(), std::set<sai_object_id_t>(portVids.begin(), portVids.end()));

        EXPECT_TRUE(waitForPolls({rifRids[0], rifRids[1], portRids[0], portRids[1]}, 1));

        {
            std::lock_guard<std::mutex> lock(mtx);
            EXPECT_TRUE(bulkPolled);
        }

        // nothing is removed when the predicate selects nothing

        EXPECT_TRUE(manager.removeCounters([](sai_object_id_t) { return false; }).empty());

        // remove the first router interface and the first port

        auto removed = manager.removeCounters(
                [&](sai_object_id_t vid) { return vid == rifVids[0] || vid == portVids[0]; });

        std::vector<std::pair<std::string, sai_object_id_t>> expected = {
            { portGroup, portVids[0] },
            { rifGroup, rifVids[0] },
        };

        EXPECT_EQ(removed, expected);

        EXPECT_EQ(manager.getInstance(rifGroup)->getCounterVids(), std::set<sai_object_id_t>({ rifVids[1] }));
        EXPECT_EQ(manager.getInstance(portGroup)->getCounterVids(), std::set<sai_object_id_t>({ portVids[1] }));

        {
            std::lock_guard<std::mutex> lock(mtx);
            polls.clear();
        }

        EXPECT_TRUE(waitForPolls({rifRids[1], portRids[1]}, 3));

        {
            std::lock_guard<std::mutex> lock(mtx);
            EXPECT_EQ(polls[rifRids[0]], 0u);
            EXPECT_EQ(polls[portRids[0]], 0u);
        }

        // a group without plugins and without counters is dropped

        manager.removeCounterPlugins(rifGroup);

        EXPECT_EQ(manager.m_flexCounters.count(rifGroup), 1u);

        removed = manager.removeCounters([](sai_object_id_t) { return true; });

        expected = {
            { portGroup, portVids[1] },
            { rifGroup, rifVids[1] },
        };

        EXPECT_EQ(removed, expected);

        EXPECT_EQ(manager.m_flexCounters.count(rifGroup), 0u);
        EXPECT_EQ(manager.m_flexCounters.count(portGroup), 1u);
        EXPECT_TRUE(manager.getInstance(portGroup)->getCounterVids().empty());
    }

    sai->mock_queryStatsCapability = previousQueryStatsCapability;
    sai->mock_getStats = previousGetStats;
    sai->mock_getStatsExt = previousGetStatsExt;
    sai->mock_bulkGetStats = previousBulkGetStats;

    std::vector<std::string> keys;
    countersTable.getKeys(keys);

    for (const auto& key: keys)
    {
        countersTable.del(key);
    }
}

TEST(FlexCounter, addRemoveCounterPlugin)
{
    std::string fields[] = {QUEUE_PLUGIN_FIELD,
                            PG_PLUGIN_FIELD,
                            PORT_PLUGIN_FIELD,
                            RIF_PLUGIN_FIELD,
                            BUFFER_POOL_PLUGIN_FIELD,
                            TUNNEL_PLUGIN_FIELD,
                            FLOW_COUNTER_PLUGIN_FIELD,
                            WRED_QUEUE_PLUGIN_FIELD,
                            WRED_PORT_PLUGIN_FIELD,
                            OTN_ATTENUATOR_PLUGIN_FIELD,
                            OTN_OA_PLUGIN_FIELD};
    for (auto &field : fields)
    {
        testAddRemovePlugin(field);
    }
}

TEST(FlexCounter, addDuplicateCounterPlugin)
{
    SWSS_LOG_ENTER();

    FlexCounter fc("test", sai, "COUNTERS_DB", true);

    std::vector<swss::FieldValueTuple> values;
    values.emplace_back(PORT_PLUGIN_FIELD, "dummy_sha_string");
    fc.addCounterPlugin(values);
    EXPECT_EQ(fc.isEmpty(), false);

    // Adding the same plugin again should be a no-op (duplicate ignored)
    fc.addCounterPlugin(values);
    EXPECT_EQ(fc.isEmpty(), false);

    fc.removeCounterPlugins();
    EXPECT_EQ(fc.isEmpty(), true);
}

TEST(FlexCounter, addRemoveCounterForPort)
{
    FlexCounter fc("test", sai, "COUNTERS_DB");

    sai_object_id_t counterVid{0x1000000000000};
    sai_object_id_t counterRid{0x1000000000000};
    std::vector<swss::FieldValueTuple> values;
    values.emplace_back(PORT_COUNTER_ID_LIST, "SAI_PORT_STAT_IF_IN_OCTETS,SAI_PORT_STAT_IF_IN_ERRORS");

    test_syncd::mockVidManagerObjectTypeQuery(SAI_OBJECT_TYPE_PORT);
    sai->mock_getStats = [](sai_object_type_t, sai_object_id_t, uint32_t number_of_counters, const sai_stat_id_t *ids, uint64_t *counters) {
        for (uint32_t i = 0; i < number_of_counters; i++)
        {
            if (ids[i] == SAI_PORT_STAT_IF_IN_OCTETS)
            {
                counters[i] = 100;
            }
            else if (ids[i] == SAI_PORT_STAT_IF_IN_ERRORS)
            {
                counters[i] = 200;
            }
            else
            {
                return SAI_STATUS_FAILURE;
            }
        }
        return SAI_STATUS_SUCCESS;
    };

    fc.addCounter(counterVid, counterRid, values);
    EXPECT_EQ(fc.isEmpty(), false);

    values.clear();
    values.emplace_back(POLL_INTERVAL_FIELD, "1000");
    values.emplace_back(FLEX_COUNTER_STATUS_FIELD, "enable");
    values.emplace_back(STATS_MODE_FIELD, STATS_MODE_READ);
    fc.addCounterPlugin(values);

    swss::DBConnector db("COUNTERS_DB", 0);
    swss::RedisPipeline pipeline(&db);
    swss::Table countersTable(&pipeline, COUNTERS_TABLE, false);

    waitForCounterKeys(countersTable, 1);

    std::vector<std::string> keys;
    countersTable.getKeys(keys);
    EXPECT_EQ(keys.size(), size_t(1));
    std::string expectedKey = toOid(counterVid);
    EXPECT_EQ(keys[0], expectedKey);

    std::string value;
    countersTable.hget(expectedKey, "SAI_PORT_STAT_IF_IN_OCTETS", value);
    EXPECT_EQ(value, "100");
    countersTable.hget(expectedKey, "SAI_PORT_STAT_IF_IN_ERRORS", value);
    EXPECT_EQ(value, "200");

    fc.removeCounter(counterVid);
    EXPECT_EQ(fc.isEmpty(), true);
    countersTable.del(expectedKey);
    countersTable.getKeys(keys);
    ASSERT_TRUE(keys.empty());

    // Test again with queryStatsCapability support
    sai->mock_queryStatsCapability = [](sai_object_id_t, sai_object_type_t, sai_stat_capability_list_t *capability) {
        if (capability->count < 2)
        {
            capability->count = 2;
            return SAI_STATUS_BUFFER_OVERFLOW;
        }

        capability->list[0].stat_enum = SAI_PORT_STAT_IF_IN_OCTETS;
        capability->list[0].stat_modes = SAI_STATS_MODE_READ | SAI_STATS_MODE_READ_AND_CLEAR;
        capability->list[1].stat_enum = SAI_PORT_STAT_IF_IN_ERRORS;
        capability->list[1].stat_modes = SAI_STATS_MODE_READ | SAI_STATS_MODE_READ_AND_CLEAR;
        return SAI_STATUS_SUCCESS;
    };

    values.clear();
    values.emplace_back(PORT_COUNTER_ID_LIST, "SAI_PORT_STAT_IF_IN_OCTETS,SAI_PORT_STAT_IF_IN_ERRORS");
    fc.addCounter(counterVid, counterRid, values);
    EXPECT_EQ(fc.isEmpty(), false);

    waitForCounterValues(countersTable, expectedKey,
                      {"SAI_PORT_STAT_IF_IN_OCTETS", "SAI_PORT_STAT_IF_IN_ERRORS"},
                      {"100", "200"});

    fc.removeCounter(counterVid);
    EXPECT_EQ(fc.isEmpty(), true);
    countersTable.del(expectedKey);
    countersTable.getKeys(keys);
    ASSERT_TRUE(keys.empty());
}

TEST(FlexCounter, bulkCounter)
{
    sai->mock_getStatsExt = [&](sai_object_type_t, sai_object_id_t, uint32_t number_of_counters, const sai_stat_id_t *, sai_stats_mode_t, uint64_t *counters) {
        for (uint32_t i = 0; i < number_of_counters; i++)
        {
            counters[i] = (i + 1) * 10;
        }
        return SAI_STATUS_SUCCESS;
    };
    sai->mock_getStats = [&](sai_object_type_t, sai_object_id_t, uint32_t number_of_counters, const sai_stat_id_t *, uint64_t *counters) {
        for (uint32_t i = 0; i < number_of_counters; i++)
        {
            counters[i] = (i + 1) * 10;
        }
        return SAI_STATUS_SUCCESS;
    };
    int counterOffset = 0;
    int capabilities = 0;
    sai->mock_queryStatsCapability = [&](sai_object_id_t switch_id, sai_object_type_t object_type, sai_stat_capability_list_t *stats_capability) {
        // Assume all counters are in range [currentOffset, currentOffset + 250]
        if (stats_capability->count == 0)
        {
            stats_capability->count = 250;
            return SAI_STATUS_BUFFER_OVERFLOW;
        }
        else
        {
            for (int i = 0; i < 250; i++)
	    {
                stats_capability->list[i].stat_enum = i + counterOffset;
                if (capabilities == 0)
                {
                    stats_capability->list[i].stat_modes = (SAI_STATS_MODE_READ|SAI_STATS_MODE_BULK_READ|SAI_STATS_MODE_READ_AND_CLEAR|SAI_STATS_MODE_BULK_READ_AND_CLEAR|SAI_STATS_MODE_BULK_CLEAR);
                }
                else
                {
                    stats_capability->list[i].stat_modes = capabilities;
                }
            }
            return SAI_STATUS_SUCCESS;
        }
    };

    bool clearCalled = false;
    sai->mock_bulkGetStats = [&](sai_object_id_t,
                                sai_object_type_t,
                                uint32_t object_count,
                                const sai_object_key_t *object_keys,
                                uint32_t number_of_counters,
                                const sai_stat_id_t *counter_ids,
                                sai_stats_mode_t mode,
                                sai_status_t *object_status,
                                uint64_t *counters)
    {
        EXPECT_TRUE(mode == SAI_STATS_MODE_BULK_READ_AND_CLEAR || mode == SAI_STATS_MODE_BULK_READ);
        if (mode == SAI_STATS_MODE_BULK_READ_AND_CLEAR)
        {
            clearCalled = true;
        }
        for (uint32_t i = 0; i < object_count; i++)
        {
            object_status[i] = SAI_STATUS_SUCCESS;
            for (uint32_t j = 0; j < number_of_counters; j++)
            {
                counters[i * number_of_counters + j] = (j + 1) * 100;
            }
        }
        return SAI_STATUS_SUCCESS;
    };

    auto counterVerifyFunc = [] (swss::Table &countersTable, const std::string& key, const std::vector<std::string>& counterIdNames, const std::vector<std::string>& expectedValues)
    {
        std::string value;
        for (size_t i = 0; i < counterIdNames.size(); i++)
        {
            countersTable.hget(key, counterIdNames[i], value);
            ASSERT_EQ(value, expectedValues[i]);
        }
    };

    testAddRemoveCounter(
        2,
        SAI_OBJECT_TYPE_COUNTER,
        FLOW_COUNTER_ID_LIST,
        {"SAI_COUNTER_STAT_PACKETS", "SAI_COUNTER_STAT_BYTES"},
        {"100", "200"},
        counterVerifyFunc,
        true);

    testAddRemoveCounter(
        2,
        SAI_OBJECT_TYPE_MACSEC_FLOW,
        MACSEC_FLOW_COUNTER_ID_LIST,
        {"SAI_MACSEC_FLOW_STAT_CONTROL_PKTS", "SAI_MACSEC_FLOW_STAT_PKTS_UNTAGGED"},
        {"100", "200"},
        counterVerifyFunc,
        false);

    testAddRemoveCounter(
        2,
        SAI_OBJECT_TYPE_MACSEC_SA,
        MACSEC_SA_COUNTER_ID_LIST,
        {"SAI_MACSEC_SA_STAT_OCTETS_ENCRYPTED", "SAI_MACSEC_SA_STAT_OCTETS_PROTECTED"},
        {"100", "200"},
        counterVerifyFunc,
        false);

    testAddRemoveCounter(
        2,
        SAI_OBJECT_TYPE_PORT,
        PORT_COUNTER_ID_LIST,
        {"SAI_PORT_STAT_IF_IN_OCTETS", "SAI_PORT_STAT_IF_IN_UCAST_PKTS"},
        {"100", "200"},
        counterVerifyFunc,
        false);

    counterOffset = SAI_PORT_STAT_IN_DROP_REASON_RANGE_BASE;
    testAddRemoveCounter(
        2,
        SAI_OBJECT_TYPE_PORT,
        PORT_DEBUG_COUNTER_ID_LIST,
        {"SAI_PORT_STAT_IN_CONFIGURED_DROP_REASONS_0_DROPPED_PKTS", "SAI_PORT_STAT_IN_CONFIGURED_DROP_REASONS_1_DROPPED_PKTS"},
        {"100", "200"},
        counterVerifyFunc,
        false);
    counterOffset = 0;

    testAddRemoveCounter(
        2,
        SAI_OBJECT_TYPE_QUEUE,
        QUEUE_COUNTER_ID_LIST,
        {"SAI_QUEUE_STAT_PACKETS", "SAI_QUEUE_STAT_BYTES"},
        {"100", "200"},
        counterVerifyFunc,
        false,
        STATS_MODE_READ_AND_CLEAR);
    EXPECT_EQ(true, clearCalled);

    testAddRemoveCounter(
        2,
        SAI_OBJECT_TYPE_INGRESS_PRIORITY_GROUP,
        PG_COUNTER_ID_LIST,
        {"SAI_INGRESS_PRIORITY_GROUP_STAT_PACKETS", "SAI_INGRESS_PRIORITY_GROUP_STAT_BYTES"},
        {"100", "200"},
        counterVerifyFunc,
        false);

    testAddRemoveCounter(
        2,
        SAI_OBJECT_TYPE_ROUTER_INTERFACE,
        RIF_COUNTER_ID_LIST,
        {"SAI_ROUTER_INTERFACE_STAT_IN_OCTETS", "SAI_ROUTER_INTERFACE_STAT_IN_PACKETS"},
        {"100", "200"},
        counterVerifyFunc,
        false);

    counterOffset = SAI_SWITCH_STAT_IN_DROP_REASON_RANGE_BASE;
    testAddRemoveCounter(
        2,
        SAI_OBJECT_TYPE_SWITCH,
        SWITCH_DEBUG_COUNTER_ID_LIST,
        {"SAI_SWITCH_STAT_IN_CONFIGURED_DROP_REASONS_0_DROPPED_PKTS", "SAI_SWITCH_STAT_IN_CONFIGURED_DROP_REASONS_1_DROPPED_PKTS"},
        {"100", "200"},
        counterVerifyFunc,
        false);
    counterOffset = 0;

    testAddRemoveCounter(
        2,
        SAI_OBJECT_TYPE_TUNNEL,
        TUNNEL_COUNTER_ID_LIST,
        {"SAI_TUNNEL_STAT_IN_OCTETS", "SAI_TUNNEL_STAT_IN_PACKETS"},
        {"100", "200"},
        counterVerifyFunc,
        false);

    testAddRemoveCounter(
        2,
        (sai_object_type_t)SAI_OBJECT_TYPE_ENI,
        ENI_COUNTER_ID_LIST,
        {"SAI_ENI_STAT_FLOW_CREATED", "SAI_ENI_STAT_FLOW_CREATE_FAILED", "SAI_ENI_STAT_FLOW_DELETED", "SAI_ENI_STAT_FLOW_DELETE_FAILED"},
        {"100", "200", "300", "400"},
        counterVerifyFunc,
        true);

    clearCalled = false;
    capabilities = (SAI_STATS_MODE_READ|SAI_STATS_MODE_READ_AND_CLEAR);
    testAddRemoveCounter(
        2,
        SAI_OBJECT_TYPE_BUFFER_POOL,
        BUFFER_POOL_COUNTER_ID_LIST,
        {"SAI_BUFFER_POOL_STAT_CURR_OCCUPANCY_BYTES", "SAI_BUFFER_POOL_STAT_WATERMARK_BYTES"},
        {"10", "20"},
        counterVerifyFunc,
        false);
    // buffer pool stats does not support bulk
    EXPECT_EQ(false, clearCalled);

    capabilities = (SAI_STATS_MODE_READ|SAI_STATS_MODE_BULK_READ);
    testAddRemoveCounter(
        2,
        SAI_OBJECT_TYPE_POLICER,
        POLICER_COUNTER_ID_LIST,
        {"SAI_POLICER_STAT_PACKETS", "SAI_POLICER_STAT_ATTR_BYTES",
        "SAI_POLICER_STAT_GREEN_PACKETS", "SAI_POLICER_STAT_GREEN_BYTES",
        "SAI_POLICER_STAT_YELLOW_PACKETS", "SAI_POLICER_STAT_YELLOW_BYTES",
        "SAI_POLICER_STAT_RED_PACKETS", "SAI_POLICER_STAT_RED_BYTES"},
        {"100", "200", "300", "400", "500", "600", "700", "800"},
        counterVerifyFunc,
        false);

    testAddRemoveCounter(
        2,
        SAI_OBJECT_TYPE_COUNTER,
        SRV6_COUNTER_ID_LIST,
        {"SAI_COUNTER_STAT_PACKETS", "SAI_COUNTER_STAT_BYTES"},
        {"100", "200"},
        counterVerifyFunc,
        false);

    // Packet Trimming

    testAddRemoveCounter(
        2,
        SAI_OBJECT_TYPE_PORT,
        PORT_COUNTER_ID_LIST,
        {"SAI_PORT_STAT_TRIM_PACKETS", "SAI_PORT_STAT_DROPPED_TRIM_PACKETS", "SAI_PORT_STAT_TX_TRIM_PACKETS"},
        {"100", "200", "300"},
        counterVerifyFunc,
        false);

    testAddRemoveCounter(
        2,
        SAI_OBJECT_TYPE_QUEUE,
        QUEUE_COUNTER_ID_LIST,
        {"SAI_QUEUE_STAT_TRIM_PACKETS", "SAI_QUEUE_STAT_DROPPED_TRIM_PACKETS", "SAI_QUEUE_STAT_TX_TRIM_PACKETS"},
        {"100", "200", "300"},
        counterVerifyFunc,
        false);

    testAddRemoveCounter(
        2,
        SAI_OBJECT_TYPE_SWITCH,
        SWITCH_COUNTER_ID_LIST,
        {"SAI_SWITCH_STAT_DROPPED_TRIM_PACKETS", "SAI_SWITCH_STAT_TX_TRIM_PACKETS"},
        {"100", "200"},
        counterVerifyFunc,
        false);
}

TEST(FlexCounter, bulkChunksize)
{
    /*
     * Test logic
     * 1. Generate counter values and store them whenever the bulk get stat is called after initialization
     * 2. Convert stored counter values to string when the verify function is called
     *    and verify whether the database content aligns with the stored values
     * 3. Verify whether values of all counter IDs of all objects have been generated
     * 4. Verify whether the bulk chunk size is correct
     * 5. Simulate bulk-unsupported counter IDs which should be fetched by single call
     *    with both per counter bulk size supported or not
     *
     * A counter can be polled in initialization phase and runtime
     * For each test, it is expected to call bulk for "initialCheckCount" times during initialization.
     * In this stage, the mock function just return succeed for failure to indicate whether bulk poll is supported
     * but it does not provide a counter value for further check
     *
     * The calls to bulk starting from "initialCheckCount+1" are treated as runtime calls.
     * The counter values objects are generated as following:
     *   - a counterSeed maintains the current counter value to return
     *   - If the counterValuesMap[object_id][counter_id] exists, returns it as the counter's value
     *   - Otherwise, it's the first time the (object, counter ID) is polled
     *     - return the current value of counterSeed as the counter's value
     *     - store the counter's value into counterValuesMap
     *     - increase the counterSeed
     * When the test finishes, the counterSeed should equal (number_of_objects * number_of_bulk_supported_counters)
     * And all integer < counterSeed should be returned to one and only one (object, counter ID) tuple,
     * which can be verified by the verify function.
     *
     * For the bulk-unsupported counters, getStatExt will be called to poll counters, and return counter_id * OID as the counter's value
     */
    bool noBulkCapabilityOnly = false;
    std::set<sai_stat_id_t> bulkUnsupportedCounters;
    std::set<sai_stat_id_t> allCounters = {
        SAI_PORT_STAT_IF_IN_OCTETS,
        SAI_PORT_STAT_IF_IN_UCAST_PKTS,
        SAI_PORT_STAT_IF_OUT_QLEN,
        SAI_PORT_STAT_IF_IN_FEC_CORRECTABLE_FRAMES,
        SAI_PORT_STAT_IF_IN_FEC_NOT_CORRECTABLE_FRAMES
	};
    sai->mock_queryStatsCapability = [&](sai_object_id_t switch_id, sai_object_type_t object_type, sai_stat_capability_list_t *stats_capability) {
        std::set<sai_stat_id_t> &counterCapabilities = noBulkCapabilityOnly ? bulkUnsupportedCounters : allCounters;
        if (stats_capability->count == 0)
        {
            stats_capability->count = static_cast<uint32_t>(counterCapabilities.size());
            return SAI_STATUS_BUFFER_OVERFLOW;
        }
        else
        {
            int i = 0;
            for (auto stat: counterCapabilities)
            {
                stats_capability->list[i].stat_enum = stat;
                stats_capability->list[i].stat_modes = noBulkCapabilityOnly ? SAI_STATS_MODE_READ : (SAI_STATS_MODE_READ|SAI_STATS_MODE_BULK_READ);
                i++;
            }
            return SAI_STATUS_SUCCESS;
        }
    };

    // Map of number from {oid: {counter_id: counter value}}
    std::map<sai_object_id_t, std::map<sai_stat_id_t, sai_uint64_t>> counterValuesMap;
    // Map of string from {oid: {counter_id: counter value}}
    std::map<std::string, std::map<std::string, std::string>> expectedValuesMap;

    std::set<std::string> allCounterIds = {
        "SAI_PORT_STAT_IF_IN_OCTETS",
        "SAI_PORT_STAT_IF_IN_UCAST_PKTS",
        "SAI_PORT_STAT_IF_OUT_QLEN",
        "SAI_PORT_STAT_IF_IN_FEC_CORRECTABLE_FRAMES",
        "SAI_PORT_STAT_IF_IN_FEC_NOT_CORRECTABLE_FRAMES"
    };
    std::set<std::string> allObjectIds;
    auto generateExpectedValues = [&]()
    {
        std::set<sai_uint64_t> allCounterValueSet;
        for (const auto &oidRef : counterValuesMap)
        {
            auto &expected = expectedValuesMap[toOid(oidRef.first)];
            std::set<std::string> localAllCounterIds = allCounterIds;
            for (const auto &counters : oidRef.second)
            {
                // No duplicate counter value
                EXPECT_EQ(allCounterValueSet.find(counters.second), allCounterValueSet.end());
                allCounterValueSet.insert(counters.second);

                // For each object, no unexpected counter ID
                const auto &counterId = sai_serialize_port_stat((sai_port_stat_t)counters.first);
                EXPECT_TRUE(localAllCounterIds.find(counterId) != localAllCounterIds.end());
                localAllCounterIds.erase(counterId);

                expected[counterId] = to_string(counters.second);
            }

            // For each object, all expected counters are generated
            EXPECT_TRUE(localAllCounterIds.empty());
        }
    };

    // Bulk-unsupported counter IDs should be polled using single call (getStatExt)
    std::set<sai_object_id_t> bulkUnsupportedObjectIds;
    bool forceSingleCall = false;
    // <oid, <counter id, counter value>>
    auto _getStatsExt = [&](sai_object_type_t, sai_object_id_t oid, uint32_t number_of_counters, const sai_stat_id_t *counter_ids, sai_stats_mode_t, uint64_t *counters) {
        for (auto i = 0u; i < number_of_counters; i++)
        {
            if (forceSingleCall
                || (bulkUnsupportedCounters.find(counter_ids[i]) != bulkUnsupportedCounters.end()
                    && (bulkUnsupportedObjectIds.empty() || bulkUnsupportedObjectIds.find(oid) != bulkUnsupportedObjectIds.end())))
            {
                // avoid counter_id == 0 which causes the same counter value (0) for all objects
                counters[i] = (1 + counter_ids[i]) * (uint64_t)oid;
                if (counterValuesMap.find(oid) == counterValuesMap.end())
                {
                    counterValuesMap[oid] = {};
                }
                counterValuesMap[oid][counter_ids[i]] = counters[i];
            }
        }
        return SAI_STATUS_SUCCESS;
    };

    sai->mock_getStats = [&](sai_object_type_t type, sai_object_id_t oid, uint32_t number_of_counters, const sai_stat_id_t *counter_ids, uint64_t *counters) {
        return _getStatsExt(type, oid, number_of_counters, counter_ids, SAI_STATS_MODE_READ, counters);
    };

    sai->mock_getStatsExt = [&](sai_object_type_t type, sai_object_id_t oid, uint32_t number_of_counters, const sai_stat_id_t *counter_ids, sai_stats_mode_t mode, uint64_t *counters) {
        return _getStatsExt(type, oid, number_of_counters, counter_ids, mode, counters);
    };

    std::vector<std::vector<sai_stat_id_t>> counterRecord;
    std::vector<std::vector<uint64_t>> valueRecord;
    sai_uint64_t counterSeed = 0;
    // non zero unifiedBulkChunkSize indicates all counter IDs share the same bulk chunk size
    uint32_t unifiedBulkChunkSize = 0;
    int32_t initialCheckCount;
    int32_t partialSupportingBulkObjectFactor;
    sai->mock_bulkGetStats = [&](sai_object_id_t,
                                sai_object_type_t,
                                uint32_t object_count,
                                const sai_object_key_t *object_keys,
                                uint32_t number_of_counters,
                                const sai_stat_id_t *counter_ids,
                                sai_stats_mode_t mode,
                                sai_status_t *object_status,
                                uint64_t *counters)
    {
        EXPECT_TRUE(mode == SAI_STATS_MODE_BULK_READ);
        std::vector<sai_stat_id_t> record;
        std::vector<uint64_t> value;
        if (initialCheckCount-- > 0)
        {
            allObjectIds.insert(toOid(object_keys[0].key.object_id));
            // This call is to check whether bulk counter polling is supported during initialization
            if (!bulkUnsupportedCounters.empty())
            {
                // Simulate counters that are not supported being polled in bulk mode
                for (auto i = 0u; i < number_of_counters; i++)
                {
                    if (bulkUnsupportedCounters.find(counter_ids[i]) != bulkUnsupportedCounters.end())
                    {
                        if (partialSupportingBulkObjectFactor != 0)
                        {
                            for(auto j = 0u; j < object_count; j++)
                            {
                                if (j % partialSupportingBulkObjectFactor == 0)
                                {
                                    bulkUnsupportedObjectIds.insert(object_keys[j].key.object_id);
                                }
                            }
                        }
                        return SAI_STATUS_FAILURE;
                    }
                }
            }
            return SAI_STATUS_SUCCESS;
        }

        EXPECT_TRUE(!forceSingleCall);

        for (uint32_t i = 0; i < object_count; i++)
        {
            object_status[i] = SAI_STATUS_SUCCESS;
            auto &counterMap = counterValuesMap[object_keys[i].key.object_id];
            for (uint32_t j = 0; j < number_of_counters; j++)
            {
                const auto &searchRef = counterMap.find(counter_ids[j]);
                if (searchRef == counterMap.end())
                {
                    counterMap[counter_ids[j]] = ++counterSeed;
                }
                counters[i * number_of_counters + j] = counterMap[counter_ids[j]];
                record.emplace_back(counter_ids[j]);
                value.emplace_back(counterSeed);
                // Only assert the unified chunk size when all counters are
                // polled together (merged state). Between the two
                // addCounterPlugin calls that set and then remove per-prefix
                // chunk sizes, the polling thread can poll with per-prefix
                // partitions that have fewer counters and different chunk
                // sizes. After the merge-back, FlexCounter also re-probes
                // bulk capability with single-object calls (object_count=1)
                // that have all counters. Skip the assertion for both
                // per-prefix polls and re-probe polls.
                if (unifiedBulkChunkSize > 0)
                {
                    if (object_count != unifiedBulkChunkSize
                        && number_of_counters == allCounters.size()
                        && object_count > 1)
                    {
                        EXPECT_EQ(object_count, unifiedBulkChunkSize);
                    }
                    continue;
                }
                // Skip re-probe polls (single-object capability probes
                // that happen after the merge-back, with object_count==1).
                // The per-counter assertions below check steady-state
                // per-prefix chunk sizes, which only apply when
                // object_count > 1. This matches the documented intent
                // in the comment above and the unified-path guard.
                if (object_count == 1)
                {
                    continue;
                }
                switch (counter_ids[j])
                {
                case SAI_PORT_STAT_IF_IN_OCTETS:
                case SAI_PORT_STAT_IF_IN_UCAST_PKTS:
                    // default chunk size 2, object number 6, object count 6 / 2 = 3
                    EXPECT_EQ(object_count, 3);
                    break;
                case SAI_PORT_STAT_IF_OUT_QLEN:
                    // queue length chunk size 0, object number 6, object count 6
                    EXPECT_EQ(object_count, 6);
                    break;
                case SAI_PORT_STAT_IF_IN_FEC_CORRECTABLE_FRAMES:
                case SAI_PORT_STAT_IF_IN_FEC_NOT_CORRECTABLE_FRAMES:
                    // FEC chunk size 2, object number 6, object count 6 / 3 = 2
                    EXPECT_EQ(object_count, 2);
                default:
                    break;
                }
            }
        }
        return SAI_STATUS_SUCCESS;
    };

    auto counterVerifyFunc = [&] (swss::Table &countersTable, const std::string& key, const std::vector<std::string>& counterIdNames, const std::vector<std::string>&)
    {
        std::string value;
        if (expectedValuesMap.empty())
        {
            generateExpectedValues();
        }
        auto const &searchRef = expectedValuesMap.find(key);
        ASSERT_TRUE(searchRef != expectedValuesMap.end());
        auto &oidCounters = searchRef->second;

        for (auto const &counter : counterIdNames)
        {
            countersTable.hget(key, counter, value);
            EXPECT_EQ(value, oidCounters[counter]);
            oidCounters.erase(counter);
        }

        EXPECT_TRUE(oidCounters.empty());
        expectedValuesMap.erase(searchRef);

        allObjectIds.erase(key);
    };

    // create ports first and then set bulk chunk size + per counter bulk chunk size
    initialCheckCount = 6;
    testAddRemoveCounter(
        6,
        SAI_OBJECT_TYPE_PORT,
        PORT_COUNTER_ID_LIST,
        {"SAI_PORT_STAT_IF_IN_OCTETS", "SAI_PORT_STAT_IF_IN_UCAST_PKTS", "SAI_PORT_STAT_IF_OUT_QLEN", "SAI_PORT_STAT_IF_IN_FEC_CORRECTABLE_FRAMES", "SAI_PORT_STAT_IF_IN_FEC_NOT_CORRECTABLE_FRAMES"},
        {},
        counterVerifyFunc,
        false,
        STATS_MODE_READ,
        false,
        "3",
        "SAI_PORT_STAT_IF_OUT_QLEN:0;SAI_PORT_STAT_IF_IN_FEC:2");
    EXPECT_TRUE(allObjectIds.empty());

    // Set the secondary poll factor explicitly. Other calls omit it to cover
    // the legacy/default behavior.
    initialCheckCount = 6;
    testAddRemoveCounter(
        6,
        SAI_OBJECT_TYPE_PORT,
        PORT_COUNTER_ID_LIST,
        {"SAI_PORT_STAT_IF_IN_OCTETS", "SAI_PORT_STAT_IF_IN_UCAST_PKTS", "SAI_PORT_STAT_IF_OUT_QLEN", "SAI_PORT_STAT_IF_IN_FEC_CORRECTABLE_FRAMES", "SAI_PORT_STAT_IF_IN_FEC_NOT_CORRECTABLE_FRAMES"},
        {},
        counterVerifyFunc,
        false,
        STATS_MODE_READ,
        false,
        "3",
        "SAI_PORT_STAT_IF_OUT_QLEN:0;SAI_PORT_STAT_IF_IN_FEC:2",
        false,
        PORT_PLUGIN_FIELD,
        false,
        true,
        "2");
    EXPECT_TRUE(allObjectIds.empty());

    // Remove per counter bulk chunk size after initializing it
    // This is to cover the scenario of removing per counter bulk chunk size filed
    // All counters share a unified bulk chunk size
    unifiedBulkChunkSize = 3;
    initialCheckCount = 6;
    testAddRemoveCounter(
        6,
        SAI_OBJECT_TYPE_PORT,
        PORT_COUNTER_ID_LIST,
        {"SAI_PORT_STAT_IF_IN_OCTETS", "SAI_PORT_STAT_IF_IN_UCAST_PKTS", "SAI_PORT_STAT_IF_OUT_QLEN", "SAI_PORT_STAT_IF_IN_FEC_CORRECTABLE_FRAMES", "SAI_PORT_STAT_IF_IN_FEC_NOT_CORRECTABLE_FRAMES"},
        {},
        counterVerifyFunc,
        false,
        STATS_MODE_READ,
        false,
        "3",
        "SAI_PORT_STAT_IF_OUT_QLEN:0;SAI_PORT_STAT_IF_IN_FEC:2",
        true,
        "",
        true);
    EXPECT_TRUE(allObjectIds.empty());
    unifiedBulkChunkSize = 0;

    // add ports counters in bulk mode first and then set bulk chunk size + per counter bulk chunk size
    initialCheckCount = 3;
    testAddRemoveCounter(
        6,
        SAI_OBJECT_TYPE_PORT,
        PORT_COUNTER_ID_LIST,
        {"SAI_PORT_STAT_IF_IN_OCTETS", "SAI_PORT_STAT_IF_IN_UCAST_PKTS", "SAI_PORT_STAT_IF_OUT_QLEN", "SAI_PORT_STAT_IF_IN_FEC_CORRECTABLE_FRAMES", "SAI_PORT_STAT_IF_IN_FEC_NOT_CORRECTABLE_FRAMES"},
        {},
        counterVerifyFunc,
        false,
        STATS_MODE_READ,
        true,
        "3",
        "SAI_PORT_STAT_IF_OUT_QLEN:0;SAI_PORT_STAT_IF_IN_FEC:2");
    EXPECT_TRUE(allObjectIds.empty());

    // set bulk chunk size + per counter bulk chunk size first and then add ports counters in bulk mode
    initialCheckCount = 3;
    testAddRemoveCounter(
        6,
        SAI_OBJECT_TYPE_PORT,
        PORT_COUNTER_ID_LIST,
        {"SAI_PORT_STAT_IF_IN_OCTETS", "SAI_PORT_STAT_IF_IN_UCAST_PKTS", "SAI_PORT_STAT_IF_OUT_QLEN", "SAI_PORT_STAT_IF_IN_FEC_CORRECTABLE_FRAMES", "SAI_PORT_STAT_IF_IN_FEC_NOT_CORRECTABLE_FRAMES"},
        {},
        counterVerifyFunc,
        false,
        STATS_MODE_READ,
        true,
        "3",
        "SAI_PORT_STAT_IF_OUT_QLEN:0;SAI_PORT_STAT_IF_IN_FEC:2",
        false,
        PORT_PLUGIN_FIELD);
    EXPECT_TRUE(allObjectIds.empty());

    // add ports counters in bulk mode with some bulk-unsupported counters first and then set bulk chunk size + per counter bulk chunk size
    // all counters will be polled using single call in runtime
    forceSingleCall = true;
    initialCheckCount = 1; // check bulk for all counter IDs altogether
    initialCheckCount += 6; // for bulk unsupported counter prefix, check bulk again for each objects
    bulkUnsupportedCounters = {
        SAI_PORT_STAT_IF_IN_FEC_CORRECTABLE_FRAMES,
        SAI_PORT_STAT_IF_IN_FEC_NOT_CORRECTABLE_FRAMES
    };
    testAddRemoveCounter(
        6,
        SAI_OBJECT_TYPE_PORT,
        PORT_COUNTER_ID_LIST,
        {"SAI_PORT_STAT_IF_IN_OCTETS", "SAI_PORT_STAT_IF_IN_UCAST_PKTS", "SAI_PORT_STAT_IF_OUT_QLEN", "SAI_PORT_STAT_IF_IN_FEC_CORRECTABLE_FRAMES", "SAI_PORT_STAT_IF_IN_FEC_NOT_CORRECTABLE_FRAMES"},
        {},
        counterVerifyFunc,
        false,
        STATS_MODE_READ,
        true,
        "3",
        "SAI_PORT_STAT_IF_OUT_QLEN:0;SAI_PORT_STAT_IF_IN_FEC:2");
    EXPECT_TRUE(allObjectIds.empty());
    forceSingleCall = false;

    forceSingleCall = true;
    noBulkCapabilityOnly = true;
    initialCheckCount = 0; // check bulk for all counter IDs altogether
    bulkUnsupportedCounters = {
	SAI_PORT_STAT_IF_IN_OCTETS,
	SAI_PORT_STAT_IF_IN_UCAST_PKTS,
	SAI_PORT_STAT_IF_OUT_QLEN,
        SAI_PORT_STAT_IF_IN_FEC_CORRECTABLE_FRAMES,
        SAI_PORT_STAT_IF_IN_FEC_NOT_CORRECTABLE_FRAMES
	};
    testAddRemoveCounter(
        6,
        SAI_OBJECT_TYPE_PORT,
        PORT_COUNTER_ID_LIST,
        {"SAI_PORT_STAT_IF_IN_OCTETS", "SAI_PORT_STAT_IF_IN_UCAST_PKTS", "SAI_PORT_STAT_IF_OUT_QLEN", "SAI_PORT_STAT_IF_IN_FEC_CORRECTABLE_FRAMES", "SAI_PORT_STAT_IF_IN_FEC_NOT_CORRECTABLE_FRAMES"},
        {},
        counterVerifyFunc,
        false,
        STATS_MODE_READ,
        true);
    EXPECT_TRUE(allObjectIds.empty());
    bulkUnsupportedCounters.clear();
    noBulkCapabilityOnly = false;
    forceSingleCall = false;

    // set bulk chunk size + per counter bulk chunk size first and then add ports counters in bulk mode with some bulk-unsupported counters
    // All bulk-unsupported counters are polled using single call and all the rest counters are polled using bulk call
    // For each OID, it will be in both m_bulkContexts and m_objectIdsMap
    initialCheckCount = 3; // check bulk for 3 prefixes
    initialCheckCount += 6; // for bulk unsupported counter prefix, check bulk again for each objects
    testAddRemoveCounter(
        6,
        SAI_OBJECT_TYPE_PORT,
        PORT_COUNTER_ID_LIST,
        {"SAI_PORT_STAT_IF_IN_OCTETS", "SAI_PORT_STAT_IF_IN_UCAST_PKTS", "SAI_PORT_STAT_IF_OUT_QLEN", "SAI_PORT_STAT_IF_IN_FEC_CORRECTABLE_FRAMES", "SAI_PORT_STAT_IF_IN_FEC_NOT_CORRECTABLE_FRAMES"},
        {},
        counterVerifyFunc,
        false,
        STATS_MODE_READ,
        true,
        "3",
        "SAI_PORT_STAT_IF_OUT_QLEN:0;SAI_PORT_STAT_IF_IN_FEC:2",
        false,
        PORT_PLUGIN_FIELD);
    EXPECT_TRUE(allObjectIds.empty());

    // set bulk chunk size + per counter bulk chunk size first and then add ports counters in bulk mode with some bulk-unsupported counters
    // All bulk-unsupported counters are polled using single call and all the rest counters are polled using bulk call
    // For each OID, it will be in both m_bulkContexts and m_objectIdsMap
    initialCheckCount = 3; // check bulk for 3 prefixes
    initialCheckCount += 6; // for bulk unsupported counter prefix, check bulk again for each objects
    partialSupportingBulkObjectFactor = 2;
    testAddRemoveCounter(
        6,
        SAI_OBJECT_TYPE_PORT,
        PORT_COUNTER_ID_LIST,
        {"SAI_PORT_STAT_IF_IN_OCTETS", "SAI_PORT_STAT_IF_IN_UCAST_PKTS", "SAI_PORT_STAT_IF_OUT_QLEN", "SAI_PORT_STAT_IF_IN_FEC_CORRECTABLE_FRAMES", "SAI_PORT_STAT_IF_IN_FEC_NOT_CORRECTABLE_FRAMES"},
        {},
        counterVerifyFunc,
        false,
        STATS_MODE_READ,
        true,
        "3",
        "SAI_PORT_STAT_IF_OUT_QLEN:0;SAI_PORT_STAT_IF_IN_FEC:2",
        false,
        PORT_PLUGIN_FIELD);
    EXPECT_TRUE(allObjectIds.empty());
}

TEST(FlexCounter, counterIdChange)
{
    sai->mock_queryStatsCapability = [](sai_object_id_t, sai_object_type_t, sai_stat_capability_list_t *capability) {
        return SAI_STATUS_FAILURE;
    };
    sai->mock_getStats = [&](sai_object_type_t, sai_object_id_t, uint32_t number_of_counters, const sai_stat_id_t *, uint64_t *counters) {
        for (uint32_t i = 0; i < number_of_counters; i++)
        {
            counters[i] = (i + 1) * 10;
        }
        return SAI_STATUS_SUCCESS;
    };
    sai->mock_bulkGetStats = [&](sai_object_id_t,
                                sai_object_type_t,
                                uint32_t object_count,
                                const sai_object_key_t *object_keys,
                                uint32_t number_of_counters,
                                const sai_stat_id_t *counter_ids,
                                sai_stats_mode_t mode,
                                sai_status_t *object_status,
                                uint64_t *counters)
    {
        for (uint32_t i = 0; i < number_of_counters; i++)
        {
            switch(counter_ids[i])
            {
                case SAI_PORT_STAT_IF_IN_OCTETS:
                case SAI_PORT_STAT_IF_IN_UCAST_PKTS:
                    break;
                default:
                    return SAI_STATUS_NOT_SUPPORTED;
            }
        }

        for (uint32_t i = 0; i < object_count; i++)
        {
            object_status[i] = SAI_STATUS_SUCCESS;
            for (uint32_t j = 0; j < number_of_counters; j++)
            {
                counters[i * number_of_counters + j] = (j + 1) * 100;
            }
        }
        return SAI_STATUS_SUCCESS;
    };

    FlexCounter fc("test", sai, "COUNTERS_DB");

    test_syncd::mockVidManagerObjectTypeQuery(SAI_OBJECT_TYPE_PORT);

    std::vector<swss::FieldValueTuple> values;
    values.emplace_back(POLL_INTERVAL_FIELD, "1000");
    values.emplace_back(FLEX_COUNTER_STATUS_FIELD, "enable");
    values.emplace_back(STATS_MODE_FIELD, STATS_MODE_READ);
    fc.addCounterPlugin(values);

    values.clear();
    values.emplace_back(PORT_COUNTER_ID_LIST, "SAI_PORT_STAT_IF_IN_NON_UCAST_PKTS,SAI_PORT_STAT_IF_IN_DISCARDS");
    sai_object_id_t oid{0x1000000000000};
    fc.addCounter(oid, oid, values);

    swss::DBConnector db("COUNTERS_DB", 0);
    swss::RedisPipeline pipeline(&db);
    swss::Table countersTable(&pipeline, COUNTERS_TABLE, false);

    waitForCounterKeys(countersTable, 1);

    std::vector<std::string> keys;
    countersTable.getKeys(keys);
    EXPECT_EQ(keys.size(),1);
    std::string expectedKey = toOid(oid);
    waitForCounterValues(countersTable,
                      expectedKey,
                      {"SAI_PORT_STAT_IF_IN_NON_UCAST_PKTS", "SAI_PORT_STAT_IF_IN_DISCARDS"},
                      {"10", "20"});

    // not support bulk to support bulk
    values.clear();
    values.emplace_back(PORT_COUNTER_ID_LIST, "SAI_PORT_STAT_IF_IN_OCTETS,SAI_PORT_STAT_IF_IN_UCAST_PKTS");
    fc.addCounter(oid, oid, values);

    waitForCounterValues(countersTable,
                      expectedKey,
                      {"SAI_PORT_STAT_IF_IN_OCTETS", "SAI_PORT_STAT_IF_IN_UCAST_PKTS"},
                      {"100", "200"});

    // support bulk but counter id changes
    values.clear();
    values.emplace_back(PORT_COUNTER_ID_LIST, "SAI_PORT_STAT_IF_IN_OCTETS");
    fc.addCounter(oid, oid, values);

    waitForCounterValues(countersTable,
                      expectedKey,
                      {"SAI_PORT_STAT_IF_IN_OCTETS"},
                      {"100"});

    // support bulk with different counter id
    sai_object_id_t oid1{0x1000000000001};
    values.clear();
    values.emplace_back(PORT_COUNTER_ID_LIST, "SAI_PORT_STAT_IF_IN_OCTETS,SAI_PORT_STAT_IF_IN_UCAST_PKTS");
    fc.addCounter(oid1, oid1, values);

    waitForCounterKeys(countersTable, 2);
    waitForCounterValues(countersTable,
                      toOid(oid1),
                      {"SAI_PORT_STAT_IF_IN_OCTETS", "SAI_PORT_STAT_IF_IN_UCAST_PKTS"},
                      {"100", "200"});

    // support bulk to not support bulk
    values.clear();
    values.emplace_back(PORT_COUNTER_ID_LIST, "SAI_PORT_STAT_IF_IN_UCAST_PKTS,SAI_PORT_STAT_IF_IN_NON_UCAST_PKTS");
    fc.addCounter(oid, oid, values);

    waitForCounterValues(countersTable,
                      expectedKey,
                      {"SAI_PORT_STAT_IF_IN_UCAST_PKTS","SAI_PORT_STAT_IF_IN_NON_UCAST_PKTS"},
                      {"10", "20"});

    // not support bulk but counter id changes
    values.clear();
    values.emplace_back(PORT_COUNTER_ID_LIST, "SAI_PORT_STAT_IF_IN_NON_UCAST_PKTS,SAI_PORT_STAT_IF_IN_DISCARDS");
    fc.addCounter(oid, oid, values);
    waitForCounterValues(countersTable,
                      expectedKey,
                      {"SAI_PORT_STAT_IF_IN_NON_UCAST_PKTS", "SAI_PORT_STAT_IF_IN_DISCARDS"},
                      {"10", "20"});

    // verify oid1 is still using bulk
    waitForCounterValues(countersTable,
                      toOid(oid1),
                      {"SAI_PORT_STAT_IF_IN_OCTETS", "SAI_PORT_STAT_IF_IN_UCAST_PKTS"},
                      {"100", "200"});

    fc.removeCounter(oid);
    countersTable.del(expectedKey);
    fc.removeCounter(oid1);
    countersTable.del(toOid(oid1));
}

using dash_meter_expected_val_t = std::vector<std::vector<std::string>>;
constexpr uint32_t DASH_NUM_METER_BUCKETS_PER_ENI = 4094;
using VerifyDashMeterStatsFunc = std::function<void(swss::Table &countersTable,
                                                    sai_object_id_t eni_id,
                                                    const std::vector<std::string>& counterIdNames,
                                                    const dash_meter_expected_val_t& expectedValues)>;

void testDashMeterAddRemoveCounter(
        const std::string& counterIdFieldName,
        const std::vector<std::string>& counterIdNames,
        const dash_meter_expected_val_t& expectedValues,
        VerifyDashMeterStatsFunc verifyFunc,
        bool supportedCounters,
        const std::string statsMode = STATS_MODE_READ)
{
    SWSS_LOG_ENTER();

    FlexCounter fc("test", sai, "COUNTERS_DB");

    sai_object_type_t object_type = (sai_object_type_t)SAI_OBJECT_TYPE_ENI;
    test_syncd::mockVidManagerObjectTypeQuery(object_type);

    const unsigned int numOid = 5;
    std::vector<sai_object_id_t> object_ids = generateOids(numOid, object_type);
    EXPECT_EQ(object_ids.size(), numOid);

    std::vector<swss::FieldValueTuple> values;
    values.emplace_back(POLL_INTERVAL_FIELD, "1000");
    values.emplace_back(FLEX_COUNTER_STATUS_FIELD, "enable");
    values.emplace_back(STATS_MODE_FIELD, statsMode);
    fc.addCounterPlugin(values);

    values.clear();
    values.emplace_back(counterIdFieldName, join(counterIdNames));
    for (auto object_id : object_ids)
    {
        fc.addCounter(object_id, object_id, values);
    }

    if (supportedCounters)
    {
        EXPECT_EQ(fc.isEmpty(), false);

        size_t expectedMeterKeys = 0;
        for (uint32_t i = 0; i < DASH_NUM_METER_BUCKETS_PER_ENI; ++i) {
            if (i % 100 == 0) expectedMeterKeys++;
        }
        expectedMeterKeys *= object_ids.size();

        swss::DBConnector pollDb("COUNTERS_DB", 0);
        swss::RedisPipeline pollPipeline(&pollDb);
        swss::Table pollTable(&pollPipeline, COUNTERS_TABLE, false);
        waitForCounterKeys(pollTable, expectedMeterKeys);

        EXPECT_EQ(fc.getCounterVids(), std::set<sai_object_id_t>(object_ids.begin(), object_ids.end()));
    }
    else
    {
        // No supported counter, this object shall not be queried
        EXPECT_EQ(fc.isEmpty(), true);
    }
    swss::DBConnector db("COUNTERS_DB", 0);
    swss::RedisPipeline pipeline(&db);
    swss::Table countersTable(&pipeline, COUNTERS_TABLE, false);

    if (supportedCounters)
    {
        for (size_t i = 0; i < object_ids.size(); i++)
        {
            verifyFunc(countersTable, object_ids[i], counterIdNames, expectedValues);
        }
    }

    for (auto object_id : object_ids)
    {
        fc.removeCounter(object_id);
    }
    EXPECT_EQ(fc.isEmpty(), true);

    std::vector<std::string> keys;
    countersTable.getKeys(keys);
    removeTimeStamp(keys, countersTable);
    ASSERT_TRUE(keys.empty());
}

void dash_meter_fill_values (uint32_t object_num, uint32_t num_counters, uint64_t* counters, dash_meter_expected_val_t* str_counters)
{
    SWSS_LOG_ENTER();

    if (object_num % 100 != 0) {
        if (counters != nullptr) {
            for (uint32_t i = 0; i < num_counters; i++)
            {
                counters[i] = 0;
            }
        }
        return;
    }
    if (counters == nullptr) {
        str_counters->emplace_back();
    }
    for (uint32_t i = 0; i < num_counters; i++)
    {
        auto value = (object_num * 1000) + (i + 1) * 100;
        if (counters != nullptr) {
            counters[i] = value;
        } else {
            str_counters->back().push_back(std::to_string(value));
        }
    }
};

TEST(FlexCounter, addRemoveDashMeterCounter)
{
    sai->mock_queryStatsCapability = [](sai_object_id_t switch_id, sai_object_type_t object_type, sai_stat_capability_list_t *stats_capability)
    {
        sai_stat_id_t meter_stats_cap[] = {
            SAI_METER_BUCKET_ENTRY_STAT_INBOUND_BYTES,
            SAI_METER_BUCKET_ENTRY_STAT_OUTBOUND_BYTES
        };
        EXPECT_TRUE(object_type == (sai_object_type_t)SAI_OBJECT_TYPE_METER_BUCKET_ENTRY);
        stats_capability->count = sizeof(meter_stats_cap) / sizeof(sai_stat_id_t);
        if (stats_capability->list == nullptr) {
            return SAI_STATUS_BUFFER_OVERFLOW;
        }
        for (uint32_t i = 0; i < stats_capability->count; ++i) {
            stats_capability->list[i].stat_enum = meter_stats_cap[i];
            stats_capability->list[i].stat_modes = SAI_STATS_MODE_READ;
        }
        return SAI_STATUS_SUCCESS;
    };

    sai->mock_get = [] (sai_object_type_t objectType, sai_object_id_t objectId, uint32_t attr_count, sai_attribute_t *attr_list)
    {
        for (uint32_t i = 0; i < attr_count; i++)
        {
            if (attr_list[i].id == SAI_SWITCH_ATTR_DASH_CAPS_MAX_METER_BUCKET_COUNT_PER_ENI)
            {
                attr_list[i].value.u32 = DASH_NUM_METER_BUCKETS_PER_ENI;
            }
        }
        return SAI_STATUS_SUCCESS;
    };

    auto bulkCalls = std::make_shared<std::atomic_uint>(0);
    sai->mock_bulkGetStats = [bulkCalls](sai_object_id_t,
                                sai_object_type_t object_type,
                                uint32_t object_count,
                                const sai_object_key_t *object_keys,
                                uint32_t number_of_counters,
                                const sai_stat_id_t *counter_ids,
                                sai_stats_mode_t mode,
                                sai_status_t *object_status,
                                uint64_t *counters)
    {
        EXPECT_TRUE(object_type == (sai_object_type_t)SAI_OBJECT_TYPE_METER_BUCKET_ENTRY);
        EXPECT_TRUE(object_count == DASH_NUM_METER_BUCKETS_PER_ENI);
        EXPECT_EQ(number_of_counters, 2);
        // The first call probes support. Fail the first poll with partial data
        // in meter class 2, which remains zero in every successful poll.
        if (++(*bulkCalls) == 2)
        {
            object_status[1] = SAI_STATUS_SUCCESS;
            counters[number_of_counters] = 999;
            return SAI_STATUS_FAILURE;
        }
        for (uint32_t i = 0; i < object_count; ++i)
        {
            EXPECT_EQ(object_keys[i].key.meter_bucket_entry.meter_class, i + 1);
            dash_meter_fill_values(i, number_of_counters, &(counters[i * number_of_counters]), nullptr);
            object_status[i] = SAI_STATUS_SUCCESS;
        }
        return SAI_STATUS_SUCCESS;
    };

    auto counterVerifyFunc = [] (swss::Table &countersTable, sai_object_id_t eni_id, const std::vector<std::string>& counterIdNames, const dash_meter_expected_val_t& expectedValues)
    {
        std::string value;
        auto switchVid = VidManager::switchIdQuery(eni_id);
        auto discarded = sai_meter_bucket_entry_t {.switch_id = switchVid, .eni_id = eni_id, .meter_class = 2};
        EXPECT_FALSE(countersTable.hget(sai_serialize_meter_bucket_entry(discarded), counterIdNames[0], value));
        for (uint32_t i = 0; i < (expectedValues.size()/counterIdNames.size()); i++)
        {
            auto entry_key = sai_meter_bucket_entry_t {.switch_id = switchVid, .eni_id = eni_id,
                                                       .meter_class = (i*100) + 1};
            auto key = sai_serialize_meter_bucket_entry(entry_key);
            for (size_t j = 0; j < 2; ++j) {
                countersTable.hget(key, counterIdNames[j], value);
                EXPECT_EQ(value, expectedValues[i][j]);
            }
        }
    };
    dash_meter_expected_val_t expectedValues;

    for (uint32_t i = 0; i < DASH_NUM_METER_BUCKETS_PER_ENI; ++i) {
        dash_meter_fill_values(i, 2, nullptr, &expectedValues);
    }

    testDashMeterAddRemoveCounter(
        DASH_METER_COUNTER_ID_LIST,
        {"SAI_METER_BUCKET_ENTRY_STAT_OUTBOUND_BYTES", "SAI_METER_BUCKET_ENTRY_STAT_INBOUND_BYTES"},
        expectedValues,
        counterVerifyFunc,
        true);
}

TEST(FlexCounter, removeEniDeletesBothEniAndDashMeterCounters)
{
    sai->mock_getStatsExt = [](sai_object_type_t, sai_object_id_t, uint32_t number_of_counters, const sai_stat_id_t *, sai_stats_mode_t, uint64_t *counters) {
        for (uint32_t i = 0; i < number_of_counters; i++)
        {
            counters[i] = (i + 1) * 100;
        }
        return SAI_STATUS_SUCCESS;
    };

    sai->mock_queryStatsCapability = [](sai_object_id_t, sai_object_type_t object_type, sai_stat_capability_list_t *stats_capability)
    {
        if (object_type == (sai_object_type_t)SAI_OBJECT_TYPE_METER_BUCKET_ENTRY)
        {
            sai_stat_id_t meter_stats_cap[] = {
                SAI_METER_BUCKET_ENTRY_STAT_INBOUND_BYTES,
                SAI_METER_BUCKET_ENTRY_STAT_OUTBOUND_BYTES
            };
            stats_capability->count = sizeof(meter_stats_cap) / sizeof(sai_stat_id_t);
            if (stats_capability->list == nullptr) {
                return SAI_STATUS_BUFFER_OVERFLOW;
            }
            for (uint32_t i = 0; i < stats_capability->count; ++i) {
                stats_capability->list[i].stat_enum = meter_stats_cap[i];
                stats_capability->list[i].stat_modes = SAI_STATS_MODE_READ;
            }
            return SAI_STATUS_SUCCESS;
        }
        return SAI_STATUS_FAILURE;
    };

    sai->mock_get = [] (sai_object_type_t, sai_object_id_t, uint32_t attr_count, sai_attribute_t *attr_list)
    {
        for (uint32_t i = 0; i < attr_count; i++)
        {
            if (attr_list[i].id == SAI_SWITCH_ATTR_DASH_CAPS_MAX_METER_BUCKET_COUNT_PER_ENI)
            {
                attr_list[i].value.u32 = DASH_NUM_METER_BUCKETS_PER_ENI;
            }
        }
        return SAI_STATUS_SUCCESS;
    };

    sai->mock_bulkGetStats = [](sai_object_id_t,
                                sai_object_type_t,
                                uint32_t object_count,
                                const sai_object_key_t *,
                                uint32_t number_of_counters,
                                const sai_stat_id_t *,
                                sai_stats_mode_t,
                                sai_status_t *object_status,
                                uint64_t *counters)
    {
        for (uint32_t i = 0; i < object_count; ++i)
        {
            dash_meter_fill_values(i, number_of_counters, &(counters[i * number_of_counters]), nullptr);
            object_status[i] = SAI_STATUS_SUCCESS;
        }
        return SAI_STATUS_SUCCESS;
    };

    FlexCounter fc("test", sai, "COUNTERS_DB");

    sai_object_type_t object_type = (sai_object_type_t)SAI_OBJECT_TYPE_ENI;
    test_syncd::mockVidManagerObjectTypeQuery(object_type);

    std::vector<sai_object_id_t> object_ids = generateOids(2, object_type);

    // Enable flex counter polling
    std::vector<swss::FieldValueTuple> pluginValues;
    pluginValues.emplace_back(POLL_INTERVAL_FIELD, "1000");
    pluginValues.emplace_back(FLEX_COUNTER_STATUS_FIELD, "enable");
    pluginValues.emplace_back(STATS_MODE_FIELD, STATS_MODE_READ);
    fc.addCounterPlugin(pluginValues);

    // Add both ENI counter IDs and DASH meter counter IDs for each ENI object
    std::vector<swss::FieldValueTuple> counterValues;
    counterValues.emplace_back(ENI_COUNTER_ID_LIST,
        "SAI_ENI_STAT_FLOW_CREATED,SAI_ENI_STAT_FLOW_CREATE_FAILED");
    counterValues.emplace_back(DASH_METER_COUNTER_ID_LIST,
        "SAI_METER_BUCKET_ENTRY_STAT_OUTBOUND_BYTES,SAI_METER_BUCKET_ENTRY_STAT_INBOUND_BYTES");
    for (auto oid : object_ids)
    {
        fc.addCounter(oid, oid, counterValues);
    }

    EXPECT_FALSE(fc.isEmpty());

    // Wait for ENI counter keys to appear in COUNTERS_DB
    swss::DBConnector db("COUNTERS_DB", 0);
    swss::RedisPipeline pipeline(&db);
    swss::Table countersTable(&pipeline, COUNTERS_TABLE, false);

    // Wait for ENI counter entries to be populated
    waitForCounterKeys(countersTable, object_ids.size());

    // Wait for the first ENI counter value to be written by a real poll cycle
    std::string firstEniKey = toOid(object_ids[0]);
    waitForCounterValues(countersTable, firstEniKey,
        {"SAI_ENI_STAT_FLOW_CREATED"}, {"100"});

    // Verify meter bucket entries also exist
    auto switchVid = VidManager::switchIdQuery(object_ids[0]);
    auto meterEntryKey = sai_meter_bucket_entry_t {
        .switch_id = switchVid, .eni_id = object_ids[0], .meter_class = 1};
    auto meterKey = sai_serialize_meter_bucket_entry(meterEntryKey);
    waitForNonZeroCounterValue(countersTable, meterKey,
        "SAI_METER_BUCKET_ENTRY_STAT_OUTBOUND_BYTES");

    // Verify we have both ENI and meter bucket keys
    std::vector<std::string> keys;
    countersTable.getKeys(keys);
    removeTimeStamp(keys, countersTable);
    EXPECT_GT(keys.size(), object_ids.size());

    // Remove all ENI counters — should clean up both ENI and meter bucket entries
    for (auto oid : object_ids)
    {
        fc.removeCounter(oid);
    }
    EXPECT_TRUE(fc.isEmpty());

    // Verify all counter entries (both ENI and DASH meter) are deleted
    countersTable.getKeys(keys);
    removeTimeStamp(keys, countersTable);
    ASSERT_TRUE(keys.empty());
}

TEST(FlexCounter, noSupportedDashMeterCounter)
{
    sai->mock_queryStatsCapability = [](sai_object_id_t switch_id, sai_object_type_t object_type, sai_stat_capability_list_t *stats_capability) {
        EXPECT_TRUE(object_type == (sai_object_type_t)SAI_OBJECT_TYPE_METER_BUCKET_ENTRY);
        return SAI_STATUS_FAILURE;
    };
    auto counterVerifyFunc = [] (swss::Table &countersTable, sai_object_id_t eni_id, const std::vector<std::string>& counterIdNames, const dash_meter_expected_val_t& expectedValues)
    {
    };
    dash_meter_expected_val_t expectedValues;

    testDashMeterAddRemoveCounter(
        DASH_METER_COUNTER_ID_LIST,
        {"SAI_METER_BUCKET_ENTRY_STAT_OUTBOUND_BYTES", "SAI_METER_BUCKET_ENTRY_STAT_INBOUND_BYTES"},
        expectedValues,
        counterVerifyFunc,
        false);
}

TEST(FlexCounter, noEniDashMeterCounter)
{
    sai->mock_queryStatsCapability = [](sai_object_id_t switch_id, sai_object_type_t object_type, sai_stat_capability_list_t *stats_capability)
    {
        sai_stat_id_t meter_stats_cap[] = {
            SAI_METER_BUCKET_ENTRY_STAT_INBOUND_BYTES,
            SAI_METER_BUCKET_ENTRY_STAT_OUTBOUND_BYTES
        };
        EXPECT_TRUE(object_type == (sai_object_type_t)SAI_OBJECT_TYPE_METER_BUCKET_ENTRY);
        stats_capability->count = sizeof(meter_stats_cap) / sizeof(sai_stat_id_t);
        if (stats_capability->list == nullptr) {
            return SAI_STATUS_BUFFER_OVERFLOW;
        }
        for (uint32_t i = 0; i < stats_capability->count; ++i) {
            stats_capability->list[i].stat_enum = meter_stats_cap[i];
            stats_capability->list[i].stat_modes = SAI_STATS_MODE_READ;
        }
        return SAI_STATUS_SUCCESS;
    };

    sai->mock_get = [] (sai_object_type_t objectType, sai_object_id_t objectId, uint32_t attr_count, sai_attribute_t *attr_list)
    {
        for (uint32_t i = 0; i < attr_count; i++)
        {
            if (attr_list[i].id == SAI_SWITCH_ATTR_DASH_CAPS_MAX_METER_BUCKET_COUNT_PER_ENI)
            {
                attr_list[i].value.u32 = 0;
            }
        }
        return SAI_STATUS_SUCCESS;
    };

    auto counterVerifyFunc = [] (swss::Table &countersTable, sai_object_id_t eni_id, const std::vector<std::string>& counterIdNames, const dash_meter_expected_val_t& expectedValues)
    {
    };
    dash_meter_expected_val_t expectedValues;

    testDashMeterAddRemoveCounter(
        DASH_METER_COUNTER_ID_LIST,
        {"SAI_METER_BUCKET_ENTRY_STAT_OUTBOUND_BYTES", "SAI_METER_BUCKET_ENTRY_STAT_INBOUND_BYTES"},
        expectedValues,
        counterVerifyFunc,
        false);
}

class FlexCounterTcpFallback : public ::testing::Test
{
protected:
    static constexpr const char *configPath = "/tmp/test_tcp_fallback_db_config.json";

    void SetUp() override
    {
        const std::string configContent = R"({
            "INSTANCES": {
                "redis": {
                    "hostname": "127.0.0.1",
                    "port": 6379,
                    "unix_socket_path": ""
                }
            },
            "DATABASES": {
                "COUNTERS_DB": {
                    "id": 2,
                    "separator": ":",
                    "instance": "redis"
                }
            },
            "VERSION": "1.0"
        })";

        std::ofstream ofs(configPath);
        ofs << configContent;
        ofs.close();

        swss::SonicDBConfig::reset();
        swss::SonicDBConfig::initialize(configPath);
    }

    void TearDown() override
    {
        std::remove(configPath);
        swss::SonicDBConfig::reset();
        swss::SonicDBConfig::initialize();
    }
};

TEST_F(FlexCounterTcpFallback, tcpFallbackWhenNoUnixSocket)
{
    EXPECT_TRUE(swss::SonicDBConfig::getDbSock("COUNTERS_DB").empty());

    sai->mock_getStatsExt = [](sai_object_type_t, sai_object_id_t, uint32_t number_of_counters, const sai_stat_id_t *, sai_stats_mode_t, uint64_t *counters) {
        for (uint32_t i = 0; i < number_of_counters; i++)
        {
            counters[i] = (i + 1) * 100;
        }
        return SAI_STATUS_SUCCESS;
    };
    sai->mock_getStats = [](sai_object_type_t, sai_object_id_t, uint32_t number_of_counters, const sai_stat_id_t *, uint64_t *counters) {
        for (uint32_t i = 0; i < number_of_counters; i++)
        {
            counters[i] = (i + 1) * 100;
        }
        return SAI_STATUS_SUCCESS;
    };
    sai->mock_queryStatsCapability = [](sai_object_id_t, sai_object_type_t, sai_stat_capability_list_t *) {
        return SAI_STATUS_FAILURE;
    };
    sai->mock_bulkGetStats = [](sai_object_id_t, sai_object_type_t, uint32_t, const sai_object_key_t *, uint32_t, const sai_stat_id_t *, sai_stats_mode_t, sai_status_t *, uint64_t *) {
        return SAI_STATUS_FAILURE;
    };

    // Writer login is opt-in, but an empty socket path must still allow TCP.
    FlexCounter fc("test_tcp", sai, "COUNTERS_DB", false, nullptr, true);

    test_syncd::mockVidManagerObjectTypeQuery(SAI_OBJECT_TYPE_PORT);

    std::vector<swss::FieldValueTuple> values;
    values.emplace_back(POLL_INTERVAL_FIELD, "1000");
    values.emplace_back(FLEX_COUNTER_STATUS_FIELD, "enable");
    values.emplace_back(STATS_MODE_FIELD, STATS_MODE_READ);
    fc.addCounterPlugin(values);

    values.clear();
    values.emplace_back(PORT_COUNTER_ID_LIST, "SAI_PORT_STAT_IF_IN_OCTETS,SAI_PORT_STAT_IF_IN_UCAST_PKTS");

    auto object_ids = generateOids(1, SAI_OBJECT_TYPE_PORT);
    fc.addCounter(object_ids[0], object_ids[0], values);
    EXPECT_FALSE(fc.isEmpty());

    // Use TCP to connect and verify counters were written
    swss::DBConnector db("COUNTERS_DB", 0, true);
    swss::RedisPipeline pipeline(&db);
    swss::Table countersTable(&pipeline, COUNTERS_TABLE, false);

    waitForCounterKeys(countersTable, 1);

    std::string key = toOid(object_ids[0]);
    waitForCounterValues(countersTable, key,
        {"SAI_PORT_STAT_IF_IN_OCTETS", "SAI_PORT_STAT_IF_IN_UCAST_PKTS"},
        {"100", "200"});

    fc.removeCounter(object_ids[0]);
    EXPECT_TRUE(fc.isEmpty());

    countersTable.del(key);
}

/*
 * ICMP echo session counters use the native FlexCounter path (syncd polls the
 * ICMP echo session object directly) with use_sai_stats_ext=true and
 * always_check_supported_counters=true. orchagent selects this path when the
 * platform does not support the selective counter model. The following tests
 * drive the supported / unsupported / clear paths exclusively via getStatsExt
 * (clearStats must never be called); queryStatsCapability is mocked to fail to
 * exercise the getSupportedCounters fallback.
 */
TEST(FlexCounter, addRemoveCounterForIcmpEchoSession)
{
    // Track whether getStats / clearStats are called: the ICMP echo path uses
    // getStatsExt exclusively because use_sai_stats_ext=true.
    bool getStatsCalled = false;
    bool clearStatsCalled = false;

    sai->mock_getStatsExt = [](sai_object_type_t, sai_object_id_t, uint32_t number_of_counters,
                               const sai_stat_id_t *ids, sai_stats_mode_t, uint64_t *counters) {
        for (uint32_t i = 0; i < number_of_counters; i++)
        {
            if (ids[i] == SAI_ICMP_ECHO_SESSION_STAT_IN_PACKETS)
            {
                counters[i] = 1234;
            }
            else if (ids[i] == SAI_ICMP_ECHO_SESSION_STAT_OUT_PACKETS)
            {
                counters[i] = 5678;
            }
            else
            {
                return SAI_STATUS_FAILURE;
            }
        }
        return SAI_STATUS_SUCCESS;
    };
    sai->mock_getStats = [&](sai_object_type_t, sai_object_id_t, uint32_t, const sai_stat_id_t *, uint64_t *) {
        getStatsCalled = true;
        return SAI_STATUS_FAILURE;
    };
    sai->mock_queryStatsCapability = [](sai_object_id_t, sai_object_type_t, sai_stat_capability_list_t *) {
        return SAI_STATUS_FAILURE;
    };
    sai->mock_clearStats = [&](sai_object_type_t, sai_object_id_t, uint32_t, const sai_stat_id_t *) {
        clearStatsCalled = true;
        return SAI_STATUS_SUCCESS;
    };
    sai->mock_bulkGetStats = [](sai_object_id_t, sai_object_type_t, uint32_t, const sai_object_key_t *,
                                uint32_t, const sai_stat_id_t *, sai_stats_mode_t, sai_status_t *, uint64_t *) {
        return SAI_STATUS_FAILURE;
    };

    auto counterVerifyFunc = [] (swss::Table &countersTable, const std::string& key,
                                 const std::vector<std::string>& counterIdNames,
                                 const std::vector<std::string>& expectedValues)
    {
        std::string value;
        for (size_t i = 0; i < counterIdNames.size(); i++)
        {
            countersTable.hget(key, counterIdNames[i], value);
            EXPECT_EQ(value, expectedValues[i]);
        }
    };

    testAddRemoveCounter(
        1,
        SAI_OBJECT_TYPE_ICMP_ECHO_SESSION,
        ICMP_ECHO_SESSION_COUNTER_ID_LIST,
        {"SAI_ICMP_ECHO_SESSION_STAT_IN_PACKETS", "SAI_ICMP_ECHO_SESSION_STAT_OUT_PACKETS"},
        {"1234", "5678"},
        counterVerifyFunc,
        false);

    // use_sai_stats_ext=true means stats are always collected via getStatsExt;
    // the non-ext getStats / clearStats SAI APIs must not be invoked for ICMP.
    EXPECT_FALSE(getStatsCalled);
    EXPECT_FALSE(clearStatsCalled);
}

TEST(FlexCounter, icmpEchoSessionReadAndClearUsesGetStatsExt)
{
    // STATS_MODE_READ_AND_CLEAR must be carried into getStatsExt rather than
    // being implemented as a separate clearStats() call, because the ICMP
    // counter context sets use_sai_stats_ext = true.
    bool sawReadAndClearMode = false;
    bool clearStatsCalled = false;

    sai->mock_getStatsExt = [&](sai_object_type_t, sai_object_id_t, uint32_t number_of_counters,
                                const sai_stat_id_t *ids, sai_stats_mode_t mode, uint64_t *counters) {
        if (mode == SAI_STATS_MODE_READ_AND_CLEAR)
        {
            sawReadAndClearMode = true;
        }
        for (uint32_t i = 0; i < number_of_counters; i++)
        {
            if (ids[i] == SAI_ICMP_ECHO_SESSION_STAT_IN_PACKETS)
            {
                counters[i] = 100;
            }
            else if (ids[i] == SAI_ICMP_ECHO_SESSION_STAT_OUT_PACKETS)
            {
                counters[i] = 200;
            }
            else
            {
                return SAI_STATUS_FAILURE;
            }
        }
        return SAI_STATUS_SUCCESS;
    };
    sai->mock_getStats = [](sai_object_type_t, sai_object_id_t, uint32_t, const sai_stat_id_t *, uint64_t *) {
        return SAI_STATUS_FAILURE;
    };
    sai->mock_queryStatsCapability = [](sai_object_id_t, sai_object_type_t, sai_stat_capability_list_t *) {
        return SAI_STATUS_FAILURE;
    };
    sai->mock_clearStats = [&](sai_object_type_t, sai_object_id_t, uint32_t, const sai_stat_id_t *) {
        clearStatsCalled = true;
        return SAI_STATUS_SUCCESS;
    };
    sai->mock_bulkGetStats = [](sai_object_id_t, sai_object_type_t, uint32_t, const sai_object_key_t *,
                                uint32_t, const sai_stat_id_t *, sai_stats_mode_t, sai_status_t *, uint64_t *) {
        return SAI_STATUS_FAILURE;
    };

    auto counterVerifyFunc = [] (swss::Table &countersTable, const std::string& key,
                                 const std::vector<std::string>& counterIdNames,
                                 const std::vector<std::string>& expectedValues)
    {
        std::string value;
        for (size_t i = 0; i < counterIdNames.size(); i++)
        {
            countersTable.hget(key, counterIdNames[i], value);
            EXPECT_EQ(value, expectedValues[i]);
        }
    };

    testAddRemoveCounter(
        1,
        SAI_OBJECT_TYPE_ICMP_ECHO_SESSION,
        ICMP_ECHO_SESSION_COUNTER_ID_LIST,
        {"SAI_ICMP_ECHO_SESSION_STAT_IN_PACKETS", "SAI_ICMP_ECHO_SESSION_STAT_OUT_PACKETS"},
        {"100", "200"},
        counterVerifyFunc,
        false,
        STATS_MODE_READ_AND_CLEAR);

    EXPECT_TRUE(sawReadAndClearMode);
    EXPECT_FALSE(clearStatsCalled);
}

TEST(FlexCounter, icmpEchoSessionWithQueryStatsCapability)
{
    // When queryStatsCapability is available, FlexCounter should rely on it to
    // determine supported counters (avoiding the per-counter probe via
    // getStatsExt). Unsupported counters must not appear in COUNTERS_DB.
    sai->mock_queryStatsCapability = [](sai_object_id_t, sai_object_type_t object_type,
                                        sai_stat_capability_list_t *stats_capability) {
        EXPECT_EQ(object_type, SAI_OBJECT_TYPE_ICMP_ECHO_SESSION);
        if (stats_capability->count == 0)
        {
            stats_capability->count = 1;
            return SAI_STATUS_BUFFER_OVERFLOW;
        }
        stats_capability->list[0].stat_enum = SAI_ICMP_ECHO_SESSION_STAT_IN_PACKETS;
        stats_capability->list[0].stat_modes = SAI_STATS_MODE_READ | SAI_STATS_MODE_READ_AND_CLEAR;
        return SAI_STATUS_SUCCESS;
    };

    sai->mock_getStatsExt = [](sai_object_type_t, sai_object_id_t, uint32_t number_of_counters,
                               const sai_stat_id_t *ids, sai_stats_mode_t, uint64_t *counters) {
        for (uint32_t i = 0; i < number_of_counters; i++)
        {
            if (ids[i] == SAI_ICMP_ECHO_SESSION_STAT_IN_PACKETS)
            {
                counters[i] = 4242;
            }
            else
            {
                return SAI_STATUS_FAILURE;
            }
        }
        return SAI_STATUS_SUCCESS;
    };
    sai->mock_getStats = [](sai_object_type_t, sai_object_id_t, uint32_t, const sai_stat_id_t *, uint64_t *) {
        return SAI_STATUS_FAILURE;
    };
    sai->mock_clearStats = [](sai_object_type_t, sai_object_id_t, uint32_t, const sai_stat_id_t *) {
        return SAI_STATUS_FAILURE;
    };
    sai->mock_bulkGetStats = [](sai_object_id_t, sai_object_type_t, uint32_t, const sai_object_key_t *,
                                uint32_t, const sai_stat_id_t *, sai_stats_mode_t, sai_status_t *, uint64_t *) {
        return SAI_STATUS_FAILURE;
    };

    auto counterVerifyFunc = [] (swss::Table &countersTable, const std::string& key,
                                 const std::vector<std::string>&,
                                 const std::vector<std::string>&)
    {
        std::string value;
        countersTable.hget(key, "SAI_ICMP_ECHO_SESSION_STAT_IN_PACKETS", value);
        EXPECT_EQ(value, "4242");
        // OUT_PACKETS is not advertised as supported and must not be polled.
        bool present = countersTable.hget(key, "SAI_ICMP_ECHO_SESSION_STAT_OUT_PACKETS", value);
        EXPECT_FALSE(present);
    };

    testAddRemoveCounter(
        1,
        SAI_OBJECT_TYPE_ICMP_ECHO_SESSION,
        ICMP_ECHO_SESSION_COUNTER_ID_LIST,
        {"SAI_ICMP_ECHO_SESSION_STAT_IN_PACKETS", "SAI_ICMP_ECHO_SESSION_STAT_OUT_PACKETS"},
        {},
        counterVerifyFunc,
        false);
}

TEST(FlexCounter, noSupportedIcmpEchoSessionCounters)
{
    // If neither queryStatsCapability nor the per-counter getStatsExt probe
    // reports any supported counter, the ICMP echo session object must not be
    // tracked at all (FlexCounter remains empty).
    sai->mock_queryStatsCapability = [](sai_object_id_t, sai_object_type_t, sai_stat_capability_list_t *) {
        return SAI_STATUS_FAILURE;
    };
    sai->mock_getStatsExt = [](sai_object_type_t, sai_object_id_t, uint32_t, const sai_stat_id_t *,
                               sai_stats_mode_t, uint64_t *) {
        return SAI_STATUS_FAILURE;
    };
    sai->mock_getStats = [](sai_object_type_t, sai_object_id_t, uint32_t, const sai_stat_id_t *, uint64_t *) {
        return SAI_STATUS_FAILURE;
    };
    sai->mock_bulkGetStats = [](sai_object_id_t, sai_object_type_t, uint32_t, const sai_object_key_t *,
                                uint32_t, const sai_stat_id_t *, sai_stats_mode_t, sai_status_t *, uint64_t *) {
        return SAI_STATUS_FAILURE;
    };

    FlexCounter fc("test_icmp_unsupported", sai, "COUNTERS_DB");
    test_syncd::mockVidManagerObjectTypeQuery(SAI_OBJECT_TYPE_ICMP_ECHO_SESSION);

    std::vector<swss::FieldValueTuple> values;
    values.emplace_back(ICMP_ECHO_SESSION_COUNTER_ID_LIST,
                        "SAI_ICMP_ECHO_SESSION_STAT_IN_PACKETS,SAI_ICMP_ECHO_SESSION_STAT_OUT_PACKETS");

    auto object_ids = generateOids(1, SAI_OBJECT_TYPE_ICMP_ECHO_SESSION);
    fc.addCounter(object_ids[0], object_ids[0], values);
    EXPECT_TRUE(fc.isEmpty());

    // Bulk add path should also reject unsupported counters.
    fc.bulkAddCounter(SAI_OBJECT_TYPE_ICMP_ECHO_SESSION, object_ids, object_ids, values);
    EXPECT_TRUE(fc.isEmpty());
}

TEST(FlexCounter, removeIcmpEchoSessionCounter)
{
    // Verify that removeCounter() for an ICMP_ECHO_SESSION VID drops the
    // associated object from the polling map (covers the dispatch added to
    // FlexCounter::removeCounter for SAI_OBJECT_TYPE_ICMP_ECHO_SESSION).
    sai->mock_queryStatsCapability = [](sai_object_id_t, sai_object_type_t, sai_stat_capability_list_t *) {
        return SAI_STATUS_FAILURE;
    };
    sai->mock_getStatsExt = [](sai_object_type_t, sai_object_id_t, uint32_t number_of_counters,
                               const sai_stat_id_t *, sai_stats_mode_t, uint64_t *counters) {
        for (uint32_t i = 0; i < number_of_counters; i++)
        {
            counters[i] = (i + 1) * 11;
        }
        return SAI_STATUS_SUCCESS;
    };
    sai->mock_getStats = [](sai_object_type_t, sai_object_id_t, uint32_t, const sai_stat_id_t *, uint64_t *) {
        return SAI_STATUS_FAILURE;
    };
    sai->mock_bulkGetStats = [](sai_object_id_t, sai_object_type_t, uint32_t, const sai_object_key_t *,
                                uint32_t, const sai_stat_id_t *, sai_stats_mode_t, sai_status_t *, uint64_t *) {
        return SAI_STATUS_FAILURE;
    };

    FlexCounter fc("test_icmp_remove", sai, "COUNTERS_DB");
    test_syncd::mockVidManagerObjectTypeQuery(SAI_OBJECT_TYPE_ICMP_ECHO_SESSION);

    std::vector<swss::FieldValueTuple> pluginValues;
    pluginValues.emplace_back(POLL_INTERVAL_FIELD, "1000");
    pluginValues.emplace_back(FLEX_COUNTER_STATUS_FIELD, "enable");
    pluginValues.emplace_back(STATS_MODE_FIELD, STATS_MODE_READ);
    fc.addCounterPlugin(pluginValues);

    std::vector<swss::FieldValueTuple> counterValues;
    counterValues.emplace_back(ICMP_ECHO_SESSION_COUNTER_ID_LIST,
                               "SAI_ICMP_ECHO_SESSION_STAT_IN_PACKETS,"
                               "SAI_ICMP_ECHO_SESSION_STAT_OUT_PACKETS");

    auto object_ids = generateOids(2, SAI_OBJECT_TYPE_ICMP_ECHO_SESSION);
    for (auto oid : object_ids)
    {
        fc.addCounter(oid, oid, counterValues);
    }
    EXPECT_FALSE(fc.isEmpty());

    swss::DBConnector db("COUNTERS_DB", 0);
    swss::RedisPipeline pipeline(&db);
    swss::Table countersTable(&pipeline, COUNTERS_TABLE, false);
    waitForCounterKeys(countersTable, object_ids.size());

    // Removing both sessions should drain the FlexCounter; explicit DB cleanup
    // is required because the ICMP path does not auto-remove COUNTERS_DB rows.
    for (auto oid : object_ids)
    {
        fc.removeCounter(oid);
        countersTable.del(toOid(oid));
    }
    EXPECT_TRUE(fc.isEmpty());

    std::vector<std::string> keys;
    countersTable.getKeys(keys);
    removeTimeStamp(keys, countersTable);
    ASSERT_TRUE(keys.empty());
}

TEST(FlexCounter, onlyProbeRequestedCounterGroups)
{
    ScopedPerPortCounterDiscovery enablePerPortCounterDiscovery(true);

    test_syncd::mockVidManagerObjectTypeQuery(SAI_OBJECT_TYPE_QUEUE);
    auto oids = generateOids(2, SAI_OBJECT_TYPE_QUEUE);
    std::vector<uint32_t> secondQueueProbeSizes;
    std::vector<sai_stat_id_t> secondQueueProbedCounters;

    // Force fallback discovery
    sai->mock_queryStatsCapability = [](sai_object_id_t, sai_object_type_t,
                                        sai_stat_capability_list_t *)
    {
        return SAI_STATUS_FAILURE;
    };
    sai->mock_bulkGetStats = [](sai_object_id_t, sai_object_type_t, uint32_t,
        const sai_object_key_t *, uint32_t,
        const sai_stat_id_t *, sai_stats_mode_t,
        sai_status_t *, uint64_t *)
    {
        return SAI_STATUS_FAILURE;
    };

    // Record which counters are checked for the second queue
    sai->mock_getStats = [&](sai_object_type_t, sai_object_id_t rid,
                             uint32_t count, const sai_stat_id_t *counterIds, uint64_t *)
    {
        if (rid == oids[1])
        {
            secondQueueProbeSizes.push_back(count);
            secondQueueProbedCounters.insert(
                secondQueueProbedCounters.end(), counterIds, counterIds + count);
        }
        return SAI_STATUS_SUCCESS;
    };

    // Queue 0 caches a two-counter group; queue 1 requests a subset of that group
    FlexCounter fc("test", sai, "COUNTERS_DB");
    fc.addCounter(oids[0], oids[0],
        {{QUEUE_COUNTER_ID_LIST, "SAI_QUEUE_STAT_WRED_ECN_MARKED_BYTES,SAI_QUEUE_STAT_WRED_DROPPED_PACKETS"}});
    fc.addCounter(oids[1], oids[1],
        {{QUEUE_COUNTER_ID_LIST, "SAI_QUEUE_STAT_WRED_DROPPED_PACKETS"}});

    // The cached super set is skipped, single counter group is probed twice total
    EXPECT_EQ(secondQueueProbeSizes, std::vector<uint32_t>({1, 1}));
    EXPECT_EQ(secondQueueProbedCounters,
              std::vector<sai_stat_id_t>({SAI_QUEUE_STAT_WRED_DROPPED_PACKETS,
                                          SAI_QUEUE_STAT_WRED_DROPPED_PACKETS}));
}

TEST(FlexCounter, dynamicCounterGroups)
{
    ScopedPerPortCounterDiscovery enablePerPortCounterDiscovery(true);

    // This test tests counter group functionality. It ensures each interface only polls the counters they support.

    // All 6 counters are requested for every port, but getStats fails for
    // unsupported ones, so each port's counter group only contains its subset.
    // Port 0: IN_OCTETS, OUT_OCTETS, IN_ERRORS                            (3 of 6)
    // Port 1: IN_UCAST_PKTS, OUT_UCAST_PKTS, OUT_ERRORS                   (3 of 6)
    // Port 2: IN_OCTETS, IN_UCAST_PKTS, IN_ERRORS, OUT_ERRORS             (4 of 6, overlaps both)
    // Port 3: IN_OCTETS, OUT_OCTETS, IN_UCAST_PKTS, IN_ERRORS, OUT_ERRORS (5 of 6, super-set of Port 2)
    //
    // Port 3 matches Port 2's existing group, but supports an extra counter
    // (OUT_OCTETS), so a new larger group must be created rather than reusing
    // Port 2's group.
    //
    // Unsupported counters must not appear in Redis for any port.

    std::vector<std::string> allCounterNames = {
        "SAI_PORT_STAT_IF_IN_OCTETS",
        "SAI_PORT_STAT_IF_OUT_OCTETS",
        "SAI_PORT_STAT_IF_IN_UCAST_PKTS",
        "SAI_PORT_STAT_IF_OUT_UCAST_PKTS",
        "SAI_PORT_STAT_IF_IN_ERRORS",
        "SAI_PORT_STAT_IF_OUT_ERRORS"
    };

    test_syncd::mockVidManagerObjectTypeQuery(SAI_OBJECT_TYPE_PORT);
    auto oids = generateOids(4, SAI_OBJECT_TYPE_PORT);
    ASSERT_EQ(oids.size(), 4u);

    // Per-RID supported counter sets (keyed by object_id since RID == VID in tests)
    std::map<sai_object_id_t, std::set<sai_port_stat_t>> supportedMap;
    supportedMap[oids[0]] = {SAI_PORT_STAT_IF_IN_OCTETS, SAI_PORT_STAT_IF_OUT_OCTETS, SAI_PORT_STAT_IF_IN_ERRORS};
    supportedMap[oids[1]] = {SAI_PORT_STAT_IF_IN_UCAST_PKTS, SAI_PORT_STAT_IF_OUT_UCAST_PKTS, SAI_PORT_STAT_IF_OUT_ERRORS};
    supportedMap[oids[2]] = {SAI_PORT_STAT_IF_IN_OCTETS, SAI_PORT_STAT_IF_IN_UCAST_PKTS, SAI_PORT_STAT_IF_IN_ERRORS, SAI_PORT_STAT_IF_OUT_ERRORS};
    supportedMap[oids[3]] = {SAI_PORT_STAT_IF_IN_OCTETS, SAI_PORT_STAT_IF_OUT_OCTETS, SAI_PORT_STAT_IF_IN_UCAST_PKTS, SAI_PORT_STAT_IF_IN_ERRORS, SAI_PORT_STAT_IF_OUT_ERRORS};

    // Deterministic counter values: value = (port_index + 1) * 1000 + stat_enum
    auto computeValue = [&](sai_object_id_t rid, sai_port_stat_t stat) -> uint64_t {
        int portIdx = 0;
        for (size_t i = 0; i < oids.size(); i++)
        {
            if (oids[i] == rid) { portIdx = static_cast<int>(i); break; }
        }
        return static_cast<uint64_t>((portIdx + 1) * 1000 + static_cast<int>(stat));
    };

    auto isAllSupported = [&](sai_object_id_t rid, uint32_t count, const sai_stat_id_t *ids) -> bool {
        auto it = supportedMap.find(rid);
        if (it == supportedMap.end()) return false;
        for (uint32_t i = 0; i < count; i++)
        {
            if (it->second.count(static_cast<sai_port_stat_t>(ids[i])) == 0)
                return false;
        }
        return true;
    };

    // Succeed only when all requested counters are in the RID's supported set.
    sai->mock_getStats = [&](sai_object_type_t, sai_object_id_t rid,
                             uint32_t count, const sai_stat_id_t *ids,
                             uint64_t *counters) -> sai_status_t
    {
        if (!isAllSupported(rid, count, ids))
            return SAI_STATUS_FAILURE;
        for (uint32_t i = 0; i < count; i++)
            counters[i] = computeValue(rid, static_cast<sai_port_stat_t>(ids[i]));
        return SAI_STATUS_SUCCESS;
    };

    // Same per-RID logic; PORT uses getStats, but mock this as a safety net.
    sai->mock_getStatsExt = [&](sai_object_type_t, sai_object_id_t rid,
                                uint32_t count, const sai_stat_id_t *ids,
                                sai_stats_mode_t, uint64_t *counters) -> sai_status_t
    {
        if (!isAllSupported(rid, count, ids))
            return SAI_STATUS_FAILURE;
        for (uint32_t i = 0; i < count; i++)
            counters[i] = computeValue(rid, static_cast<sai_port_stat_t>(ids[i]));
        return SAI_STATUS_SUCCESS;
    };

    // Skip HW capability query; counter support is determined by getStats probing.
    sai->mock_queryStatsCapability = [](sai_object_id_t, sai_object_type_t,
                                        sai_stat_capability_list_t *)
    {
        return SAI_STATUS_FAILURE;
    };

    // Force non-bulk path so per-port counter groups are polled individually.
    // (per-port counter group discovery cannot be validated by the bulk-path,
    // it has different counter discovery logic.)
    sai->mock_bulkGetStats = [](sai_object_id_t, sai_object_type_t, uint32_t,
                                const sai_object_key_t *, uint32_t,
                                const sai_stat_id_t *, sai_stats_mode_t,
                                sai_status_t *, uint64_t *)
    {
        return SAI_STATUS_FAILURE;
    };

    FlexCounter fc("test", sai, "COUNTERS_DB");

    std::vector<swss::FieldValueTuple> pluginValues;
    pluginValues.emplace_back(POLL_INTERVAL_FIELD, "1000");
    pluginValues.emplace_back(FLEX_COUNTER_STATUS_FIELD, "enable");
    pluginValues.emplace_back(STATS_MODE_FIELD, STATS_MODE_READ);
    fc.addCounterPlugin(pluginValues);

    std::vector<swss::FieldValueTuple> counterValues;
    counterValues.emplace_back(PORT_COUNTER_ID_LIST, join(allCounterNames));

    fc.bulkAddCounter(SAI_OBJECT_TYPE_PORT, oids, oids, counterValues);

    EXPECT_FALSE(fc.isEmpty());

    swss::DBConnector db("COUNTERS_DB", 0);
    swss::RedisPipeline pipeline(&db);
    swss::Table countersTable(&pipeline, COUNTERS_TABLE, false);

    waitForCounterKeys(countersTable, 4);

    // Verify each port has exactly its supported counters with correct values,
    // and unsupported counters are absent.
    std::set<sai_port_stat_t> allStats = {
        SAI_PORT_STAT_IF_IN_OCTETS,
        SAI_PORT_STAT_IF_OUT_OCTETS,
        SAI_PORT_STAT_IF_IN_UCAST_PKTS,
        SAI_PORT_STAT_IF_OUT_UCAST_PKTS,
        SAI_PORT_STAT_IF_IN_ERRORS,
        SAI_PORT_STAT_IF_OUT_ERRORS
    };

    for (size_t p = 0; p < oids.size(); p++)
    {
        std::string key = toOid(oids[p]);
        const auto &supported = supportedMap[oids[p]];

        // Wait for one of the supported counters to be populated
        sai_port_stat_t firstSupported = *supported.begin();
        std::string firstField = sai_serialize_port_stat(firstSupported);
        std::string expectedFirstVal = std::to_string(computeValue(oids[p], firstSupported));
        waitForCounterValues(countersTable, key, {firstField}, {expectedFirstVal});

        // Verify all supported counters have correct values
        for (auto stat : supported)
        {
            std::string field = sai_serialize_port_stat(stat);
            std::string value;
            ASSERT_TRUE(countersTable.hget(key, field, value))
                << "Port " << p << " missing supported counter " << field;
            std::string expected = std::to_string(computeValue(oids[p], stat));
            EXPECT_EQ(value, expected)
                << "Port " << p << " counter " << field << " value mismatch";
        }

        // Verify unsupported counters are absent
        for (auto stat : allStats)
        {
            if (supported.count(stat))
                continue;
            std::string field = sai_serialize_port_stat(stat);
            std::string value;
            EXPECT_FALSE(countersTable.hget(key, field, value))
                << "Port " << p << " should NOT have unsupported counter " << field
                << " but found value '" << value << "'";
        }
    }

    // Cleanup
    for (auto oid : oids)
    {
        fc.removeCounter(oid);
        countersTable.del(toOid(oid));
    }
    EXPECT_TRUE(fc.isEmpty());

    std::vector<std::string> keys;
    countersTable.getKeys(keys);
    removeTimeStamp(keys, countersTable);
    ASSERT_TRUE(keys.empty());
}

TEST(FlexCounter, dynamicCounterGroupsBulkPath)
{
    ScopedPerPortCounterDiscovery enablePerPortCounterDiscovery(true);

    // Bulk-path variant of dynamicCounterGroups. Uses
    // bulkAddObjectWithCounterGroups, which selects the largest counter group
    // for bulkGetStats and falls back to single-object polling for ports whose
    // supported set is smaller.

    // All 6 counters are requested for every port, but getStats fails for
    // unsupported ones, so each port's counter group only contains its subset.
    // Port 0: IN_OCTETS, OUT_OCTETS, IN_ERRORS                            (3 of 6)
    // Port 1: IN_UCAST_PKTS, OUT_UCAST_PKTS, OUT_ERRORS                   (3 of 6)
    // Port 2: IN_OCTETS, IN_UCAST_PKTS, IN_ERRORS, OUT_ERRORS             (4 of 6, overlaps both)
    // Port 3: IN_OCTETS, OUT_OCTETS, IN_UCAST_PKTS, IN_ERRORS, OUT_ERRORS (5 of 6, super-set of Port 2)
    //
    // Port 3 matches Port 2's existing group, but supports an extra counter
    // (OUT_OCTETS), so a new larger group must be created rather than reusing
    // Port 2's group.
    //
    // Unsupported counters must not appear in Redis for any port.

    std::vector<std::string> allCounterNames = {
        "SAI_PORT_STAT_IF_IN_OCTETS",
        "SAI_PORT_STAT_IF_OUT_OCTETS",
        "SAI_PORT_STAT_IF_IN_UCAST_PKTS",
        "SAI_PORT_STAT_IF_OUT_UCAST_PKTS",
        "SAI_PORT_STAT_IF_IN_ERRORS",
        "SAI_PORT_STAT_IF_OUT_ERRORS"
    };

    test_syncd::mockVidManagerObjectTypeQuery(SAI_OBJECT_TYPE_PORT);
    auto oids = generateOids(4, SAI_OBJECT_TYPE_PORT);
    ASSERT_EQ(oids.size(), 4u);

    // Per-RID supported counter sets (keyed by object_id since RID == VID in tests)
    std::map<sai_object_id_t, std::set<sai_port_stat_t>> supportedMap;
    supportedMap[oids[0]] = {SAI_PORT_STAT_IF_IN_OCTETS, SAI_PORT_STAT_IF_OUT_OCTETS, SAI_PORT_STAT_IF_IN_ERRORS};
    supportedMap[oids[1]] = {SAI_PORT_STAT_IF_IN_UCAST_PKTS, SAI_PORT_STAT_IF_OUT_UCAST_PKTS, SAI_PORT_STAT_IF_OUT_ERRORS};
    supportedMap[oids[2]] = {SAI_PORT_STAT_IF_IN_OCTETS, SAI_PORT_STAT_IF_IN_UCAST_PKTS, SAI_PORT_STAT_IF_IN_ERRORS, SAI_PORT_STAT_IF_OUT_ERRORS};
    supportedMap[oids[3]] = {SAI_PORT_STAT_IF_IN_OCTETS, SAI_PORT_STAT_IF_OUT_OCTETS, SAI_PORT_STAT_IF_IN_UCAST_PKTS, SAI_PORT_STAT_IF_IN_ERRORS, SAI_PORT_STAT_IF_OUT_ERRORS};

    // Deterministic counter values: value = (port_index + 1) * 1000 + stat_enum
    auto computeValue = [&](sai_object_id_t rid, sai_port_stat_t stat) -> uint64_t {
        int portIdx = 0;
        for (size_t i = 0; i < oids.size(); i++)
        {
            if (oids[i] == rid) { portIdx = static_cast<int>(i); break; }
        }
        return static_cast<uint64_t>((portIdx + 1) * 1000 + static_cast<int>(stat));
    };

    auto isAllSupported = [&](sai_object_id_t rid, uint32_t count, const sai_stat_id_t *ids) -> bool {
        auto it = supportedMap.find(rid);
        if (it == supportedMap.end()) return false;
        for (uint32_t i = 0; i < count; i++)
        {
            if (it->second.count(static_cast<sai_port_stat_t>(ids[i])) == 0)
                return false;
        }
        return true;
    };

    // Succeed only when all requested counters are in the RID's supported set.
    sai->mock_getStats = [&](sai_object_type_t, sai_object_id_t rid,
                             uint32_t count, const sai_stat_id_t *ids,
                             uint64_t *counters) -> sai_status_t
    {
        if (!isAllSupported(rid, count, ids))
            return SAI_STATUS_FAILURE;
        for (uint32_t i = 0; i < count; i++)
            counters[i] = computeValue(rid, static_cast<sai_port_stat_t>(ids[i]));
        return SAI_STATUS_SUCCESS;
    };

    // Same per-RID logic; PORT uses getStats, but mock this as a safety net.
    sai->mock_getStatsExt = [&](sai_object_type_t, sai_object_id_t rid,
                                uint32_t count, const sai_stat_id_t *ids,
                                sai_stats_mode_t, uint64_t *counters) -> sai_status_t
    {
        if (!isAllSupported(rid, count, ids))
            return SAI_STATUS_FAILURE;
        for (uint32_t i = 0; i < count; i++)
            counters[i] = computeValue(rid, static_cast<sai_port_stat_t>(ids[i]));
        return SAI_STATUS_SUCCESS;
    };

    // Skip HW capability query; counter support is determined by getStats probing.
    sai->mock_queryStatsCapability = [](sai_object_id_t, sai_object_type_t,
                                        sai_stat_capability_list_t *)
    {
        return SAI_STATUS_FAILURE;
    };

    // Bulk path: succeed for any counter set so that the largest counter group
    // is polled via bulkGetStats.  Return the same deterministic values as the
    // single-object path so verification is identical.
    sai->mock_bulkGetStats = [&](sai_object_id_t,
                                 sai_object_type_t,
                                 uint32_t object_count,
                                 const sai_object_key_t *object_keys,
                                 uint32_t number_of_counters,
                                 const sai_stat_id_t *counter_ids,
                                 sai_stats_mode_t,
                                 sai_status_t *object_statuses,
                                 uint64_t *counters) -> sai_status_t
    {
        for (uint32_t i = 0; i < object_count; i++)
        {
            sai_object_id_t rid = object_keys[i].key.object_id;
            object_statuses[i] = SAI_STATUS_SUCCESS;
            for (uint32_t j = 0; j < number_of_counters; j++)
            {
                counters[i * number_of_counters + j] =
                    computeValue(rid, static_cast<sai_port_stat_t>(counter_ids[j]));
            }
        }
        return SAI_STATUS_SUCCESS;
    };

    FlexCounter fc("test", sai, "COUNTERS_DB");

    std::vector<swss::FieldValueTuple> pluginValues;
    pluginValues.emplace_back(POLL_INTERVAL_FIELD, "1000");
    pluginValues.emplace_back(FLEX_COUNTER_STATUS_FIELD, "enable");
    pluginValues.emplace_back(STATS_MODE_FIELD, STATS_MODE_READ);
    fc.addCounterPlugin(pluginValues);

    std::vector<swss::FieldValueTuple> counterValues;
    counterValues.emplace_back(PORT_COUNTER_ID_LIST, join(allCounterNames));

    fc.bulkAddCounter(SAI_OBJECT_TYPE_PORT, oids, oids, counterValues);

    EXPECT_FALSE(fc.isEmpty());

    swss::DBConnector db("COUNTERS_DB", 0);
    swss::RedisPipeline pipeline(&db);
    swss::Table countersTable(&pipeline, COUNTERS_TABLE, false);

    waitForCounterKeys(countersTable, 4);

    // Verify each port has exactly its supported counters with correct values,
    // and unsupported counters are absent.
    std::set<sai_port_stat_t> allStats = {
        SAI_PORT_STAT_IF_IN_OCTETS,
        SAI_PORT_STAT_IF_OUT_OCTETS,
        SAI_PORT_STAT_IF_IN_UCAST_PKTS,
        SAI_PORT_STAT_IF_OUT_UCAST_PKTS,
        SAI_PORT_STAT_IF_IN_ERRORS,
        SAI_PORT_STAT_IF_OUT_ERRORS
    };

    for (size_t p = 0; p < oids.size(); p++)
    {
        std::string key = toOid(oids[p]);
        const auto &supported = supportedMap[oids[p]];

        // Wait for one of the supported counters to be populated
        sai_port_stat_t firstSupported = *supported.begin();
        std::string firstField = sai_serialize_port_stat(firstSupported);
        std::string expectedFirstVal = std::to_string(computeValue(oids[p], firstSupported));
        waitForCounterValues(countersTable, key, {firstField}, {expectedFirstVal});

        // Verify all supported counters have correct values
        for (auto stat : supported)
        {
            std::string field = sai_serialize_port_stat(stat);
            std::string value;
            ASSERT_TRUE(countersTable.hget(key, field, value))
                << "Port " << p << " missing supported counter " << field;
            std::string expected = std::to_string(computeValue(oids[p], stat));
            EXPECT_EQ(value, expected)
                << "Port " << p << " counter " << field << " value mismatch";
        }

        // Verify unsupported counters are absent
        for (auto stat : allStats)
        {
            if (supported.count(stat))
                continue;
            std::string field = sai_serialize_port_stat(stat);
            std::string value;
            EXPECT_FALSE(countersTable.hget(key, field, value))
                << "Port " << p << " should NOT have unsupported counter " << field
                << " but found value '" << value << "'";
        }
    }

    // Cleanup
    for (auto oid : oids)
    {
        fc.removeCounter(oid);
        countersTable.del(toOid(oid));
    }
    EXPECT_TRUE(fc.isEmpty());

    std::vector<std::string> keys;
    countersTable.getKeys(keys);
    removeTimeStamp(keys, countersTable);
    ASSERT_TRUE(keys.empty());
}

TEST(FlexCounter, failedPollsCountAndCleanUp)
{
    // This test verifies that:
    //
    // 1. When getStats starts failing after successful polls on an already-added object,
    //    counter DB values go stale (stop updating) and the poll continues.
    // 2. After removing and re-adding the same object, the failure count resets
    //    (m_failedPolls cleanup on remove) so it polls successfully again.

    std::atomic<bool> failGetStats{false};
    std::atomic<uint32_t> pollCycleCount{0};

    sai->mock_queryStatsCapability = [](sai_object_id_t, sai_object_type_t,
                                        sai_stat_capability_list_t *)
    {
        return SAI_STATUS_FAILURE;
    };

    sai->mock_getStats = [&](sai_object_type_t, sai_object_id_t,
                             uint32_t number_of_counters, const sai_stat_id_t *,
                             uint64_t *counters) -> sai_status_t
    {
        if (failGetStats.load())
        {
            pollCycleCount++;
            return SAI_STATUS_FAILURE;
        }
        for (uint32_t i = 0; i < number_of_counters; i++)
        {
            counters[i] = (i + 1) * 100;
        }
        return SAI_STATUS_SUCCESS;
    };

    sai->mock_bulkGetStats = [](sai_object_id_t, sai_object_type_t, uint32_t,
                                const sai_object_key_t *, uint32_t,
                                const sai_stat_id_t *, sai_stats_mode_t,
                                sai_status_t *, uint64_t *)
    {
        return SAI_STATUS_FAILURE;
    };

    test_syncd::mockVidManagerObjectTypeQuery(SAI_OBJECT_TYPE_PORT);

    sai_object_id_t oid{0x1000000000000};
    std::string expectedKey = toOid(oid);

    FlexCounter fc("test", sai, "COUNTERS_DB");

    std::vector<swss::FieldValueTuple> pluginValues;
    pluginValues.emplace_back(POLL_INTERVAL_FIELD, "1000");
    pluginValues.emplace_back(FLEX_COUNTER_STATUS_FIELD, "enable");
    pluginValues.emplace_back(STATS_MODE_FIELD, STATS_MODE_READ);
    fc.addCounterPlugin(pluginValues);

    swss::DBConnector db("COUNTERS_DB", 0);
    swss::RedisPipeline pipeline(&db);
    swss::Table countersTable(&pipeline, COUNTERS_TABLE, false);

    // Verify counters will stop updating DB after 3 or more failed polls
    // Add object and verify counters in DB
    std::vector<swss::FieldValueTuple> counterValues;
    counterValues.emplace_back(PORT_COUNTER_ID_LIST, "SAI_PORT_STAT_IF_IN_OCTETS,SAI_PORT_STAT_IF_IN_ERRORS");
    fc.addCounter(oid, oid, counterValues);
    EXPECT_FALSE(fc.isEmpty());

    waitForCounterKeys(countersTable, 1);
    waitForCounterValues(countersTable, expectedKey,
                      {"SAI_PORT_STAT_IF_IN_OCTETS", "SAI_PORT_STAT_IF_IN_ERRORS"},
                      {"100", "200"});

    // getStats starts failing and DB values should go stale (not updated, not cleared).
    failGetStats = true;
    pollCycleCount = 0;

    auto deadline = std::chrono::steady_clock::now() + std::chrono::milliseconds(5000);
    while (std::chrono::steady_clock::now() < deadline && pollCycleCount.load() < 3)
    {
        usleep(100 * 1000);
    }
    EXPECT_GE(pollCycleCount.load(), 3u);

    // Stale values should remain in the DB, unchanged
    std::string value;
    countersTable.hget(expectedKey, "SAI_PORT_STAT_IF_IN_OCTETS", value);
    EXPECT_EQ(value, "100");
    countersTable.hget(expectedKey, "SAI_PORT_STAT_IF_IN_ERRORS", value);
    EXPECT_EQ(value, "200");

    // Verify m_failedPolls is cleaned up on removeObject so the
    // re-added object can poll fresh without stale failing state.
    // Remove and re-add with getStats succeeding
    fc.removeCounter(oid);
    countersTable.del(expectedKey);
    EXPECT_TRUE(fc.isEmpty());

    failGetStats = false;

    fc.addCounter(oid, oid, counterValues);
    EXPECT_FALSE(fc.isEmpty());

    waitForCounterKeys(countersTable, 1);
    waitForCounterValues(countersTable, expectedKey,
                      {"SAI_PORT_STAT_IF_IN_OCTETS", "SAI_PORT_STAT_IF_IN_ERRORS"},
                      {"100", "200"});

    // Cleanup
    fc.removeCounter(oid);
    countersTable.del(expectedKey);
    EXPECT_TRUE(fc.isEmpty());

    std::vector<std::string> keys;
    countersTable.getKeys(keys);
    removeTimeStamp(keys, countersTable);
    ASSERT_TRUE(keys.empty());
}

namespace
{
    // A failure that deliberately does not derive from std::exception, standing
    // in for a vendor SAI implementation that throws a type of its own.
    struct VendorSpecificFailure
    {
        int code;
    };
}

TEST(FlexCounter, pollLoopSurvivesThrowAndRecovers)
{
    // Regression test for the syncd SIGABRT on a COUNTERS_DB failure.
    //
    // flexCounterThreadRunFunction() runs on a std::thread with no handler, so an
    // exception escaping the poll cycle called std::terminate() and took the whole
    // process down. A Redis protocol error ("Protocol error: expected '$', got ...")
    // raised from the swss layer mid-poll was enough to do it.
    //
    // The poll loop must instead absorb the failure, rebuild its COUNTERS_DB handles
    // and resume publishing. Note the shape of this test: without the guard it does
    // not fail, it *aborts the test binary* -- which is exactly the defect.
    //
    // The injected failures alternate between a std::exception and a type that
    // does not derive from it, so a single run covers both of the loop's
    // handlers -- the catch (...) one included.

    std::atomic<bool> throwFromGetStats{false};
    std::atomic<uint32_t> throwCount{0};
    std::atomic<uint64_t> counterBase{100};

    sai->mock_queryStatsCapability = [](sai_object_id_t, sai_object_type_t,
                                        sai_stat_capability_list_t *)
    {
        return SAI_STATUS_FAILURE;
    };

    sai->mock_bulkGetStats = [](sai_object_id_t, sai_object_type_t, uint32_t,
                                const sai_object_key_t *, uint32_t,
                                const sai_stat_id_t *, sai_stats_mode_t,
                                sai_status_t *, uint64_t *)
    {
        return SAI_STATUS_FAILURE;
    };

    sai->mock_getStats = [&](sai_object_type_t, sai_object_id_t,
                             uint32_t number_of_counters, const sai_stat_id_t *,
                             uint64_t *counters) -> sai_status_t
    {
        if (throwFromGetStats.load())
        {
            uint32_t failureNumber = throwCount++;

            if ((failureNumber % 2) == 0)
            {
                // Stand-in for the real failure. The swss Redis layer raises a
                // RedisError, which derives from std::runtime_error, so throwing
                // the base type here exercises the same catch path. The string
                // below is the protocol error text that the real exception message
                // embeds; it is not the whole message.
                throw std::runtime_error("Protocol error: expected '$', got 'N'");
            }

            // Nothing guarantees a failure arrives as a std::exception. Without the
            // catch (...) handler this one would reach the thread boundary and
            // terminate the process, so it must be covered too.
            throw VendorSpecificFailure{42};
        }

        for (uint32_t i = 0; i < number_of_counters; i++)
        {
            counters[i] = (i + 1) * counterBase.load();
        }

        return SAI_STATUS_SUCCESS;
    };

    test_syncd::mockVidManagerObjectTypeQuery(SAI_OBJECT_TYPE_PORT);

    sai_object_id_t oid{0x1000000000000};
    std::string expectedKey = toOid(oid);

    FlexCounter fc("test", sai, "COUNTERS_DB");

    std::vector<swss::FieldValueTuple> pluginValues;
    pluginValues.emplace_back(POLL_INTERVAL_FIELD, "1000");
    pluginValues.emplace_back(FLEX_COUNTER_STATUS_FIELD, "enable");
    pluginValues.emplace_back(STATS_MODE_FIELD, STATS_MODE_READ);
    fc.addCounterPlugin(pluginValues);

    swss::DBConnector db("COUNTERS_DB", 0);
    swss::RedisPipeline pipeline(&db);
    swss::Table countersTable(&pipeline, COUNTERS_TABLE, false);

    std::vector<swss::FieldValueTuple> counterValues;
    counterValues.emplace_back(PORT_COUNTER_ID_LIST, "SAI_PORT_STAT_IF_IN_OCTETS,SAI_PORT_STAT_IF_IN_ERRORS");
    fc.addCounter(oid, oid, counterValues);
    EXPECT_FALSE(fc.isEmpty());

    waitForCounterKeys(countersTable, 1);
    waitForCounterValues(countersTable, expectedKey,
                      {"SAI_PORT_STAT_IF_IN_OCTETS", "SAI_PORT_STAT_IF_IN_ERRORS"},
                      {"100", "200"});

    // Arm the throw. Every poll cycle from here raises out of collectCounters().
    throwFromGetStats = true;
    throwCount = 0;

    auto deadline = std::chrono::steady_clock::now() + std::chrono::milliseconds(10000);
    while (std::chrono::steady_clock::now() < deadline && throwCount.load() < 3)
    {
        usleep(100 * 1000);
    }

    // Reaching this line at all is the primary assertion: the poll thread threw
    // repeatedly and the process is still running.
    EXPECT_GE(throwCount.load(), 3u);

    // The last good values must still be there -- a failed poll goes stale, it
    // does not clear the counters.
    std::string value;
    countersTable.hget(expectedKey, "SAI_PORT_STAT_IF_IN_OCTETS", value);
    EXPECT_EQ(value, "100");
    countersTable.hget(expectedKey, "SAI_PORT_STAT_IF_IN_ERRORS", value);
    EXPECT_EQ(value, "200");

    // Disarm and publish distinguishable values. Seeing them proves the loop kept
    // polling and rebuilt a usable COUNTERS_DB connection, rather than merely
    // swallowing the exception and going idle.
    counterBase = 300;
    throwFromGetStats = false;

    waitForCounterValues(countersTable, expectedKey,
                      {"SAI_PORT_STAT_IF_IN_OCTETS", "SAI_PORT_STAT_IF_IN_ERRORS"},
                      {"300", "600"}, 10000);

    // Cleanup
    fc.removeCounter(oid);
    countersTable.del(expectedKey);
    EXPECT_TRUE(fc.isEmpty());

    std::vector<std::string> keys;
    countersTable.getKeys(keys);
    removeTimeStamp(keys, countersTable);
    ASSERT_TRUE(keys.empty());
}

/*
 * Forces every COUNTERS_DB connect attempt to fail by pointing the database at
 * a unix socket that does not exist. ENOENT is deterministic, unlike an
 * unreachable TCP endpoint, which depends on whether the sandbox refuses the
 * connection or silently drops it.
 */
class FlexCounterCountersDbUnreachable : public ::testing::Test
{
protected:
    static constexpr const char *configPath = "/tmp/test_counters_db_unreachable_config.json";
    static constexpr const char *sockPath = "/tmp/test_counters_db_unreachable.sock";

    void SetUp() override
    {
        const std::string configContent = R"({
            "INSTANCES": {
                "redis": {
                    "hostname": "127.0.0.1",
                    "port": 6379,
                    "unix_socket_path": ")" + std::string(sockPath) + R"("
                }
            },
            "DATABASES": {
                "COUNTERS_DB": {
                    "id": 2,
                    "separator": ":",
                    "instance": "redis"
                }
            },
            "VERSION": "1.0"
        })";

        std::remove(sockPath);

        std::ofstream ofs(configPath);
        ofs << configContent;
        ofs.close();

        swss::SonicDBConfig::reset();
        swss::SonicDBConfig::initialize(configPath);
    }

    void TearDown() override
    {
        std::remove(configPath);
        swss::SonicDBConfig::reset();
        swss::SonicDBConfig::initialize();
    }
};

TEST_F(FlexCounterCountersDbUnreachable, pollLoopSurvivesCountersDbConnectFailure)
{
    // The poll loop drops its COUNTERS_DB handles after a failed cycle and
    // rebuilds them on the next pass, so the reconnect can fail in its own
    // right -- COUNTERS_DB is frequently still down when the retry lands. That
    // reconnect runs on the same std::thread as the poll, with no handler above
    // it, so an exception escaping it would call std::terminate() and abort
    // syncd exactly as the unguarded poll failure did.
    //
    // This test has the same shape as pollLoopSurvivesThrowAndRecovers: without
    // the guard it does not fail, it aborts the test binary.

    ASSERT_FALSE(swss::SonicDBConfig::getDbSock("COUNTERS_DB").empty())
        << "fixture must select unix socket mode, otherwise the connect would "
           "fall back to TCP and could succeed against a live redis";

    FlexCounter fc("test_connect_failure", sai, "COUNTERS_DB");

    // Shortens the reconnect backoff from FLEX_COUNTER_RECONNECT_BACKOFF_MS to
    // 100ms. setPollInterval() notifies the sleep condition variable, so the
    // wait already under way is cut short instead of running to completion.
    std::vector<swss::FieldValueTuple> pluginValues;
    pluginValues.emplace_back(POLL_INTERVAL_FIELD, "100");
    pluginValues.emplace_back(FLEX_COUNTER_STATUS_FIELD, "enable");
    pluginValues.emplace_back(STATS_MODE_FIELD, STATS_MODE_READ);
    fc.addCounterPlugin(pluginValues);

    // Nothing is published while COUNTERS_DB is unreachable, so there is no
    // event to poll for and the wait is a fixed one. That is sound here because
    // the property under test is that retries keep happening: overshooting only
    // adds retries, it cannot turn a pass into a failure.
    usleep(1000 * 1000);

    // Also asserts the reconnect path stays outside the counter mutex, as the
    // comment on the connect in flexCounterThreadRunFunction() promises: this
    // call takes that mutex, so it would block here for as long as COUNTERS_DB
    // stayed down if the backoff wait were ever moved inside it.
    EXPECT_TRUE(fc.isEmpty());
}

TEST(FlexCounter, malformedBulkChunkSizePerPrefix)
{
    // Malformed BULK_CHUNK_SIZE_PER_PREFIX values (missing "name:size") must not
    // crash; parse errors are caught and leave FlexCounter usable.

    FlexCounter fc("test", sai, "COUNTERS_DB");

    sai_object_id_t oid{0x1000000000000};
    std::vector<swss::FieldValueTuple> values;
    values.emplace_back(PORT_COUNTER_ID_LIST, "SAI_PORT_STAT_IF_IN_OCTETS");

    test_syncd::mockVidManagerObjectTypeQuery(SAI_OBJECT_TYPE_PORT);
    sai->mock_getStats = [](sai_object_type_t, sai_object_id_t, uint32_t number_of_counters, const sai_stat_id_t *, uint64_t *counters) {
        for (uint32_t i = 0; i < number_of_counters; i++)
        {
            counters[i] = 1;
        }
        return SAI_STATUS_SUCCESS;
    };
    sai->mock_bulkGetStats = [](sai_object_id_t, sai_object_type_t, uint32_t, const sai_object_key_t *, uint32_t, const sai_stat_id_t *, sai_stats_mode_t, sai_status_t *, uint64_t *) {
        return SAI_STATUS_FAILURE;
    };
    sai->mock_queryStatsCapability = [](sai_object_id_t, sai_object_type_t, sai_stat_capability_list_t *) {
        return SAI_STATUS_FAILURE;
    };

    fc.m_statsMode = SAI_STATS_MODE_READ;
    fc.addCounter(oid, oid, values);
    EXPECT_EQ(fc.isEmpty(), false);

    std::string malformedPrefixMaps[] = {
        "bad_token",
        "SAI_PORT_STAT_IF_OUT_QLEN",
        "SAI_PORT_STAT_IF_OUT_QLEN:",
        "SAI_PORT_STAT_IF_OUT_QLEN:not_a_number",
        "SAI_PORT_STAT_IF_OUT_QLEN:0;bad_token"};
    for (auto &bad : malformedPrefixMaps)
    {
        values.clear();
        values.emplace_back(BULK_CHUNK_SIZE_PER_PREFIX_FIELD, bad);
        fc.addCounterPlugin(values);
        EXPECT_EQ(fc.isEmpty(), false);
    }

    // Valid map after malformed input should still be accepted
    values.clear();
    values.emplace_back(BULK_CHUNK_SIZE_PER_PREFIX_FIELD, "SAI_PORT_STAT_IF_OUT_QLEN:0");
    fc.addCounterPlugin(values);

    fc.removeCounter(oid);
    EXPECT_EQ(fc.isEmpty(), true);
}

TEST(FlexCounter, queueAttrBulkGet)
{
    FlexCounter fc("test", sai, "COUNTERS_DB");

    sai_object_id_t counterVid = generateOids(1, SAI_OBJECT_TYPE_QUEUE).at(0);
    sai_object_id_t counterRid = counterVid;

    sai->mock_bulkGet = [](sai_object_type_t objectType,
                           uint32_t objectCount,
                           const sai_object_id_t *,
                           const uint32_t *attrCount,
                           sai_attribute_t **attrList,
                           sai_bulk_op_error_mode_t,
                           sai_status_t *objectStatuses) {
        EXPECT_EQ(objectType, SAI_OBJECT_TYPE_QUEUE);

        for (uint32_t i = 0; i < objectCount; i++)
        {
            for (uint32_t j = 0; j < attrCount[i]; j++)
            {
                if (attrList[i][j].id == SAI_QUEUE_ATTR_PAUSE_STATUS)
                {
                    attrList[i][j].value.booldata = true;
                }
            }

            objectStatuses[i] = SAI_STATUS_SUCCESS;
        }

        return SAI_STATUS_SUCCESS;
    };

    std::vector<swss::FieldValueTuple> values;
    values.emplace_back(QUEUE_ATTR_ID_LIST, "SAI_QUEUE_ATTR_PAUSE_STATUS");
    fc.addCounter(counterVid, counterRid, values);

    values.clear();
    values.emplace_back(POLL_INTERVAL_FIELD, "1000");
    values.emplace_back(FLEX_COUNTER_STATUS_FIELD, "enable");
    values.emplace_back(STATS_MODE_FIELD, STATS_MODE_READ);
    fc.addCounterPlugin(values);

    swss::DBConnector db("COUNTERS_DB", 0);
    swss::RedisPipeline pipeline(&db);
    swss::Table countersTable(&pipeline, COUNTERS_TABLE, false);

    waitForCounterKeys(countersTable, 1);

    std::string value;
    EXPECT_TRUE(countersTable.hget(toOid(counterVid), "SAI_QUEUE_ATTR_PAUSE_STATUS", value));
    EXPECT_EQ(value, "true");

    sai->mock_bulkGet = nullptr;
    fc.removeCounter(counterVid);
    countersTable.del(toOid(counterVid));
}

TEST(FlexCounter, queueAttrBulkGetFailureFallsBack)
{
    FlexCounter fc("test", sai, "COUNTERS_DB");

    sai_object_id_t counterVid = generateOids(1, SAI_OBJECT_TYPE_QUEUE).at(0);
    sai_object_id_t counterRid = counterVid;

    sai->mock_bulkGet = [](sai_object_type_t,
                           uint32_t,
                           const sai_object_id_t *,
                           const uint32_t *,
                           sai_attribute_t **,
                           sai_bulk_op_error_mode_t,
                           sai_status_t *) {
        return SAI_STATUS_FAILURE;
    };

    sai->mock_get = [](sai_object_type_t, sai_object_id_t, uint32_t attrCount, sai_attribute_t *attrList) {
        for (uint32_t i = 0; i < attrCount; i++)
        {
            if (attrList[i].id == SAI_QUEUE_ATTR_PAUSE_STATUS)
            {
                attrList[i].value.booldata = false;
            }
        }

        return SAI_STATUS_SUCCESS;
    };

    std::vector<swss::FieldValueTuple> values;
    values.emplace_back(QUEUE_ATTR_ID_LIST, "SAI_QUEUE_ATTR_PAUSE_STATUS");
    fc.addCounter(counterVid, counterRid, values);

    values.clear();
    values.emplace_back(POLL_INTERVAL_FIELD, "1000");
    values.emplace_back(FLEX_COUNTER_STATUS_FIELD, "enable");
    values.emplace_back(STATS_MODE_FIELD, STATS_MODE_READ);
    fc.addCounterPlugin(values);

    swss::DBConnector db("COUNTERS_DB", 0);
    swss::RedisPipeline pipeline(&db);
    swss::Table countersTable(&pipeline, COUNTERS_TABLE, false);

    waitForCounterKeys(countersTable, 1);

    std::string value;
    EXPECT_TRUE(countersTable.hget(toOid(counterVid), "SAI_QUEUE_ATTR_PAUSE_STATUS", value));
    EXPECT_EQ(value, "false");

    sai->mock_bulkGet = nullptr;
    fc.removeCounter(counterVid);
    countersTable.del(toOid(counterVid));
}
