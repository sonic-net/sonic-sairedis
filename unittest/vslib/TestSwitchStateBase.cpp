#include <gtest/gtest.h>

#include <cstdint>
#include <vector>
#include <set>
#include <algorithm>
#include <fstream>
#include <cstdio>

#include "Globals.h"
#include "sai_serialize.h"

#include "MACsecAttr.h"
#include "RealObjectIdManager.h"
#include "ContextConfigContainer.h"

#include "SwitchStateBase.h"
#include "SwitchBCM56850.h"

using namespace saimeta;
using namespace saivs;

class SwitchStateBaseTest : public ::testing::Test
{
public:
    SwitchStateBaseTest() = default;
    virtual ~SwitchStateBaseTest() = default;

public:
    virtual void SetUp() override
    {
        m_ccc = ContextConfigContainer::getDefault();
        m_cc = m_ccc->get(m_guid);
        m_scc = m_cc->m_scc;
        m_sc = m_scc->getConfig(m_scid);

        m_ridmgr = std::make_shared<RealObjectIdManager>(m_cc->m_guid, m_cc->m_scc);
        m_swid = m_ridmgr->allocateNewSwitchObjectId(Globals::getHardwareInfo(0, nullptr));
        m_ss = std::make_shared<SwitchStateBase>(m_swid, m_ridmgr, m_sc);
    }

    virtual void TearDown() override
    {
        // Empty
    }

protected:
    std::shared_ptr<ContextConfigContainer> m_ccc;
    std::shared_ptr<ContextConfig> m_cc;
    std::shared_ptr<SwitchConfigContainer> m_scc;
    std::shared_ptr<SwitchConfig> m_sc;
    std::shared_ptr<RealObjectIdManager> m_ridmgr;
    std::shared_ptr<SwitchStateBase> m_ss;

    sai_object_id_t m_swid = SAI_NULL_OBJECT_ID;

    const std::uint32_t m_guid = 0; // default context config id
    const std::uint32_t m_scid = 0; // default switch config id
};

TEST_F(SwitchStateBaseTest, portSamplePacketDefaults)
{
    m_sc->m_useTapDevice = false;
    m_sc->m_laneMap = LaneMap::getDefaultLaneMap(0);
    m_ss = std::make_shared<SwitchBCM56850>(m_swid, m_ridmgr, m_sc);
    ASSERT_EQ(m_ss->initialize_default_objects(0, nullptr), SAI_STATUS_SUCCESS);

    sai_attribute_t attr{};
    attr.id = SAI_SWITCH_ATTR_PORT_NUMBER;
    ASSERT_EQ(m_ss->get(SAI_OBJECT_TYPE_SWITCH, m_swid, 1, &attr), SAI_STATUS_SUCCESS);
    std::vector<sai_object_id_t> ports(attr.value.u32);
    ASSERT_FALSE(ports.empty());
    attr.id = SAI_SWITCH_ATTR_PORT_LIST;
    attr.value.objlist.count = static_cast<uint32_t>(ports.size());
    attr.value.objlist.list = ports.data();
    ASSERT_EQ(m_ss->get(SAI_OBJECT_TYPE_SWITCH, m_swid, 1, &attr), SAI_STATUS_SUCCESS);

    for (auto port : ports)
    {
        for (auto id : { SAI_PORT_ATTR_INGRESS_SAMPLEPACKET_ENABLE,
                         SAI_PORT_ATTR_EGRESS_SAMPLEPACKET_ENABLE })
        {
            attr.id = id;
            attr.value.oid = m_swid;
            ASSERT_EQ(m_ss->get(SAI_OBJECT_TYPE_PORT, port, 1, &attr), SAI_STATUS_SUCCESS);
            EXPECT_EQ(attr.value.oid, SAI_NULL_OBJECT_ID);
        }
    }

    // Dynamic creation must default missing attributes without overwriting
    // either direction's explicitly supplied SamplePacket.
    sai_object_id_t sample;
    attr.id = SAI_SAMPLEPACKET_ATTR_SAMPLE_RATE;
    attr.value.u32 = 1000;
    ASSERT_EQ(m_ss->create(SAI_OBJECT_TYPE_SAMPLEPACKET, &sample, m_swid, 1, &attr), SAI_STATUS_SUCCESS);
    for (int configured = -1; configured < 2; ++configured)
    {
        sai_attribute_t attrs[2]{};
        attrs[0].id = SAI_PORT_ATTR_INGRESS_SAMPLEPACKET_ENABLE;
        attrs[1].id = SAI_PORT_ATTR_EGRESS_SAMPLEPACKET_ENABLE;
        const auto port = m_ridmgr->allocateNewObjectId(SAI_OBJECT_TYPE_PORT, m_swid);
        if (configured >= 0)
            attrs[configured].value.oid = sample;
        ASSERT_EQ(m_ss->create(SAI_OBJECT_TYPE_PORT, sai_serialize_object_id(port), m_swid,
                               configured < 0 ? 0 : 1,
                               configured < 0 ? nullptr : &attrs[configured]), SAI_STATUS_SUCCESS);
        for (int direction = 0; direction < 2; ++direction)
        {
            ASSERT_EQ(m_ss->get(SAI_OBJECT_TYPE_PORT, port, 1, &attrs[direction]), SAI_STATUS_SUCCESS);
            EXPECT_EQ(attrs[direction].value.oid, direction == configured ? sample : SAI_NULL_OBJECT_ID);
        }
    }
}

