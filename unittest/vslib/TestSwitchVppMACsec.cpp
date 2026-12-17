#include "SwitchVppTestHarness.h"

#include "ContextConfigContainer.h"
#include "meta/sai_serialize.h"
#include "saivs.h"

#include <gtest/gtest.h>

#include <cstring>
#include <string>
#include <vector>
#include <unistd.h>

using namespace saivs;
using namespace saivs_test;

namespace
{
    // IEEE 802.1AE-2018 Annex GCM-AES-128 test SAK (not a secret).
    const uint8_t kSak128[16] = {
        0xad, 0x7a, 0x2b, 0xd0, 0x3e, 0xac, 0x83, 0x5a,
        0x6f, 0x62, 0x0f, 0xdc, 0xb5, 0x06, 0xb3, 0x45
    };
    // IEEE 802.1AEbn-2011 2.2.2 GCM-AES-256 test SAK (not a secret).
    const uint8_t kSak256[32] = {
        0xe3, 0xc0, 0x8a, 0x8f, 0x06, 0xc6, 0xe3, 0xad,
        0x95, 0xa7, 0x05, 0x57, 0xb2, 0x3f, 0x75, 0x48,
        0x3c, 0xe3, 0x30, 0x21, 0xa9, 0xc7, 0x2b, 0x70,
        0x25, 0x66, 0x62, 0x04, 0xc6, 0x9c, 0x0b, 0x72
    };
    const uint8_t kSalt[12] = {
        0x00, 0x01, 0x02, 0x03, 0x04, 0x05,
        0x06, 0x07, 0x08, 0x09, 0x0a, 0x0b
    };
    const uint64_t kSci = 0x12153524C0895E81ULL;
    const uint32_t kSsci = 0x01000000;

    void sak128Attr(sai_attribute_t &attr)
    {
        SWSS_LOG_ENTER();

        memset(attr.value.macsecsak, 0xaa, 16);
        memcpy(attr.value.macsecsak + 16, kSak128, 16);
    }

    void sak256Attr(sai_attribute_t &attr)
    {
        SWSS_LOG_ENTER();

        memcpy(attr.value.macsecsak, kSak256, 32);
    }
}

/*
 * sonicExtFeatureEnabled() caches per process. Run this before any TEST_F
 * that queries "macsec"; ASSERT_EXIT isolates the empty cache in a child.
 */
TEST(SwitchVppMACsecFeature, disabledRefusesPort)
{
    ::testing::FLAGS_gtest_death_test_style = "threadsafe";

    ASSERT_EXIT({
        vppMock().reset();

        auto context = ContextConfigContainer::getDefault()->get(0);
        auto config = context->m_scc->getConfig(0);

        config->m_useTapDevice = false;
        config->m_profileMap[SAI_KEY_VS_PORT_CONFIG_FILE] = "/dev/null";

        auto manager = std::make_shared<RealObjectIdManager>(context->m_guid, context->m_scc);
        auto switchId = manager->allocateNewSwitchObjectId("");
        auto sw = std::make_shared<TestableSwitchVpp>(switchId, manager, config);

        config->m_useTapDevice = true;

        auto oid = manager->allocateNewObjectId(SAI_OBJECT_TYPE_MACSEC_PORT, switchId);

        sai_attribute_t attrs[2] = {};

        attrs[0].id = SAI_MACSEC_PORT_ATTR_MACSEC_DIRECTION;
        attrs[0].value.s32 = SAI_MACSEC_DIRECTION_EGRESS;
        attrs[1].id = SAI_MACSEC_PORT_ATTR_PORT_ID;
        attrs[1].value.oid = 0;

        if (sw->create(SAI_OBJECT_TYPE_MACSEC_PORT, sai_serialize_object_id(oid),
                       switchId, 2, attrs) != SAI_STATUS_NOT_SUPPORTED ||
            !vppMock().macsecPortCalls.empty())
        {
            _exit(1);
        }

        _exit(0);
    }, ::testing::ExitedWithCode(0), "");
}

class SwitchVppMACsecTest : public SwitchVppTest
{
    protected:

        void SetUp() override
        {
            SWSS_LOG_ENTER();

            SwitchVppTest::SetUp();
            vppMock().enabledFeatures.insert("macsec");

            addEthernetPort("Ethernet0", "Ethernet0", m_port, m_bridgePort);
            vppMock().calls.clear();
            vppMock().macsecPortCalls.clear();
            vppMock().macsecScCalls.clear();
            vppMock().macsecSaCalls.clear();
            vppMock().macsecEncodingAnCalls.clear();
            vppMock().macsecXpnCalls.clear();
        }

        void addEthernetPort(
                const std::string& hwif,
                const std::string& osif,
                sai_object_id_t& port,
                sai_object_id_t& bridgePort)
        {
            SWSS_LOG_ENTER();

            port = m_mgr->allocateNewObjectId(SAI_OBJECT_TYPE_PORT, m_switchId);

            sai_attribute_t pattr;

            pattr.id = SAI_PORT_ATTR_ADMIN_STATE;
            pattr.value.booldata = false;

            ASSERT_EQ(SAI_STATUS_SUCCESS,
                    m_sw->create_internal(SAI_OBJECT_TYPE_PORT,
                                          sai_serialize_object_id(port),
                                          m_switchId, 1, &pattr));
            ASSERT_NE(nullptr, m_sw->m_ifaceRegistry.addPhysicalPort(hwif, osif, port));

            bridgePort = m_mgr->allocateNewObjectId(SAI_OBJECT_TYPE_BRIDGE_PORT, m_switchId);

            sai_attribute_t battrs[2];

            battrs[0].id = SAI_BRIDGE_PORT_ATTR_TYPE;
            battrs[0].value.s32 = SAI_BRIDGE_PORT_TYPE_PORT;
            battrs[1].id = SAI_BRIDGE_PORT_ATTR_PORT_ID;
            battrs[1].value.oid = port;

            ASSERT_EQ(SAI_STATUS_SUCCESS,
                    m_sw->create_internal(SAI_OBJECT_TYPE_BRIDGE_PORT,
                                          sai_serialize_object_id(bridgePort),
                                          m_switchId, 2, battrs));
        }

