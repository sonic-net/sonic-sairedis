#include "SwitchVppTestHarness.h"

#include "meta/sai_serialize.h"

#include <arpa/inet.h>
#include <netinet/in.h>

#include <cstring>
#include <string>
#include <vector>

using namespace saivs;
using namespace saivs_test;

namespace
{
    const sai_mac_t DST_MAC = { 0x00, 0x11, 0x22, 0x33, 0x44, 0x55 };
    const sai_mac_t OTHER_MAC = { 0x00, 0xaa, 0xbb, 0xcc, 0xdd, 0xee };

    const char SRC_IP[] = "10.0.0.1";
    const char DST_IP[] = "10.0.0.50";
    const char NH_IP[] = "192.168.1.10";
    const char OTHER_NH_IP[] = "192.168.2.10";
    const char SRC_IP6[] = "2001:db8::1";
    const char DST_IP6[] = "2001:db8::50";

    constexpr uint32_t MONITOR_IDX = 5;
    constexpr uint32_t SOURCE_IDX = 6;
    constexpr uint32_t OUTER_FIB_BASE = 0x7f000000;
    constexpr uint16_t DEFAULT_GRE = 0x88BE;
    constexpr uint8_t DEFAULT_TTL = 255;
    constexpr uint32_t SPAN_DISABLE_TO = ~0u;

    class SwitchVppMirrorTest : public SwitchVppTest
    {
        protected:

            void SetUp() override
            {
                SWSS_LOG_ENTER();

                SwitchVppTest::SetUp();

                m_sw->nbr_env_read = true;
                m_sw->nbr_active = true;

                m_monitor = addPort("bobm0", MONITOR_IDX);
                m_source = addPort("bobm1", SOURCE_IDX);

                vppMock().calls.clear();
            }

            sai_object_id_t addPort(
                    const char *hwif,
                    uint32_t swIfIndex)
            {
                SWSS_LOG_ENTER();

                auto port = m_mgr->allocateNewObjectId(SAI_OBJECT_TYPE_PORT, m_switchId);

                EXPECT_EQ(SAI_STATUS_SUCCESS, m_sw->create_internal(
                            SAI_OBJECT_TYPE_PORT, sai_serialize_object_id(port),
                            m_switchId, 0, nullptr));
                EXPECT_NE(nullptr, m_sw->m_ifaceRegistry.addPhysicalPort(
                            hwif, std::string("os_") + hwif, port));

                vppMock().swIfIndexByName[hwif] = swIfIndex;

                return port;
            }

            sai_object_id_t addPortRif(
                    sai_object_id_t port)
            {
                SWSS_LOG_ENTER();

                auto rif = m_mgr->allocateNewObjectId(SAI_OBJECT_TYPE_ROUTER_INTERFACE, m_switchId);

                sai_attribute_t attrs[3] {};

                attrs[0].id = SAI_ROUTER_INTERFACE_ATTR_TYPE;
                attrs[0].value.s32 = SAI_ROUTER_INTERFACE_TYPE_PORT;
                attrs[1].id = SAI_ROUTER_INTERFACE_ATTR_PORT_ID;
                attrs[1].value.oid = port;
                attrs[2].id = SAI_ROUTER_INTERFACE_ATTR_VIRTUAL_ROUTER_ID;
                attrs[2].value.oid = m_defaultVr;

                EXPECT_EQ(SAI_STATUS_SUCCESS, m_sw->create_internal(
                            SAI_OBJECT_TYPE_ROUTER_INTERFACE, sai_serialize_object_id(rif),
                            m_switchId, 3, attrs));

                return rif;
            }

            sai_status_t addNeighbor(
                    sai_object_id_t rif,
                    const char *ip,
                    const sai_mac_t mac)
            {
                SWSS_LOG_ENTER();

                sai_neighbor_entry_t entry {};

                entry.switch_id = m_switchId;
                entry.rif_id = rif;
                sai_deserialize_ip_address(ip, entry.ip_address);

                sai_attribute_t attr {};

                attr.id = SAI_NEIGHBOR_ENTRY_ATTR_DST_MAC_ADDRESS;
                memcpy(attr.value.mac, mac, sizeof(sai_mac_t));

                return m_sw->addIpNbr(sai_serialize_neighbor_entry(entry), m_switchId, 1, &attr);
            }

            sai_status_t createSpan(
                    sai_object_id_t& oid,
                    sai_object_id_t monitor)
            {
                SWSS_LOG_ENTER();

                oid = m_mgr->allocateNewObjectId(SAI_OBJECT_TYPE_MIRROR_SESSION, m_switchId);

                sai_attribute_t attrs[2] {};

                attrs[0].id = SAI_MIRROR_SESSION_ATTR_TYPE;
                attrs[0].value.s32 = SAI_MIRROR_SESSION_TYPE_LOCAL;
                attrs[1].id = SAI_MIRROR_SESSION_ATTR_MONITOR_PORT;
                attrs[1].value.oid = monitor;

                return m_sw->create(SAI_OBJECT_TYPE_MIRROR_SESSION,
                        sai_serialize_object_id(oid), m_switchId, 2, attrs);
            }

            sai_status_t createErspan(
                    sai_object_id_t& oid,
                    const char *srcIp = SRC_IP,
                    const char *dstIp = DST_IP,
                    sai_object_id_t monitor = SAI_NULL_OBJECT_ID,
                    const sai_mac_t *mac = nullptr,
                    const uint8_t *ttl = nullptr,
                    const uint16_t *gre = nullptr)
            {
                SWSS_LOG_ENTER();

                oid = m_mgr->allocateNewObjectId(SAI_OBJECT_TYPE_MIRROR_SESSION, m_switchId);

                std::vector<sai_attribute_t> attrs;
                sai_attribute_t attr {};

                attr.id = SAI_MIRROR_SESSION_ATTR_TYPE;
                attr.value.s32 = SAI_MIRROR_SESSION_TYPE_ENHANCED_REMOTE;
                attrs.push_back(attr);

                attr = {};
                attr.id = SAI_MIRROR_SESSION_ATTR_SRC_IP_ADDRESS;
                sai_deserialize_ip_address(srcIp, attr.value.ipaddr);
                attrs.push_back(attr);

                attr = {};
                attr.id = SAI_MIRROR_SESSION_ATTR_DST_IP_ADDRESS;
                sai_deserialize_ip_address(dstIp, attr.value.ipaddr);
                attrs.push_back(attr);

                if (monitor != SAI_NULL_OBJECT_ID)
                {
                    attr = {};
                    attr.id = SAI_MIRROR_SESSION_ATTR_MONITOR_PORT;
                    attr.value.oid = monitor;
                    attrs.push_back(attr);
                }

                if (mac)
                {
                    attr = {};
                    attr.id = SAI_MIRROR_SESSION_ATTR_DST_MAC_ADDRESS;
                    memcpy(attr.value.mac, mac, sizeof(sai_mac_t));
                    attrs.push_back(attr);
                }

                if (ttl)
                {
                    attr = {};
                    attr.id = SAI_MIRROR_SESSION_ATTR_TTL;
                    attr.value.u8 = *ttl;
                    attrs.push_back(attr);
                }

                if (gre)
                {
                    attr = {};
                    attr.id = SAI_MIRROR_SESSION_ATTR_GRE_PROTOCOL_TYPE;
                    attr.value.u16 = *gre;
                    attrs.push_back(attr);
                }

                return m_sw->create(SAI_OBJECT_TYPE_MIRROR_SESSION,
                        sai_serialize_object_id(oid), m_switchId,
                        static_cast<uint32_t>(attrs.size()), attrs.data());
            }

            sai_status_t bindPort(
                    sai_object_id_t port,
                    sai_attr_id_t attrId,
                    sai_object_id_t session)
            {
                SWSS_LOG_ENTER();

                sai_object_id_t list = session;
                sai_attribute_t attr {};

                attr.id = attrId;

                if (session == SAI_NULL_OBJECT_ID)
                {
                    attr.value.objlist.count = 0;
                    attr.value.objlist.list = nullptr;
                }
                else
                {
                    attr.value.objlist.count = 1;
                    attr.value.objlist.list = &list;
                }

                return m_sw->set(SAI_OBJECT_TYPE_PORT, sai_serialize_object_id(port), &attr);
            }

            sai_status_t removeSession(
                    sai_object_id_t oid)
            {
                SWSS_LOG_ENTER();

                return m_sw->remove(SAI_OBJECT_TYPE_MIRROR_SESSION, sai_serialize_object_id(oid));
            }