TEST_F(SwitchStateBaseTest, switchHashGet)
{
    ASSERT_EQ(m_ss->create_default_hash(), SAI_STATUS_SUCCESS);

    sai_attribute_t attr;
    attr.id = SAI_SWITCH_ATTR_ECMP_HASH;
    ASSERT_EQ(m_ss->get(SAI_OBJECT_TYPE_SWITCH, sai_serialize_object_id(m_swid), 1, &attr), SAI_STATUS_SUCCESS);

    const auto ecmpHashOid = attr.value.oid;
    ASSERT_NE(ecmpHashOid, SAI_NULL_OBJECT_ID);

    attr.id = SAI_HASH_ATTR_NATIVE_HASH_FIELD_LIST;
    attr.value.s32list.list = nullptr;
    attr.value.s32list.count = 0;
    ASSERT_EQ(m_ss->get(SAI_OBJECT_TYPE_HASH, sai_serialize_object_id(ecmpHashOid), 1, &attr), SAI_STATUS_SUCCESS);

    std::vector<sai_int32_t> hfList(attr.value.s32list.count);
    attr.value.s32list.list = hfList.data();
    ASSERT_EQ(m_ss->get(SAI_OBJECT_TYPE_HASH, sai_serialize_object_id(ecmpHashOid), 1, &attr), SAI_STATUS_SUCCESS);

    const std::set<sai_native_hash_field_t> hfSet1 = {
        SAI_NATIVE_HASH_FIELD_DST_MAC,
        SAI_NATIVE_HASH_FIELD_SRC_MAC,
        SAI_NATIVE_HASH_FIELD_ETHERTYPE,
        SAI_NATIVE_HASH_FIELD_IN_PORT
    };

    std::set<sai_native_hash_field_t> hfSet2;

    std::transform(
        hfList.cbegin(), hfList.cend(), std::inserter(hfSet2, hfSet2.begin()),
        [](sai_int32_t value) { return static_cast<sai_native_hash_field_t>(value); }
    );
    ASSERT_EQ(hfSet1, hfSet2);
}

TEST_F(SwitchStateBaseTest, switchHashCapabilitiesGet)
{
    sai_s32_list_t data = { .count = 0, .list = nullptr };

    auto status = m_ss->queryAttrEnumValuesCapability(
        m_swid, SAI_OBJECT_TYPE_HASH, SAI_HASH_ATTR_NATIVE_HASH_FIELD_LIST, &data
    );
    ASSERT_EQ(status, SAI_STATUS_BUFFER_OVERFLOW);

    std::vector<sai_int32_t> hfList(data.count);
    data.list = hfList.data();

    status = m_ss->queryAttrEnumValuesCapability(
        m_swid, SAI_OBJECT_TYPE_HASH, SAI_HASH_ATTR_NATIVE_HASH_FIELD_LIST, &data
    );
    ASSERT_EQ(status, SAI_STATUS_SUCCESS);

    const std::set<sai_native_hash_field_t> hfSet1 = {
        SAI_NATIVE_HASH_FIELD_IN_PORT,
        SAI_NATIVE_HASH_FIELD_DST_MAC,
        SAI_NATIVE_HASH_FIELD_SRC_MAC,
        SAI_NATIVE_HASH_FIELD_ETHERTYPE,
        SAI_NATIVE_HASH_FIELD_VLAN_ID,
        SAI_NATIVE_HASH_FIELD_IP_PROTOCOL,
        SAI_NATIVE_HASH_FIELD_DST_IP,
        SAI_NATIVE_HASH_FIELD_SRC_IP,
        SAI_NATIVE_HASH_FIELD_L4_DST_PORT,
        SAI_NATIVE_HASH_FIELD_L4_SRC_PORT,
        SAI_NATIVE_HASH_FIELD_INNER_DST_MAC,
        SAI_NATIVE_HASH_FIELD_INNER_SRC_MAC,
        SAI_NATIVE_HASH_FIELD_INNER_ETHERTYPE,
        SAI_NATIVE_HASH_FIELD_INNER_IP_PROTOCOL,
        SAI_NATIVE_HASH_FIELD_INNER_DST_IP,
        SAI_NATIVE_HASH_FIELD_INNER_SRC_IP,
        SAI_NATIVE_HASH_FIELD_INNER_L4_DST_PORT,
        SAI_NATIVE_HASH_FIELD_INNER_L4_SRC_PORT,
        SAI_NATIVE_HASH_FIELD_IPV6_FLOW_LABEL
    };

    std::set<sai_native_hash_field_t> hfSet2;

    std::transform(
        hfList.cbegin(), hfList.cend(), std::inserter(hfSet2, hfSet2.begin()),
        [](sai_int32_t value) { return static_cast<sai_native_hash_field_t>(value); }
    );
    ASSERT_EQ(hfSet1, hfSet2);
}

