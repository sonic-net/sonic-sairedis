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
        SAI_NATIVE_HASH_FIELD_IPV6_FLOW_LABEL,
        SAI_NATIVE_HASH_FIELD_RDMA_BTH_OPCODE,
        SAI_NATIVE_HASH_FIELD_RDMA_BTH_DEST_QP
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

class BridgePortProtectionTest : public SwitchStateBaseTest
{
protected:
    sai_object_id_t createGroup(sai_next_hop_group_type_t type)
    {
        SWSS_LOG_ENTER();

        sai_attribute_t attr;
        attr.id = SAI_NEXT_HOP_GROUP_ATTR_TYPE;
        attr.value.s32 = type;

        auto group = m_ridmgr->allocateNewObjectId(SAI_OBJECT_TYPE_NEXT_HOP_GROUP, m_swid);

        EXPECT_EQ(m_ss->create(SAI_OBJECT_TYPE_NEXT_HOP_GROUP, sai_serialize_object_id(group), m_swid, 1, &attr),
                  SAI_STATUS_SUCCESS);

        return group;
    }

    sai_status_t createBridgePort(sai_bridge_port_type_t type, std::vector<sai_attribute_t> attrs, sai_object_id_t &bridgePort)
    {
        SWSS_LOG_ENTER();

        sai_attribute_t attr;
        attr.id = SAI_BRIDGE_PORT_ATTR_TYPE;
        attr.value.s32 = type;
        attrs.push_back(attr);

        bridgePort = m_ridmgr->allocateNewObjectId(SAI_OBJECT_TYPE_BRIDGE_PORT, m_swid);

        return m_ss->create(SAI_OBJECT_TYPE_BRIDGE_PORT, sai_serialize_object_id(bridgePort), m_swid,
                            static_cast<uint32_t>(attrs.size()), attrs.data());
    }

    sai_status_t setGroup(sai_object_id_t bridgePort, sai_object_id_t group)
    {
        SWSS_LOG_ENTER();

        sai_attribute_t attr;
        attr.id = SAI_BRIDGE_PORT_ATTR_BRIDGE_PORT_PROTECTION_NEXT_HOP_GROUP_ID;
        attr.value.oid = group;

        return m_ss->set(SAI_OBJECT_TYPE_BRIDGE_PORT, bridgePort, &attr);
    }

    sai_status_t setEnum(sai_object_id_t bridgePort, sai_attr_id_t id, int32_t value)
    {
        SWSS_LOG_ENTER();

        sai_attribute_t attr;
        attr.id = id;
        attr.value.s32 = value;

        return m_ss->set(SAI_OBJECT_TYPE_BRIDGE_PORT, bridgePort, &attr);
    }

    sai_status_t setSwitchover(sai_object_id_t bridgePort, bool value)
    {
        SWSS_LOG_ENTER();

        sai_attribute_t attr;
        attr.id = SAI_BRIDGE_PORT_ATTR_BRIDGE_PORT_SET_SWITCHOVER;
        attr.value.booldata = value;

        return m_ss->set(SAI_OBJECT_TYPE_BRIDGE_PORT, bridgePort, &attr);
    }

    int32_t getState(sai_object_id_t bridgePort)
    {
        SWSS_LOG_ENTER();

        sai_attribute_t attr;
        attr.id = SAI_BRIDGE_PORT_ATTR_BRIDGE_PORT_PROTECTION_STATE;
        attr.value.s32 = -1;

        EXPECT_EQ(m_ss->get(SAI_OBJECT_TYPE_BRIDGE_PORT, bridgePort, 1, &attr), SAI_STATUS_SUCCESS);

        return attr.value.s32;
    }
};