            bool sessionInStore(
                    sai_object_id_t oid) const
            {
                SWSS_LOG_ENTER();

                auto it = m_sw->m_objectHash.find(SAI_OBJECT_TYPE_MIRROR_SESSION);

                return it != m_sw->m_objectHash.end() &&
                    it->second.count(sai_serialize_object_id(oid)) != 0;
            }

            uint64_t availableSessions() const
            {
                SWSS_LOG_ENTER();

                return m_sw->getObjectTypeAvailability(SAI_OBJECT_TYPE_MIRROR_SESSION);
            }

            void clearVppLogs()
            {
                SWSS_LOG_ENTER();

                vppMock().calls.clear();
                vppMock().spanCalls.clear();
                vppMock().greTunnelCalls.clear();
                vppMock().fixupCalls.clear();
            }

            sai_object_id_t m_monitor = SAI_NULL_OBJECT_ID;
            sai_object_id_t m_source = SAI_NULL_OBJECT_ID;
    };
}

/*
 * SPAN create only records the monitor ifindex. VPP SPAN is programmed later,
 * when a source port is bound.
 */
TEST_F(SwitchVppMirrorTest, spanCreateStoresMonitorIfindexAndDoesNotProgramVpp)
{
    sai_object_id_t session = SAI_NULL_OBJECT_ID;

    ASSERT_EQ(SAI_STATUS_SUCCESS, createSpan(session, m_monitor));

    ASSERT_EQ(1u, m_sw->m_mirror_sessions.size());
    EXPECT_FALSE(m_sw->m_mirror_sessions[session].is_erspan);
    EXPECT_EQ(MONITOR_IDX, m_sw->m_mirror_sessions[session].sw_if_index);
    EXPECT_EQ(1u, m_sw->m_mirror_session_count);
    EXPECT_EQ(9u, availableSessions());
    EXPECT_TRUE(sessionInStore(session));

    EXPECT_TRUE(vppMock().spanCalls.empty());
    EXPECT_TRUE(vppMock().greTunnelCalls.empty());
    EXPECT_TRUE(vppCallsTo("ip_vrf_add").empty());

    sai_attribute_t attr {};

    attr.id = SAI_MIRROR_SESSION_ATTR_TYPE;
    ASSERT_EQ(SAI_STATUS_SUCCESS, m_sw->get(SAI_OBJECT_TYPE_MIRROR_SESSION, session, 1, &attr));
    EXPECT_EQ(SAI_MIRROR_SESSION_TYPE_LOCAL, attr.value.s32);

    attr.id = SAI_MIRROR_SESSION_ATTR_MONITOR_PORT;
    ASSERT_EQ(SAI_STATUS_SUCCESS, m_sw->get(SAI_OBJECT_TYPE_MIRROR_SESSION, session, 1, &attr));
    EXPECT_EQ(m_monitor, attr.value.oid);
}

TEST_F(SwitchVppMirrorTest, spanCreateRequiresMonitorPort)
{
    sai_object_id_t oid = m_mgr->allocateNewObjectId(SAI_OBJECT_TYPE_MIRROR_SESSION, m_switchId);

    sai_attribute_t attr {};

    attr.id = SAI_MIRROR_SESSION_ATTR_TYPE;
    attr.value.s32 = SAI_MIRROR_SESSION_TYPE_LOCAL;

    EXPECT_EQ(SAI_STATUS_ITEM_NOT_FOUND, m_sw->create(
                SAI_OBJECT_TYPE_MIRROR_SESSION, sai_serialize_object_id(oid),
                m_switchId, 1, &attr));
    EXPECT_FALSE(sessionInStore(oid));
    EXPECT_EQ(0u, m_sw->m_mirror_session_count);
}

TEST_F(SwitchVppMirrorTest, spanCreateFailsWhenMonitorHwifUnknown)
{
    auto unknown = m_mgr->allocateNewObjectId(SAI_OBJECT_TYPE_PORT, m_switchId);
    sai_object_id_t session = SAI_NULL_OBJECT_ID;

    EXPECT_EQ(SAI_STATUS_FAILURE, createSpan(session, unknown));
    EXPECT_FALSE(sessionInStore(session));
    EXPECT_TRUE(m_sw->m_mirror_sessions.empty());
}

TEST_F(SwitchVppMirrorTest, spanCreateFailsWhenMonitorIfindexMissing)
{
    vppMock().missingInterfaces.insert("bobm0");

    sai_object_id_t session = SAI_NULL_OBJECT_ID;

    EXPECT_EQ(SAI_STATUS_FAILURE, createSpan(session, m_monitor));
    EXPECT_FALSE(sessionInStore(session));
    EXPECT_EQ(0u, m_sw->m_mirror_session_count);
}

TEST_F(SwitchVppMirrorTest, spanRemoveTearsDownSession)
{
    sai_object_id_t session = SAI_NULL_OBJECT_ID;

    ASSERT_EQ(SAI_STATUS_SUCCESS, createSpan(session, m_monitor));
    ASSERT_EQ(SAI_STATUS_SUCCESS, removeSession(session));

    EXPECT_TRUE(m_sw->m_mirror_sessions.empty());
    EXPECT_EQ(0u, m_sw->m_mirror_session_count);
    EXPECT_FALSE(sessionInStore(session));
    EXPECT_EQ(10u, availableSessions());
}

TEST_F(SwitchVppMirrorTest, spanRemoveUnknownOidReturnsNotFound)
{
    sai_object_id_t session = SAI_NULL_OBJECT_ID;

    ASSERT_EQ(SAI_STATUS_SUCCESS, createSpan(session, m_monitor));

    auto unknown = m_mgr->allocateNewObjectId(SAI_OBJECT_TYPE_MIRROR_SESSION, m_switchId);

    EXPECT_EQ(SAI_STATUS_ITEM_NOT_FOUND, removeSession(unknown));
    EXPECT_EQ(1u, m_sw->m_mirror_session_count);
}

TEST_F(SwitchVppMirrorTest, spanRemoveWithCountZeroReturnsFailure)
{
    auto oid = m_mgr->allocateNewObjectId(SAI_OBJECT_TYPE_MIRROR_SESSION, m_switchId);

    EXPECT_EQ(SAI_STATUS_FAILURE, removeSession(oid));
}

TEST_F(SwitchVppMirrorTest, unsupportedRemoteAndSflowTypesFail)
{
    const int32_t unsupportedTypes[] = {
        SAI_MIRROR_SESSION_TYPE_REMOTE,
        SAI_MIRROR_SESSION_TYPE_SFLOW,
        99
    };

    for (int32_t type : unsupportedTypes)
    {
        auto oid = m_mgr->allocateNewObjectId(SAI_OBJECT_TYPE_MIRROR_SESSION, m_switchId);

        sai_attribute_t attr {};

        attr.id = SAI_MIRROR_SESSION_ATTR_TYPE;
        attr.value.s32 = type;

        EXPECT_EQ(SAI_STATUS_FAILURE, m_sw->create(
                    SAI_OBJECT_TYPE_MIRROR_SESSION, sai_serialize_object_id(oid),
                    m_switchId, 1, &attr));
        EXPECT_FALSE(sessionInStore(oid));
    }

    EXPECT_EQ(0u, m_sw->m_mirror_session_count);
}

TEST_F(SwitchVppMirrorTest, eleventhSessionReturnsInsufficientResources)
{
    std::vector<sai_object_id_t> sessions;

    for (int i = 0; i < 10; i++)
    {
        sai_object_id_t session = SAI_NULL_OBJECT_ID;

        ASSERT_EQ(SAI_STATUS_SUCCESS, createSpan(session, m_monitor));
        sessions.push_back(session);
    }

    EXPECT_EQ(0u, availableSessions());

    sai_object_id_t extra = SAI_NULL_OBJECT_ID;

    EXPECT_EQ(SAI_STATUS_INSUFFICIENT_RESOURCES, createSpan(extra, m_monitor));
    EXPECT_FALSE(sessionInStore(extra));
    EXPECT_EQ(10u, m_sw->m_mirror_session_count);
}

