/**
 * @file TestPortPhySerdesAttr.cpp
 * @brief Unit tests for PORT_SERDES_ATTR flex counter functionality
 *
 * Tests implementation according to UT Plan:
 * 1. sai_serialize_port_serdes_attr() function
 * 2. sai_deserialize_port_serdes_attr() function
 * 3. collectData() with mocked SAI and counters DB validation
 */

#include "FlexCounter.h"
#include "DisabledRedisClient.h"
#include "VirtualOidTranslator.h"
#include "sai_serialize.h"
#include "MockableSaiInterface.h"
#include "MockHelper.h"
#include "PollCycleGuard.h"
#include "swss/table.h"
#include "swss/schema.h"
#include "syncd/SaiSwitch.h"
#include <chrono>
#include <string>
#include <gtest/gtest.h>
#include <memory>
#include <functional>
#include <future>
#include <thread>
#include <nlohmann/json.hpp>

using namespace saimeta;
using namespace sairedis;
using namespace syncd;
using namespace std;
using json = nlohmann::json;

static const std::string ATTR_TYPE_PORT_PHY_SERDES_ATTR = "Port Serdes Attributes";
static const uint32_t TEST_LANE_COUNT = 4;
static const uint32_t TEST_TAP_COUNT = 6;

template <typename T>
std::string toOid(T value)
{
    SWSS_LOG_ENTER();
    std::ostringstream ostream;
    ostream << "oid:0x" << std::hex << value;
    return ostream.str();
}


class TestPortPhySerdesAttr : public ::testing::Test
{
protected:
    void SetUp() override
    {
        sai = std::make_shared<MockableSaiInterface>();

        sai->mock_switchIdQuery = [](sai_object_id_t) {
            return 0x21000000000000;
        };

        // No VID allocation is needed: these tests insert known mappings.
        translator = std::make_shared<VirtualOidTranslator>(
                std::make_shared<DisabledRedisClient>(), nullptr, sai);
        flexCounter = std::make_shared<FlexCounter>(
                "TEST_PORT_SERDES_ATTR", sai, "COUNTERS_DB", false, translator);

        // Setup test port serdes OID and port OID
        // PORT_SERDES object type = 87 (0x57), so OID is 0x57000000000001
        testPortSerdesOid = 0x57000000000001;
        testPortSerdesRid = 0x57000000000001;
        testPortOid = 0x1000000000001;
        testPortRid = 0x1000000000099;
    }

    void TearDown() override
    {
        flexCounter.reset();
        translator.reset();
        sai.reset();
    }

    void populatePortVidToRid(sai_object_id_t portVid, sai_object_id_t portRid)
    {
        SWSS_LOG_ENTER();
        // Keep the Redis entry absent so a direct VIDTORID lookup cannot pass.
        swss::DBConnector asicDb("ASIC_DB", 0);
        asicDb.hdel("VIDTORID", toOid(portVid));
        translator->insertRidAndVid(portRid, portVid);
        ASSERT_EQ(asicDb.hget("VIDTORID", toOid(portVid)), nullptr);
    }

    std::shared_ptr<VirtualOidTranslator> translator;
    std::shared_ptr<MockableSaiInterface> sai;
    std::shared_ptr<FlexCounter> flexCounter;
    sai_object_id_t testPortSerdesOid;
    sai_object_id_t testPortSerdesRid;
    sai_object_id_t testPortOid;
    sai_object_id_t testPortRid;
};

TEST_F(TestPortPhySerdesAttr, SerializePortSerdesAttr)
{
    sai_port_serdes_attr_t attr = SAI_PORT_SERDES_ATTR_RX_VGA;
    std::string result = sai_serialize_port_serdes_attr(attr);
    EXPECT_EQ(result, "SAI_PORT_SERDES_ATTR_RX_VGA");

    attr = SAI_PORT_SERDES_ATTR_TX_FIR_TAPS_LIST;
    result = sai_serialize_port_serdes_attr(attr);
    EXPECT_EQ(result, "SAI_PORT_SERDES_ATTR_TX_FIR_TAPS_LIST");

    attr = SAI_PORT_SERDES_ATTR_TX_FIR_COUNT;
    result = sai_serialize_port_serdes_attr(attr);
    EXPECT_EQ(result, "SAI_PORT_SERDES_ATTR_TX_FIR_COUNT");
}

TEST_F(TestPortPhySerdesAttr, DeserializePortSerdesAttr)
{
    sai_port_serdes_attr_t attr_out;

    std::string input = "SAI_PORT_SERDES_ATTR_RX_VGA";
    sai_deserialize_port_serdes_attr(input, attr_out);
    EXPECT_EQ(attr_out, SAI_PORT_SERDES_ATTR_RX_VGA);

    input = "SAI_PORT_SERDES_ATTR_TX_FIR_TAPS_LIST";
    sai_deserialize_port_serdes_attr(input, attr_out);
    EXPECT_EQ(attr_out, SAI_PORT_SERDES_ATTR_TX_FIR_TAPS_LIST);

    input = "SAI_PORT_SERDES_ATTR_TX_FIR_COUNT";
    sai_deserialize_port_serdes_attr(input, attr_out);
    EXPECT_EQ(attr_out, SAI_PORT_SERDES_ATTR_TX_FIR_COUNT);
}

/**
 * Test collectData() with mocked SAI and COUNTERS_DB validation
 * This test verifies the complete data collection workflow:
 * 1. Mock SAI interface returns realistic PORT_SERDES attribute data
 * 2. FlexCounter collects the data via collectData()
 * 3. Verify collected data is properly written to COUNTERS_DB with friendly aliases
 *
 * This test validates the complete PORT_SERDES_ATTR collection workflow
 * including RX_VGA and TX_FIR_TAPS_LIST attributes.
 */