        sai_status_t create(
                sai_object_type_t type,
                sai_object_id_t oid,
                const std::vector<sai_attribute_t>& attrs)
        {
            SWSS_LOG_ENTER();

            return m_sw->create(type, sai_serialize_object_id(oid), m_switchId,
                                static_cast<uint32_t>(attrs.size()), attrs.data());
        }

        sai_object_id_t createMacsecPort(
                sai_object_id_t portId,
                sai_macsec_direction_t dir)
        {
            SWSS_LOG_ENTER();

            auto oid = m_mgr->allocateNewObjectId(SAI_OBJECT_TYPE_MACSEC_PORT, m_switchId);

            sai_attribute_t attrs[2] = {};

            attrs[0].id = SAI_MACSEC_PORT_ATTR_MACSEC_DIRECTION;
            attrs[0].value.s32 = dir;
            attrs[1].id = SAI_MACSEC_PORT_ATTR_PORT_ID;
            attrs[1].value.oid = portId;

            EXPECT_EQ(SAI_STATUS_SUCCESS, create(SAI_OBJECT_TYPE_MACSEC_PORT, oid,
                                                 {attrs[0], attrs[1]}));
            return oid;
        }

        sai_object_id_t createMacsecFlow(sai_macsec_direction_t dir)
        {
            SWSS_LOG_ENTER();

            auto oid = m_mgr->allocateNewObjectId(SAI_OBJECT_TYPE_MACSEC_FLOW, m_switchId);

            sai_attribute_t attr = {};

            attr.id = SAI_MACSEC_FLOW_ATTR_MACSEC_DIRECTION;
            attr.value.s32 = dir;

            EXPECT_EQ(SAI_STATUS_SUCCESS, create(SAI_OBJECT_TYPE_MACSEC_FLOW, oid, {attr}));
            return oid;
        }

        sai_object_id_t createMacsecSc(
                sai_object_id_t flow,
                sai_macsec_direction_t dir,
                uint64_t sci = kSci,
                sai_macsec_cipher_suite_t cipher = SAI_MACSEC_CIPHER_SUITE_GCM_AES_128,
                bool encrypt = true,
                bool replay = false,
                uint32_t window = 0,
                bool sendSci = true)
        {
            SWSS_LOG_ENTER();

            auto oid = m_mgr->allocateNewObjectId(SAI_OBJECT_TYPE_MACSEC_SC, m_switchId);

            std::vector<sai_attribute_t> attrs(7);

            attrs[0].id = SAI_MACSEC_SC_ATTR_MACSEC_DIRECTION;
            attrs[0].value.s32 = dir;
            attrs[1].id = SAI_MACSEC_SC_ATTR_FLOW_ID;
            attrs[1].value.oid = flow;
            attrs[2].id = SAI_MACSEC_SC_ATTR_MACSEC_SCI;
            attrs[2].value.u64 = sci;
            attrs[3].id = SAI_MACSEC_SC_ATTR_MACSEC_CIPHER_SUITE;
            attrs[3].value.s32 = cipher;
            attrs[4].id = SAI_MACSEC_SC_ATTR_ENCRYPTION_ENABLE;
            attrs[4].value.booldata = encrypt;
            attrs[5].id = SAI_MACSEC_SC_ATTR_MACSEC_EXPLICIT_SCI_ENABLE;
            attrs[5].value.booldata = sendSci;
            attrs[6].id = SAI_MACSEC_SC_ATTR_MACSEC_REPLAY_PROTECTION_ENABLE;
            attrs[6].value.booldata = replay;

            if (window != 0 || replay)
            {
                sai_attribute_t w = {};

                w.id = SAI_MACSEC_SC_ATTR_MACSEC_REPLAY_PROTECTION_WINDOW;
                w.value.u32 = window;
                attrs.push_back(w);
            }

            EXPECT_EQ(SAI_STATUS_SUCCESS, create(SAI_OBJECT_TYPE_MACSEC_SC, oid, attrs));
            return oid;
        }