TEST_F(BridgePortProtectionTest, stateFollowsSoftwareControl)
{
    auto group = createGroup(SAI_NEXT_HOP_GROUP_TYPE_BRIDGE_PORT);
    auto other = createGroup(SAI_NEXT_HOP_GROUP_TYPE_BRIDGE_PORT);

    sai_object_id_t bp;
    ASSERT_EQ(createBridgePort(SAI_BRIDGE_PORT_TYPE_PORT, {}, bp), SAI_STATUS_SUCCESS);
    EXPECT_EQ(getState(bp), SAI_BRIDGE_PORT_PROTECTION_STATE_NOT_APPLICABLE);

    // attach in the order orchagent writes it
    ASSERT_EQ(setGroup(bp, group), SAI_STATUS_SUCCESS);
    ASSERT_EQ(setEnum(bp, SAI_BRIDGE_PORT_ATTR_BRIDGE_PORT_PROTECTION_MODE, SAI_BRIDGE_PORT_PROTECTION_MODE_SOFTWARE), SAI_STATUS_SUCCESS);
    ASSERT_EQ(setEnum(bp, SAI_BRIDGE_PORT_ATTR_BRIDGE_PORT_PROTECTION_ADMIN_MODE, SAI_BRIDGE_PORT_PROTECTION_ADMIN_MODE_PRIMARY), SAI_STATUS_SUCCESS);
    EXPECT_EQ(getState(bp), SAI_BRIDGE_PORT_PROTECTION_STATE_PRIMARY);

    ASSERT_EQ(setEnum(bp, SAI_BRIDGE_PORT_ATTR_BRIDGE_PORT_PROTECTION_ADMIN_MODE, SAI_BRIDGE_PORT_PROTECTION_ADMIN_MODE_PROTECTION), SAI_STATUS_SUCCESS);
    EXPECT_EQ(getState(bp), SAI_BRIDGE_PORT_PROTECTION_STATE_PROTECTION);

    // AUTO in software mode keeps the committed path
    ASSERT_EQ(setEnum(bp, SAI_BRIDGE_PORT_ATTR_BRIDGE_PORT_PROTECTION_ADMIN_MODE, SAI_BRIDGE_PORT_PROTECTION_ADMIN_MODE_AUTO), SAI_STATUS_SUCCESS);
    EXPECT_EQ(getState(bp), SAI_BRIDGE_PORT_PROTECTION_STATE_PROTECTION);

    ASSERT_EQ(setEnum(bp, SAI_BRIDGE_PORT_ATTR_BRIDGE_PORT_PROTECTION_ADMIN_MODE, SAI_BRIDGE_PORT_PROTECTION_ADMIN_MODE_PRIMARY), SAI_STATUS_SUCCESS);
    EXPECT_EQ(getState(bp), SAI_BRIDGE_PORT_PROTECTION_STATE_PRIMARY);

    ASSERT_EQ(setSwitchover(bp, true), SAI_STATUS_SUCCESS);
    EXPECT_EQ(getState(bp), SAI_BRIDGE_PORT_PROTECTION_STATE_PROTECTION);
    ASSERT_EQ(setSwitchover(bp, false), SAI_STATUS_SUCCESS);
    EXPECT_EQ(getState(bp), SAI_BRIDGE_PORT_PROTECTION_STATE_PROTECTION);

    ASSERT_EQ(setGroup(bp, other), SAI_STATUS_SUCCESS);
    EXPECT_EQ(getState(bp), SAI_BRIDGE_PORT_PROTECTION_STATE_PROTECTION);

    ASSERT_EQ(setGroup(bp, SAI_NULL_OBJECT_ID), SAI_STATUS_SUCCESS);
    EXPECT_EQ(getState(bp), SAI_BRIDGE_PORT_PROTECTION_STATE_NOT_APPLICABLE);

    ASSERT_EQ(setEnum(bp, SAI_BRIDGE_PORT_ATTR_BRIDGE_PORT_PROTECTION_ADMIN_MODE, SAI_BRIDGE_PORT_PROTECTION_ADMIN_MODE_PROTECTION), SAI_STATUS_SUCCESS);
    EXPECT_EQ(getState(bp), SAI_BRIDGE_PORT_PROTECTION_STATE_NOT_APPLICABLE);

    // re-attach takes the path the leftover administrative mode forces
    ASSERT_EQ(setGroup(bp, group), SAI_STATUS_SUCCESS);
    EXPECT_EQ(getState(bp), SAI_BRIDGE_PORT_PROTECTION_STATE_PROTECTION);
}