TEST_F(TestPortPhySerdesAttr, CollectDataAndValidateCountersDB)
{
    // Setup mock for PORT_SERDES attributes with realistic data
    sai->mock_get = [this](sai_object_type_t object_type,
                      sai_object_id_t object_id,
                      uint32_t attr_count,
                      sai_attribute_t *attr_list) -> sai_status_t
    {
        if (object_type == SAI_OBJECT_TYPE_PORT_SERDES) {
            for (uint32_t i = 0; i < attr_count; i++) {
                switch (attr_list[i].id) {
                    case SAI_PORT_SERDES_ATTR_PORT_ID:
                        ADD_FAILURE() << "Unexpected PORT_SERDES PORT_ID GET";
                        return SAI_STATUS_FAILURE;

                    case SAI_PORT_SERDES_ATTR_TX_FIR_COUNT:
                        // Return tap count
                        attr_list[i].value.u32 = TEST_TAP_COUNT;
                        break;

                    case SAI_PORT_SERDES_ATTR_RX_VGA:
                        if (attr_list[i].value.u32list.list == nullptr) {
                            // First call: return count needed
                            attr_list[i].value.u32list.count = TEST_LANE_COUNT;
                            return SAI_STATUS_BUFFER_OVERFLOW;
                        } else {
                            // Second call: fill actual data
                            uint32_t count = attr_list[i].value.u32list.count;
                            for (uint32_t lane = 0; lane < count && lane < TEST_LANE_COUNT; lane++) {
                                attr_list[i].value.u32list.list[lane] = 177 + lane; // VGA values: 177, 178, 179, 180
                            }
                            attr_list[i].value.u32list.count = std::min(count, TEST_LANE_COUNT);
                        }
                        break;

                    case SAI_PORT_SERDES_ATTR_TX_FIR_TAPS_LIST:
                        if (attr_list[i].value.portserdestaps.list == nullptr) {
                            // First call: return tap count needed
                            attr_list[i].value.portserdestaps.count = TEST_TAP_COUNT;
                            return SAI_STATUS_BUFFER_OVERFLOW;
                        } else {
                            // Second call: fill actual data
                            uint32_t tap_count = attr_list[i].value.portserdestaps.count;
                            for (uint32_t tap_idx = 0; tap_idx < tap_count && tap_idx < TEST_TAP_COUNT; tap_idx++) {
                                if (attr_list[i].value.portserdestaps.list[tap_idx].list == nullptr) {
                                    // Query for lane count for this tap
                                    attr_list[i].value.portserdestaps.list[tap_idx].count = TEST_LANE_COUNT;
                                } else {
                                    // Fill lane values for this tap
                                    uint32_t lane_count = attr_list[i].value.portserdestaps.list[tap_idx].count;
                                    for (uint32_t lane = 0; lane < lane_count && lane < TEST_LANE_COUNT; lane++) {
                                        // Generate tap values: tap0: -23,-22,-21,-20, tap1: -13,-12,-11,-10, etc.
                                        int32_t base_value = -23 + (tap_idx * 10);
                                        attr_list[i].value.portserdestaps.list[tap_idx].list[lane] = base_value + lane;
                                    }
                                    attr_list[i].value.portserdestaps.list[tap_idx].count = std::min(lane_count, TEST_LANE_COUNT);
                                }
                            }
                            attr_list[i].value.portserdestaps.count = std::min(tap_count, TEST_TAP_COUNT);
                        }
                        break;

                    default:
                        return SAI_STATUS_NOT_SUPPORTED;
                }
            }
            return SAI_STATUS_SUCCESS;
        } else if (object_type == SAI_OBJECT_TYPE_PORT) {
            EXPECT_EQ(object_id, testPortRid);
            for (uint32_t i = 0; i < attr_count; i++) {
                if (attr_list[i].id == SAI_PORT_ATTR_HW_LANE_LIST) {
                    if (attr_list[i].value.u32list.list == nullptr) {
                        // Return lane count
                        attr_list[i].value.u32list.count = TEST_LANE_COUNT;
                        return SAI_STATUS_BUFFER_OVERFLOW;
                    } else {
                        // Fill lane list
                        uint32_t count = attr_list[i].value.u32list.count;
                        for (uint32_t lane = 0; lane < count && lane < TEST_LANE_COUNT; lane++) {
                            attr_list[i].value.u32list.list[lane] = lane;
                        }
                        attr_list[i].value.u32list.count = std::min(count, TEST_LANE_COUNT);
                        return SAI_STATUS_SUCCESS;
                    }
                }
            }
        }
        return SAI_STATUS_INVALID_PARAMETER;
    };

    ASSERT_NO_FATAL_FAILURE(populatePortVidToRid(testPortOid, testPortRid));

    // Setup COUNTERS_PORT_SERDES_ID_TO_PORT_ID_MAP in COUNTERS_DB
    swss::DBConnector db("COUNTERS_DB", 0);
    swss::Table portSerdesIdToPortIdTable(&db, "COUNTERS_PORT_SERDES_ID_TO_PORT_ID_MAP");
    portSerdesIdToPortIdTable.hset("", toOid(testPortSerdesOid), toOid(testPortOid));

    vector<swss::FieldValueTuple> portSerdesAttrValues;

    std::string attrIds = "SAI_PORT_SERDES_ATTR_RX_VGA,SAI_PORT_SERDES_ATTR_TX_FIR_TAPS_LIST";

    portSerdesAttrValues.emplace_back(PORT_PHY_SERDES_ATTR_ID_LIST, attrIds);

    test_syncd::mockVidManagerObjectTypeQuery(SAI_OBJECT_TYPE_PORT_SERDES);

    flexCounter->addCounter(testPortSerdesOid, testPortSerdesRid, portSerdesAttrValues);

    vector<swss::FieldValueTuple> pluginValues;
    pluginValues.emplace_back(POLL_INTERVAL_FIELD, "1000");
    pluginValues.emplace_back(FLEX_COUNTER_STATUS_FIELD, "enable");
    pluginValues.emplace_back(STATS_MODE_FIELD, STATS_MODE_READ);
    flexCounter->addCounterPlugin(pluginValues);

    usleep(1000 * 1050); // 1.05 seconds to ensure at least one poll cycle

    // Connect to COUNTERS_DB and verify entries in PORT_PHY_ATTR_TABLE
    swss::RedisPipeline pipeline(&db);
    swss::Table portPhyAttrTable(&pipeline, PORT_PHY_ATTR_TABLE, false);

    // The key should be the port VID (not port serdes VID)
    std::string expectedKey = toOid(testPortOid);

    // Validate RX_VGA with friendly alias "rx_vga"
    std::string rxVgaValue;
    bool found = portPhyAttrTable.hget(expectedKey, "rx_vga", rxVgaValue);
    EXPECT_TRUE(found) << "rx_vga not found in COUNTERS_DB PORT_PHY_ATTR_TABLE table";

    // Parse JSON and validate structure
    json rxVgaJson;
    try {
        rxVgaJson = json::parse(rxVgaValue);
    } catch (const json::parse_error& e) {
        FAIL() << "Failed to parse rx_vga as JSON: " << e.what()
               << "\nValue: " << rxVgaValue;
    }

    // Verify it's a JSON object
    EXPECT_TRUE(rxVgaJson.is_object())
        << "rx_vga should be a JSON object\nActual: " << rxVgaValue;

    // Verify we have exactly TEST_LANE_COUNT lanes
    EXPECT_EQ(rxVgaJson.size(), TEST_LANE_COUNT)
        << "rx_vga should have " << TEST_LANE_COUNT << " lanes";

    // Verify lane keys are exactly "0", "1", "2", "3"
    for (uint32_t lane = 0; lane < TEST_LANE_COUNT; lane++) {
        std::string lane_key = std::to_string(lane);
        EXPECT_TRUE(rxVgaJson.contains(lane_key))
            << "Missing lane key '" << lane_key << "' in rx_vga JSON";
    }

    // Verify each lane's value
    for (uint32_t lane = 0; lane < TEST_LANE_COUNT; lane++) {
        std::string lane_key = std::to_string(lane);
        uint32_t expected_vga = 177 + lane;

        ASSERT_TRUE(rxVgaJson.contains(lane_key))
            << "Missing lane " << lane << " in rx_vga";

        ASSERT_TRUE(rxVgaJson[lane_key].is_number_integer())
            << "Lane " << lane << " value should be an integer";

        uint32_t actual_vga = rxVgaJson[lane_key].get<uint32_t>();
        EXPECT_EQ(actual_vga, expected_vga)
            << "Lane " << lane << " VGA should be " << expected_vga
            << " but got " << actual_vga;
    }

    // Validate TX_FIR_TAPS_LIST with friendly alias "tx_fir_taps_list"
    std::string txFirTapsValue;
    found = portPhyAttrTable.hget(expectedKey, "tx_fir_taps_list", txFirTapsValue);
    EXPECT_TRUE(found) << "tx_fir_taps_list not found in COUNTERS_DB PORT_SERDES_ATTR table";

    // Parse JSON and validate structure
    json txFirTapsJson;
    try {
        txFirTapsJson = json::parse(txFirTapsValue);
    } catch (const json::parse_error& e) {
        FAIL() << "Failed to parse tx_fir_taps_list as JSON: " << e.what()
               << "\nValue: " << txFirTapsValue;
    }

    // Verify it's a JSON object
    EXPECT_TRUE(txFirTapsJson.is_object())
        << "tx_fir_taps_list should be a JSON object\nActual: " << txFirTapsValue;

    // Verify we have exactly TEST_LANE_COUNT lanes
    EXPECT_EQ(txFirTapsJson.size(), TEST_LANE_COUNT)
        << "Should have " << TEST_LANE_COUNT << " lanes";

    // Verify that lane keys are exactly "0", "1", "2", ... "TEST_LANE_COUNT-1"
    for (uint32_t lane = 0; lane < TEST_LANE_COUNT; lane++) {
        std::string lane_key = std::to_string(lane);
        EXPECT_TRUE(txFirTapsJson.contains(lane_key))
            << "Missing lane key '" << lane_key << "' in JSON";
    }

    // Verify each lane's tap values with sequential tap numbering per lane
    for (uint32_t lane = 0; lane < TEST_LANE_COUNT; lane++) {
        std::string lane_key = std::to_string(lane);

        ASSERT_TRUE(txFirTapsJson.contains(lane_key))
            << "Missing lane " << lane << " in JSON";

        ASSERT_TRUE(txFirTapsJson[lane_key].is_array())
            << "Lane " << lane << " should be an array";

        const json& lane_taps = txFirTapsJson[lane_key];
        EXPECT_EQ(lane_taps.size(), TEST_TAP_COUNT)
            << "Lane " << lane << " should have " << TEST_TAP_COUNT << " taps";

        // Verify each tap in this lane (with sequential numbering: tap0, tap1, tap2...)
        for (uint32_t tap_idx = 0; tap_idx < TEST_TAP_COUNT; tap_idx++) {
            ASSERT_LT(tap_idx, lane_taps.size())
                << "Lane " << lane << " missing tap at index " << tap_idx;

            const json& tap_obj = lane_taps[tap_idx];
            ASSERT_TRUE(tap_obj.is_object())
                << "Lane " << lane << " tap " << tap_idx << " should be an object";

            std::string tap_key = "tap" + std::to_string(tap_idx);
            ASSERT_TRUE(tap_obj.contains(tap_key))
                << "Lane " << lane << " tap object at index " << tap_idx
                << " should have key '" << tap_key << "'";

            // Calculate expected value
            // tap_idx=0, base=-23: lane0=-23, lane1=-22, lane2=-21, lane3=-20
            // tap_idx=1, base=-13: lane0=-13, lane1=-12, lane2=-11, lane3=-10
            int32_t base_value = -23 + (tap_idx * 10);
            int32_t expected_value = base_value + lane;

            int32_t actual_value = tap_obj[tap_key].get<int32_t>();
            EXPECT_EQ(actual_value, expected_value)
                << "Lane " << lane << " " << tap_key << " should be " << expected_value
                << " but got " << actual_value;
        }
    }

    flexCounter->removeCounter(testPortSerdesOid);
}