        sai_object_id_t createMacsecSa(
                sai_object_id_t sc,
                sai_macsec_direction_t dir,
                uint8_t an,
                bool use256 = false,
                bool xpn = false)
        {
            SWSS_LOG_ENTER();

            auto oid = m_mgr->allocateNewObjectId(SAI_OBJECT_TYPE_MACSEC_SA, m_switchId);

            std::vector<sai_attribute_t> attrs(4);

            attrs[0].id = SAI_MACSEC_SA_ATTR_MACSEC_DIRECTION;
            attrs[0].value.s32 = dir;
            attrs[1].id = SAI_MACSEC_SA_ATTR_SC_ID;
            attrs[1].value.oid = sc;
            attrs[2].id = SAI_MACSEC_SA_ATTR_AN;
            attrs[2].value.u8 = an;
            attrs[3].id = SAI_MACSEC_SA_ATTR_SAK;

            if (use256)
            {
                sak256Attr(attrs[3]);
            }
            else
            {
                sak128Attr(attrs[3]);
            }

            if (xpn)
            {
                sai_attribute_t salt = {};
                sai_attribute_t ssci = {};

                salt.id = SAI_MACSEC_SA_ATTR_SALT;
                memcpy(salt.value.macsecsalt, kSalt, sizeof(kSalt));
                ssci.id = SAI_MACSEC_SA_ATTR_MACSEC_SSCI;
                ssci.value.u32 = kSsci;
                attrs.push_back(salt);
                attrs.push_back(ssci);
            }

            EXPECT_EQ(SAI_STATUS_SUCCESS, create(SAI_OBJECT_TYPE_MACSEC_SA, oid, attrs));
            return oid;
        }

        sai_object_id_t m_port = SAI_NULL_OBJECT_ID;
        sai_object_id_t m_bridgePort = SAI_NULL_OBJECT_ID;
};

TEST_F(SwitchVppMACsecTest, createPortCachesDoesNotProgram)
{
    auto port = createMacsecPort(m_port, SAI_MACSEC_DIRECTION_EGRESS);

    ASSERT_EQ(1u, m_sw->m_vppMacsecPorts.count(port));
    EXPECT_FALSE(m_sw->m_vppMacsecPorts[port].vpp_programmed);
    EXPECT_TRUE(vppMock().macsecPortCalls.empty());
}

TEST_F(SwitchVppMACsecTest, createFlowBindsUniquePort)
{
    auto macsecPort = createMacsecPort(m_port, SAI_MACSEC_DIRECTION_EGRESS);
    auto flow = createMacsecFlow(SAI_MACSEC_DIRECTION_EGRESS);

    ASSERT_EQ(1u, m_sw->m_vppMacsecFlows.count(flow));
    EXPECT_EQ(m_sw->m_vppMacsecPorts[macsecPort].sw_if_index,
              m_sw->m_vppMacsecFlows[flow].sw_if_index);
    EXPECT_EQ(flow, m_sw->m_vppMacsecPorts[macsecPort].flow_id);
}

TEST_F(SwitchVppMACsecTest, createFlowLeavesUnboundWhenTwoPorts)
{
    sai_object_id_t port1 = SAI_NULL_OBJECT_ID;
    sai_object_id_t bp1 = SAI_NULL_OBJECT_ID;

    addEthernetPort("Ethernet4", "Ethernet4", port1, bp1);

    auto p0 = createMacsecPort(m_port, SAI_MACSEC_DIRECTION_EGRESS);
    auto p1 = createMacsecPort(port1, SAI_MACSEC_DIRECTION_EGRESS);
    auto flow = createMacsecFlow(SAI_MACSEC_DIRECTION_EGRESS);

    EXPECT_EQ(~0u, m_sw->m_vppMacsecFlows[flow].sw_if_index);
    EXPECT_EQ(SAI_NULL_OBJECT_ID, m_sw->m_vppMacsecPorts[p0].flow_id);
    EXPECT_EQ(SAI_NULL_OBJECT_ID, m_sw->m_vppMacsecPorts[p1].flow_id);
}

TEST_F(SwitchVppMACsecTest, createFlowFailsWithNoPort)
{
    auto oid = m_mgr->allocateNewObjectId(SAI_OBJECT_TYPE_MACSEC_FLOW, m_switchId);

    sai_attribute_t attr = {};

    attr.id = SAI_MACSEC_FLOW_ATTR_MACSEC_DIRECTION;
    attr.value.s32 = SAI_MACSEC_DIRECTION_EGRESS;

    EXPECT_EQ(SAI_STATUS_FAILURE, create(SAI_OBJECT_TYPE_MACSEC_FLOW, oid, {attr}));
    EXPECT_EQ(0u, m_sw->m_vppMacsecFlows.count(oid));
}

TEST_F(SwitchVppMACsecTest, createScProgramsPortAndSc)
{
    auto macsecPort = createMacsecPort(m_port, SAI_MACSEC_DIRECTION_EGRESS);
    auto flow = createMacsecFlow(SAI_MACSEC_DIRECTION_EGRESS);
    auto sc = createMacsecSc(flow, SAI_MACSEC_DIRECTION_EGRESS);

    ASSERT_EQ(1u, vppMock().macsecPortCalls.size());
    EXPECT_TRUE(vppMock().macsecPortCalls[0].is_add);
    EXPECT_EQ(1, vppMock().macsecPortCalls[0].encrypt);
    ASSERT_EQ(1u, vppMock().macsecScCalls.size());
    EXPECT_TRUE(vppMock().macsecScCalls[0].is_add);
    EXPECT_EQ(kSci, vppMock().macsecScCalls[0].sci);
    EXPECT_TRUE(m_sw->m_vppMacsecPorts[macsecPort].vpp_programmed);
    EXPECT_TRUE(m_sw->m_vppMacsecScs[sc].vpp_programmed);
}