TEST_F(BridgePortProtectionTest, stateOfPortCreatedWithGroup)
{
    auto group = createGroup(SAI_NEXT_HOP_GROUP_TYPE_BRIDGE_PORT);

    std::vector<sai_attribute_t> attrs(2);
    attrs[0].id = SAI_BRIDGE_PORT_ATTR_BRIDGE_PORT_PROTECTION_NEXT_HOP_GROUP_ID;
    attrs[0].value.oid = group;
    attrs[1].id = SAI_BRIDGE_PORT_ATTR_BRIDGE_PORT_PROTECTION_ADMIN_MODE;
    attrs[1].value.s32 = SAI_BRIDGE_PORT_PROTECTION_ADMIN_MODE_PROTECTION;

    sai_object_id_t bp;
    ASSERT_EQ(createBridgePort(SAI_BRIDGE_PORT_TYPE_PORT, attrs, bp), SAI_STATUS_SUCCESS);

    // AUTO before any read still keeps the path taken at create
    ASSERT_EQ(setEnum(bp, SAI_BRIDGE_PORT_ATTR_BRIDGE_PORT_PROTECTION_ADMIN_MODE, SAI_BRIDGE_PORT_PROTECTION_ADMIN_MODE_AUTO), SAI_STATUS_SUCCESS);
    EXPECT_EQ(getState(bp), SAI_BRIDGE_PORT_PROTECTION_STATE_PROTECTION);
}

TEST_F(BridgePortProtectionTest, rejectsUnsupportedConfiguration)
{
    auto ecmp = createGroup(SAI_NEXT_HOP_GROUP_TYPE_DYNAMIC_UNORDERED_ECMP);
    auto missing = m_ridmgr->allocateNewObjectId(SAI_OBJECT_TYPE_NEXT_HOP_GROUP, m_swid);

    sai_object_id_t bp;
    ASSERT_EQ(createBridgePort(SAI_BRIDGE_PORT_TYPE_PORT, {}, bp), SAI_STATUS_SUCCESS);

    EXPECT_EQ(setGroup(bp, ecmp), SAI_STATUS_INVALID_PARAMETER);
    EXPECT_EQ(setGroup(bp, missing), SAI_STATUS_INVALID_PARAMETER);
    EXPECT_EQ(setEnum(bp, SAI_BRIDGE_PORT_ATTR_BRIDGE_PORT_PROTECTION_MODE, SAI_BRIDGE_PORT_PROTECTION_MODE_HARDWARE), SAI_STATUS_NOT_SUPPORTED);
    EXPECT_EQ(getState(bp), SAI_BRIDGE_PORT_PROTECTION_STATE_NOT_APPLICABLE);

    sai_attribute_t attr;
    attr.id = SAI_BRIDGE_PORT_ATTR_BRIDGE_PORT_PROTECTION_MODE;
    attr.value.s32 = SAI_BRIDGE_PORT_PROTECTION_MODE_HARDWARE;
    EXPECT_EQ(createBridgePort(SAI_BRIDGE_PORT_TYPE_PORT, {attr}, bp), SAI_STATUS_NOT_SUPPORTED);
    EXPECT_EQ(m_ss->m_objectHash.at(SAI_OBJECT_TYPE_BRIDGE_PORT).count(sai_serialize_object_id(bp)), 0u);

    attr.id = SAI_BRIDGE_PORT_ATTR_BRIDGE_PORT_PROTECTION_NEXT_HOP_GROUP_ID;
    attr.value.oid = ecmp;
    EXPECT_EQ(createBridgePort(SAI_BRIDGE_PORT_TYPE_PORT, {attr}, bp), SAI_STATUS_INVALID_PARAMETER);
    EXPECT_EQ(m_ss->m_objectHash.at(SAI_OBJECT_TYPE_BRIDGE_PORT).count(sai_serialize_object_id(bp)), 0u);
}