/**
 * Collect RX VGA when the lane count is available, even if the tap count
 * cannot be read. Only TX FIR taps collection should be deferred.
 */
TEST_F(TestPortPhySerdesAttr, CollectDataPartialSuccess)
{
    sai_object_id_t partialSerdesOid = 0x57000000000002;
    sai_object_id_t partialSerdesRid = 0x57000000000002;
    sai_object_id_t partialPortOid   = 0x1000000000002;
    sai_object_id_t partialPortRid   = 0x100000000009a;

    sai->mock_get = [partialPortRid](sai_object_type_t object_type,
                      sai_object_id_t object_id,
                      uint32_t attr_count,
                      sai_attribute_t *attr_list) -> sai_status_t
    {
        if (object_type == SAI_OBJECT_TYPE_PORT_SERDES)
        {
            for (uint32_t i = 0; i < attr_count; i++)
            {
                switch (attr_list[i].id)
                {
                    case SAI_PORT_SERDES_ATTR_PORT_ID:
                        ADD_FAILURE() << "Unexpected PORT_SERDES PORT_ID GET";
                        return SAI_STATUS_FAILURE;

                    case SAI_PORT_SERDES_ATTR_TX_FIR_COUNT:
                        // Keep TX FIR taps unavailable while RX VGA is supported
                        return SAI_STATUS_OBJECT_IN_USE;

                    case SAI_PORT_SERDES_ATTR_RX_VGA:
                        if (attr_list[i].value.u32list.list == nullptr)
                        {
                            attr_list[i].value.u32list.count = TEST_LANE_COUNT;
                            return SAI_STATUS_BUFFER_OVERFLOW;
                        }
                        for (uint32_t lane = 0;
                             lane < attr_list[i].value.u32list.count
                             && lane < TEST_LANE_COUNT; lane++)
                        {
                            attr_list[i].value.u32list.list[lane] = 200 + lane;
                        }
                        attr_list[i].value.u32list.count =
                            std::min(attr_list[i].value.u32list.count,
                                     TEST_LANE_COUNT);
                        break;

                    default:
                        return SAI_STATUS_NOT_SUPPORTED;
                }
            }
            return SAI_STATUS_SUCCESS;
        }
        else if (object_type == SAI_OBJECT_TYPE_PORT)
        {
            EXPECT_EQ(object_id, partialPortRid);
            for (uint32_t i = 0; i < attr_count; i++)
            {
                if (attr_list[i].id == SAI_PORT_ATTR_HW_LANE_LIST)
                {
                    if (attr_list[i].value.u32list.list == nullptr)
                    {
                        attr_list[i].value.u32list.count = TEST_LANE_COUNT;
                        return SAI_STATUS_BUFFER_OVERFLOW;
                    }
                    for (uint32_t lane = 0;
                         lane < attr_list[i].value.u32list.count
                         && lane < TEST_LANE_COUNT; lane++)
                    {
                        attr_list[i].value.u32list.list[lane] = lane;
                    }
                    attr_list[i].value.u32list.count =
                        std::min(attr_list[i].value.u32list.count,
                                 TEST_LANE_COUNT);
                    return SAI_STATUS_SUCCESS;
                }
            }
        }
        return SAI_STATUS_INVALID_PARAMETER;
    };

    ASSERT_NO_FATAL_FAILURE(populatePortVidToRid(partialPortOid, partialPortRid));

    // Register the serdes→port VID mapping in COUNTERS_DB
    swss::DBConnector db("COUNTERS_DB", 0);
    swss::Table portSerdesIdToPortIdTable(
        &db, "COUNTERS_PORT_SERDES_ID_TO_PORT_ID_MAP");
    portSerdesIdToPortIdTable.hset(
        "", toOid(partialSerdesOid), toOid(partialPortOid));

    vector<swss::FieldValueTuple> portSerdesAttrValues;
    std::string attrIds =
        "SAI_PORT_SERDES_ATTR_RX_VGA,SAI_PORT_SERDES_ATTR_TX_FIR_TAPS_LIST";
    portSerdesAttrValues.emplace_back(PORT_PHY_SERDES_ATTR_ID_LIST, attrIds);

    test_syncd::mockVidManagerObjectTypeQuery(SAI_OBJECT_TYPE_PORT_SERDES);
    flexCounter->addCounter(
        partialSerdesOid, partialSerdesRid, portSerdesAttrValues);

    swss::Table portPhyAttrTable(&db, PORT_PHY_ATTR_TABLE);
    std::string expectedKey = toOid(partialPortOid);
    portPhyAttrTable.del(expectedKey);

    vector<swss::FieldValueTuple> pluginValues;
    pluginValues.emplace_back(POLL_INTERVAL_FIELD, "50");
    pluginValues.emplace_back(FLEX_COUNTER_STATUS_FIELD, "enable");
    pluginValues.emplace_back(STATS_MODE_FIELD, STATS_MODE_READ);
    flexCounter->addCounterPlugin(pluginValues);

    std::string rxVgaValue;
    bool foundRxVga = false;
    for (int attempt = 0; attempt < 60; ++attempt)
    {
        foundRxVga = portPhyAttrTable.hget(expectedKey, "rx_vga", rxVgaValue);
        if (foundRxVga)
            break;
        usleep(1000 * 50);
    }

    // removeCounter() synchronizes with the polling thread.
    flexCounter->removeCounter(partialSerdesOid);

    std::string txFirTapsValue;
    EXPECT_FALSE(portPhyAttrTable.hget(
        expectedKey, "tx_fir_taps_list", txFirTapsValue))
        << "TX FIR taps collection must wait for the tap count";

    EXPECT_TRUE(foundRxVga) << "RX VGA must not wait for the tap count";
    if (foundRxVga)
    {
        json expectedRx = json::object();
        for (uint32_t lane = 0; lane < TEST_LANE_COUNT; ++lane)
            expectedRx[std::to_string(lane)] = 200 + lane;
        EXPECT_EQ(expectedRx, json::parse(rxVgaValue));
    }
    portPhyAttrTable.del(expectedKey);
    portSerdesIdToPortIdTable.hdel("", toOid(partialSerdesOid));
}

// Exercise individual polls without enabling the background collector.
class TestPortPhySerdesAttrResize : public TestPortPhySerdesAttr
{
protected:
    void SetUp() override
    {
        TestPortPhySerdesAttr::SetUp();
        flexCounter->addCounterPlugin({{FLEX_COUNTER_STATUS_FIELD, "disable"}});

        // Use distinct VIDs and RIDs to check publication under the port VID.
        testPortSerdesOid = 0x570000000000f1;
        testPortSerdesRid = 0x570000000000b1;
        testPortOid = 0x10000000000f1;
        testPortRid = 0x10000000000b1;
        ASSERT_NO_FATAL_FAILURE(populatePortVidToRid(testPortOid, testPortRid));

        db.reset(new swss::DBConnector("COUNTERS_DB", 0));
        phyTable.reset(new swss::Table(db.get(), PORT_PHY_ATTR_TABLE));
        mappingTable.reset(new swss::Table(db.get(), "COUNTERS_PORT_SERDES_ID_TO_PORT_ID_MAP"));
        phyTable->del(toOid(testPortOid));
        phyTable->hset(toOid(testPortOid), "rx_vga", "previous-rx");
        phyTable->hset(toOid(testPortOid), "tx_fir_taps_list", "previous-taps");
        mappingTable->hset("", toOid(testPortSerdesOid), toOid(testPortOid));

        sai->mock_get = [this](sai_object_type_t type, sai_object_id_t rid,
                              uint32_t count, sai_attribute_t *attrs) -> sai_status_t
        {
            if (type == SAI_OBJECT_TYPE_PORT && rid == testPortRid &&
                count == 1 && attrs[0].id == SAI_PORT_ATTR_HW_LANE_LIST)
            {
                ++laneQueries;
                EXPECT_EQ(0u, attrs[0].value.u32list.count);
                EXPECT_EQ(nullptr, attrs[0].value.u32list.list);
                attrs[0].value.u32list.count = queriedLanes;
                return laneQueryStatus;
            }
            if (type == SAI_OBJECT_TYPE_PORT_SERDES && rid == testPortSerdesRid)
            {
                if (count == 1 && attrs[0].id == SAI_PORT_SERDES_ATTR_PORT_ID)
                {
                    ADD_FAILURE() << "Unexpected PORT_SERDES PORT_ID GET";
                    return SAI_STATUS_FAILURE;
                }
                if (count == 1 && attrs[0].id == SAI_PORT_SERDES_ATTR_TX_FIR_COUNT)
                {
                    ++tapQueries;
                    attrs[0].value.u32 = queriedTaps;
                    return tapQueryStatus;
                }
                ++collectionGets;
                if (onCollect)
                    return onCollect(count, attrs);
            }
            ADD_FAILURE() << "Unexpected GET: type=" << type << ", RID=" << toOid(rid);
            return SAI_STATUS_FAILURE;
        };
    }