TEST_F(SwitchVppMACsecTest, createScEncryptOffFails)
{
    createMacsecPort(m_port, SAI_MACSEC_DIRECTION_EGRESS);
    auto flow = createMacsecFlow(SAI_MACSEC_DIRECTION_EGRESS);
    auto oid = m_mgr->allocateNewObjectId(SAI_OBJECT_TYPE_MACSEC_SC, m_switchId);

    sai_attribute_t attrs[5] = {};

    attrs[0].id = SAI_MACSEC_SC_ATTR_MACSEC_DIRECTION;
    attrs[0].value.s32 = SAI_MACSEC_DIRECTION_EGRESS;
    attrs[1].id = SAI_MACSEC_SC_ATTR_FLOW_ID;
    attrs[1].value.oid = flow;
    attrs[2].id = SAI_MACSEC_SC_ATTR_MACSEC_SCI;
    attrs[2].value.u64 = kSci;
    attrs[3].id = SAI_MACSEC_SC_ATTR_MACSEC_CIPHER_SUITE;
    attrs[3].value.s32 = SAI_MACSEC_CIPHER_SUITE_GCM_AES_128;
    attrs[4].id = SAI_MACSEC_SC_ATTR_ENCRYPTION_ENABLE;
    attrs[4].value.booldata = false;

    EXPECT_EQ(SAI_STATUS_FAILURE, create(SAI_OBJECT_TYPE_MACSEC_SC, oid,
                                         {attrs[0], attrs[1], attrs[2], attrs[3], attrs[4]}));
    EXPECT_EQ(0u, m_sw->m_vppMacsecScs.count(oid));
    ASSERT_EQ(1u, vppMock().macsecPortCalls.size());
    EXPECT_EQ(0, vppMock().macsecPortCalls[0].encrypt);
    EXPECT_TRUE(vppMock().macsecScCalls.empty());
}

TEST_F(SwitchVppMACsecTest, createSa128UsesSakTailAndSetsEncodingAn)
{
    createMacsecPort(m_port, SAI_MACSEC_DIRECTION_EGRESS);
    auto flow = createMacsecFlow(SAI_MACSEC_DIRECTION_EGRESS);
    auto sc = createMacsecSc(flow, SAI_MACSEC_DIRECTION_EGRESS);
    auto sa = createMacsecSa(sc, SAI_MACSEC_DIRECTION_EGRESS, 0);

    ASSERT_EQ(1u, vppMock().macsecSaCalls.size());
    EXPECT_TRUE(vppMock().macsecSaCalls[0].is_add);
    EXPECT_EQ(16, vppMock().macsecSaCalls[0].sak_len);
    EXPECT_EQ(0, memcmp(vppMock().macsecSaCalls[0].sak, kSak128, 16));
    ASSERT_EQ(1u, vppMock().macsecEncodingAnCalls.size());
    EXPECT_EQ(0, vppMock().macsecEncodingAnCalls[0].an);
    EXPECT_EQ(1u, m_sw->m_vppMacsecSas.count(sa));
}

TEST_F(SwitchVppMACsecTest, createSa256UsesFullSak)
{
    createMacsecPort(m_port, SAI_MACSEC_DIRECTION_EGRESS);
    auto flow = createMacsecFlow(SAI_MACSEC_DIRECTION_EGRESS);
    auto sc = createMacsecSc(flow, SAI_MACSEC_DIRECTION_EGRESS, kSci,
                             SAI_MACSEC_CIPHER_SUITE_GCM_AES_256);

    createMacsecSa(sc, SAI_MACSEC_DIRECTION_EGRESS, 0, true);

    ASSERT_EQ(1u, vppMock().macsecSaCalls.size());
    EXPECT_EQ(32, vppMock().macsecSaCalls[0].sak_len);
    EXPECT_EQ(0, memcmp(vppMock().macsecSaCalls[0].sak, kSak256, 32));
}

TEST_F(SwitchVppMACsecTest, createSaXpnRequiresSaltSsci)
{
    createMacsecPort(m_port, SAI_MACSEC_DIRECTION_INGRESS);
    auto flow = createMacsecFlow(SAI_MACSEC_DIRECTION_INGRESS);
    auto sc = createMacsecSc(flow, SAI_MACSEC_DIRECTION_INGRESS, kSci,
                             SAI_MACSEC_CIPHER_SUITE_GCM_AES_XPN_256);
    auto oid = m_mgr->allocateNewObjectId(SAI_OBJECT_TYPE_MACSEC_SA, m_switchId);

    sai_attribute_t attrs[4] = {};

    attrs[0].id = SAI_MACSEC_SA_ATTR_MACSEC_DIRECTION;
    attrs[0].value.s32 = SAI_MACSEC_DIRECTION_INGRESS;
    attrs[1].id = SAI_MACSEC_SA_ATTR_SC_ID;
    attrs[1].value.oid = sc;
    attrs[2].id = SAI_MACSEC_SA_ATTR_AN;
    attrs[2].value.u8 = 0;
    attrs[3].id = SAI_MACSEC_SA_ATTR_SAK;
    sak256Attr(attrs[3]);

    EXPECT_EQ(SAI_STATUS_MANDATORY_ATTRIBUTE_MISSING,
              create(SAI_OBJECT_TYPE_MACSEC_SA, oid,
                     {attrs[0], attrs[1], attrs[2], attrs[3]}));

    createMacsecSa(sc, SAI_MACSEC_DIRECTION_INGRESS, 0, true, true);

    ASSERT_EQ(1u, vppMock().macsecSaCalls.size());
    EXPECT_EQ(1, vppMock().macsecSaCalls[0].xpn_en);
    EXPECT_EQ(kSsci, vppMock().macsecSaCalls[0].ssci);
    EXPECT_EQ(0, memcmp(vppMock().macsecSaCalls[0].salt, kSalt, sizeof(kSalt)));
}