TEST_F(BridgePortProtectionTest, modeCapabilityIsSoftwareOnly)
{
    sai_s32_list_t data = { .count = 0, .list = nullptr };

    EXPECT_EQ(m_ss->queryAttrEnumValuesCapability(m_swid, SAI_OBJECT_TYPE_BRIDGE_PORT,
                                                  SAI_BRIDGE_PORT_ATTR_BRIDGE_PORT_PROTECTION_MODE, &data),
              SAI_STATUS_BUFFER_OVERFLOW);
    ASSERT_EQ(data.count, 1u);

    int32_t mode = -1;
    data.list = &mode;

    EXPECT_EQ(m_ss->queryAttrEnumValuesCapability(m_swid, SAI_OBJECT_TYPE_BRIDGE_PORT,
                                                  SAI_BRIDGE_PORT_ATTR_BRIDGE_PORT_PROTECTION_MODE, &data),
              SAI_STATUS_SUCCESS);
    EXPECT_EQ(data.count, 1u);
    EXPECT_EQ(mode, SAI_BRIDGE_PORT_PROTECTION_MODE_SOFTWARE);
}

TEST_F(BridgePortProtectionTest, switchoverSetBeforeAttachSelectsProtection)
{
    auto group = createGroup(SAI_NEXT_HOP_GROUP_TYPE_BRIDGE_PORT);

    sai_object_id_t bp;
    ASSERT_EQ(createBridgePort(SAI_BRIDGE_PORT_TYPE_PORT, {}, bp), SAI_STATUS_SUCCESS);

    ASSERT_EQ(setSwitchover(bp, true), SAI_STATUS_SUCCESS);
    EXPECT_EQ(getState(bp), SAI_BRIDGE_PORT_PROTECTION_STATE_NOT_APPLICABLE);

    ASSERT_EQ(setGroup(bp, group), SAI_STATUS_SUCCESS);
    EXPECT_EQ(getState(bp), SAI_BRIDGE_PORT_PROTECTION_STATE_PROTECTION);
}

TEST_F(BridgePortProtectionTest, switchoverAndAdminModeAreOneControl)
{
    auto group = createGroup(SAI_NEXT_HOP_GROUP_TYPE_BRIDGE_PORT);

    auto expectControl = [&](sai_object_id_t bp, int32_t admin, bool switchover)
    {
        sai_attribute_t attrs[2];
        attrs[0].id = SAI_BRIDGE_PORT_ATTR_BRIDGE_PORT_PROTECTION_ADMIN_MODE;
        attrs[1].id = SAI_BRIDGE_PORT_ATTR_BRIDGE_PORT_SET_SWITCHOVER;

        ASSERT_EQ(m_ss->get(SAI_OBJECT_TYPE_BRIDGE_PORT, bp, 2, attrs), SAI_STATUS_SUCCESS);
        EXPECT_EQ(attrs[0].value.s32, admin);
        EXPECT_EQ(attrs[1].value.booldata, switchover);
    };

    sai_attribute_t attr;
    attr.id = SAI_BRIDGE_PORT_ATTR_BRIDGE_PORT_SET_SWITCHOVER;
    attr.value.booldata = true;

    sai_object_id_t bp;
    ASSERT_EQ(createBridgePort(SAI_BRIDGE_PORT_TYPE_PORT, {attr}, bp), SAI_STATUS_SUCCESS);
    expectControl(bp, SAI_BRIDGE_PORT_PROTECTION_ADMIN_MODE_PROTECTION, true);

    ASSERT_EQ(setEnum(bp, SAI_BRIDGE_PORT_ATTR_BRIDGE_PORT_PROTECTION_ADMIN_MODE, SAI_BRIDGE_PORT_PROTECTION_ADMIN_MODE_PRIMARY), SAI_STATUS_SUCCESS);
    expectControl(bp, SAI_BRIDGE_PORT_PROTECTION_ADMIN_MODE_PRIMARY, false);

    ASSERT_EQ(setSwitchover(bp, false), SAI_STATUS_SUCCESS);
    expectControl(bp, SAI_BRIDGE_PORT_PROTECTION_ADMIN_MODE_AUTO, false);

    // the latest request decides the path at attach, whichever form it took
    ASSERT_EQ(setEnum(bp, SAI_BRIDGE_PORT_ATTR_BRIDGE_PORT_PROTECTION_ADMIN_MODE, SAI_BRIDGE_PORT_PROTECTION_ADMIN_MODE_PRIMARY), SAI_STATUS_SUCCESS);
    ASSERT_EQ(setSwitchover(bp, true), SAI_STATUS_SUCCESS);
    expectControl(bp, SAI_BRIDGE_PORT_PROTECTION_ADMIN_MODE_PROTECTION, true);
    ASSERT_EQ(setGroup(bp, group), SAI_STATUS_SUCCESS);
    EXPECT_EQ(getState(bp), SAI_BRIDGE_PORT_PROTECTION_STATE_PROTECTION);

    // given both at create, the administrative mode wins
    std::vector<sai_attribute_t> attrs(2);
    attrs[0].id = SAI_BRIDGE_PORT_ATTR_BRIDGE_PORT_PROTECTION_ADMIN_MODE;
    attrs[0].value.s32 = SAI_BRIDGE_PORT_PROTECTION_ADMIN_MODE_AUTO;
    attrs[1] = attr;

    sai_object_id_t both;
    ASSERT_EQ(createBridgePort(SAI_BRIDGE_PORT_TYPE_PORT, attrs, both), SAI_STATUS_SUCCESS);
    expectControl(both, SAI_BRIDGE_PORT_PROTECTION_ADMIN_MODE_AUTO, false);
    ASSERT_EQ(setGroup(both, group), SAI_STATUS_SUCCESS);
    EXPECT_EQ(getState(both), SAI_BRIDGE_PORT_PROTECTION_STATE_PRIMARY);
}