    void TearDown() override
    {
        flexCounter.reset();
        if (phyTable)
        {
            phyTable->del(toOid(testPortOid));
            if (secondPortOid != SAI_NULL_OBJECT_ID)
                phyTable->del(toOid(secondPortOid));
        }
        if (mappingTable)
        {
            mappingTable->hdel("", toOid(testPortSerdesOid));
            if (secondSerdesOid != SAI_NULL_OBJECT_ID)
                mappingTable->hdel("", toOid(secondSerdesOid));
        }
        phyTable.reset();
        mappingTable.reset();
        db.reset();
        TestPortPhySerdesAttr::TearDown();
    }

    void registerCounter(bool rx = true, bool taps = true)
    {
        SWSS_LOG_ENTER();
        std::string ids;
        if (rx)
            ids = "SAI_PORT_SERDES_ATTR_RX_VGA";
        if (taps)
        {
            if (!ids.empty())
                ids += ",";
            ids += "SAI_PORT_SERDES_ATTR_TX_FIR_TAPS_LIST";
        }
        test_syncd::mockVidManagerObjectTypeQuery(SAI_OBJECT_TYPE_PORT_SERDES);
        flexCounter->addCounter(testPortSerdesOid, testPortSerdesRid,
                {{PORT_PHY_SERDES_ATTR_ID_LIST, ids}});
        EXPECT_EQ(0u, collectionGets);
        EXPECT_EQ(1u, laneQueries);
        EXPECT_EQ(1u, tapQueries);
    }

    void poll()
    {
        SWSS_LOG_ENTER();
        swss::Table countersTable(db.get(), "COUNTERS");
        std::unique_lock<std::mutex> lock(flexCounter->m_syncState.mutex);
        PollCycleGuard cycle(flexCounter->m_syncState);
        flexCounter->collectCounters(countersTable, lock);
    }

    void expectCapacity(uint32_t count, sai_attribute_t *attrs,
                        uint32_t lanes, uint32_t taps)
    {
        SWSS_LOG_ENTER();
        for (uint32_t i = 0; i < count; ++i)
        {
            if (attrs[i].id == SAI_PORT_SERDES_ATTR_RX_VGA)
            {
                EXPECT_EQ(lanes, attrs[i].value.u32list.count);
                EXPECT_NE(nullptr, attrs[i].value.u32list.list);
            }
            else
            {
                ASSERT_EQ(SAI_PORT_SERDES_ATTR_TX_FIR_TAPS_LIST, attrs[i].id);
                auto &list = attrs[i].value.portserdestaps;
                ASSERT_EQ(taps, list.count);
                if (taps == 0)
                    continue;
                ASSERT_NE(nullptr, list.list);
                for (uint32_t tap = 0; tap < list.count; ++tap)
                {
                    EXPECT_EQ(lanes, list.list[tap].count) << "tap " << tap;
                    EXPECT_NE(nullptr, list.list[tap].list) << "tap " << tap;
                }
            }
        }
    }

    // Fill only a successful GET. Guard every write by the capacity supplied
    // by the caller, so a regression fails the test instead of overrunning it.
    sai_status_t completeGet(uint32_t count, sai_attribute_t *attrs,
                             uint32_t lanes, uint32_t taps)
    {
        SWSS_LOG_ENTER();
        for (uint32_t i = 0; i < count; ++i)
        {
            if (attrs[i].id == SAI_PORT_SERDES_ATTR_RX_VGA)
            {
                auto &list = attrs[i].value.u32list;
                if (!list.list || list.count < lanes)
                {
                    ADD_FAILURE() << "RX_VGA buffer was not resized";
                    return SAI_STATUS_FAILURE;
                }
                for (uint32_t lane = 0; lane < lanes; ++lane)
                    list.list[lane] = 100 + lane;
                list.count = lanes;
            }
            else if (attrs[i].id == SAI_PORT_SERDES_ATTR_TX_FIR_TAPS_LIST)
            {
                auto &list = attrs[i].value.portserdestaps;
                if (!list.list || list.count < taps)
                {
                    ADD_FAILURE() << "Outer tap buffer was not resized";
                    return SAI_STATUS_FAILURE;
                }
                for (uint32_t tap = 0; tap < taps; ++tap)
                {
                    auto &inner = list.list[tap];
                    if (!inner.list || inner.count < lanes)
                    {
                        ADD_FAILURE() << "Lane buffer was not resized for tap " << tap;
                        return SAI_STATUS_FAILURE;
                    }
                    for (uint32_t lane = 0; lane < lanes; ++lane)
                        inner.list[lane] = -100 + 10 * static_cast<int32_t>(tap) + static_cast<int32_t>(lane);
                    inner.count = lanes;
                }
                list.count = taps;
            }
            else
            {
                ADD_FAILURE() << "Unexpected collection attribute " << attrs[i].id;
                return SAI_STATUS_FAILURE;
            }
        }
        return SAI_STATUS_SUCCESS;
    }

    void expectPublished(uint32_t lanes, uint32_t taps, bool rx = true, bool tx = true)
    {
        SWSS_LOG_ENTER();
        json expectedRx = json::object();
        json expectedTx = json::object();
        for (uint32_t lane = 0; lane < lanes; ++lane)
        {
            const auto key = std::to_string(lane);
            expectedRx[key] = 100 + lane;
            expectedTx[key] = json::array();
            for (uint32_t tap = 0; tap < taps; ++tap)
            {
                const int32_t value = -100 + 10 * static_cast<int32_t>(tap) + static_cast<int32_t>(lane);
                expectedTx[key].push_back({{"tap" + std::to_string(tap), value}});
            }
        }
        std::string value;
        if (rx)
        {
            ASSERT_TRUE(phyTable->hget(toOid(testPortOid), "rx_vga", value));
            EXPECT_EQ(expectedRx, json::parse(value));
        }
        if (tx)
        {
            ASSERT_TRUE(phyTable->hget(toOid(testPortOid), "tx_fir_taps_list", value));
            EXPECT_EQ(expectedTx, json::parse(value));
        }
    }

    void expectUnchanged()
    {
        SWSS_LOG_ENTER();
        std::string value;
        ASSERT_TRUE(phyTable->hget(toOid(testPortOid), "rx_vga", value));
        EXPECT_EQ("previous-rx", value);
        ASSERT_TRUE(phyTable->hget(toOid(testPortOid), "tx_fir_taps_list", value));
        EXPECT_EQ("previous-taps", value);
    }

    std::unique_ptr<swss::DBConnector> db;
    std::unique_ptr<swss::Table> phyTable;
    std::unique_ptr<swss::Table> mappingTable;
    std::function<sai_status_t(uint32_t, sai_attribute_t *)> onCollect;
    uint32_t queriedLanes = 2;
    uint32_t queriedTaps = 3;
    uint32_t laneQueries = 0;
    uint32_t tapQueries = 0;
    uint32_t collectionGets = 0;
    sai_status_t laneQueryStatus = SAI_STATUS_BUFFER_OVERFLOW;
    sai_status_t tapQueryStatus = SAI_STATUS_SUCCESS;
    sai_object_id_t secondPortOid = SAI_NULL_OBJECT_ID;
    sai_object_id_t secondSerdesOid = SAI_NULL_OBJECT_ID;
};

TEST_F(TestPortPhySerdesAttrResize, UnknownPortVidIsNotMapped)
{
    // The translator has no RID for this port VID
    mappingTable->hset("", toOid(testPortSerdesOid), toOid(testPortOid + 1));
    test_syncd::mockVidManagerObjectTypeQuery(SAI_OBJECT_TYPE_PORT_SERDES);
    flexCounter->addCounter(testPortSerdesOid, testPortSerdesRid,
            {{PORT_PHY_SERDES_ATTR_ID_LIST,
              "SAI_PORT_SERDES_ATTR_RX_VGA,SAI_PORT_SERDES_ATTR_TX_FIR_TAPS_LIST"}});

    poll();
    EXPECT_EQ(0u, laneQueries);
    EXPECT_EQ(0u, collectionGets);
    expectUnchanged();
}

TEST_F(TestPortPhySerdesAttrResize, TapCountGrowthRetriesAndCachesCapacity)
{
    registerCounter(false, true);
    onCollect = [this](uint32_t count, sai_attribute_t *attrs) -> sai_status_t
    {
        EXPECT_EQ(1u, count);
        expectCapacity(count, attrs, 2, collectionGets == 1 ? 3 : 6);
        if (collectionGets == 1)
        {
            // Only the required outer count changes. There are still just
            // three allocated entries; the overflow handler must not read six.
            attrs[0].value.portserdestaps.count = 6;
            return SAI_STATUS_BUFFER_OVERFLOW;
        }
        if (collectionGets == 2)
            expectUnchanged();
        return completeGet(count, attrs, 2, 6);
    };

    poll();
    ASSERT_EQ(2u, collectionGets);
    expectPublished(2, 6, false, true);
    poll();
    EXPECT_EQ(3u, collectionGets);
    expectPublished(2, 6, false, true);
    // Explicit queries still report 3 taps: returned list counts take priority.
    EXPECT_EQ(1u, laneQueries);
    EXPECT_EQ(1u, tapQueries);
}