TEST_F(SwitchVppMirrorTest, bindIngressSpanEnablesRxToMonitorIfindex)
{
    sai_object_id_t session = SAI_NULL_OBJECT_ID;

    ASSERT_EQ(SAI_STATUS_SUCCESS, createSpan(session, m_monitor));
    clearVppLogs();

    ASSERT_EQ(SAI_STATUS_SUCCESS, bindPort(m_source, SAI_PORT_ATTR_INGRESS_MIRROR_SESSION, session));

    ASSERT_EQ(1u, vppMock().spanCalls.size());
    EXPECT_EQ(SOURCE_IDX, vppMock().spanCalls[0].from);
    EXPECT_EQ(MONITOR_IDX, vppMock().spanCalls[0].to);
    EXPECT_EQ(1u, vppMock().spanCalls[0].state);
    EXPECT_FALSE(vppMock().spanCalls[0].is_l2);

    ASSERT_EQ(1u, m_sw->m_port_mirror_bindings.count(m_source));
    EXPECT_TRUE(m_sw->m_port_mirror_bindings[m_source].rx);
    EXPECT_FALSE(m_sw->m_port_mirror_bindings[m_source].tx);
}

TEST_F(SwitchVppMirrorTest, bindEgressThenIngressSameSessionSetsStateBoth)
{
    sai_object_id_t session = SAI_NULL_OBJECT_ID;

    ASSERT_EQ(SAI_STATUS_SUCCESS, createSpan(session, m_monitor));
    ASSERT_EQ(SAI_STATUS_SUCCESS, bindPort(m_source, SAI_PORT_ATTR_EGRESS_MIRROR_SESSION, session));
    ASSERT_EQ(SAI_STATUS_SUCCESS, bindPort(m_source, SAI_PORT_ATTR_INGRESS_MIRROR_SESSION, session));

    ASSERT_EQ(2u, vppMock().spanCalls.size());
    EXPECT_EQ(2u, vppMock().spanCalls[0].state);
    EXPECT_EQ(3u, vppMock().spanCalls[1].state);
    EXPECT_TRUE(m_sw->m_port_mirror_bindings[m_source].rx);
    EXPECT_TRUE(m_sw->m_port_mirror_bindings[m_source].tx);
}

TEST_F(SwitchVppMirrorTest, unbindOneDirectionReprogramsRemainingState)
{
    sai_object_id_t session = SAI_NULL_OBJECT_ID;

    ASSERT_EQ(SAI_STATUS_SUCCESS, createSpan(session, m_monitor));
    ASSERT_EQ(SAI_STATUS_SUCCESS, bindPort(m_source, SAI_PORT_ATTR_INGRESS_MIRROR_SESSION, session));
    ASSERT_EQ(SAI_STATUS_SUCCESS, bindPort(m_source, SAI_PORT_ATTR_EGRESS_MIRROR_SESSION, session));
    clearVppLogs();

    ASSERT_EQ(SAI_STATUS_SUCCESS, bindPort(m_source, SAI_PORT_ATTR_INGRESS_MIRROR_SESSION, SAI_NULL_OBJECT_ID));

    ASSERT_EQ(1u, vppMock().spanCalls.size());
    EXPECT_EQ(SOURCE_IDX, vppMock().spanCalls[0].from);
    EXPECT_EQ(MONITOR_IDX, vppMock().spanCalls[0].to);
    EXPECT_EQ(2u, vppMock().spanCalls[0].state);
    EXPECT_FALSE(m_sw->m_port_mirror_bindings[m_source].rx);
    EXPECT_TRUE(m_sw->m_port_mirror_bindings[m_source].tx);
}

TEST_F(SwitchVppMirrorTest, unbindBothDirectionsDisablesSpanAndErasesBinding)
{
    sai_object_id_t session = SAI_NULL_OBJECT_ID;

    ASSERT_EQ(SAI_STATUS_SUCCESS, createSpan(session, m_monitor));
    ASSERT_EQ(SAI_STATUS_SUCCESS, bindPort(m_source, SAI_PORT_ATTR_INGRESS_MIRROR_SESSION, session));
    ASSERT_EQ(SAI_STATUS_SUCCESS, bindPort(m_source, SAI_PORT_ATTR_EGRESS_MIRROR_SESSION, session));
    ASSERT_EQ(SAI_STATUS_SUCCESS, bindPort(m_source, SAI_PORT_ATTR_INGRESS_MIRROR_SESSION, SAI_NULL_OBJECT_ID));
    clearVppLogs();

    ASSERT_EQ(SAI_STATUS_SUCCESS, bindPort(m_source, SAI_PORT_ATTR_EGRESS_MIRROR_SESSION, SAI_NULL_OBJECT_ID));

    ASSERT_EQ(1u, vppMock().spanCalls.size());
    EXPECT_EQ(SOURCE_IDX, vppMock().spanCalls[0].from);
    EXPECT_EQ(SPAN_DISABLE_TO, vppMock().spanCalls[0].to);
    EXPECT_EQ(0u, vppMock().spanCalls[0].state);
    EXPECT_TRUE(m_sw->m_port_mirror_bindings.empty());
}

TEST_F(SwitchVppMirrorTest, unbindWithNoBindingIsIdempotentSuccess)
{
    EXPECT_EQ(SAI_STATUS_SUCCESS, bindPort(m_source, SAI_PORT_ATTR_INGRESS_MIRROR_SESSION, SAI_NULL_OBJECT_ID));
    EXPECT_TRUE(vppMock().spanCalls.empty());
}

TEST_F(SwitchVppMirrorTest, bindUnknownSessionFails)
{
    auto unknown = m_mgr->allocateNewObjectId(SAI_OBJECT_TYPE_MIRROR_SESSION, m_switchId);

    EXPECT_EQ(SAI_STATUS_FAILURE, bindPort(m_source, SAI_PORT_ATTR_INGRESS_MIRROR_SESSION, unknown));
    EXPECT_TRUE(vppMock().spanCalls.empty());
    EXPECT_TRUE(m_sw->m_port_mirror_bindings.empty());
}

TEST_F(SwitchVppMirrorTest, bindSecondSessionWithoutUnbindFailsOnDstMismatch)
{
    auto otherMonitor = addPort("bobm2", 7);
    sai_object_id_t sessionA = SAI_NULL_OBJECT_ID;
    sai_object_id_t sessionB = SAI_NULL_OBJECT_ID;

    ASSERT_EQ(SAI_STATUS_SUCCESS, createSpan(sessionA, m_monitor));
    ASSERT_EQ(SAI_STATUS_SUCCESS, createSpan(sessionB, otherMonitor));
    ASSERT_EQ(SAI_STATUS_SUCCESS, bindPort(m_source, SAI_PORT_ATTR_INGRESS_MIRROR_SESSION, sessionA));
    clearVppLogs();

    EXPECT_EQ(SAI_STATUS_FAILURE, bindPort(m_source, SAI_PORT_ATTR_EGRESS_MIRROR_SESSION, sessionB));
    EXPECT_TRUE(vppMock().spanCalls.empty());
    EXPECT_EQ(sessionA, m_sw->m_port_mirror_bindings[m_source].session_oid);
}

TEST_F(SwitchVppMirrorTest, bindUsesOnlyFirstSessionWhenObjlistHasTwo)
{
    sai_object_id_t sessionA = SAI_NULL_OBJECT_ID;
    sai_object_id_t sessionB = SAI_NULL_OBJECT_ID;

    ASSERT_EQ(SAI_STATUS_SUCCESS, createSpan(sessionA, m_monitor));
    ASSERT_EQ(SAI_STATUS_SUCCESS, createSpan(sessionB, m_monitor));

    sai_object_id_t list[2] = { sessionA, sessionB };
    sai_attribute_t attr {};

    attr.id = SAI_PORT_ATTR_INGRESS_MIRROR_SESSION;
    attr.value.objlist.count = 2;
    attr.value.objlist.list = list;

    ASSERT_EQ(SAI_STATUS_SUCCESS, m_sw->set(
                SAI_OBJECT_TYPE_PORT, sai_serialize_object_id(m_source), &attr));

    ASSERT_EQ(1u, vppMock().spanCalls.size());
    EXPECT_EQ(MONITOR_IDX, vppMock().spanCalls[0].to);
    EXPECT_EQ(sessionA, m_sw->m_port_mirror_bindings[m_source].session_oid);
}