TEST_F(SwitchStateBaseTest, switchHashAlgorithmCapabilitiesGet)
{
    sai_s32_list_t data = { .count = 0, .list = nullptr };

    auto status = m_ss->queryAttrEnumValuesCapability(
        m_swid, SAI_OBJECT_TYPE_SWITCH, SAI_SWITCH_ATTR_ECMP_DEFAULT_HASH_ALGORITHM, &data
    );
    ASSERT_EQ(status, SAI_STATUS_BUFFER_OVERFLOW);

    std::vector<sai_int32_t> haList(data.count);
    data.list = haList.data();

    status = m_ss->queryAttrEnumValuesCapability(
        m_swid, SAI_OBJECT_TYPE_SWITCH, SAI_SWITCH_ATTR_ECMP_DEFAULT_HASH_ALGORITHM, &data
    );
    ASSERT_EQ(status, SAI_STATUS_SUCCESS);

    const std::set<sai_hash_algorithm_t> haSet1 = {
        SAI_HASH_ALGORITHM_CRC,
        SAI_HASH_ALGORITHM_XOR,
        SAI_HASH_ALGORITHM_RANDOM,
        SAI_HASH_ALGORITHM_CRC_32LO,
        SAI_HASH_ALGORITHM_CRC_32HI,
        SAI_HASH_ALGORITHM_CRC_CCITT,
        SAI_HASH_ALGORITHM_CRC_XOR
    };

    std::set<sai_hash_algorithm_t> haSet2;

    std::transform(
        haList.cbegin(), haList.cend(), std::inserter(haSet2, haSet2.begin()),
        [](sai_int32_t value) { return static_cast<sai_hash_algorithm_t>(value); }
    );
    ASSERT_EQ(haSet1, haSet2);
}

TEST_F(SwitchStateBaseTest, switchPacketTrimmingDscpModeCapabilitiesGet)
{
    sai_s32_list_t data = { .count = 0, .list = nullptr };

    auto status = m_ss->queryAttrEnumValuesCapability(
        m_swid, SAI_OBJECT_TYPE_SWITCH, SAI_SWITCH_ATTR_PACKET_TRIM_DSCP_RESOLUTION_MODE, &data
    );
    ASSERT_EQ(status, SAI_STATUS_BUFFER_OVERFLOW);

    std::vector<sai_int32_t> qmList(data.count);
    data.list = qmList.data();

    status = m_ss->queryAttrEnumValuesCapability(
        m_swid, SAI_OBJECT_TYPE_SWITCH, SAI_SWITCH_ATTR_PACKET_TRIM_DSCP_RESOLUTION_MODE, &data
    );
    ASSERT_EQ(status, SAI_STATUS_SUCCESS);

    const std::set<sai_packet_trim_dscp_resolution_mode_t> qmSet1 = {
        SAI_PACKET_TRIM_DSCP_RESOLUTION_MODE_DSCP_VALUE,
        SAI_PACKET_TRIM_DSCP_RESOLUTION_MODE_FROM_TC
    };

    std::set<sai_packet_trim_dscp_resolution_mode_t> qmSet2;

    std::transform(
        qmList.cbegin(), qmList.cend(), std::inserter(qmSet2, qmSet2.begin()),
        [](sai_int32_t value) { return static_cast<sai_packet_trim_dscp_resolution_mode_t>(value); }
    );
    ASSERT_EQ(qmSet1, qmSet2);
}