TEST_F(SwitchVppMACsecTest, createIngressSaDoesNotSetEncodingAn)
{
    createMacsecPort(m_port, SAI_MACSEC_DIRECTION_INGRESS);
    auto flow = createMacsecFlow(SAI_MACSEC_DIRECTION_INGRESS);
    auto sc = createMacsecSc(flow, SAI_MACSEC_DIRECTION_INGRESS);

    createMacsecSa(sc, SAI_MACSEC_DIRECTION_INGRESS, 0);

    EXPECT_TRUE(vppMock().macsecEncodingAnCalls.empty());
    ASSERT_EQ(1u, vppMock().macsecSaCalls.size());
    EXPECT_TRUE(vppMock().macsecSaCalls[0].is_add);
}

TEST_F(SwitchVppMACsecTest, rekeyRetiresOldEgressSa)
{
    createMacsecPort(m_port, SAI_MACSEC_DIRECTION_EGRESS);
    auto flow = createMacsecFlow(SAI_MACSEC_DIRECTION_EGRESS);
    auto sc = createMacsecSc(flow, SAI_MACSEC_DIRECTION_EGRESS);
    auto sa0 = createMacsecSa(sc, SAI_MACSEC_DIRECTION_EGRESS, 0);

    ASSERT_EQ(SAI_STATUS_SUCCESS,
              m_sw->remove(SAI_OBJECT_TYPE_MACSEC_SA, sai_serialize_object_id(sa0)));

    size_t dels = 0;

    for (auto &c : vppMock().macsecSaCalls)
    {
        if (!c.is_add)
        {
            dels++;
        }
    }

    EXPECT_EQ(0u, dels);
    EXPECT_EQ(1u, m_sw->m_vppMacsecRetiredEgressSas.size());

    createMacsecSa(sc, SAI_MACSEC_DIRECTION_EGRESS, 1);

    dels = 0;

    for (auto &c : vppMock().macsecSaCalls)
    {
        if (!c.is_add && c.an == 0)
        {
            dels++;
        }
    }

    EXPECT_EQ(1u, dels);
    EXPECT_TRUE(m_sw->m_vppMacsecRetiredEgressSas.empty());
}

TEST_F(SwitchVppMACsecTest, setSaXpnCallsVpp)
{
    createMacsecPort(m_port, SAI_MACSEC_DIRECTION_EGRESS);
    auto flow = createMacsecFlow(SAI_MACSEC_DIRECTION_EGRESS);
    auto sc = createMacsecSc(flow, SAI_MACSEC_DIRECTION_EGRESS);
    auto sa = createMacsecSa(sc, SAI_MACSEC_DIRECTION_EGRESS, 0);

    sai_attribute_t attr = {};

    attr.id = SAI_MACSEC_SA_ATTR_CONFIGURED_EGRESS_XPN;
    attr.value.u64 = 42;

    ASSERT_EQ(SAI_STATUS_SUCCESS,
              m_sw->set(SAI_OBJECT_TYPE_MACSEC_SA, sai_serialize_object_id(sa), &attr));
    ASSERT_EQ(1u, vppMock().macsecXpnCalls.size());
    EXPECT_EQ(42u, vppMock().macsecXpnCalls[0].xpn);
}

TEST_F(SwitchVppMACsecTest, getSaStatsMapsCounters)
{
    createMacsecPort(m_port, SAI_MACSEC_DIRECTION_EGRESS);
    auto flow = createMacsecFlow(SAI_MACSEC_DIRECTION_EGRESS);
    auto sc = createMacsecSc(flow, SAI_MACSEC_DIRECTION_EGRESS);
    auto sa = createMacsecSa(sc, SAI_MACSEC_DIRECTION_EGRESS, 0);

    uint32_t saIndex = m_sw->m_vppMacsecSas[sa].sa_index;
    vpp_macsec_sa_stats_t st = {};

    st.out_pkts_encrypted = 7;
    st.in_pkts_ok = 9;
    st.current_xpn = 11;
    vppMock().macsecSaStats[saIndex] = st;

    sai_stat_id_t ids[] = {
        SAI_MACSEC_SA_STAT_OUT_PKTS_ENCRYPTED,
        SAI_MACSEC_SA_STAT_IN_PKTS_OK,
    };
    uint64_t counters[2] = {};

    ASSERT_EQ(SAI_STATUS_SUCCESS,
              m_sw->getStatsExt(SAI_OBJECT_TYPE_MACSEC_SA, sa, 2, ids,
                                SAI_STATS_MODE_READ, counters));
    EXPECT_EQ(7u, counters[0]);
    EXPECT_EQ(0u, counters[1]);
}

TEST_F(SwitchVppMACsecTest, removePortDeletesVppPort)
{
    auto macsecPort = createMacsecPort(m_port, SAI_MACSEC_DIRECTION_EGRESS);
    auto flow = createMacsecFlow(SAI_MACSEC_DIRECTION_EGRESS);

    createMacsecSc(flow, SAI_MACSEC_DIRECTION_EGRESS);

    ASSERT_EQ(SAI_STATUS_SUCCESS,
              m_sw->remove(SAI_OBJECT_TYPE_MACSEC_PORT,
                           sai_serialize_object_id(macsecPort)));

    ASSERT_GE(vppMock().macsecPortCalls.size(), 2u);
    EXPECT_FALSE(vppMock().macsecPortCalls.back().is_add);
    EXPECT_EQ(0u, m_sw->m_vppMacsecPorts.count(macsecPort));
}