TEST_F(SwitchVppMirrorTest, bindErspanUsesGreSwIfIndexAsSpanDest)
{
    sai_object_id_t session = SAI_NULL_OBJECT_ID;

    ASSERT_EQ(SAI_STATUS_SUCCESS, createErspan(session));

    const uint32_t greIf = m_sw->m_mirror_sessions[session].sw_if_index;

    clearVppLogs();

    ASSERT_EQ(SAI_STATUS_SUCCESS, bindPort(m_source, SAI_PORT_ATTR_INGRESS_MIRROR_SESSION, session));

    ASSERT_EQ(1u, vppMock().spanCalls.size());
    EXPECT_EQ(SOURCE_IDX, vppMock().spanCalls[0].from);
    EXPECT_EQ(greIf, vppMock().spanCalls[0].to);
    EXPECT_NE(MONITOR_IDX, greIf);
}

TEST_F(SwitchVppMirrorTest, removeSessionUnbindsStillAttachedPorts)
{
    sai_object_id_t session = SAI_NULL_OBJECT_ID;

    ASSERT_EQ(SAI_STATUS_SUCCESS, createSpan(session, m_monitor));
    ASSERT_EQ(SAI_STATUS_SUCCESS, bindPort(m_source, SAI_PORT_ATTR_INGRESS_MIRROR_SESSION, session));
    clearVppLogs();

    ASSERT_EQ(SAI_STATUS_SUCCESS, removeSession(session));

    ASSERT_EQ(1u, vppMock().spanCalls.size());
    EXPECT_EQ(SOURCE_IDX, vppMock().spanCalls[0].from);
    EXPECT_EQ(SPAN_DISABLE_TO, vppMock().spanCalls[0].to);
    EXPECT_EQ(0u, vppMock().spanCalls[0].state);
    EXPECT_TRUE(m_sw->m_port_mirror_bindings.empty());
}

TEST_F(SwitchVppMirrorTest, spanEnableFailureReturnsFailure)
{
    sai_object_id_t session = SAI_NULL_OBJECT_ID;

    ASSERT_EQ(SAI_STATUS_SUCCESS, createSpan(session, m_monitor));

    vppMock().spanResults = { -1 };

    EXPECT_EQ(SAI_STATUS_FAILURE, bindPort(m_source, SAI_PORT_ATTR_INGRESS_MIRROR_SESSION, session));

    sai_object_id_t buf = SAI_NULL_OBJECT_ID;
    sai_attribute_t attr {};

    attr.id = SAI_PORT_ATTR_INGRESS_MIRROR_SESSION;
    attr.value.objlist.count = 1;
    attr.value.objlist.list = &buf;

    EXPECT_EQ(SAI_STATUS_ITEM_NOT_FOUND, m_sw->get(SAI_OBJECT_TYPE_PORT, m_source, 1, &attr));
}

TEST_F(SwitchVppMirrorTest, spanEnableFailureLeavesRetryablePortSet)
{
    sai_object_id_t session = SAI_NULL_OBJECT_ID;

    ASSERT_EQ(SAI_STATUS_SUCCESS, createSpan(session, m_monitor));

    vppMock().spanResults = { -1 };

    EXPECT_EQ(SAI_STATUS_FAILURE, bindPort(m_source, SAI_PORT_ATTR_INGRESS_MIRROR_SESSION, session));

    vppMock().spanResults.clear();

    EXPECT_EQ(SAI_STATUS_SUCCESS, bindPort(m_source, SAI_PORT_ATTR_INGRESS_MIRROR_SESSION, session));
    ASSERT_FALSE(vppMock().spanCalls.empty());
    EXPECT_EQ(1u, vppMock().spanCalls.back().state);
}

TEST_F(SwitchVppMirrorTest, bindFailsWhenSourceHwifUnknown)
{
    sai_object_id_t session = SAI_NULL_OBJECT_ID;

    ASSERT_EQ(SAI_STATUS_SUCCESS, createSpan(session, m_monitor));

    auto unknown = m_mgr->allocateNewObjectId(SAI_OBJECT_TYPE_PORT, m_switchId);

    ASSERT_EQ(SAI_STATUS_SUCCESS, m_sw->create_internal(
                SAI_OBJECT_TYPE_PORT, sai_serialize_object_id(unknown), m_switchId, 0, nullptr));

    EXPECT_EQ(SAI_STATUS_FAILURE, bindPort(unknown, SAI_PORT_ATTR_INGRESS_MIRROR_SESSION, session));
}

TEST_F(SwitchVppMirrorTest, bindFailsWhenSourceIfindexMissing)
{
    sai_object_id_t session = SAI_NULL_OBJECT_ID;

    ASSERT_EQ(SAI_STATUS_SUCCESS, createSpan(session, m_monitor));

    vppMock().missingInterfaces.insert("bobm1");

    EXPECT_EQ(SAI_STATUS_FAILURE, bindPort(m_source, SAI_PORT_ATTR_INGRESS_MIRROR_SESSION, session));
}

TEST_F(SwitchVppMirrorTest, erspanCreateProgramsFibGreAdminUpAndFixupInOrder)
{
    sai_object_id_t session = SAI_NULL_OBJECT_ID;

    ASSERT_EQ(SAI_STATUS_SUCCESS, createErspan(session));

    ASSERT_EQ(1u, m_sw->m_mirror_sessions.count(session));

    const auto& info = m_sw->m_mirror_sessions[session];

    EXPECT_TRUE(info.is_erspan);
    EXPECT_EQ(0u, info.gre_instance);
    EXPECT_EQ(OUTER_FIB_BASE, info.outer_fib_id);
    EXPECT_EQ(DEFAULT_GRE, info.gre_protocol);
    EXPECT_EQ(DEFAULT_TTL, info.ttl);
    EXPECT_FALSE(info.monitor_pinned);

    auto vrfs = vppCallsTo("ip_vrf_add");
    auto routes = vppCallsTo("ip_route_add_del");

    ASSERT_EQ(1u, vrfs.size());
    EXPECT_EQ(OUTER_FIB_BASE, vrfs[0].id);
    EXPECT_FALSE(vrfs[0].flag);

    ASSERT_FALSE(routes.empty());
    EXPECT_EQ("10.0.0.50/32", routes[0].name);
    EXPECT_EQ(OUTER_FIB_BASE, routes[0].id);
    EXPECT_TRUE(routes[0].flag);

    ASSERT_EQ(1u, vppMock().greTunnelCalls.size());
    EXPECT_TRUE(vppMock().greTunnelCalls[0].is_add);
    EXPECT_EQ(1u, vppMock().greTunnelCalls[0].type);
    EXPECT_EQ(0u, vppMock().greTunnelCalls[0].instance);
    EXPECT_EQ(OUTER_FIB_BASE, vppMock().greTunnelCalls[0].outer_table_id);
    EXPECT_EQ(SRC_IP, vppMock().greTunnelCalls[0].src);
    EXPECT_EQ(DST_IP, vppMock().greTunnelCalls[0].dst);
    EXPECT_EQ(info.sw_if_index, vppMock().greTunnelCalls[0].sw_if_index);

    auto ups = vppCallsTo("interface_set_state_by_index");

    ASSERT_EQ(1u, ups.size());
    EXPECT_TRUE(ups[0].flag);
    EXPECT_EQ(info.sw_if_index, ups[0].id);

    ASSERT_EQ(1u, vppMock().fixupCalls.size());
    EXPECT_TRUE(vppMock().fixupCalls[0].enable);
    EXPECT_EQ(DEFAULT_GRE, vppMock().fixupCalls[0].gre_protocol);
    EXPECT_EQ(DEFAULT_TTL, vppMock().fixupCalls[0].ttl);
    EXPECT_EQ(info.sw_if_index, vppMock().fixupCalls[0].sw_if_index);

    EXPECT_LT(vppCallIndex("ip_vrf_add", ""), vppCallIndex("ip_route_add_del", "10.0.0.50/32"));
    EXPECT_LT(vppCallIndex("ip_route_add_del", "10.0.0.50/32"), vppCallIndex("vpp_gre_tunnel_add_del", "gre0"));
    EXPECT_LT(vppCallIndex("vpp_gre_tunnel_add_del", "gre0"), vppCallIndex("interface_set_state_by_index", "gre0"));
    EXPECT_LT(vppCallIndex("interface_set_state_by_index", "gre0"),
            vppCallIndex("vpp_sonic_ext_mirror_encap_fixup_enable_disable", "gre0"));

    sai_attribute_t attr {};

    attr.id = SAI_MIRROR_SESSION_ATTR_TYPE;
    ASSERT_EQ(SAI_STATUS_SUCCESS, m_sw->get(SAI_OBJECT_TYPE_MIRROR_SESSION, session, 1, &attr));
    EXPECT_EQ(SAI_MIRROR_SESSION_TYPE_ENHANCED_REMOTE, attr.value.s32);

    attr.id = SAI_MIRROR_SESSION_ATTR_SRC_IP_ADDRESS;
    ASSERT_EQ(SAI_STATUS_SUCCESS, m_sw->get(SAI_OBJECT_TYPE_MIRROR_SESSION, session, 1, &attr));
    EXPECT_EQ(SRC_IP, sai_serialize_ip_address(attr.value.ipaddr));

    attr.id = SAI_MIRROR_SESSION_ATTR_DST_IP_ADDRESS;
    ASSERT_EQ(SAI_STATUS_SUCCESS, m_sw->get(SAI_OBJECT_TYPE_MIRROR_SESSION, session, 1, &attr));
    EXPECT_EQ(DST_IP, sai_serialize_ip_address(attr.value.ipaddr));
}