TEST_F(SwitchStateBaseTest, switchPacketTrimmingQueueModeCapabilitiesGet)
{
    sai_s32_list_t data = { .count = 0, .list = nullptr };

    auto status = m_ss->queryAttrEnumValuesCapability(
        m_swid, SAI_OBJECT_TYPE_SWITCH, SAI_SWITCH_ATTR_PACKET_TRIM_QUEUE_RESOLUTION_MODE, &data
    );
    ASSERT_EQ(status, SAI_STATUS_BUFFER_OVERFLOW);

    std::vector<sai_int32_t> qmList(data.count);
    data.list = qmList.data();

    status = m_ss->queryAttrEnumValuesCapability(
        m_swid, SAI_OBJECT_TYPE_SWITCH, SAI_SWITCH_ATTR_PACKET_TRIM_QUEUE_RESOLUTION_MODE, &data
    );
    ASSERT_EQ(status, SAI_STATUS_SUCCESS);

    const std::set<sai_packet_trim_queue_resolution_mode_t> qmSet1 = {
        SAI_PACKET_TRIM_QUEUE_RESOLUTION_MODE_STATIC,
        SAI_PACKET_TRIM_QUEUE_RESOLUTION_MODE_DYNAMIC
    };

    std::set<sai_packet_trim_queue_resolution_mode_t> qmSet2;

    std::transform(
        qmList.cbegin(), qmList.cend(), std::inserter(qmSet2, qmSet2.begin()),
        [](sai_int32_t value) { return static_cast<sai_packet_trim_queue_resolution_mode_t>(value); }
    );
    ASSERT_EQ(qmSet1, qmSet2);
}

TEST_F(SwitchStateBaseTest, bufferProfilePacketAdmissionFailActionCapabilitiesGet)
{
    sai_s32_list_t data = { .count = 0, .list = nullptr };

    auto status = m_ss->queryAttrEnumValuesCapability(
        m_swid, SAI_OBJECT_TYPE_BUFFER_PROFILE, SAI_BUFFER_PROFILE_ATTR_PACKET_ADMISSION_FAIL_ACTION, &data
    );
    ASSERT_EQ(status, SAI_STATUS_BUFFER_OVERFLOW);

    std::vector<sai_int32_t> paList(data.count);
    data.list = paList.data();

    status = m_ss->queryAttrEnumValuesCapability(
        m_swid, SAI_OBJECT_TYPE_BUFFER_PROFILE, SAI_BUFFER_PROFILE_ATTR_PACKET_ADMISSION_FAIL_ACTION, &data
    );
    ASSERT_EQ(status, SAI_STATUS_SUCCESS);

    const std::set<sai_buffer_profile_packet_admission_fail_action_t> paSet1 = {
        SAI_BUFFER_PROFILE_PACKET_ADMISSION_FAIL_ACTION_DROP,
        SAI_BUFFER_PROFILE_PACKET_ADMISSION_FAIL_ACTION_DROP_AND_TRIM
    };

    std::set<sai_buffer_profile_packet_admission_fail_action_t> paSet2;

    std::transform(
        paList.cbegin(), paList.cend(), std::inserter(paSet2, paSet2.begin()),
        [](sai_int32_t value) { return static_cast<sai_buffer_profile_packet_admission_fail_action_t>(value); }
    );
    ASSERT_EQ(paSet1, paSet2);
}

TEST_F(SwitchStateBaseTest, mirrorSessionTypeCapabilitiesGet)
{
    sai_s32_list_t data = { .count = 0, .list = nullptr };

    auto status = m_ss->queryAttrEnumValuesCapability(
        m_swid, SAI_OBJECT_TYPE_MIRROR_SESSION, SAI_MIRROR_SESSION_ATTR_TYPE, &data
    );
    ASSERT_EQ(status, SAI_STATUS_BUFFER_OVERFLOW);

    std::vector<sai_int32_t> mtList(data.count);
    data.list = mtList.data();

    status = m_ss->queryAttrEnumValuesCapability(
        m_swid, SAI_OBJECT_TYPE_MIRROR_SESSION, SAI_MIRROR_SESSION_ATTR_TYPE, &data
    );
    ASSERT_EQ(status, SAI_STATUS_SUCCESS);

    const std::set<sai_mirror_session_type_t> mtSet1 = {
        SAI_MIRROR_SESSION_TYPE_LOCAL,
        SAI_MIRROR_SESSION_TYPE_REMOTE,
        SAI_MIRROR_SESSION_TYPE_ENHANCED_REMOTE,
        SAI_MIRROR_SESSION_TYPE_SFLOW
    };

    std::set<sai_mirror_session_type_t> mtSet2;

    std::transform(
        mtList.cbegin(), mtList.cend(), std::inserter(mtSet2, mtSet2.begin()),
        [](sai_int32_t value) { return static_cast<sai_mirror_session_type_t>(value); }
    );
    ASSERT_EQ(mtSet1, mtSet2);
}