TEST_F(TestPortPhySerdesAttrResize, PendingRemovalWaitsForResizeRetry)
{
    registerCounter(false, true);

    std::promise<void> firstRead;
    auto entered = firstRead.get_future();
    std::promise<void> releaseRead;
    auto release = releaseRead.get_future().share();
    onCollect = [&](uint32_t count, sai_attribute_t *attrs) -> sai_status_t
    {
        expectCapacity(count, attrs, 2, collectionGets == 1 ? 3 : 6);
        if (collectionGets == 1)
        {
            firstRead.set_value();
            if (release.wait_for(std::chrono::seconds(5)) != std::future_status::ready)
            {
                ADD_FAILURE() << "Timed out waiting to release the SerDes read";
                return SAI_STATUS_FAILURE;
            }

            attrs[0].value.portserdestaps.count = 6;
            return SAI_STATUS_BUFFER_OVERFLOW;
        }

        // The retry uses the same registration and buffers before the polling thread
        // reaches its next safe release point, even with removal pending.
        EXPECT_NE(0u, flexCounter->m_syncState.pendingUpdates.load());
        return completeGet(count, attrs, 2, 6);
    };

    auto polling = std::async(std::launch::async, [this]
    {
        poll();
    });
    const auto readEntered = entered.wait_for(std::chrono::seconds(5));
    EXPECT_EQ(std::future_status::ready, readEntered);

    std::future<void> removal;
    if (readEntered == std::future_status::ready)
    {
        removal = std::async(std::launch::async, [this]
        {
            flexCounter->removeCounter(testPortSerdesOid);
        });
        const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(5);
        while (flexCounter->m_syncState.pendingUpdates.load() == 0 &&
               std::chrono::steady_clock::now() < deadline)
        {
            std::this_thread::sleep_for(std::chrono::milliseconds(1));
        }

        EXPECT_NE(0u, flexCounter->m_syncState.pendingUpdates.load());
        EXPECT_EQ(std::future_status::timeout, removal.wait_for(std::chrono::seconds(0)));
    }

    // Always unblock the read before waiting for either worker, including on
    // a failed expectation, so the fixture can safely destroy its state.
    releaseRead.set_value();
    polling.get();
    if (removal.valid())
    {
        removal.get();
    }

    EXPECT_EQ(2u, collectionGets);
    expectPublished(2, 6, false, true);
    phyTable->del(toOid(testPortOid));
    poll();
    EXPECT_EQ(2u, collectionGets);
    std::string value;
    EXPECT_FALSE(phyTable->hget(toOid(testPortOid), "tx_fir_taps_list", value));
}

TEST_F(TestPortPhySerdesAttrResize, RxVgaLaneGrowthRetriesAndCachesCapacity)
{
    registerCounter(true, false);
    onCollect = [this](uint32_t count, sai_attribute_t *attrs) -> sai_status_t
    {
        EXPECT_EQ(1u, count);
        expectCapacity(count, attrs, collectionGets == 1 ? 2 : 4, 3);
        if (collectionGets == 1)
        {
            attrs[0].value.u32list.count = 4;
            return SAI_STATUS_BUFFER_OVERFLOW;
        }
        return completeGet(count, attrs, 4, 3);
    };

    poll();
    ASSERT_EQ(2u, collectionGets);
    expectPublished(4, 3, true, false);
    poll();
    EXPECT_EQ(3u, collectionGets);
    EXPECT_EQ(1u, laneQueries);
    EXPECT_EQ(1u, tapQueries);
}

TEST_F(TestPortPhySerdesAttrResize, InnerLaneGrowthUsesLargestReturnedCount)
{
    registerCounter(false, true);
    onCollect = [this](uint32_t count, sai_attribute_t *attrs) -> sai_status_t
    {
        expectCapacity(count, attrs, collectionGets == 1 ? 2 : 8, 3);
        if (collectionGets == 1)
        {
            auto &list = attrs[0].value.portserdestaps;
            list.list[0].count = 4;
            list.list[2].count = 8;
            return SAI_STATUS_BUFFER_OVERFLOW;
        }
        return completeGet(count, attrs, 8, 3);
    };

    poll();
    EXPECT_EQ(2u, collectionGets);
    expectPublished(8, 3, false, true);
    EXPECT_EQ(1u, laneQueries);
    EXPECT_EQ(1u, tapQueries);
}

TEST_F(TestPortPhySerdesAttrResize, TapThenLaneOverflowUsesThirdAttempt)
{
    registerCounter(false, true);
    onCollect = [this](uint32_t count, sai_attribute_t *attrs) -> sai_status_t
    {
        expectCapacity(count, attrs, collectionGets < 3 ? 2 : 4,
                       collectionGets == 1 ? 3 : 6);
        if (collectionGets == 1)
        {
            attrs[0].value.portserdestaps.count = 6;
            return SAI_STATUS_BUFFER_OVERFLOW;
        }
        if (collectionGets == 2)
        {
            attrs[0].value.portserdestaps.list[5].count = 4;
            return SAI_STATUS_BUFFER_OVERFLOW;
        }
        return completeGet(count, attrs, 4, 6);
    };

    poll();
    ASSERT_EQ(3u, collectionGets);
    expectPublished(4, 6, false, true);
    poll();
    EXPECT_EQ(4u, collectionGets);
    EXPECT_EQ(1u, laneQueries);
    EXPECT_EQ(1u, tapQueries);
}

TEST_F(TestPortPhySerdesAttrResize, SimultaneousGrowthRebuildsBothAttributeBuffers)
{
    registerCounter();
    onCollect = [this](uint32_t count, sai_attribute_t *attrs) -> sai_status_t
    {
        EXPECT_EQ(2u, count);
        expectCapacity(count, attrs, collectionGets == 1 ? 2 : 4,
                       collectionGets == 1 ? 3 : 6);
        if (collectionGets == 1)
        {
            for (uint32_t i = 0; i < count; ++i)
            {
                if (attrs[i].id == SAI_PORT_SERDES_ATTR_RX_VGA)
                    attrs[i].value.u32list.count = 4;
                else
                {
                    attrs[i].value.portserdestaps.list[0].count = 4;
                    attrs[i].value.portserdestaps.count = 6;
                }
            }
            return SAI_STATUS_BUFFER_OVERFLOW;
        }
        return completeGet(count, attrs, 4, 6);
    };

    poll();
    EXPECT_EQ(2u, collectionGets);
    expectPublished(4, 6);
    EXPECT_EQ(1u, laneQueries);
    EXPECT_EQ(1u, tapQueries);
}

struct SerdesFallbackCounts
{
    uint32_t initialLanes;
    uint32_t initialTaps;
    uint32_t reportedTaps;
    uint32_t expectedTapCapacity;
};

class TestPortPhySerdesAttrFallback : public TestPortPhySerdesAttrResize,
                                    public ::testing::WithParamInterface<SerdesFallbackCounts>
{
};

TEST_P(TestPortPhySerdesAttrFallback, QueriesGrowTapBuffersOnly)
{
    const auto sizes = GetParam();
    queriedLanes = sizes.initialLanes;
    queriedTaps = sizes.initialTaps;
    registerCounter();
    // Lanes stay the same - HW_LANE_LIST is CREATE_ONLY.
    queriedTaps = sizes.reportedTaps;
    onCollect = [this, sizes](uint32_t count, sai_attribute_t *attrs) -> sai_status_t
    {
        expectCapacity(count, attrs,
                sizes.initialLanes,
                collectionGets == 1 ? sizes.initialTaps : sizes.expectedTapCapacity);
        if (collectionGets == 1)
            return SAI_STATUS_BUFFER_OVERFLOW; // Vendor leaves all counts unchanged.
        return completeGet(count, attrs, sizes.initialLanes, sizes.reportedTaps);
    };

    if (sizes.reportedTaps > sizes.initialTaps)
    {
        poll();
        ASSERT_EQ(2u, collectionGets);
        expectPublished(sizes.initialLanes, sizes.reportedTaps);
        EXPECT_EQ(1u, laneQueries);   // registration only, no fallback lane query
        EXPECT_EQ(2u, tapQueries);    // registration + fallback
        poll();
        EXPECT_EQ(3u, collectionGets);
        EXPECT_EQ(1u, laneQueries);
        EXPECT_EQ(2u, tapQueries);
    }
    else
    {
        // Taps unchanged - fallback should NOT retry.
        poll();
        EXPECT_EQ(1u, collectionGets);
        EXPECT_EQ(1u, laneQueries);
        EXPECT_EQ(2u, tapQueries);
        expectUnchanged();
    }
}