TEST_F(SwitchVppMirrorTest, erspanCreateDefaultsGreProtocolAndTtlWhenOmitted)
{
    sai_object_id_t session = SAI_NULL_OBJECT_ID;

    ASSERT_EQ(SAI_STATUS_SUCCESS, createErspan(session));

    EXPECT_EQ(DEFAULT_GRE, m_sw->m_mirror_sessions[session].gre_protocol);
    EXPECT_EQ(DEFAULT_TTL, m_sw->m_mirror_sessions[session].ttl);
    ASSERT_EQ(1u, vppMock().fixupCalls.size());
    EXPECT_EQ(DEFAULT_GRE, vppMock().fixupCalls[0].gre_protocol);
    EXPECT_EQ(DEFAULT_TTL, vppMock().fixupCalls[0].ttl);
}

TEST_F(SwitchVppMirrorTest, erspanCreateRejectsTtlZero)
{
    auto oid = m_mgr->allocateNewObjectId(SAI_OBJECT_TYPE_MIRROR_SESSION, m_switchId);

    sai_attribute_t attrs[4] {};

    attrs[0].id = SAI_MIRROR_SESSION_ATTR_TYPE;
    attrs[0].value.s32 = SAI_MIRROR_SESSION_TYPE_ENHANCED_REMOTE;
    attrs[1].id = SAI_MIRROR_SESSION_ATTR_SRC_IP_ADDRESS;
    sai_deserialize_ip_address(SRC_IP, attrs[1].value.ipaddr);
    attrs[2].id = SAI_MIRROR_SESSION_ATTR_DST_IP_ADDRESS;
    sai_deserialize_ip_address(DST_IP, attrs[2].value.ipaddr);
    attrs[3].id = SAI_MIRROR_SESSION_ATTR_TTL;
    attrs[3].value.u8 = 0;

    EXPECT_EQ(SAI_STATUS_INVALID_ATTR_VALUE_0 + 3, m_sw->create(
                SAI_OBJECT_TYPE_MIRROR_SESSION, sai_serialize_object_id(oid),
                m_switchId, 4, attrs));
    EXPECT_FALSE(sessionInStore(oid));
    EXPECT_TRUE(vppMock().greTunnelCalls.empty());
    EXPECT_TRUE(vppCallsTo("ip_vrf_add").empty());
    EXPECT_EQ(10u, availableSessions());
}

TEST_F(SwitchVppMirrorTest, erspanCreateWithoutMonitorStaysUnpinned)
{
    sai_object_id_t session = SAI_NULL_OBJECT_ID;

    ASSERT_EQ(SAI_STATUS_SUCCESS, createErspan(session));

    EXPECT_FALSE(m_sw->m_mirror_sessions[session].monitor_pinned);
    EXPECT_TRUE(m_sw->m_mirror_sessions[session].monitor_hwif.empty());

    auto routes = vppCallsTo("ip_route_add_del");

    ASSERT_FALSE(routes.empty());
    EXPECT_EQ("10.0.0.50/32", routes[0].name);
    EXPECT_TRUE(routes[0].flag);
}

TEST_F(SwitchVppMirrorTest, erspanRemoveDisablesFixupDeletesGreThenDestroysFib)
{
    sai_object_id_t session = SAI_NULL_OBJECT_ID;

    ASSERT_EQ(SAI_STATUS_SUCCESS, createErspan(session));
    clearVppLogs();

    ASSERT_EQ(SAI_STATUS_SUCCESS, removeSession(session));

    EXPECT_LT(vppCallIndex("vpp_sonic_ext_mirror_encap_fixup_enable_disable", "gre0"),
            vppCallIndex("vpp_gre_tunnel_add_del", "gre0"));
    EXPECT_LT(vppCallIndex("vpp_gre_tunnel_add_del", "gre0"),
            vppCallIndex("ip_route_add_del", "10.0.0.50/32"));
    EXPECT_LT(vppCallIndex("ip_route_add_del", "10.0.0.50/32"),
            vppCallIndex("ip_vrf_del", ""));

    ASSERT_EQ(1u, vppMock().fixupCalls.size());
    EXPECT_FALSE(vppMock().fixupCalls[0].enable);

    ASSERT_EQ(1u, vppMock().greTunnelCalls.size());
    EXPECT_FALSE(vppMock().greTunnelCalls[0].is_add);

    EXPECT_TRUE(m_sw->m_mirror_sessions.empty());
    EXPECT_TRUE(vppMock().greTunnels.empty());
    EXPECT_EQ(0u, vppMock().vrfTables.count(OUTER_FIB_BASE));

    clearVppLogs();

    sai_object_id_t again = SAI_NULL_OBJECT_ID;

    ASSERT_EQ(SAI_STATUS_SUCCESS, createErspan(again));
    EXPECT_EQ(0u, m_sw->m_mirror_sessions[again].gre_instance);
    EXPECT_EQ(OUTER_FIB_BASE, m_sw->m_mirror_sessions[again].outer_fib_id);
}

TEST_F(SwitchVppMirrorTest, twoErspanSessionsToSameCollectorUseSeparateFibs)
{
    sai_object_id_t a = SAI_NULL_OBJECT_ID;
    sai_object_id_t b = SAI_NULL_OBJECT_ID;

    ASSERT_EQ(SAI_STATUS_SUCCESS, createErspan(a));
    ASSERT_EQ(SAI_STATUS_SUCCESS, createErspan(b));

    EXPECT_EQ(OUTER_FIB_BASE, m_sw->m_mirror_sessions[a].outer_fib_id);
    EXPECT_EQ(OUTER_FIB_BASE + 1, m_sw->m_mirror_sessions[b].outer_fib_id);
    EXPECT_EQ(0u, m_sw->m_mirror_sessions[a].gre_instance);
    EXPECT_EQ(1u, m_sw->m_mirror_sessions[b].gre_instance);

    auto vrfs = vppCallsTo("ip_vrf_add");

    ASSERT_EQ(2u, vrfs.size());
    EXPECT_EQ(OUTER_FIB_BASE, vrfs[0].id);
    EXPECT_EQ(OUTER_FIB_BASE + 1, vrfs[1].id);
}

TEST_F(SwitchVppMirrorTest, erspanMissingSrcOrDstIpFailsWithoutPoolLeak)
{
    auto oid = m_mgr->allocateNewObjectId(SAI_OBJECT_TYPE_MIRROR_SESSION, m_switchId);

    sai_attribute_t attrs[2] {};

    attrs[0].id = SAI_MIRROR_SESSION_ATTR_TYPE;
    attrs[0].value.s32 = SAI_MIRROR_SESSION_TYPE_ENHANCED_REMOTE;
    attrs[1].id = SAI_MIRROR_SESSION_ATTR_SRC_IP_ADDRESS;
    sai_deserialize_ip_address(SRC_IP, attrs[1].value.ipaddr);

    EXPECT_EQ(SAI_STATUS_ITEM_NOT_FOUND, m_sw->create(
                SAI_OBJECT_TYPE_MIRROR_SESSION, sai_serialize_object_id(oid),
                m_switchId, 2, attrs));
    EXPECT_EQ(10u, availableSessions());
    EXPECT_TRUE(vppMock().greTunnelCalls.empty());

    sai_object_id_t session = SAI_NULL_OBJECT_ID;

    ASSERT_EQ(SAI_STATUS_SUCCESS, createErspan(session));
    EXPECT_EQ(0u, m_sw->m_mirror_sessions[session].gre_instance);
}