TEST_F(SwitchStateBaseTest, tamTransportTypeCapabilitiesGet)
{
    sai_s32_list_t data = { .count = 0, .list = nullptr };

    auto status = m_ss->queryAttrEnumValuesCapability(
        m_swid, SAI_OBJECT_TYPE_TAM_TRANSPORT, SAI_TAM_TRANSPORT_ATTR_TRANSPORT_TYPE, &data
    );
    ASSERT_EQ(status, SAI_STATUS_BUFFER_OVERFLOW);
    ASSERT_EQ(data.count, 1U);

    std::vector<sai_int32_t> values(data.count);
    data.list = values.data();

    status = m_ss->queryAttrEnumValuesCapability(
        m_swid, SAI_OBJECT_TYPE_TAM_TRANSPORT, SAI_TAM_TRANSPORT_ATTR_TRANSPORT_TYPE, &data
    );
    ASSERT_EQ(status, SAI_STATUS_SUCCESS);
    ASSERT_EQ(data.count, 1U);
    ASSERT_EQ(static_cast<sai_tam_transport_type_t>(values[0]), SAI_TAM_TRANSPORT_TYPE_NONE);
}

TEST_F(SwitchStateBaseTest, tamBindPointTypeCapabilitiesGet)
{
    sai_s32_list_t data = { .count = 0, .list = nullptr };

    auto status = m_ss->queryAttrEnumValuesCapability(
        m_swid, SAI_OBJECT_TYPE_TAM, SAI_TAM_ATTR_TAM_BIND_POINT_TYPE_LIST, &data
    );
    ASSERT_EQ(status, SAI_STATUS_BUFFER_OVERFLOW);
    ASSERT_EQ(data.count, 1U);

    std::vector<sai_int32_t> values(data.count);
    data.list = values.data();

    status = m_ss->queryAttrEnumValuesCapability(
        m_swid, SAI_OBJECT_TYPE_TAM, SAI_TAM_ATTR_TAM_BIND_POINT_TYPE_LIST, &data
    );
    ASSERT_EQ(status, SAI_STATUS_SUCCESS);
    ASSERT_EQ(data.count, 1U);
    ASSERT_EQ(static_cast<sai_tam_bind_point_type_t>(values[0]), SAI_TAM_BIND_POINT_TYPE_SWITCH);
}

TEST_F(SwitchStateBaseTest, tamTelTypeModeCapabilitiesGet)
{
    sai_s32_list_t data = { .count = 0, .list = nullptr };

    auto status = m_ss->queryAttrEnumValuesCapability(
        m_swid, SAI_OBJECT_TYPE_TAM_TEL_TYPE, SAI_TAM_TEL_TYPE_ATTR_MODE, &data
    );
    ASSERT_EQ(status, SAI_STATUS_BUFFER_OVERFLOW);
    ASSERT_EQ(data.count, 2U);

    std::vector<sai_int32_t> values(data.count);
    data.list = values.data();

    status = m_ss->queryAttrEnumValuesCapability(
        m_swid, SAI_OBJECT_TYPE_TAM_TEL_TYPE, SAI_TAM_TEL_TYPE_ATTR_MODE, &data
    );
    ASSERT_EQ(status, SAI_STATUS_SUCCESS);
    ASSERT_EQ(data.count, 2U);

    const std::set<sai_tam_tel_type_mode_t> expected = {
        SAI_TAM_TEL_TYPE_MODE_SINGLE_TYPE,
        SAI_TAM_TEL_TYPE_MODE_MIXED_TYPE,
    };

    std::set<sai_tam_tel_type_mode_t> actual;
    std::transform(
        values.cbegin(), values.cend(), std::inserter(actual, actual.begin()),
        [](sai_int32_t value) { return static_cast<sai_tam_tel_type_mode_t>(value); }
    );
    ASSERT_EQ(expected, actual);
}

TEST_F(SwitchStateBaseTest, switchQoSMaxNumOfTrafficClasses)
{
    ASSERT_EQ(m_ss->set_maximum_number_of_traffic_classes(), SAI_STATUS_SUCCESS);

    sai_attribute_t attr;
    attr.id = SAI_SWITCH_ATTR_QOS_MAX_NUMBER_OF_TRAFFIC_CLASSES;
    ASSERT_EQ(m_ss->get(SAI_OBJECT_TYPE_SWITCH, sai_serialize_object_id(m_swid), 1, &attr), SAI_STATUS_SUCCESS);

    const sai_uint8_t maxTcNum = 16;
    ASSERT_EQ(attr.value.u8, maxTcNum);
}