INSTANTIATE_TEST_SUITE_P(CountChanges, TestPortPhySerdesAttrFallback,
        ::testing::Values(
            SerdesFallbackCounts{2, 3, 6, 6},
            SerdesFallbackCounts{4, 6, 8, 8},
            SerdesFallbackCounts{2, 3, 3, 3}));

TEST_F(TestPortPhySerdesAttrResize, OverflowWithoutLargerCountsStops)
{
    registerCounter();
    onCollect = [this](uint32_t count, sai_attribute_t *attrs) -> sai_status_t
    {
        expectCapacity(count, attrs, 2, 3);
        return SAI_STATUS_BUFFER_OVERFLOW;
    };

    poll();
    EXPECT_EQ(1u, collectionGets);
    EXPECT_EQ(1u, laneQueries);   // registration only, no fallback lane query
    EXPECT_EQ(2u, tapQueries);    // registration + fallback
    expectUnchanged();

    // Second poll: query still runs (recovery path stays open), but logs are suppressed.
    poll();
    EXPECT_EQ(2u, collectionGets);
    EXPECT_EQ(1u, laneQueries);
    EXPECT_EQ(3u, tapQueries);    // registration + 2 fallback queries
    expectUnchanged();
}

TEST_F(TestPortPhySerdesAttrResize, FallbackRecoversAfterQueryReportsLargerCount)
{
    registerCounter(false, true);
    onCollect = [this](uint32_t count, sai_attribute_t *attrs) -> sai_status_t
    {
        if (attrs[0].value.portserdestaps.count < 6)
            return SAI_STATUS_BUFFER_OVERFLOW; // Vendor leaves all counts unchanged.
        return completeGet(count, attrs, 2, 6);
    };

    poll(); // The fallback query still returns 3 taps.
    EXPECT_EQ(1u, collectionGets);
    expectUnchanged();

    queriedTaps = 6;
    poll(); // The fallback query returns 6 taps.
    EXPECT_EQ(3u, collectionGets);
    expectPublished(2, 6, false, true);
}

TEST_F(TestPortPhySerdesAttrResize, OverflowCountAboveLimitIsRejected)
{
    registerCounter(false, true);
    onCollect = [this](uint32_t count, sai_attribute_t *attrs) -> sai_status_t
    {
        expectCapacity(count, attrs, 2, 3);
        if (collectionGets == 1)
        {
            attrs[0].value.portserdestaps.count = 65; // Above the limit.
            return SAI_STATUS_BUFFER_OVERFLOW;
        }
        return completeGet(count, attrs, 2, 3);
    };

    poll();
    EXPECT_EQ(1u, collectionGets);
    expectUnchanged();

    poll();
    EXPECT_EQ(2u, collectionGets);
    expectPublished(2, 3, false, true);
}

TEST_F(TestPortPhySerdesAttrResize, OverflowInnerLaneCountAboveLimitIsRejected)
{
    registerCounter(false, true);
    onCollect = [this](uint32_t count, sai_attribute_t *attrs) -> sai_status_t
    {
        expectCapacity(count, attrs, 2, 3);
        if (collectionGets == 1)
        {
            attrs[0].value.portserdestaps.list[0].count = 65; // Above the limit.
            return SAI_STATUS_BUFFER_OVERFLOW;
        }
        return completeGet(count, attrs, 2, 3);
    };

    poll();
    EXPECT_EQ(1u, collectionGets);
    expectUnchanged();

    poll();
    EXPECT_EQ(2u, collectionGets);
    expectPublished(2, 3, false, true);
}

TEST_F(TestPortPhySerdesAttrResize, TxFirCountAboveLimitAtRegistrationIsRejected)
{
    queriedTaps = 65;
    registerCounter(false, true);
    onCollect = [this](uint32_t count, sai_attribute_t *attrs) -> sai_status_t
    {
        return completeGet(count, attrs, 2, 3);
    };

    // Reject an invalid tap count at registration and during polling
    poll();
    EXPECT_EQ(0u, collectionGets);
    expectUnchanged();

    // A later poll refreshes the missing count and recovers without re-registration
    queriedTaps = 3;
    poll();
    EXPECT_EQ(1u, collectionGets);
    expectPublished(2, 3, false, true);
}

TEST_F(TestPortPhySerdesAttrResize, FailedCountQueriesStopWithoutRetry)
{
    registerCounter();
    tapQueryStatus = SAI_STATUS_FAILURE;
    // Failed queries must not corrupt cached capacities, even if they write data.
    queriedTaps = 9;
    onCollect = [](uint32_t, sai_attribute_t *) -> sai_status_t
    {
        return SAI_STATUS_BUFFER_OVERFLOW;
    };

    poll();
    ASSERT_EQ(1u, collectionGets);
    EXPECT_EQ(1u, laneQueries);   // registration only
    EXPECT_EQ(2u, tapQueries);    // registration + fallback (failed)
    expectUnchanged();
    onCollect = [this](uint32_t count, sai_attribute_t *attrs) -> sai_status_t
    {
        expectCapacity(count, attrs, 2, 3);
        return completeGet(count, attrs, 2, 3);
    };
    poll();
    EXPECT_EQ(2u, collectionGets);
    expectPublished(2, 3);
}

TEST_F(TestPortPhySerdesAttrResize, RetryLimitPreservesRequirementsForNextPoll)
{
    registerCounter(false, true);
    onCollect = [this](uint32_t count, sai_attribute_t *attrs) -> sai_status_t
    {
        expectCapacity(count, attrs, 2, 2 + collectionGets);
        ++attrs[0].value.portserdestaps.count;
        return SAI_STATUS_BUFFER_OVERFLOW;
    };

    poll();
    ASSERT_EQ(3u, collectionGets);
    expectUnchanged();
    onCollect = [this](uint32_t count, sai_attribute_t *attrs) -> sai_status_t
    {
        expectCapacity(count, attrs, 2, 6);
        return completeGet(count, attrs, 2, 6);
    };
    poll();
    EXPECT_EQ(4u, collectionGets);
    expectPublished(2, 6, false, true);
    EXPECT_EQ(1u, laneQueries);
    EXPECT_EQ(1u, tapQueries);
}

TEST_F(TestPortPhySerdesAttrResize, SmallerSuccessfulListsDoNotShrinkCapacity)
{
    queriedLanes = 4;
    queriedTaps = 6;
    registerCounter();
    onCollect = [this](uint32_t count, sai_attribute_t *attrs) -> sai_status_t
    {
        expectCapacity(count, attrs, 4, 6);
        return completeGet(count, attrs, 2, 3);
    };

    poll();
    expectPublished(2, 3);
    poll();
    EXPECT_EQ(2u, collectionGets);
    expectPublished(2, 3);
    EXPECT_EQ(1u, laneQueries);
    EXPECT_EQ(1u, tapQueries);
}

class TestPortPhySerdesAttrGetFailure : public TestPortPhySerdesAttrResize,
                                      public ::testing::WithParamInterface<bool>
{
};

TEST_P(TestPortPhySerdesAttrGetFailure, OrdinaryErrorDoesNotRetryOrPublish)
{
    const bool failAfterResize = GetParam();
    registerCounter(false, true);
    onCollect = [this, failAfterResize](uint32_t count, sai_attribute_t *attrs) -> sai_status_t
    {
        expectCapacity(count, attrs, 2, collectionGets == 1 ? 3 : 6);
        if (failAfterResize && collectionGets == 1)
        {
            attrs[0].value.portserdestaps.count = 6;
            return SAI_STATUS_BUFFER_OVERFLOW;
        }
        return SAI_STATUS_FAILURE;
    };

    poll();
    EXPECT_EQ(failAfterResize ? 2u : 1u, collectionGets);
    EXPECT_EQ(1u, laneQueries);
    EXPECT_EQ(1u, tapQueries);
    expectUnchanged();
}

INSTANTIATE_TEST_SUITE_P(InitialAndRetry, TestPortPhySerdesAttrGetFailure,
        ::testing::Bool());

TEST_F(TestPortPhySerdesAttrResize, MissingTapCountStillAllowsRxResizeRetry)
{
    tapQueryStatus = SAI_STATUS_NOT_SUPPORTED;
    registerCounter();
    phyTable->hdel(toOid(testPortOid), "tx_fir_taps_list");
    onCollect = [this](uint32_t count, sai_attribute_t *attrs) -> sai_status_t
    {
        EXPECT_EQ(1u, count);
        EXPECT_EQ(SAI_PORT_SERDES_ATTR_RX_VGA, attrs[0].id);
        expectCapacity(count, attrs, collectionGets == 1 ? 2 : 4, 0);
        if (collectionGets == 1)
        {
            attrs[0].value.u32list.count = 4;
            return SAI_STATUS_BUFFER_OVERFLOW;
        }
        return completeGet(count, attrs, 4, 0);
    };

    poll();

    EXPECT_EQ(2u, collectionGets);
    EXPECT_EQ(1u, laneQueries);
    // One registration query and one refresh, including across resize retries
    EXPECT_EQ(2u, tapQueries);
    expectPublished(4, 0, true, false);
    std::string value;
    EXPECT_FALSE(phyTable->hget(toOid(testPortOid), "tx_fir_taps_list", value));
}