TEST_F(SwitchVppMirrorTest, erspanIpv6CollectorUsesIpv6OuterFib)
{
    sai_object_id_t session = SAI_NULL_OBJECT_ID;

    ASSERT_EQ(SAI_STATUS_SUCCESS, createErspan(session, SRC_IP6, DST_IP6));

    const auto& info = m_sw->m_mirror_sessions[session];

    EXPECT_TRUE(info.is_erspan);
    EXPECT_EQ(AF_INET6, info.dst_ip.sa_family);

    auto vrfs = vppCallsTo("ip_vrf_add");

    ASSERT_EQ(1u, vrfs.size());
    EXPECT_TRUE(vrfs[0].flag);
    EXPECT_EQ(OUTER_FIB_BASE, vrfs[0].id);
}

TEST_F(SwitchVppMirrorTest, setErspanTtlReenablesFixup)
{
    sai_object_id_t session = SAI_NULL_OBJECT_ID;

    ASSERT_EQ(SAI_STATUS_SUCCESS, createErspan(session));
    clearVppLogs();

    sai_attribute_t attr {};

    attr.id = SAI_MIRROR_SESSION_ATTR_TTL;
    attr.value.u8 = 64;

    ASSERT_EQ(SAI_STATUS_SUCCESS, m_sw->set(
                SAI_OBJECT_TYPE_MIRROR_SESSION, sai_serialize_object_id(session), &attr));

    EXPECT_EQ(64, m_sw->m_mirror_sessions[session].ttl);
    ASSERT_EQ(1u, vppMock().fixupCalls.size());
    EXPECT_TRUE(vppMock().fixupCalls[0].enable);
    EXPECT_EQ(64, vppMock().fixupCalls[0].ttl);
    EXPECT_EQ(DEFAULT_GRE, vppMock().fixupCalls[0].gre_protocol);

    attr = {};
    attr.id = SAI_MIRROR_SESSION_ATTR_TTL;
    ASSERT_EQ(SAI_STATUS_SUCCESS, m_sw->get(SAI_OBJECT_TYPE_MIRROR_SESSION, session, 1, &attr));
    EXPECT_EQ(64, attr.value.u8);
}

TEST_F(SwitchVppMirrorTest, setErspanTtlZeroRejectedAndNotPersisted)
{
    sai_object_id_t session = SAI_NULL_OBJECT_ID;

    ASSERT_EQ(SAI_STATUS_SUCCESS, createErspan(session));
    clearVppLogs();

    sai_attribute_t attr {};

    attr.id = SAI_MIRROR_SESSION_ATTR_TTL;
    attr.value.u8 = 0;

    EXPECT_EQ(SAI_STATUS_INVALID_ATTR_VALUE_0, m_sw->set(
                SAI_OBJECT_TYPE_MIRROR_SESSION, sai_serialize_object_id(session), &attr));
    EXPECT_EQ(DEFAULT_TTL, m_sw->m_mirror_sessions[session].ttl);
    EXPECT_TRUE(vppMock().fixupCalls.empty());

    attr = {};
    attr.id = SAI_MIRROR_SESSION_ATTR_TTL;
    EXPECT_EQ(SAI_STATUS_ITEM_NOT_FOUND, m_sw->get(SAI_OBJECT_TYPE_MIRROR_SESSION, session, 1, &attr));
}

TEST_F(SwitchVppMirrorTest, setErspanGreProtocolReenablesFixup)
{
    sai_object_id_t session = SAI_NULL_OBJECT_ID;

    ASSERT_EQ(SAI_STATUS_SUCCESS, createErspan(session));
    clearVppLogs();

    sai_attribute_t attr {};

    attr.id = SAI_MIRROR_SESSION_ATTR_GRE_PROTOCOL_TYPE;
    attr.value.u16 = 0x22EB;

    ASSERT_EQ(SAI_STATUS_SUCCESS, m_sw->set(
                SAI_OBJECT_TYPE_MIRROR_SESSION, sai_serialize_object_id(session), &attr));

    EXPECT_EQ(0x22EB, m_sw->m_mirror_sessions[session].gre_protocol);
    ASSERT_EQ(1u, vppMock().fixupCalls.size());
    EXPECT_EQ(0x22EB, vppMock().fixupCalls[0].gre_protocol);
    EXPECT_EQ(DEFAULT_TTL, vppMock().fixupCalls[0].ttl);
}

TEST_F(SwitchVppMirrorTest, setSpanMonitorPortOnlyPersists)
{
    auto other = addPort("bobm2", 7);
    sai_object_id_t session = SAI_NULL_OBJECT_ID;

    ASSERT_EQ(SAI_STATUS_SUCCESS, createSpan(session, m_monitor));

    const uint32_t originalIf = m_sw->m_mirror_sessions[session].sw_if_index;

    clearVppLogs();

    sai_attribute_t attr {};

    attr.id = SAI_MIRROR_SESSION_ATTR_MONITOR_PORT;
    attr.value.oid = other;

    ASSERT_EQ(SAI_STATUS_SUCCESS, m_sw->set(
                SAI_OBJECT_TYPE_MIRROR_SESSION, sai_serialize_object_id(session), &attr));

    EXPECT_TRUE(vppMock().spanCalls.empty());
    EXPECT_TRUE(vppMock().greTunnelCalls.empty());
    EXPECT_EQ(originalIf, m_sw->m_mirror_sessions[session].sw_if_index);

    attr = {};
    attr.id = SAI_MIRROR_SESSION_ATTR_MONITOR_PORT;
    ASSERT_EQ(SAI_STATUS_SUCCESS, m_sw->get(SAI_OBJECT_TYPE_MIRROR_SESSION, session, 1, &attr));
    EXPECT_EQ(other, attr.value.oid);
}

TEST_F(SwitchVppMirrorTest, setSrcOrDstIpDoesNotRebuildTunnel)
{
    sai_object_id_t session = SAI_NULL_OBJECT_ID;

    ASSERT_EQ(SAI_STATUS_SUCCESS, createErspan(session));
    clearVppLogs();

    sai_attribute_t attr {};

    attr.id = SAI_MIRROR_SESSION_ATTR_DST_IP_ADDRESS;
    sai_deserialize_ip_address("10.0.0.99", attr.value.ipaddr);

    ASSERT_EQ(SAI_STATUS_SUCCESS, m_sw->set(
                SAI_OBJECT_TYPE_MIRROR_SESSION, sai_serialize_object_id(session), &attr));

    EXPECT_TRUE(vppMock().greTunnelCalls.empty());
    EXPECT_TRUE(vppMock().fixupCalls.empty());
}

TEST_F(SwitchVppMirrorTest, setUnknownSessionPersistsViaSetInternal)
{
    auto oid = m_mgr->allocateNewObjectId(SAI_OBJECT_TYPE_MIRROR_SESSION, m_switchId);

    sai_attribute_t createAttr {};

    createAttr.id = SAI_MIRROR_SESSION_ATTR_TYPE;
    createAttr.value.s32 = SAI_MIRROR_SESSION_TYPE_LOCAL;

    ASSERT_EQ(SAI_STATUS_SUCCESS, m_sw->create_internal(
                SAI_OBJECT_TYPE_MIRROR_SESSION, sai_serialize_object_id(oid),
                m_switchId, 1, &createAttr));

    sai_attribute_t attr {};

    attr.id = SAI_MIRROR_SESSION_ATTR_TTL;
    attr.value.u8 = 64;

    ASSERT_EQ(SAI_STATUS_SUCCESS, m_sw->set(
                SAI_OBJECT_TYPE_MIRROR_SESSION, sai_serialize_object_id(oid), &attr));

    EXPECT_EQ(0u, m_sw->m_mirror_sessions.count(oid));
    EXPECT_TRUE(vppMock().fixupCalls.empty());

    attr = {};
    attr.id = SAI_MIRROR_SESSION_ATTR_TTL;
    ASSERT_EQ(SAI_STATUS_SUCCESS, m_sw->get(SAI_OBJECT_TYPE_MIRROR_SESSION, oid, 1, &attr));
    EXPECT_EQ(64, attr.value.u8);
}