TEST_F(SwitchStateBaseTest, processFipsPostConfig)
{
    std::ofstream post_config_file(VS_SAI_FIPS_POST_CONFIG_FILE);
    std::vector<std::vector<std::string>> configs = {
        {VS_SAI_FIPS_SWITCH_MACSEC_POST_STATUS_QUERY, "SAI_SWITCH_MACSEC_POST_STATUS_PASS"},
        {VS_SAI_FIPS_SWITCH_MACSEC_POST_STATUS_NOTIFY, "SAI_SWITCH_MACSEC_POST_STATUS_PASS"},
        {VS_SAI_FIPS_INGRESS_MACSEC_POST_STATUS_NOTIFY, "SAI_MACSEC_POST_STATUS_PASS"},
        {VS_SAI_FIPS_EGRESS_MACSEC_POST_STATUS_NOTIFY, "SAI_MACSEC_POST_STATUS_PASS"}};
    for(const auto &config : configs)
    {
        post_config_file << config[0] << " " << config[1] << std::endl;
    }
    post_config_file << "macsec-post-capability" << " switch" << std::endl;
    post_config_file.close();

    for(const auto &config : configs)
    {
        m_ss->process_fips_post_config(config[0]);
    }

    sai_object_id_t switch_id = m_ss->getSwitchId();

    std::vector<sai_attribute_t> attrs;
    sai_attribute_t attr;
    attr.id = SAI_MACSEC_ATTR_ENABLE_POST;
    attr.value.booldata = true;
    attrs.push_back(attr);
    attr.id = SAI_MACSEC_ATTR_DIRECTION;
    attr.value.s32 = SAI_MACSEC_DIRECTION_INGRESS;
    attrs.push_back(attr);
    m_ss->create(SAI_OBJECT_TYPE_MACSEC, "oid:0x5800000000", switch_id, static_cast<uint32_t>(attrs.size()), attrs.data());

    attrs.clear();
    attr.id = SAI_MACSEC_ATTR_ENABLE_POST;
    attr.value.booldata = true;
    attrs.push_back(attr);
    attr.id = SAI_MACSEC_ATTR_DIRECTION;
    attr.value.s32 = SAI_MACSEC_DIRECTION_EGRESS;
    attrs.push_back(attr);
    m_ss->create(SAI_OBJECT_TYPE_MACSEC, "oid:0x5800000001", switch_id, static_cast<uint32_t>(attrs.size()), attrs.data());

    sai_attr_capability_t attr_capability;
    m_ss->queryAttributeCapability(switch_id, SAI_OBJECT_TYPE_SWITCH, SAI_SWITCH_ATTR_MACSEC_ENABLE_POST, &attr_capability);
    m_ss->queryAttributeCapability(switch_id, SAI_OBJECT_TYPE_MACSEC, SAI_MACSEC_ATTR_ENABLE_POST, &attr_capability);

    std::remove(VS_SAI_FIPS_POST_CONFIG_FILE);
}

//Test the following function:
//sai_status_t initialize_voq_switch_objects(
//             _In_ uint32_t attr_count,
//             _In_ const sai_attribute_t *attr_list);

TEST(SwitchStateBase, initialize_voq_switch_objects)
{
    auto sc = std::make_shared<SwitchConfig>(0, "");
    auto scc = std::make_shared<SwitchConfigContainer>();

    SwitchStateBase ss(
            0x2100000000,
            std::make_shared<RealObjectIdManager>(0, scc),
            sc);

    sai_attribute_t attr;

    attr.id = SAI_SWITCH_ATTR_TYPE;
    attr.value.u32 = SAI_SWITCH_TYPE_FABRIC;
    sc->m_fabricLaneMap = LaneMap::getDefaultLaneMap(0);
    // Check the result of the initialize_voq_switch_objects
    EXPECT_EQ(SAI_STATUS_SUCCESS,
              ss.initialize_voq_switch_objects(1, &attr));
}