TEST_F(SwitchVppMACsecTest, createInternalFailureRollsBackSc)
{
    auto macsecPort = createMacsecPort(m_port, SAI_MACSEC_DIRECTION_EGRESS);
    auto flow = createMacsecFlow(SAI_MACSEC_DIRECTION_EGRESS);
    auto oid = m_mgr->allocateNewObjectId(SAI_OBJECT_TYPE_MACSEC_SC, m_switchId);

    ASSERT_EQ(SAI_STATUS_SUCCESS,
              m_sw->create_internal(SAI_OBJECT_TYPE_MACSEC_SC,
                                    sai_serialize_object_id(oid),
                                    m_switchId, 0, nullptr));

    sai_attribute_t attrs[4] = {};

    attrs[0].id = SAI_MACSEC_SC_ATTR_MACSEC_DIRECTION;
    attrs[0].value.s32 = SAI_MACSEC_DIRECTION_EGRESS;
    attrs[1].id = SAI_MACSEC_SC_ATTR_FLOW_ID;
    attrs[1].value.oid = flow;
    attrs[2].id = SAI_MACSEC_SC_ATTR_MACSEC_SCI;
    attrs[2].value.u64 = kSci;
    attrs[3].id = SAI_MACSEC_SC_ATTR_MACSEC_CIPHER_SUITE;
    attrs[3].value.s32 = SAI_MACSEC_CIPHER_SUITE_GCM_AES_128;

    EXPECT_EQ(SAI_STATUS_ITEM_ALREADY_EXISTS,
              create(SAI_OBJECT_TYPE_MACSEC_SC, oid,
                     {attrs[0], attrs[1], attrs[2], attrs[3]}));
    EXPECT_EQ(0u, m_sw->m_vppMacsecScs.count(oid));
    EXPECT_FALSE(m_sw->m_vppMacsecPorts[macsecPort].vpp_programmed);

    bool sawScDel = false;
    bool sawPortDel = false;

    for (auto &c : vppMock().macsecScCalls)
    {
        if (!c.is_add)
        {
            sawScDel = true;
        }
    }

    for (auto &c : vppMock().macsecPortCalls)
    {
        if (!c.is_add)
        {
            sawPortDel = true;
        }
    }

    EXPECT_TRUE(sawScDel);
    EXPECT_TRUE(sawPortDel);
}

TEST_F(SwitchVppMACsecTest, scAddFailureRollsBackPort)
{
    auto macsecPort = createMacsecPort(m_port, SAI_MACSEC_DIRECTION_EGRESS);
    auto flow = createMacsecFlow(SAI_MACSEC_DIRECTION_EGRESS);
    auto oid = m_mgr->allocateNewObjectId(SAI_OBJECT_TYPE_MACSEC_SC, m_switchId);

    sai_attribute_t attrs[4] = {};

    attrs[0].id = SAI_MACSEC_SC_ATTR_MACSEC_DIRECTION;
    attrs[0].value.s32 = SAI_MACSEC_DIRECTION_EGRESS;
    attrs[1].id = SAI_MACSEC_SC_ATTR_FLOW_ID;
    attrs[1].value.oid = flow;
    attrs[2].id = SAI_MACSEC_SC_ATTR_MACSEC_SCI;
    attrs[2].value.u64 = kSci;
    attrs[3].id = SAI_MACSEC_SC_ATTR_MACSEC_CIPHER_SUITE;
    attrs[3].value.s32 = SAI_MACSEC_CIPHER_SUITE_GCM_AES_128;

    vppMock().macsecScResult = -1;

    EXPECT_EQ(SAI_STATUS_FAILURE,
              create(SAI_OBJECT_TYPE_MACSEC_SC, oid,
                     {attrs[0], attrs[1], attrs[2], attrs[3]}));
    EXPECT_EQ(0u, m_sw->m_vppMacsecScs.count(oid));
    EXPECT_FALSE(m_sw->m_vppMacsecPorts[macsecPort].vpp_programmed);

    bool sawPortAdd = false;
    bool sawPortDel = false;

    for (auto &c : vppMock().macsecPortCalls)
    {
        if (c.is_add)
        {
            sawPortAdd = true;
        }
        else
        {
            sawPortDel = true;
        }
    }

    EXPECT_TRUE(sawPortAdd);
    EXPECT_TRUE(sawPortDel);
}