TEST_F(SwitchVppMirrorTest, erspanCreatePinsWhenNeighborMatchesDstMac)
{
    auto rif = addPortRif(m_monitor);

    ASSERT_EQ(SAI_STATUS_SUCCESS, addNeighbor(rif, NH_IP, DST_MAC));
    clearVppLogs();

    sai_object_id_t session = SAI_NULL_OBJECT_ID;

    ASSERT_EQ(SAI_STATUS_SUCCESS, createErspan(session, SRC_IP, DST_IP, m_monitor, &DST_MAC));

    const auto& info = m_sw->m_mirror_sessions[session];

    EXPECT_TRUE(info.monitor_pinned);
    EXPECT_EQ("bobm0", info.monitor_hwif);
    EXPECT_EQ(NH_IP, sai_serialize_ip_address(info.monitor_nh));
    EXPECT_EQ(m_monitor, info.monitor_port);
}

TEST_F(SwitchVppMirrorTest, erspanCreateUnpinnedWhenNeighborMissingThenSetMonitorPins)
{
    sai_object_id_t session = SAI_NULL_OBJECT_ID;

    ASSERT_EQ(SAI_STATUS_SUCCESS, createErspan(session, SRC_IP, DST_IP, m_monitor, &DST_MAC));
    EXPECT_FALSE(m_sw->m_mirror_sessions[session].monitor_pinned);

    auto rif = addPortRif(m_monitor);

    ASSERT_EQ(SAI_STATUS_SUCCESS, addNeighbor(rif, NH_IP, DST_MAC));

    sai_attribute_t attr {};

    attr.id = SAI_MIRROR_SESSION_ATTR_MONITOR_PORT;
    attr.value.oid = m_monitor;

    ASSERT_EQ(SAI_STATUS_SUCCESS, m_sw->set(
                SAI_OBJECT_TYPE_MIRROR_SESSION, sai_serialize_object_id(session), &attr));

    EXPECT_TRUE(m_sw->m_mirror_sessions[session].monitor_pinned);
    EXPECT_EQ("bobm0", m_sw->m_mirror_sessions[session].monitor_hwif);
    EXPECT_EQ(NH_IP, sai_serialize_ip_address(m_sw->m_mirror_sessions[session].monitor_nh));
}

TEST_F(SwitchVppMirrorTest, resolveMonitorNexthopReturnsFalseOnMacMiss)
{
    auto rif = addPortRif(m_monitor);

    ASSERT_EQ(SAI_STATUS_SUCCESS, addNeighbor(rif, NH_IP, DST_MAC));

    sai_ip_address_t nh {};

    EXPECT_FALSE(m_sw->resolveMonitorNexthop(m_monitor, OTHER_MAC, nh));
    EXPECT_TRUE(m_sw->resolveMonitorNexthop(m_monitor, DST_MAC, nh));
    EXPECT_EQ(NH_IP, sai_serialize_ip_address(nh));
}

TEST_F(SwitchVppMirrorTest, lagMemberMonitorPinsViaBond)
{
    constexpr uint32_t BOND_ID = 1;
    constexpr uint32_t BOND_IDX = 54;

    auto lag = m_mgr->allocateNewObjectId(SAI_OBJECT_TYPE_LAG, m_switchId);

    ASSERT_EQ(SAI_STATUS_SUCCESS, m_sw->create_internal(
                SAI_OBJECT_TYPE_LAG, sai_serialize_object_id(lag), m_switchId, 0, nullptr));
    ASSERT_NE(nullptr, m_sw->m_ifaceRegistry.addLag(BOND_ID, BOND_IDX, lag));
    vppMock().swIfIndexByName["BondEthernet1"] = BOND_IDX;

    auto member = m_mgr->allocateNewObjectId(SAI_OBJECT_TYPE_LAG_MEMBER, m_switchId);

    sai_attribute_t mattrs[2] {};

    mattrs[0].id = SAI_LAG_MEMBER_ATTR_LAG_ID;
    mattrs[0].value.oid = lag;
    mattrs[1].id = SAI_LAG_MEMBER_ATTR_PORT_ID;
    mattrs[1].value.oid = m_monitor;

    ASSERT_EQ(SAI_STATUS_SUCCESS, m_sw->create_internal(
                SAI_OBJECT_TYPE_LAG_MEMBER, sai_serialize_object_id(member),
                m_switchId, 2, mattrs));

    auto rif = addPortRif(lag);

    ASSERT_EQ(SAI_STATUS_SUCCESS, addNeighbor(rif, NH_IP, DST_MAC));
    clearVppLogs();

    sai_object_id_t session = SAI_NULL_OBJECT_ID;

    ASSERT_EQ(SAI_STATUS_SUCCESS, createErspan(session, SRC_IP, DST_IP, m_monitor, &DST_MAC));

    const auto& info = m_sw->m_mirror_sessions[session];

    EXPECT_TRUE(info.monitor_pinned);
    EXPECT_EQ("BondEthernet1", info.monitor_hwif);
    EXPECT_EQ(NH_IP, sai_serialize_ip_address(info.monitor_nh));
}

TEST_F(SwitchVppMirrorTest, applyErspanMonitorRestoresPreviousPinWhenOuterRouteFails)
{
    auto rif = addPortRif(m_monitor);

    ASSERT_EQ(SAI_STATUS_SUCCESS, addNeighbor(rif, NH_IP, DST_MAC));

    sai_object_id_t session = SAI_NULL_OBJECT_ID;

    ASSERT_EQ(SAI_STATUS_SUCCESS, createErspan(session, SRC_IP, DST_IP, m_monitor, &DST_MAC));
    ASSERT_TRUE(m_sw->m_mirror_sessions[session].monitor_pinned);

    auto other = addPort("bobm2", 7);
    auto otherRif = addPortRif(other);

    ASSERT_EQ(SAI_STATUS_SUCCESS, addNeighbor(otherRif, OTHER_NH_IP, DST_MAC));

    vppMock().ipRouteResults = { -1 };

    sai_attribute_t attr {};

    attr.id = SAI_MIRROR_SESSION_ATTR_MONITOR_PORT;
    attr.value.oid = other;

    EXPECT_EQ(SAI_STATUS_FAILURE, m_sw->set(
                SAI_OBJECT_TYPE_MIRROR_SESSION, sai_serialize_object_id(session), &attr));

    const auto& info = m_sw->m_mirror_sessions[session];

    EXPECT_TRUE(info.monitor_pinned);
    EXPECT_EQ("bobm0", info.monitor_hwif);
    EXPECT_EQ(NH_IP, sai_serialize_ip_address(info.monitor_nh));
    EXPECT_EQ(m_monitor, info.monitor_port);

    attr = {};
    attr.id = SAI_MIRROR_SESSION_ATTR_MONITOR_PORT;
    ASSERT_EQ(SAI_STATUS_SUCCESS, m_sw->get(SAI_OBJECT_TYPE_MIRROR_SESSION, session, 1, &attr));
    EXPECT_EQ(m_monitor, attr.value.oid);
}

TEST_F(SwitchVppMirrorTest, createErspanOuterFibAllocatesReservedId)
{
    sai_object_id_t session = SAI_NULL_OBJECT_ID;

    ASSERT_EQ(SAI_STATUS_SUCCESS, createErspan(session));

    auto vrfs = vppCallsTo("ip_vrf_add");

    ASSERT_EQ(1u, vrfs.size());
    EXPECT_GE(vrfs[0].id, OUTER_FIB_BASE);
    EXPECT_LE(vrfs[0].id, OUTER_FIB_BASE + 9);
}

TEST_F(SwitchVppMirrorTest, outerRouteIsHostPrefixInSessionFib)
{
    sai_object_id_t session = SAI_NULL_OBJECT_ID;

    ASSERT_EQ(SAI_STATUS_SUCCESS, createErspan(session));

    auto routes = vppCallsTo("ip_route_add_del");

    ASSERT_FALSE(routes.empty());
    EXPECT_EQ("10.0.0.50/32", routes[0].name);
    EXPECT_EQ(OUTER_FIB_BASE, routes[0].id);
    EXPECT_TRUE(routes[0].flag);
}

TEST_F(SwitchVppMirrorTest, destroyErspanOuterFibDeletesRouteThenVrfAndFreesId)
{
    sai_object_id_t session = SAI_NULL_OBJECT_ID;

    ASSERT_EQ(SAI_STATUS_SUCCESS, createErspan(session));
    clearVppLogs();

    ASSERT_EQ(SAI_STATUS_SUCCESS, removeSession(session));

    auto routes = vppCallsTo("ip_route_add_del");
    auto dels = vppCallsTo("ip_vrf_del");

    ASSERT_EQ(1u, routes.size());
    EXPECT_FALSE(routes[0].flag);
    ASSERT_EQ(1u, dels.size());
    EXPECT_EQ(OUTER_FIB_BASE, dels[0].id);
    EXPECT_EQ(0u, vppMock().vrfTables.count(OUTER_FIB_BASE));

    sai_object_id_t again = SAI_NULL_OBJECT_ID;

    ASSERT_EQ(SAI_STATUS_SUCCESS, createErspan(again));
    EXPECT_EQ(OUTER_FIB_BASE, m_sw->m_mirror_sessions[again].outer_fib_id);
}