TEST_F(TestPortPhySerdesAttrResize, RxOnlyCollectionDoesNotWaitForTapCount)
{
    tapQueryStatus = SAI_STATUS_NOT_SUPPORTED;
    registerCounter(true, false);
    onCollect = [this](uint32_t count, sai_attribute_t *attrs) -> sai_status_t
    {
        EXPECT_EQ(1u, count);
        EXPECT_EQ(SAI_PORT_SERDES_ATTR_RX_VGA, attrs[0].id);
        expectCapacity(count, attrs, 2, 0);
        return completeGet(count, attrs, 2, 0);
    };

    poll();
    poll();

    EXPECT_EQ(2u, collectionGets);
    EXPECT_EQ(1u, laneQueries);
    // Registration still queries taps; RX-only polls must not retry that query
    EXPECT_EQ(1u, tapQueries);
    expectPublished(2, 0, true, false);
    std::string value;
    ASSERT_TRUE(phyTable->hget(toOid(testPortOid), "tx_fir_taps_list", value));
    EXPECT_EQ("previous-taps", value);
}

TEST_F(TestPortPhySerdesAttrResize, MissingLaneCountSkipsBothAttributes)
{
    laneQueryStatus = SAI_STATUS_FAILURE;
    registerCounter();
    poll();
    EXPECT_EQ(0u, collectionGets);
    // One registration query and one refresh for this object in this poll
    EXPECT_EQ(2u, laneQueries);
    EXPECT_EQ(1u, tapQueries);
    expectUnchanged();
}

TEST_F(TestPortPhySerdesAttrResize, FailedObjectDoesNotBlockOtherObjects)
{
    registerCounter();
    onCollect = [](uint32_t, sai_attribute_t *) -> sai_status_t
    {
        return SAI_STATUS_BUFFER_OVERFLOW; // No progress after the fallback queries.
    };

    secondSerdesOid = testPortSerdesOid + 1;
    secondPortOid = testPortOid + 1;
    const sai_object_id_t secondSerdesRid = testPortSerdesRid + 1;
    const sai_object_id_t secondPortRid = testPortRid + 1;
    mappingTable->hset("", toOid(secondSerdesOid), toOid(secondPortOid));
    ASSERT_NO_FATAL_FAILURE(populatePortVidToRid(secondPortOid, secondPortRid));
    phyTable->del(toOid(secondPortOid));
    uint32_t secondGets = 0;
    const auto firstGet = sai->mock_get;
    sai->mock_get = [&, firstGet](sai_object_type_t type, sai_object_id_t rid,
                                uint32_t count, sai_attribute_t *attrs) -> sai_status_t
    {
        if (type == SAI_OBJECT_TYPE_PORT && rid == secondPortRid && count == 1 &&
            attrs[0].id == SAI_PORT_ATTR_HW_LANE_LIST)
        {
            attrs[0].value.u32list.count = 2;
            return SAI_STATUS_BUFFER_OVERFLOW;
        }
        if (type == SAI_OBJECT_TYPE_PORT_SERDES && rid == secondSerdesRid)
        {
            if (count == 1 && attrs[0].id == SAI_PORT_SERDES_ATTR_PORT_ID)
            {
                ADD_FAILURE() << "Unexpected PORT_SERDES PORT_ID GET";
                return SAI_STATUS_FAILURE;
            }
            if (count == 1 && attrs[0].id == SAI_PORT_SERDES_ATTR_TX_FIR_COUNT)
            {
                attrs[0].value.u32 = 3;
                return SAI_STATUS_SUCCESS;
            }
            ++secondGets;
            return completeGet(count, attrs, 2, 3);
        }
        return firstGet(type, rid, count, attrs);
    };
    flexCounter->addCounter(secondSerdesOid, secondSerdesRid,
            {{PORT_PHY_SERDES_ATTR_ID_LIST, "SAI_PORT_SERDES_ATTR_RX_VGA"}});

    poll();
    EXPECT_EQ(1u, collectionGets);
    EXPECT_EQ(1u, secondGets);
    expectUnchanged();
    std::string value;
    ASSERT_TRUE(phyTable->hget(toOid(secondPortOid), "rx_vga", value));
    EXPECT_EQ((json{{"0", 100}, {"1", 101}}), json::parse(value));
}

TEST_F(TestPortPhySerdesAttrResize, ZeroTapCountAtRegistrationRecoversOnFirstPoll)
{
    // Simulate a vendor that reports TX_FIR_COUNT = 0 at registration
    // (e.g., port is down or SerDes is not yet configured). The first poll
    // should recover via BUFFER_OVERFLOW with the actual tap count.
    queriedTaps = 0;
    registerCounter(false, true);

    onCollect = [this](uint32_t count, sai_attribute_t *attrs) -> sai_status_t
    {
        EXPECT_EQ(1u, count);
        if (collectionGets == 1)
        {
            // First GET: buffer was allocated with 0 taps.
            expectCapacity(count, attrs, 2, 0);
            // SAI reports the actual required count.
            attrs[0].value.portserdestaps.count = 6;
            return SAI_STATUS_BUFFER_OVERFLOW;
        }
        // Retry: buffer rebuilt with 6 taps.
        expectCapacity(count, attrs, 2, 6);
        return completeGet(count, attrs, 2, 6);
    };

    poll();
    ASSERT_EQ(2u, collectionGets);
    expectPublished(2, 6, false, true);

    // Subsequent polls use the cached size directly - no further overflow.
    poll();
    EXPECT_EQ(3u, collectionGets);
    expectPublished(2, 6, false, true);

    // No fallback queries needed - overflow response provided the count.
    EXPECT_EQ(1u, laneQueries);   // registration only
    EXPECT_EQ(1u, tapQueries);    // registration only
}

/**
 * Initialization makes one attempt to query each count. Polling refreshes
 * unavailable counts until collection can succeed
 *
 */