TEST_F(BridgePortProtectionTest, bulkSetIsCheckedAndSyncedLikeASet)
{
    auto group = createGroup(SAI_NEXT_HOP_GROUP_TYPE_BRIDGE_PORT);
    auto ecmp = createGroup(SAI_NEXT_HOP_GROUP_TYPE_DYNAMIC_UNORDERED_ECMP);

    sai_object_id_t bp;
    ASSERT_EQ(createBridgePort(SAI_BRIDGE_PORT_TYPE_PORT, {}, bp), SAI_STATUS_SUCCESS);
    ASSERT_EQ(setGroup(bp, group), SAI_STATUS_SUCCESS);
    EXPECT_EQ(getState(bp), SAI_BRIDGE_PORT_PROTECTION_STATE_PRIMARY);

    auto bulkSet = [&](sai_attr_id_t id, sai_attribute_value_t value, sai_status_t &objectStatus)
    {
        sai_attribute_t attr;
        attr.id = id;
        attr.value = value;

        objectStatus = SAI_STATUS_NOT_EXECUTED;

        return m_ss->bulkSet(SAI_OBJECT_TYPE_BRIDGE_PORT, {sai_serialize_object_id(bp)}, &attr,
                             SAI_BULK_OP_ERROR_MODE_STOP_ON_ERROR, &objectStatus);
    };

    sai_attribute_value_t value{};
    sai_status_t objectStatus;

    value.s32 = SAI_BRIDGE_PORT_PROTECTION_ADMIN_MODE_PROTECTION;
    EXPECT_EQ(bulkSet(SAI_BRIDGE_PORT_ATTR_BRIDGE_PORT_PROTECTION_ADMIN_MODE, value, objectStatus), SAI_STATUS_SUCCESS);
    EXPECT_EQ(objectStatus, SAI_STATUS_SUCCESS);
    EXPECT_EQ(getState(bp), SAI_BRIDGE_PORT_PROTECTION_STATE_PROTECTION);

    sai_attribute_t switchover;
    switchover.id = SAI_BRIDGE_PORT_ATTR_BRIDGE_PORT_SET_SWITCHOVER;
    switchover.value.booldata = false;
    ASSERT_EQ(m_ss->get(SAI_OBJECT_TYPE_BRIDGE_PORT, bp, 1, &switchover), SAI_STATUS_SUCCESS);
    EXPECT_TRUE(switchover.value.booldata);

    value = {};
    value.oid = ecmp;
    EXPECT_EQ(bulkSet(SAI_BRIDGE_PORT_ATTR_BRIDGE_PORT_PROTECTION_NEXT_HOP_GROUP_ID, value, objectStatus), SAI_STATUS_FAILURE);
    EXPECT_EQ(objectStatus, SAI_STATUS_INVALID_PARAMETER);

    value = {};
    value.s32 = SAI_BRIDGE_PORT_PROTECTION_MODE_HARDWARE;
    EXPECT_EQ(bulkSet(SAI_BRIDGE_PORT_ATTR_BRIDGE_PORT_PROTECTION_MODE, value, objectStatus), SAI_STATUS_FAILURE);
    EXPECT_EQ(objectStatus, SAI_STATUS_NOT_SUPPORTED);
    EXPECT_EQ(getState(bp), SAI_BRIDGE_PORT_PROTECTION_STATE_PROTECTION);
}