TEST_F(SwitchVppMirrorTest, outerFibAddFailureFreesGreSlot)
{
    vppMock().vrfAddResult = -1;

    sai_object_id_t failed = SAI_NULL_OBJECT_ID;

    EXPECT_EQ(SAI_STATUS_FAILURE, createErspan(failed));
    EXPECT_FALSE(sessionInStore(failed));
    EXPECT_EQ(0u, m_sw->m_mirror_session_count);
    EXPECT_EQ(10u, availableSessions());
    EXPECT_TRUE(vppMock().greTunnelCalls.empty());
    EXPECT_EQ(0u, vppMock().vrfTables.count(OUTER_FIB_BASE));

    vppMock().vrfAddResult = 0;

    sai_object_id_t session = SAI_NULL_OBJECT_ID;

    ASSERT_EQ(SAI_STATUS_SUCCESS, createErspan(session));
    EXPECT_EQ(0u, m_sw->m_mirror_sessions[session].gre_instance);
}

TEST_F(SwitchVppMirrorTest, erspanRollsBackWhenGreAddFails)
{
    vppMock().greTunnelResults = { -1 };

    sai_object_id_t session = SAI_NULL_OBJECT_ID;

    EXPECT_EQ(SAI_STATUS_FAILURE, createErspan(session));
    EXPECT_FALSE(sessionInStore(session));
    EXPECT_EQ(0u, m_sw->m_mirror_session_count);
    EXPECT_TRUE(m_sw->m_mirror_sessions.empty());
    EXPECT_EQ(10u, availableSessions());

    ASSERT_EQ(1u, vppMock().greTunnelCalls.size());
    EXPECT_TRUE(vppMock().greTunnelCalls[0].is_add);

    bool sawGreDel = false;

    for (const auto& call : vppMock().greTunnelCalls)
    {
        if (!call.is_add)
        {
            sawGreDel = true;
        }
    }

    EXPECT_FALSE(sawGreDel);
    EXPECT_TRUE(vppMock().greTunnels.empty());
    EXPECT_EQ(0u, vppMock().vrfTables.count(OUTER_FIB_BASE));

    vppMock().greTunnelResults.clear();

    sai_object_id_t retry = SAI_NULL_OBJECT_ID;

    ASSERT_EQ(SAI_STATUS_SUCCESS, createErspan(retry));
    EXPECT_EQ(0u, m_sw->m_mirror_sessions[retry].gre_instance);
}

TEST_F(SwitchVppMirrorTest, erspanRollsBackWhenAdminUpFails)
{
    vppMock().interfaceSetStateByIndexResults = { -1 };

    sai_object_id_t session = SAI_NULL_OBJECT_ID;

    EXPECT_EQ(SAI_STATUS_FAILURE, createErspan(session));
    EXPECT_FALSE(sessionInStore(session));
    EXPECT_EQ(0u, m_sw->m_mirror_session_count);
    EXPECT_EQ(10u, availableSessions());

    ASSERT_GE(vppMock().greTunnelCalls.size(), 2u);
    EXPECT_TRUE(vppMock().greTunnelCalls[0].is_add);
    EXPECT_FALSE(vppMock().greTunnelCalls.back().is_add);
    EXPECT_TRUE(vppMock().greTunnels.empty());
    EXPECT_EQ(0u, vppMock().vrfTables.count(OUTER_FIB_BASE));

    vppMock().interfaceSetStateByIndexResults.clear();

    sai_object_id_t retry = SAI_NULL_OBJECT_ID;

    ASSERT_EQ(SAI_STATUS_SUCCESS, createErspan(retry));
    EXPECT_EQ(0u, m_sw->m_mirror_sessions[retry].gre_instance);
}

TEST_F(SwitchVppMirrorTest, erspanRollsBackWhenFixupEnableFails)
{
    vppMock().fixupResults = { -1 };

    sai_object_id_t session = SAI_NULL_OBJECT_ID;

    EXPECT_EQ(SAI_STATUS_FAILURE, createErspan(session));
    EXPECT_FALSE(sessionInStore(session));
    EXPECT_EQ(0u, m_sw->m_mirror_session_count);
    EXPECT_EQ(10u, availableSessions());

    ASSERT_GE(vppMock().greTunnelCalls.size(), 2u);
    EXPECT_TRUE(vppMock().greTunnelCalls[0].is_add);
    EXPECT_FALSE(vppMock().greTunnelCalls.back().is_add);
    EXPECT_TRUE(vppMock().greTunnels.empty());
    EXPECT_EQ(0u, vppMock().vrfTables.count(OUTER_FIB_BASE));

    vppMock().fixupResults.clear();

    sai_object_id_t retry = SAI_NULL_OBJECT_ID;

    ASSERT_EQ(SAI_STATUS_SUCCESS, createErspan(retry));
    EXPECT_EQ(0u, m_sw->m_mirror_sessions[retry].gre_instance);
}

TEST_F(SwitchVppMirrorTest, erspanRollsBackWhenCreateInternalWouldFail)
{
    auto oid = m_mgr->allocateNewObjectId(SAI_OBJECT_TYPE_MIRROR_SESSION, m_switchId);

    sai_attribute_t existing {};

    existing.id = SAI_MIRROR_SESSION_ATTR_TYPE;
    existing.value.s32 = SAI_MIRROR_SESSION_TYPE_LOCAL;

    ASSERT_EQ(SAI_STATUS_SUCCESS, m_sw->create_internal(
                SAI_OBJECT_TYPE_MIRROR_SESSION, sai_serialize_object_id(oid),
                m_switchId, 1, &existing));

    sai_attribute_t attrs[3] {};

    attrs[0].id = SAI_MIRROR_SESSION_ATTR_TYPE;
    attrs[0].value.s32 = SAI_MIRROR_SESSION_TYPE_ENHANCED_REMOTE;
    attrs[1].id = SAI_MIRROR_SESSION_ATTR_SRC_IP_ADDRESS;
    sai_deserialize_ip_address(SRC_IP, attrs[1].value.ipaddr);
    attrs[2].id = SAI_MIRROR_SESSION_ATTR_DST_IP_ADDRESS;
    sai_deserialize_ip_address(DST_IP, attrs[2].value.ipaddr);

    EXPECT_EQ(SAI_STATUS_ITEM_ALREADY_EXISTS, m_sw->create(
                SAI_OBJECT_TYPE_MIRROR_SESSION, sai_serialize_object_id(oid),
                m_switchId, 3, attrs));

    EXPECT_EQ(0u, m_sw->m_mirror_sessions.count(oid));
    EXPECT_EQ(0u, m_sw->m_mirror_session_count);
    EXPECT_TRUE(vppMock().greTunnels.empty());
    EXPECT_EQ(0u, vppMock().vrfTables.count(OUTER_FIB_BASE));

    ASSERT_GE(vppMock().fixupCalls.size(), 2u);
    EXPECT_TRUE(vppMock().fixupCalls.front().enable);
    EXPECT_FALSE(vppMock().fixupCalls.back().enable);
    ASSERT_GE(vppMock().greTunnelCalls.size(), 2u);
    EXPECT_FALSE(vppMock().greTunnelCalls.back().is_add);
}

TEST_F(SwitchVppMirrorTest, greDeleteFailureWithholdsInstance)
{
    sai_object_id_t session = SAI_NULL_OBJECT_ID;

    ASSERT_EQ(SAI_STATUS_SUCCESS, createErspan(session));
    EXPECT_EQ(0u, m_sw->m_mirror_sessions[session].gre_instance);

    vppMock().greTunnelResults = { -1 };

    ASSERT_EQ(SAI_STATUS_SUCCESS, removeSession(session));
    EXPECT_TRUE(m_sw->m_mirror_sessions.empty());

    vppMock().greTunnelResults.clear();

    sai_object_id_t next = SAI_NULL_OBJECT_ID;

    ASSERT_EQ(SAI_STATUS_SUCCESS, createErspan(next));
    EXPECT_EQ(1u, m_sw->m_mirror_sessions[next].gre_instance);
}