TEST_F(SwitchVppMACsecTest, aclMacsecFlowSetIsBookkeepingOnly)
{
    createMacsecPort(m_port, SAI_MACSEC_DIRECTION_EGRESS);
    auto flow = createMacsecFlow(SAI_MACSEC_DIRECTION_EGRESS);
    auto sc = createMacsecSc(flow, SAI_MACSEC_DIRECTION_EGRESS);

    createMacsecSa(sc, SAI_MACSEC_DIRECTION_EGRESS, 0);

    auto table = m_mgr->allocateNewObjectId(SAI_OBJECT_TYPE_ACL_TABLE, m_switchId);
    auto entry = m_mgr->allocateNewObjectId(SAI_OBJECT_TYPE_ACL_ENTRY, m_switchId);

    sai_attribute_t tattr = {};

    tattr.id = SAI_ACL_TABLE_ATTR_ACL_STAGE;
    tattr.value.s32 = SAI_ACL_STAGE_EGRESS_MACSEC;

    ASSERT_EQ(SAI_STATUS_SUCCESS,
              m_sw->create_internal(SAI_OBJECT_TYPE_ACL_TABLE,
                                    sai_serialize_object_id(table),
                                    m_switchId, 1, &tattr));

    sai_attribute_t eattrs[2] = {};

    eattrs[0].id = SAI_ACL_ENTRY_ATTR_TABLE_ID;
    eattrs[0].value.oid = table;
    eattrs[1].id = SAI_ACL_ENTRY_ATTR_ACTION_MACSEC_FLOW;
    eattrs[1].value.aclaction.enable = false;
    eattrs[1].value.aclaction.parameter.oid = flow;

    ASSERT_EQ(SAI_STATUS_SUCCESS,
              m_sw->create_internal(SAI_OBJECT_TYPE_ACL_ENTRY,
                                    sai_serialize_object_id(entry),
                                    m_switchId, 2, eattrs));

    const auto portCalls = vppMock().macsecPortCalls.size();
    const auto saCalls = vppMock().macsecSaCalls.size();

    sai_attribute_t seta = {};

    seta.id = SAI_ACL_ENTRY_ATTR_ACTION_MACSEC_FLOW;
    seta.value.aclaction.enable = false;
    seta.value.aclaction.parameter.oid = flow;

    ASSERT_EQ(SAI_STATUS_SUCCESS,
              m_sw->set(SAI_OBJECT_TYPE_ACL_ENTRY, sai_serialize_object_id(entry), &seta));
    EXPECT_EQ(portCalls, vppMock().macsecPortCalls.size());
    EXPECT_EQ(saCalls, vppMock().macsecSaCalls.size());
}

TEST_F(SwitchVppMACsecTest, disableFlowDestroysRetiredEgressSa)
{
    createMacsecPort(m_port, SAI_MACSEC_DIRECTION_EGRESS);
    auto flow = createMacsecFlow(SAI_MACSEC_DIRECTION_EGRESS);
    auto sc = createMacsecSc(flow, SAI_MACSEC_DIRECTION_EGRESS);
    auto sa = createMacsecSa(sc, SAI_MACSEC_DIRECTION_EGRESS, 0);

    ASSERT_EQ(SAI_STATUS_SUCCESS,
              m_sw->remove(SAI_OBJECT_TYPE_MACSEC_SA, sai_serialize_object_id(sa)));
    EXPECT_EQ(1u, m_sw->m_vppMacsecRetiredEgressSas.size());

    size_t dels = 0;

    for (auto &c : vppMock().macsecSaCalls)
    {
        if (!c.is_add)
        {
            dels++;
        }
    }

    EXPECT_EQ(0u, dels);

    auto table = m_mgr->allocateNewObjectId(SAI_OBJECT_TYPE_ACL_TABLE, m_switchId);
    auto entry = m_mgr->allocateNewObjectId(SAI_OBJECT_TYPE_ACL_ENTRY, m_switchId);

    sai_attribute_t tattr = {};

    tattr.id = SAI_ACL_TABLE_ATTR_ACL_STAGE;
    tattr.value.s32 = SAI_ACL_STAGE_EGRESS_MACSEC;

    ASSERT_EQ(SAI_STATUS_SUCCESS,
              m_sw->create_internal(SAI_OBJECT_TYPE_ACL_TABLE,
                                    sai_serialize_object_id(table),
                                    m_switchId, 1, &tattr));

    sai_attribute_t eattrs[2] = {};

    eattrs[0].id = SAI_ACL_ENTRY_ATTR_TABLE_ID;
    eattrs[0].value.oid = table;
    eattrs[1].id = SAI_ACL_ENTRY_ATTR_ACTION_MACSEC_FLOW;
    eattrs[1].value.aclaction.enable = true;
    eattrs[1].value.aclaction.parameter.oid = flow;

    ASSERT_EQ(SAI_STATUS_SUCCESS,
              m_sw->create_internal(SAI_OBJECT_TYPE_ACL_ENTRY,
                                    sai_serialize_object_id(entry),
                                    m_switchId, 2, eattrs));

    sai_attribute_t seta = {};

    seta.id = SAI_ACL_ENTRY_ATTR_ACTION_MACSEC_FLOW;
    seta.value.aclaction.enable = false;
    seta.value.aclaction.parameter.oid = SAI_NULL_OBJECT_ID;

    ASSERT_EQ(SAI_STATUS_SUCCESS,
              m_sw->set(SAI_OBJECT_TYPE_ACL_ENTRY, sai_serialize_object_id(entry), &seta));

    dels = 0;

    for (auto &c : vppMock().macsecSaCalls)
    {
        if (!c.is_add)
        {
            dels++;
        }
    }

    EXPECT_EQ(1u, dels);
    EXPECT_TRUE(m_sw->m_vppMacsecRetiredEgressSas.empty());
}