TEST_F(BridgePortProtectionTest, notApplicableOnNonPortBridgePort)
{
    auto group = createGroup(SAI_NEXT_HOP_GROUP_TYPE_BRIDGE_PORT);

    sai_object_id_t bp;
    ASSERT_EQ(createBridgePort(SAI_BRIDGE_PORT_TYPE_TUNNEL, {}, bp), SAI_STATUS_SUCCESS);

    ASSERT_EQ(setGroup(bp, group), SAI_STATUS_SUCCESS);
    ASSERT_EQ(setEnum(bp, SAI_BRIDGE_PORT_ATTR_BRIDGE_PORT_PROTECTION_ADMIN_MODE, SAI_BRIDGE_PORT_PROTECTION_ADMIN_MODE_PROTECTION), SAI_STATUS_SUCCESS);
    EXPECT_EQ(getState(bp), SAI_BRIDGE_PORT_PROTECTION_STATE_NOT_APPLICABLE);
}

TEST_F(BridgePortProtectionTest, unsetConfigurationReadsAsDefaults)
{
    sai_object_id_t bp;
    ASSERT_EQ(createBridgePort(SAI_BRIDGE_PORT_TYPE_PORT, {}, bp), SAI_STATUS_SUCCESS);

    // the whole configuration and path in one get, as orchagent verifies it
    sai_attribute_t attrs[5];
    attrs[0].id = SAI_BRIDGE_PORT_ATTR_BRIDGE_PORT_PROTECTION_NEXT_HOP_GROUP_ID;
    attrs[0].value.oid = bp;
    attrs[1].id = SAI_BRIDGE_PORT_ATTR_BRIDGE_PORT_PROTECTION_MODE;
    attrs[1].value.s32 = SAI_BRIDGE_PORT_PROTECTION_MODE_HARDWARE;
    attrs[2].id = SAI_BRIDGE_PORT_ATTR_BRIDGE_PORT_PROTECTION_ADMIN_MODE;
    attrs[2].value.s32 = SAI_BRIDGE_PORT_PROTECTION_ADMIN_MODE_PROTECTION;
    attrs[3].id = SAI_BRIDGE_PORT_ATTR_BRIDGE_PORT_SET_SWITCHOVER;
    attrs[3].value.booldata = true;
    attrs[4].id = SAI_BRIDGE_PORT_ATTR_BRIDGE_PORT_PROTECTION_STATE;
    attrs[4].value.s32 = -1;

    ASSERT_EQ(m_ss->get(SAI_OBJECT_TYPE_BRIDGE_PORT, bp, 5, attrs), SAI_STATUS_SUCCESS);
    EXPECT_EQ(attrs[0].value.oid, SAI_NULL_OBJECT_ID);
    EXPECT_EQ(attrs[1].value.s32, SAI_BRIDGE_PORT_PROTECTION_MODE_SOFTWARE);
    EXPECT_EQ(attrs[2].value.s32, SAI_BRIDGE_PORT_PROTECTION_ADMIN_MODE_AUTO);
    EXPECT_FALSE(attrs[3].value.booldata);
    EXPECT_EQ(attrs[4].value.s32, SAI_BRIDGE_PORT_PROTECTION_STATE_NOT_APPLICABLE);

    // the configuration is valid only on port bridge ports
    sai_object_id_t tunnel;
    ASSERT_EQ(createBridgePort(SAI_BRIDGE_PORT_TYPE_TUNNEL, {}, tunnel), SAI_STATUS_SUCCESS);
    EXPECT_EQ(m_ss->get(SAI_OBJECT_TYPE_BRIDGE_PORT, tunnel, 1, attrs), SAI_STATUS_NOT_IMPLEMENTED);
}