TEST_F(TestPortPhySerdesAttr, CollectDataAfterDeferredCountRefresh)
{
    int portIdCalls = 0;
    int hwLaneListCalls = 0;
    int txFirCountCalls = 0;
    const int FAIL_COUNT = 2;

    sai->mock_get = [&](sai_object_type_t object_type,
                        sai_object_id_t object_id,
                        uint32_t attr_count,
                        sai_attribute_t *attr_list) -> sai_status_t
    {
        if (object_type == SAI_OBJECT_TYPE_PORT_SERDES) {
            for (uint32_t i = 0; i < attr_count; i++) {
                switch (attr_list[i].id) {
                    case SAI_PORT_SERDES_ATTR_PORT_ID:
                        portIdCalls++;
                        ADD_FAILURE() << "Unexpected PORT_SERDES PORT_ID GET";
                        return SAI_STATUS_FAILURE;

                    case SAI_PORT_SERDES_ATTR_TX_FIR_COUNT:
                        txFirCountCalls++;
                        if (txFirCountCalls <= FAIL_COUNT)
                            return SAI_STATUS_OBJECT_IN_USE;
                        attr_list[i].value.u32 = TEST_TAP_COUNT;
                        break;

                    case SAI_PORT_SERDES_ATTR_RX_VGA:
                        if (attr_list[i].value.u32list.list == nullptr) {
                            attr_list[i].value.u32list.count = TEST_LANE_COUNT;
                            return SAI_STATUS_BUFFER_OVERFLOW;
                        } else {
                            uint32_t count = attr_list[i].value.u32list.count;
                            for (uint32_t lane = 0; lane < count && lane < TEST_LANE_COUNT; lane++) {
                                attr_list[i].value.u32list.list[lane] = 177 + lane;
                            }
                            attr_list[i].value.u32list.count = std::min(count, TEST_LANE_COUNT);
                        }
                        break;

                    case SAI_PORT_SERDES_ATTR_TX_FIR_TAPS_LIST:
                        if (attr_list[i].value.portserdestaps.list == nullptr) {
                            attr_list[i].value.portserdestaps.count = TEST_TAP_COUNT;
                            return SAI_STATUS_BUFFER_OVERFLOW;
                        } else {
                            uint32_t tap_count = attr_list[i].value.portserdestaps.count;
                            for (uint32_t tap_idx = 0; tap_idx < tap_count && tap_idx < TEST_TAP_COUNT; tap_idx++) {
                                if (attr_list[i].value.portserdestaps.list[tap_idx].list == nullptr) {
                                    attr_list[i].value.portserdestaps.list[tap_idx].count = TEST_LANE_COUNT;
                                } else {
                                    uint32_t lane_count = attr_list[i].value.portserdestaps.list[tap_idx].count;
                                    for (uint32_t lane = 0; lane < lane_count && lane < TEST_LANE_COUNT; lane++) {
                                        int32_t base_value = -23 + (tap_idx * 10);
                                        attr_list[i].value.portserdestaps.list[tap_idx].list[lane] = base_value + lane;
                                    }
                                    attr_list[i].value.portserdestaps.list[tap_idx].count = std::min(lane_count, TEST_LANE_COUNT);
                                }
                            }
                            attr_list[i].value.portserdestaps.count = std::min(tap_count, TEST_TAP_COUNT);
                        }
                        break;

                    default:
                        return SAI_STATUS_NOT_SUPPORTED;
                }
            }
            return SAI_STATUS_SUCCESS;
        } else if (object_type == SAI_OBJECT_TYPE_PORT) {
            EXPECT_EQ(object_id, testPortRid);
            for (uint32_t i = 0; i < attr_count; i++) {
                if (attr_list[i].id == SAI_PORT_ATTR_HW_LANE_LIST) {
                    hwLaneListCalls++;
                    if (hwLaneListCalls <= FAIL_COUNT)
                        return SAI_STATUS_OBJECT_IN_USE;
                    if (attr_list[i].value.u32list.list == nullptr) {
                        attr_list[i].value.u32list.count = TEST_LANE_COUNT;
                        return SAI_STATUS_BUFFER_OVERFLOW;
                    } else {
                        uint32_t count = attr_list[i].value.u32list.count;
                        for (uint32_t lane = 0; lane < count && lane < TEST_LANE_COUNT; lane++) {
                            attr_list[i].value.u32list.list[lane] = lane;
                        }
                        attr_list[i].value.u32list.count = std::min(count, TEST_LANE_COUNT);
                        return SAI_STATUS_SUCCESS;
                    }
                }
            }
        }
        return SAI_STATUS_INVALID_PARAMETER;
    };

    ASSERT_NO_FATAL_FAILURE(populatePortVidToRid(testPortOid, testPortRid));

    swss::DBConnector db("COUNTERS_DB", 0);
    swss::Table portSerdesIdToPortIdTable(&db, "COUNTERS_PORT_SERDES_ID_TO_PORT_ID_MAP");
    portSerdesIdToPortIdTable.hset("", toOid(testPortSerdesOid), toOid(testPortOid));

    test_syncd::mockVidManagerObjectTypeQuery(SAI_OBJECT_TYPE_PORT_SERDES);

    vector<swss::FieldValueTuple> portSerdesAttrValues;
    portSerdesAttrValues.emplace_back(PORT_PHY_SERDES_ATTR_ID_LIST,
        "SAI_PORT_SERDES_ATTR_RX_VGA,SAI_PORT_SERDES_ATTR_TX_FIR_TAPS_LIST");

    flexCounter->addCounter(testPortSerdesOid, testPortSerdesRid, portSerdesAttrValues);

    EXPECT_EQ(portIdCalls, 0);
    EXPECT_EQ(hwLaneListCalls, 1);
    EXPECT_EQ(txFirCountCalls, 1);

    swss::Table portPhyAttrTable(&db, PORT_PHY_ATTR_TABLE);
    std::string expectedKey = toOid(testPortOid);
    portPhyAttrTable.del(expectedKey);

    vector<swss::FieldValueTuple> pluginValues;
    pluginValues.emplace_back(POLL_INTERVAL_FIELD, "50");
    pluginValues.emplace_back(FLEX_COUNTER_STATUS_FIELD, "enable");
    pluginValues.emplace_back(STATS_MODE_FIELD, STATS_MODE_READ);
    flexCounter->addCounterPlugin(pluginValues);

    std::string rxVgaValue;
    std::string txFirTapsValue;
    bool foundRxVga = false;
    bool foundTxFirTaps = false;
    for (int attempt = 0; attempt < 60; ++attempt)
    {
        foundRxVga = portPhyAttrTable.hget(expectedKey, "rx_vga", rxVgaValue);
        foundTxFirTaps = portPhyAttrTable.hget(
            expectedKey, "tx_fir_taps_list", txFirTapsValue);
        if (foundRxVga && foundTxFirTaps)
            break;
        usleep(1000 * 50);
    }

    // Synchronize with the polling thread before reading call counts
    flexCounter->removeCounter(testPortSerdesOid);
    EXPECT_EQ(portIdCalls, 0);
    EXPECT_GT(hwLaneListCalls, FAIL_COUNT);
    EXPECT_GT(txFirCountCalls, FAIL_COUNT);
    EXPECT_TRUE(foundRxVga) << "RX_VGA should recover after the lane count becomes available";
    EXPECT_TRUE(foundTxFirTaps) << "TX FIR taps should recover after both counts become available";
    portPhyAttrTable.del(expectedKey);
}

TEST_F(TestPortPhySerdesAttr, NullPortVidIsNotMapped)
{
    sai->mock_get = [this](sai_object_type_t type, sai_object_id_t rid,
                          uint32_t count, sai_attribute_t *attrs) -> sai_status_t
    {
        // Registration still queries the tap count
        if (type == SAI_OBJECT_TYPE_PORT_SERDES && rid == testPortSerdesRid &&
            count == 1 && attrs[0].id == SAI_PORT_SERDES_ATTR_TX_FIR_COUNT)
        {
            attrs[0].value.u32 = TEST_TAP_COUNT;
            return SAI_STATUS_SUCCESS;
        }
        ADD_FAILURE() << "Unexpected GET for a NULL port VID";
        return SAI_STATUS_FAILURE;
    };

    swss::DBConnector db("COUNTERS_DB", 0);
    swss::Table mappingTable(&db, "COUNTERS_PORT_SERDES_ID_TO_PORT_ID_MAP");
    mappingTable.hset("", toOid(testPortSerdesOid), "oid:0x0");

    test_syncd::mockVidManagerObjectTypeQuery(SAI_OBJECT_TYPE_PORT_SERDES);
    flexCounter->addCounter(testPortSerdesOid, testPortSerdesRid,
            {{PORT_PHY_SERDES_ATTR_ID_LIST, "SAI_PORT_SERDES_ATTR_RX_VGA"}});
    flexCounter->removeCounter(testPortSerdesOid);

    mappingTable.hdel("", toOid(testPortSerdesOid));
}

TEST_F(TestPortPhySerdesAttr, MissingTranslatorDoesNotCrashOrPublish)
{
    flexCounter.reset();
    // Use the constructor's default null translator
    flexCounter = std::make_shared<FlexCounter>(
            "TEST_PORT_SERDES_ATTR", sai, "COUNTERS_DB");

    swss::DBConnector db("COUNTERS_DB", 0);
    swss::Table mappingTable(&db, "COUNTERS_PORT_SERDES_ID_TO_PORT_ID_MAP");
    // Ensure registration reaches VID-to-RID translation
    mappingTable.hset("", toOid(testPortSerdesOid), toOid(testPortOid));

    swss::Table phyTable(&db, PORT_PHY_ATTR_TABLE);
    phyTable.del(toOid(testPortOid));
    phyTable.hset(toOid(testPortOid), "rx_vga", "previous-rx");

    sai->mock_get = [this](sai_object_type_t type, sai_object_id_t rid,
                          uint32_t count, sai_attribute_t *attrs) -> sai_status_t
    {
        // Registration still queries the tap count independently
        if (type == SAI_OBJECT_TYPE_PORT_SERDES && rid == testPortSerdesRid &&
            count == 1 && attrs[0].id == SAI_PORT_SERDES_ATTR_TX_FIR_COUNT)
        {
            attrs[0].value.u32 = TEST_TAP_COUNT;
            return SAI_STATUS_SUCCESS;
        }
        ADD_FAILURE() << "Unexpected GET without a translator";
        return SAI_STATUS_FAILURE;
    };

    test_syncd::mockVidManagerObjectTypeQuery(SAI_OBJECT_TYPE_PORT_SERDES);
    flexCounter->addCounter(testPortSerdesOid, testPortSerdesRid,
            {{PORT_PHY_SERDES_ATTR_ID_LIST, "SAI_PORT_SERDES_ATTR_RX_VGA"}});

    vector<swss::FieldValueTuple> pluginValues;
    pluginValues.emplace_back(POLL_INTERVAL_FIELD, "50");
    pluginValues.emplace_back(FLEX_COUNTER_STATUS_FIELD, "enable");
    pluginValues.emplace_back(STATS_MODE_FIELD, STATS_MODE_READ);
    flexCounter->addCounterPlugin(pluginValues);

    // Allow background polling before checking that publication was skipped
    usleep(1000 * 1050);
    // Synchronize with the polling thread before reading or cleaning up
    flexCounter->removeCounter(testPortSerdesOid);

    std::string value;
    EXPECT_TRUE(phyTable.hget(toOid(testPortOid), "rx_vga", value));
    EXPECT_EQ("previous-rx", value);

    mappingTable.hdel("", toOid(testPortSerdesOid));
    phyTable.del(toOid(testPortOid));
}