TEST(SwitchStateBase, initialize_voq_switch)
{
    auto sc = std::make_shared<SwitchConfig>(0, "");
    auto scc = std::make_shared<SwitchConfigContainer>();

    SwitchStateBase ss(
            0x2100000000,
            std::make_shared<RealObjectIdManager>(0, scc),
            sc);

    std::vector<sai_attribute_t> attrs;
    sai_attribute_t attr;
    const u_int32_t numSysPorts = 2;
    sai_system_port_config_t sysports[ numSysPorts ] = {
       { .port_id = 0, .attached_switch_id = 2, .attached_core_index = 0,
         .attached_core_port_index = 0, .speed=40000, .num_voq = 8 },
       { .port_id = 1, .attached_switch_id = 2, .attached_core_index = 0,
         .attached_core_port_index = 1, .speed=40000, .num_voq = 8 }
    };

    u_int32_t switchId = 2;
    u_int32_t maxSystemCores = 16;

    attr.id = SAI_SWITCH_ATTR_TYPE;
    attr.value.u32 = SAI_SWITCH_TYPE_VOQ;
    attrs.push_back(attr);

    attr.id = SAI_SWITCH_ATTR_SWITCH_ID;
    attr.value.u32 = switchId;
    attrs.push_back(attr);

    attr.id = SAI_SWITCH_ATTR_MAX_SYSTEM_CORES;
    attr.value.u32 = maxSystemCores;
    attrs.push_back(attr);

    attr.id = SAI_SWITCH_ATTR_SYSTEM_PORT_CONFIG_LIST;
    attr.value.sysportconfiglist.count = numSysPorts;
    attr.value.sysportconfiglist.list = sysports;
    attrs.push_back(attr);

    // Check the result of the initialize_voq_switch_objects
    EXPECT_EQ(SAI_STATUS_SUCCESS,
              ss.initialize_voq_switch_objects((uint32_t)attrs.size(), attrs.data()));
}

TEST(SwitchStateBase, query_stats_st_capability)
{
    auto sc = std::make_shared<SwitchConfig>(0, "");
    auto scc = std::make_shared<SwitchConfigContainer>();

    SwitchStateBase ss(
        0x2100000000,
        std::make_shared<RealObjectIdManager>(0, scc),
        sc);

    sai_stat_st_capability_list_t stats_capability;
    std::vector<sai_stat_st_capability_t> buffer;
    buffer.resize(128);
    stats_capability.count = static_cast<uint32_t>(buffer.size());
    stats_capability.list = buffer.data();

    EXPECT_EQ(SAI_STATUS_SUCCESS,
              ss.queryStatsStCapability(0,
                                        SAI_OBJECT_TYPE_PORT,
                                        &stats_capability));

    EXPECT_EQ(SAI_STATUS_SUCCESS,
              static_cast<SwitchState&>(ss).queryStatsStCapability(0,
                                        SAI_OBJECT_TYPE_PORT,
                                        &stats_capability));
}

TEST_F(SwitchStateBaseTest, getObjectTypeAvailability)
{
    // Test default implementation returns 0 for unsupported types
    uint64_t availability = m_ss->getObjectTypeAvailability(SAI_OBJECT_TYPE_MY_SID_ENTRY);
    EXPECT_EQ(availability, 0);
}

TEST(SwitchStateBase, getObjectTypeAvailability_standalone)
{
    auto sc = std::make_shared<SwitchConfig>(0, "");
    auto scc = std::make_shared<SwitchConfigContainer>();

    SwitchStateBase ss(
        0x2100000000,
        std::make_shared<RealObjectIdManager>(0, scc),
        sc);

    // Test that default implementation logs warning and returns 0
    uint64_t availability = ss.getObjectTypeAvailability(SAI_OBJECT_TYPE_MY_SID_ENTRY);
    EXPECT_EQ(availability, 0);
}

// --- LLR profile attribute capability tests ---

// Verify CREATE_ONLY attributes (create=true, set=false, get=true)
TEST_F(SwitchStateBaseTest, queryLlrProfileCapability_CreateOnly)
{
    sai_attr_capability_t cap;

    EXPECT_EQ(m_ss->queryAttributeCapability(m_swid,
                  SAI_OBJECT_TYPE_PORT_LLR_PROFILE,
                  SAI_PORT_LLR_PROFILE_ATTR_OUTSTANDING_FRAMES_MAX,
                  &cap),
              SAI_STATUS_SUCCESS);
    EXPECT_TRUE(cap.create_implemented);
    EXPECT_FALSE(cap.set_implemented);
    EXPECT_TRUE(cap.get_implemented);

    EXPECT_EQ(m_ss->queryAttributeCapability(m_swid,
                  SAI_OBJECT_TYPE_PORT_LLR_PROFILE,
                  SAI_PORT_LLR_PROFILE_ATTR_OUTSTANDING_BYTES_MAX,
                  &cap),
              SAI_STATUS_SUCCESS);
    EXPECT_TRUE(cap.create_implemented);
    EXPECT_FALSE(cap.set_implemented);
    EXPECT_TRUE(cap.get_implemented);
}