TEST_F(SwitchVppMACsecTest, disableThenRemoveLastSaThenDisableDestroysRetiredSa)
{
    createMacsecPort(m_port, SAI_MACSEC_DIRECTION_EGRESS);
    auto flow = createMacsecFlow(SAI_MACSEC_DIRECTION_EGRESS);
    auto sc = createMacsecSc(flow, SAI_MACSEC_DIRECTION_EGRESS);
    auto sa = createMacsecSa(sc, SAI_MACSEC_DIRECTION_EGRESS, 0);

    auto table = m_mgr->allocateNewObjectId(SAI_OBJECT_TYPE_ACL_TABLE, m_switchId);
    auto entry = m_mgr->allocateNewObjectId(SAI_OBJECT_TYPE_ACL_ENTRY, m_switchId);

    sai_attribute_t tattr = {};

    tattr.id = SAI_ACL_TABLE_ATTR_ACL_STAGE;
    tattr.value.s32 = SAI_ACL_STAGE_EGRESS_MACSEC;

    ASSERT_EQ(SAI_STATUS_SUCCESS,
              m_sw->create_internal(SAI_OBJECT_TYPE_ACL_TABLE,
                                    sai_serialize_object_id(table),
                                    m_switchId, 1, &tattr));

    sai_attribute_t eattrs[2] = {};

    eattrs[0].id = SAI_ACL_ENTRY_ATTR_TABLE_ID;
    eattrs[0].value.oid = table;
    eattrs[1].id = SAI_ACL_ENTRY_ATTR_ACTION_MACSEC_FLOW;
    eattrs[1].value.aclaction.enable = true;
    eattrs[1].value.aclaction.parameter.oid = flow;

    ASSERT_EQ(SAI_STATUS_SUCCESS,
              m_sw->create_internal(SAI_OBJECT_TYPE_ACL_ENTRY,
                                    sai_serialize_object_id(entry),
                                    m_switchId, 2, eattrs));

    sai_attribute_t seta = {};

    seta.id = SAI_ACL_ENTRY_ATTR_ACTION_MACSEC_FLOW;
    seta.value.aclaction.enable = false;
    seta.value.aclaction.parameter.oid = SAI_NULL_OBJECT_ID;

    ASSERT_EQ(SAI_STATUS_SUCCESS,
              m_sw->set(SAI_OBJECT_TYPE_ACL_ENTRY, sai_serialize_object_id(entry), &seta));
    EXPECT_TRUE(m_sw->m_vppMacsecRetiredEgressSas.empty());

    size_t dels = 0;

    for (auto &c : vppMock().macsecSaCalls)
    {
        if (!c.is_add)
        {
            dels++;
        }
    }

    EXPECT_EQ(0u, dels);

    ASSERT_EQ(SAI_STATUS_SUCCESS,
              m_sw->remove(SAI_OBJECT_TYPE_MACSEC_SA, sai_serialize_object_id(sa)));
    EXPECT_EQ(1u, m_sw->m_vppMacsecRetiredEgressSas.size());

    dels = 0;

    for (auto &c : vppMock().macsecSaCalls)
    {
        if (!c.is_add)
        {
            dels++;
        }
    }

    EXPECT_EQ(0u, dels);

    ASSERT_EQ(SAI_STATUS_SUCCESS,
              m_sw->set(SAI_OBJECT_TYPE_ACL_ENTRY, sai_serialize_object_id(entry), &seta));

    dels = 0;

    for (auto &c : vppMock().macsecSaCalls)
    {
        if (!c.is_add)
        {
            dels++;
        }
    }

    EXPECT_EQ(1u, dels);
    EXPECT_TRUE(m_sw->m_vppMacsecRetiredEgressSas.empty());
}

TEST_F(SwitchVppMACsecTest, setScReplayUpdatesPort)
{
    createMacsecPort(m_port, SAI_MACSEC_DIRECTION_INGRESS);
    auto flow = createMacsecFlow(SAI_MACSEC_DIRECTION_INGRESS);
    auto sc = createMacsecSc(flow, SAI_MACSEC_DIRECTION_INGRESS);

    sai_attribute_t attr = {};

    attr.id = SAI_MACSEC_SC_ATTR_MACSEC_REPLAY_PROTECTION_WINDOW;
    attr.value.u32 = 64;

    ASSERT_EQ(SAI_STATUS_SUCCESS,
              m_sw->set(SAI_OBJECT_TYPE_MACSEC_SC, sai_serialize_object_id(sc), &attr));
    ASSERT_GE(vppMock().macsecPortCalls.size(), 2u);
    EXPECT_TRUE(vppMock().macsecPortCalls.back().is_add);
    EXPECT_EQ(64u, vppMock().macsecPortCalls.back().replay_window);
    EXPECT_EQ(64u, m_sw->m_vppMacsecScs[sc].replay_window);
}

TEST_F(SwitchVppMACsecTest, setScEncryptOffNotSupported)
{
    createMacsecPort(m_port, SAI_MACSEC_DIRECTION_EGRESS);
    auto flow = createMacsecFlow(SAI_MACSEC_DIRECTION_EGRESS);
    auto sc = createMacsecSc(flow, SAI_MACSEC_DIRECTION_EGRESS);

    const auto nPort = vppMock().macsecPortCalls.size();
    sai_attribute_t attr = {};

    attr.id = SAI_MACSEC_SC_ATTR_ENCRYPTION_ENABLE;
    attr.value.booldata = false;

    EXPECT_EQ(SAI_STATUS_NOT_SUPPORTED,
              m_sw->set(SAI_OBJECT_TYPE_MACSEC_SC, sai_serialize_object_id(sc), &attr));
    EXPECT_EQ(nPort, vppMock().macsecPortCalls.size());
    EXPECT_EQ(1, m_sw->m_vppMacsecScs[sc].encrypt);
}