// Verify set not supported attributes (create=true, set=false, get=true)
TEST_F(SwitchStateBaseTest, queryLlrProfileCapability_NoSet)
{
    sai_attr_capability_t cap;

    EXPECT_EQ(m_ss->queryAttributeCapability(m_swid,
                  SAI_OBJECT_TYPE_PORT_LLR_PROFILE,
                  SAI_PORT_LLR_PROFILE_ATTR_REPLAY_COUNT_MAX,
                  &cap),
              SAI_STATUS_SUCCESS);
    EXPECT_TRUE(cap.create_implemented);
    EXPECT_FALSE(cap.set_implemented);
    EXPECT_TRUE(cap.get_implemented);

    EXPECT_EQ(m_ss->queryAttributeCapability(m_swid,
                  SAI_OBJECT_TYPE_PORT_LLR_PROFILE,
                  SAI_PORT_LLR_PROFILE_ATTR_PCS_LOST_TIMEOUT,
                  &cap),
              SAI_STATUS_SUCCESS);
    EXPECT_TRUE(cap.create_implemented);
    EXPECT_FALSE(cap.set_implemented);
    EXPECT_TRUE(cap.get_implemented);
}

// Verify fully unsupported attribute (create=false, set=false, get=false)
TEST_F(SwitchStateBaseTest, queryLlrProfileCapability_Unsupported)
{
    sai_attr_capability_t cap;

    EXPECT_EQ(m_ss->queryAttributeCapability(m_swid,
                  SAI_OBJECT_TYPE_PORT_LLR_PROFILE,
                  SAI_PORT_LLR_PROFILE_ATTR_DATA_AGE_TIMEOUT,
                  &cap),
              SAI_STATUS_SUCCESS);
    EXPECT_FALSE(cap.create_implemented);
    EXPECT_FALSE(cap.set_implemented);
    EXPECT_FALSE(cap.get_implemented);
}

// Verify fully supported CREATE_AND_SET attrs: create=true, set=true, get=true (default path)
TEST_F(SwitchStateBaseTest, queryLlrProfileCapability_FullySupported)
{
    const std::vector<std::pair<sai_attr_id_t, std::string>> fully_supported_attrs = {
        {SAI_PORT_LLR_PROFILE_ATTR_REPLAY_TIMER_MAX,       "REPLAY_TIMER_MAX"},
        {SAI_PORT_LLR_PROFILE_ATTR_INIT_LLR_FRAME_ACTION,  "INIT_LLR_FRAME_ACTION"},
        {SAI_PORT_LLR_PROFILE_ATTR_FLUSH_LLR_FRAME_ACTION, "FLUSH_LLR_FRAME_ACTION"},
        {SAI_PORT_LLR_PROFILE_ATTR_RE_INIT_ON_FLUSH,       "RE_INIT_ON_FLUSH"},
        {SAI_PORT_LLR_PROFILE_ATTR_CTLOS_TARGET_SPACING,   "CTLOS_TARGET_SPACING"},
    };

    for (const auto &p : fully_supported_attrs)
    {
        SCOPED_TRACE(p.second);
        sai_attr_capability_t cap;

        EXPECT_EQ(m_ss->queryAttributeCapability(m_swid,
                      SAI_OBJECT_TYPE_PORT_LLR_PROFILE,
                      p.first,
                      &cap),
                  SAI_STATUS_SUCCESS);
        EXPECT_TRUE(cap.create_implemented);
        EXPECT_TRUE(cap.set_implemented);
        EXPECT_TRUE(cap.get_implemented);
    }
}
TEST_F(SwitchStateBaseTest, hasNativePacketSamplingDefaultsToFalse)
{
    EXPECT_FALSE(m_ss->hasNativePacketSampling());
}

TEST_F(SwitchStateBaseTest, refreshLearnedFdbTimestamp)
{
    const auto port = m_ridmgr->allocateNewObjectId(SAI_OBJECT_TYPE_PORT, m_swid);
    const sai_mac_t mac = {0x02, 0x11, 0x22, 0x33, 0x44, 0x55};
    sai_fdb_entry_t entry = {};
    std::copy(mac, mac + 6, entry.mac_address);

    FdbInfo learned;
    learned.setFdbEntry(entry);
    learned.setPortId(port);
    learned.setVlanId(1000);
    learned.setTimestamp(1);
    m_ss->m_fdb_info_set.insert(learned);

    std::vector<uint8_t> frame(64, 0);
    std::copy(mac, mac + 6, frame.begin() + 6);
    frame[12] = 0x81;
    frame[13] = 0x00;
    frame[14] = 0x03;
    frame[15] = 0xe8;
    frame[16] = 0x08;
    frame[17] = 0x06;
    m_ss->process_packet_for_fdb_event(port, "Ethernet0", frame.data(), frame.size());

    ASSERT_EQ(m_ss->m_fdb_info_set.size(), 1);
    EXPECT_GT(m_ss->m_fdb_info_set.begin()->getTimestamp(), 1);
}
