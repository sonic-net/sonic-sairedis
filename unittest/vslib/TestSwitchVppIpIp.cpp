#include "SwitchVppTestHarness.h"

#include "meta/sai_serialize.h"

#include <gtest/gtest.h>

#include <cstdio>
#include <string>
#include <vector>
#include <unistd.h>

using namespace saivs;
using namespace saivs_test;

/*
 * SAI_TUNNEL_ATTR_LOOPBACK_PACKET_ACTION of IP-in-IP tunnels.
 *
 * Each switch of a dual top-of-rack pair has a P2P tunnel to its peer, which
 * orchagent creates with the action DROP and uses for encap only: the P2MP
 * terms of other SAI tunnels, the decap tunnels, match the packets of the
 * peer. The encap next hop of the P2P tunnel creates a VPP P2P tunnel, which
 * VPP takes the encapsulated packets of the peer in on rather than the MP2P
 * tunnel of the terms, so a packet routed back to the peer has that VPP tunnel
 * as both its ingress and its egress interface.
 *
 * sonicExtFeatureEnabled() keeps the iface-loopback state process-wide, so
 * each case runs as a death test, in a process that runs the test anew
 * (gtest_death_test_style), and exits 0 if it passes.
 *
 * The tunnel to the peer also has the pipe TTL model (SAI_TUNNEL_ATTR_ENCAP_TTL_MODE),
 * with the default SAI_TUNNEL_ATTR_ENCAP_TTL_VAL, 255: VPP needs the sonic_ext
 * tunnel-encap-ttl feature to give its VPP tunnel that outer TTL.
 */

#define EXIT_UNLESS(condition) \
    do \
    { \
        if (!(condition)) \
        { \
            fprintf(stderr, "%s:%d: %s\n", __FILE__, __LINE__, #condition); \
            _exit(1); \
        } \
    } while (0)

namespace
{
    const char LOCAL_IP[] = "10.1.0.32";
    const char PEER_IP[] = "10.1.0.33";
    const char OTHER_PEER_IP[] = "10.1.0.34";
    const char UNNUMBERED_SOURCE[] = "192.0.2.81";
    const char UNNUMBERED_PEER[] = "198.51.100.82";
    // TUNNEL_API_ENCAP_DECAP_FLAG_ENCAP_COPY_HOP_LIMIT
    const uint8_t ENCAP_COPY_HOP_LIMIT = 0x40;

    class SwitchVppIpIpTest : public SwitchVppTest
    {
        protected:

            void SetUp() override
            {
                SwitchVppTest::SetUp();

                ::testing::FLAGS_gtest_death_test_style = "threadsafe";
                vppMock().enabledFeatures.insert("subnet-decap");

                std::vector<sai_attribute_t> attrs(2);
                attrs[0].id = SAI_ROUTER_INTERFACE_ATTR_TYPE;
                attrs[0].value.s32 = SAI_ROUTER_INTERFACE_TYPE_LOOPBACK;
                attrs[1].id = SAI_ROUTER_INTERFACE_ATTR_VIRTUAL_ROUTER_ID;
                attrs[1].value.oid = m_defaultVr;
                ASSERT_EQ(SAI_STATUS_SUCCESS, create(SAI_OBJECT_TYPE_ROUTER_INTERFACE, m_overlayRif, attrs));
            }

            sai_status_t create(
                    sai_object_type_t type,
                    sai_object_id_t& oid,
                    std::vector<sai_attribute_t> attrs)
            {
                SWSS_LOG_ENTER();

                oid = m_mgr->allocateNewObjectId(type, m_switchId);

                return m_sw->create(type, sai_serialize_object_id(oid), m_switchId,
                        static_cast<uint32_t>(attrs.size()), attrs.data());
            }

            sai_status_t remove(
                    sai_object_type_t type,
                    sai_object_id_t oid)
            {
                SWSS_LOG_ENTER();

                return m_sw->remove(type, sai_serialize_object_id(oid));
            }

            sai_attribute_t loopbackAction(
                    int32_t action)
            {
                SWSS_LOG_ENTER();

                sai_attribute_t attr{};
                attr.id = SAI_TUNNEL_ATTR_LOOPBACK_PACKET_ACTION;
                attr.value.s32 = action;

                return attr;
            }

            /* An IP-in-IP P2P tunnel from this switch, with the extra attributes given */
            sai_status_t createTunnel(
                    sai_object_id_t& tunnel,
                    std::vector<sai_attribute_t> extra = {},
                    const char* source = LOCAL_IP)
            {
                SWSS_LOG_ENTER();

                std::vector<sai_attribute_t> attrs(4);
                attrs[0].id = SAI_TUNNEL_ATTR_TYPE;
                attrs[0].value.s32 = SAI_TUNNEL_TYPE_IPINIP;
                attrs[1].id = SAI_TUNNEL_ATTR_OVERLAY_INTERFACE;
                attrs[1].value.oid = m_overlayRif;
                attrs[2].id = SAI_TUNNEL_ATTR_PEER_MODE;
                attrs[2].value.s32 = SAI_TUNNEL_PEER_MODE_P2P;
                attrs[3].id = SAI_TUNNEL_ATTR_ENCAP_SRC_IP;
                sai_deserialize_ip_address(source, attrs[3].value.ipaddr);
                attrs.insert(attrs.end(), extra.begin(), extra.end());

                return create(SAI_OBJECT_TYPE_TUNNEL, tunnel, attrs);
            }

            /* An encap next hop to the peer switch, or to another */
            sai_status_t createNexthop(
                    sai_object_id_t& nexthop,
                    sai_object_id_t tunnel,
                    const char *peer = PEER_IP)
            {
                SWSS_LOG_ENTER();

                std::vector<sai_attribute_t> attrs(3);
                attrs[0].id = SAI_NEXT_HOP_ATTR_TYPE;
                attrs[0].value.s32 = SAI_NEXT_HOP_TYPE_TUNNEL_ENCAP;
                attrs[1].id = SAI_NEXT_HOP_ATTR_IP;
                sai_deserialize_ip_address(peer, attrs[1].value.ipaddr);
                attrs[2].id = SAI_NEXT_HOP_ATTR_TUNNEL_ID;
                attrs[2].value.oid = tunnel;

                return create(SAI_OBJECT_TYPE_NEXT_HOP, nexthop, attrs);
            }

            sai_status_t addUnderlayAddress(const std::string& prefix)
            {
                SWSS_LOG_ENTER();

                sai_route_entry_t route{};
                route.switch_id = m_switchId;
                route.vr_id = m_defaultVr;
                sai_deserialize_ip_prefix(prefix, route.destination);
                return m_sw->vpp_interface_ip_address_update(
                        "loop0", sai_serialize_route_entry(route), true);
            }

            /* A decap term for the packets of the peer switch: P2P, or P2MP as dual top-of-rack decap tunnels have */
            sai_status_t createTerm(
                    sai_object_id_t& term,
                    sai_object_id_t tunnel,
                    sai_tunnel_term_table_entry_type_t type = SAI_TUNNEL_TERM_TABLE_ENTRY_TYPE_P2P)
            {
                SWSS_LOG_ENTER();

                std::vector<sai_attribute_t> attrs(5);
                attrs[0].id = SAI_TUNNEL_TERM_TABLE_ENTRY_ATTR_VR_ID;
                attrs[0].value.oid = m_defaultVr;
                attrs[1].id = SAI_TUNNEL_TERM_TABLE_ENTRY_ATTR_TYPE;
                attrs[1].value.s32 = type;
                attrs[2].id = SAI_TUNNEL_TERM_TABLE_ENTRY_ATTR_DST_IP;
                sai_deserialize_ip_address(LOCAL_IP, attrs[2].value.ipaddr);
                attrs[3].id = SAI_TUNNEL_TERM_TABLE_ENTRY_ATTR_TUNNEL_TYPE;
                attrs[3].value.s32 = SAI_TUNNEL_TYPE_IPINIP;
                attrs[4].id = SAI_TUNNEL_TERM_TABLE_ENTRY_ATTR_ACTION_TUNNEL_ID;
                attrs[4].value.oid = tunnel;

                if (type == SAI_TUNNEL_TERM_TABLE_ENTRY_TYPE_P2P)
                {
                    sai_attribute_t src{};
                    src.id = SAI_TUNNEL_TERM_TABLE_ENTRY_ATTR_SRC_IP;
                    sai_deserialize_ip_address(PEER_IP, src.value.ipaddr);
                    attrs.push_back(src);
                }

                return create(SAI_OBJECT_TYPE_TUNNEL_TERM_TABLE_ENTRY, term, attrs);
            }

            /*
             * An MP2MP term, as orchagent creates for subnet decap: the
             * packets to the destination prefix from the source prefix. An
             * empty mask is left out.
             */
            sai_status_t createSubnetTerm(
                    sai_object_id_t& term,
                    sai_object_id_t tunnel,
                    const char *dst,
                    const char *dstMask,
                    const char *src,
                    const char *srcMask)
            {
                SWSS_LOG_ENTER();

                std::vector<sai_attribute_t> attrs(6);
                attrs[0].id = SAI_TUNNEL_TERM_TABLE_ENTRY_ATTR_VR_ID;
                attrs[0].value.oid = m_defaultVr;
                attrs[1].id = SAI_TUNNEL_TERM_TABLE_ENTRY_ATTR_TYPE;
                attrs[1].value.s32 = SAI_TUNNEL_TERM_TABLE_ENTRY_TYPE_MP2MP;
                attrs[2].id = SAI_TUNNEL_TERM_TABLE_ENTRY_ATTR_DST_IP;
                sai_deserialize_ip_address(dst, attrs[2].value.ipaddr);
                attrs[3].id = SAI_TUNNEL_TERM_TABLE_ENTRY_ATTR_SRC_IP;
                sai_deserialize_ip_address(src, attrs[3].value.ipaddr);
                attrs[4].id = SAI_TUNNEL_TERM_TABLE_ENTRY_ATTR_TUNNEL_TYPE;
                attrs[4].value.s32 = SAI_TUNNEL_TYPE_IPINIP;
                attrs[5].id = SAI_TUNNEL_TERM_TABLE_ENTRY_ATTR_ACTION_TUNNEL_ID;
                attrs[5].value.oid = tunnel;

                if (*dstMask)
                {
                    sai_attribute_t mask{};
                    mask.id = SAI_TUNNEL_TERM_TABLE_ENTRY_ATTR_DST_IP_MASK;
                    sai_deserialize_ip_address(dstMask, mask.value.ipaddr);
                    attrs.push_back(mask);
                }
                if (*srcMask)
                {
                    sai_attribute_t mask{};
                    mask.id = SAI_TUNNEL_TERM_TABLE_ENTRY_ATTR_SRC_IP_MASK;
                    sai_deserialize_ip_address(srcMask, mask.value.ipaddr);
                    attrs.push_back(mask);
                }

                return create(SAI_OBJECT_TYPE_TUNNEL_TERM_TABLE_ENTRY, term, attrs);
            }

            /* The subnet decap entry VPP has, as sw_if_index and flags; sw_if_index ~0 if none */
            std::pair<uint32_t, uint8_t> vppSubnetDecap(
                    const std::string& dst,
                    const std::string& src)
            {
                SWSS_LOG_ENTER();

                auto it = vppMock().subnetDecaps.find("0 " + dst + " " + src);

                return it == vppMock().subnetDecaps.end() ? std::make_pair(~0u, uint8_t(0)) : it->second;
            }

            sai_status_t setLoopbackAction(
                    sai_object_id_t tunnel,
                    int32_t action)
            {
                SWSS_LOG_ENTER();

                auto attr = loopbackAction(action);

                return m_sw->set(SAI_OBJECT_TYPE_TUNNEL, sai_serialize_object_id(tunnel), &attr);
            }

            /* The loopback packet action GET returns for a tunnel, or -1 if GET fails */
            int32_t storedLoopbackAction(
                    sai_object_id_t tunnel)
            {
                SWSS_LOG_ENTER();

                sai_attribute_t attr{};
                attr.id = SAI_TUNNEL_ATTR_LOOPBACK_PACKET_ACTION;

                return m_sw->get(SAI_OBJECT_TYPE_TUNNEL, sai_serialize_object_id(tunnel), 1, &attr) ==
                    SAI_STATUS_SUCCESS ? attr.value.s32 : -1;
            }

            /* The loopback packet action VPP has for an interface: 1 drop, 0 forward, -1 none set */
            int vppLoopbackAction(
                    const std::string& ifname)
            {
                SWSS_LOG_ENTER();

                auto it = vppMock().actions.find(ifname);

                return it == vppMock().actions.end() ? -1 : it->second;
            }

            sai_attribute_t encapTtlMode(
                    int32_t mode)
            {
                SWSS_LOG_ENTER();

                sai_attribute_t attr{};
                attr.id = SAI_TUNNEL_ATTR_ENCAP_TTL_MODE;
                attr.value.s32 = mode;

                return attr;
            }

            sai_attribute_t encapTtlVal(
                    uint8_t ttl)
            {
                SWSS_LOG_ENTER();

                sai_attribute_t attr{};
                attr.id = SAI_TUNNEL_ATTR_ENCAP_TTL_VAL;
                attr.value.u8 = ttl;

                return attr;
            }

            sai_status_t setEncapTtl(
                    sai_object_id_t tunnel,
                    uint8_t ttl)
            {
                SWSS_LOG_ENTER();

                auto attr = encapTtlVal(ttl);

                return m_sw->set(SAI_OBJECT_TYPE_TUNNEL, sai_serialize_object_id(tunnel), &attr);
            }

            /* The encap TTL GET returns for a tunnel, or -1 if GET fails */
            int storedEncapTtl(
                    sai_object_id_t tunnel)
            {
                SWSS_LOG_ENTER();

                auto attr = encapTtlVal(0);

                return m_sw->get(SAI_OBJECT_TYPE_TUNNEL, sai_serialize_object_id(tunnel), 1, &attr) ==
                    SAI_STATUS_SUCCESS ? attr.value.u8 : -1;
            }

            sai_status_t setEncapTtlMode(
                    sai_object_id_t tunnel,
                    int32_t mode)
            {
                SWSS_LOG_ENTER();

                auto attr = encapTtlMode(mode);

                return m_sw->set(SAI_OBJECT_TYPE_TUNNEL, sai_serialize_object_id(tunnel), &attr);
            }

            /* The encap TTL mode GET returns for a tunnel, or -1 if GET fails */
            int32_t storedEncapTtlMode(
                    sai_object_id_t tunnel)
            {
                SWSS_LOG_ENTER();

                auto attr = encapTtlMode(-1);

                return m_sw->get(SAI_OBJECT_TYPE_TUNNEL, sai_serialize_object_id(tunnel), 1, &attr) ==
                    SAI_STATUS_SUCCESS ? attr.value.s32 : -1;
            }

            /* The encap TTL VPP has for an interface, 0 if none */
            int vppEncapTtl(
                    const std::string& ifname)
            {
                SWSS_LOG_ENTER();

                auto it = vppMock().encapTtls.find(ifname);

                return it == vppMock().encapTtls.end() ? 0 : it->second;
            }

            /* Whether VPP created an IP-in-IP tunnel to copy the inner TTL, the uniform model */
            bool vppCopiesInnerTtl(
                    const std::string& ifname)
            {
                SWSS_LOG_ENTER();

                auto it = vppMock().ipipFlags.find(ifname);

                return it != vppMock().ipipFlags.end() && (it->second & ENCAP_COPY_HOP_LIMIT);
            }

            sai_object_id_t m_overlayRif = SAI_NULL_OBJECT_ID;
    };
}

TEST_F(SwitchVppIpIpTest, PendingUnnumberedRetriesWhenItsSourceAddressAppears)
{
    sai_object_id_t tunnel;
    sai_object_id_t nextHop;
    ASSERT_EQ(SAI_STATUS_SUCCESS, createTunnel(tunnel, {}, UNNUMBERED_SOURCE));
    ASSERT_EQ(SAI_STATUS_SUCCESS, createNexthop(nextHop, tunnel, UNNUMBERED_PEER));
    const auto tunnelAdds = vppCallsTo("vpp_ipip_tunnel_add");
    ASSERT_EQ(1u, tunnelAdds.size());
    const std::string prefix = std::string(UNNUMBERED_SOURCE) + "/32";
    EXPECT_TRUE(vppCallsTo("sw_interface_set_unnumbered").empty());

    ASSERT_EQ(SAI_STATUS_SUCCESS, addUnderlayAddress(prefix));
    EXPECT_TRUE(vppCallsTo("sw_interface_set_unnumbered").empty());

    auto& mock = vppMock();
    mock.findByIpResult = 0;
    mock.findByIpSwIfIndex = 42;
    ASSERT_EQ(SAI_STATUS_SUCCESS, addUnderlayAddress("192.0.2.83/32"));
    EXPECT_TRUE(vppCallsTo("sw_interface_set_unnumbered").empty());

    mock.setUnnumberedResult = -1;
    ASSERT_EQ(SAI_STATUS_SUCCESS, addUnderlayAddress(prefix));
    ASSERT_EQ(1u, vppCallsTo("sw_interface_set_unnumbered").size());

    mock.setUnnumberedResult = 0;
    ASSERT_EQ(SAI_STATUS_SUCCESS, addUnderlayAddress(prefix));
    const auto calls = vppCallsTo("sw_interface_set_unnumbered");
    ASSERT_EQ(2u, calls.size());
    for (const auto& call : calls)
    {
        EXPECT_EQ(tunnelAdds.front().id, call.id);
        EXPECT_EQ(42u, call.sub_id);
        EXPECT_TRUE(call.flag);
    }

    ASSERT_EQ(SAI_STATUS_SUCCESS, addUnderlayAddress(prefix));
    EXPECT_EQ(2u, vppCallsTo("sw_interface_set_unnumbered").size());
}

TEST_F(SwitchVppIpIpTest, PendingUnnumberedIsDiscardedWhenItsTunnelIsRemoved)
{
    sai_object_id_t tunnel;
    sai_object_id_t nextHop;
    ASSERT_EQ(SAI_STATUS_SUCCESS, createTunnel(tunnel, {}, UNNUMBERED_SOURCE));
    ASSERT_EQ(SAI_STATUS_SUCCESS, createNexthop(nextHop, tunnel, UNNUMBERED_PEER));
    ASSERT_EQ(SAI_STATUS_SUCCESS, remove(SAI_OBJECT_TYPE_NEXT_HOP, nextHop));
    ASSERT_EQ(1u, vppCallsTo("vpp_ipip_tunnel_del").size());

    vppMock().findByIpResult = 0;
    ASSERT_EQ(SAI_STATUS_SUCCESS, addUnderlayAddress(std::string(UNNUMBERED_SOURCE) + "/32"));
    EXPECT_TRUE(vppCallsTo("sw_interface_set_unnumbered").empty());
}

TEST_F(SwitchVppIpIpTest, encapNexthopTakesDropOfItsTunnel)
{
    ASSERT_EXIT({
        vppMock().loopbackEnabled = true;

        /* As on a dual top-of-rack pair, a decap tunnel without the action has the P2MP term of the peer's packets */
        sai_object_id_t decapTunnel;
        sai_object_id_t term;
        EXIT_UNLESS(createTunnel(decapTunnel) == SAI_STATUS_SUCCESS);
        EXIT_UNLESS(createTerm(term, decapTunnel, SAI_TUNNEL_TERM_TABLE_ENTRY_TYPE_P2MP) == SAI_STATUS_SUCCESS);

        sai_object_id_t tunnel;
        sai_object_id_t nexthop;
        EXIT_UNLESS(createTunnel(tunnel, {loopbackAction(SAI_PACKET_ACTION_DROP)}) == SAI_STATUS_SUCCESS);
        EXIT_UNLESS(vppMock().loopbackCalls == 0);

        /* The P2P VPP tunnel of the next hop, which VPP takes the peer's packets in on, gets DROP */
        EXIT_UNLESS(createNexthop(nexthop, tunnel) == SAI_STATUS_SUCCESS);
        auto adds = vppCallsTo("vpp_ipip_tunnel_add");
        EXIT_UNLESS(adds.size() == 2);
        EXIT_UNLESS(adds[0].name == "ipip0" && adds[0].sub_id == static_cast<uint32_t>(IpIpTunnelVPPData::TUNNEL_API_MODE_MP2P));
        EXIT_UNLESS(adds[1].name == "ipip1" && adds[1].sub_id == static_cast<uint32_t>(IpIpTunnelVPPData::TUNNEL_API_MODE_P2P));
        EXIT_UNLESS(vppLoopbackAction("ipip1") == 1);
        EXIT_UNLESS(vppLoopbackAction("ipip0") == -1);

        /* VPP resets the action of the tunnel it deletes */
        EXIT_UNLESS(remove(SAI_OBJECT_TYPE_NEXT_HOP, nexthop) == SAI_STATUS_SUCCESS);
        EXIT_UNLESS(vppCallIndex("vpp_ipip_tunnel_del", "ipip1") >= 0);
        EXIT_UNLESS(vppMock().loopbackCalls == 1);

        /* so the next tunnel, which takes the same sw_if_index, needs DROP again */
        EXIT_UNLESS(createNexthop(nexthop, tunnel) == SAI_STATUS_SUCCESS);
        EXIT_UNLESS(vppCallsTo("vpp_ipip_tunnel_add").size() == 3);
        EXIT_UNLESS(vppLoopbackAction("ipip1") == 1);
        EXIT_UNLESS(vppLoopbackAction("ipip0") == -1);
        EXIT_UNLESS(vppMock().loopbackCalls == 2);

        _exit(0);
    }, ::testing::ExitedWithCode(0), "");
}

TEST_F(SwitchVppIpIpTest, vppTunnelOfDecapTermTakesActionOfEncapNexthops)
{
    ASSERT_EXIT({
        vppMock().loopbackEnabled = true;

        sai_object_id_t decapTunnel;
        sai_object_id_t term;
        EXIT_UNLESS(createTunnel(decapTunnel) == SAI_STATUS_SUCCESS);
        EXIT_UNLESS(createTerm(term, decapTunnel) == SAI_STATUS_SUCCESS);
        EXIT_UNLESS(vppCallsTo("vpp_ipip_tunnel_add").size() == 1);

        sai_object_id_t tunnel;
        sai_object_id_t nexthop;
        EXIT_UNLESS(createTunnel(tunnel, {loopbackAction(SAI_PACKET_ACTION_DROP)}) == SAI_STATUS_SUCCESS);
        EXIT_UNLESS(createNexthop(nexthop, tunnel) == SAI_STATUS_SUCCESS);
        EXIT_UNLESS(vppCallsTo("vpp_ipip_tunnel_add").size() == 1);
        EXIT_UNLESS(vppLoopbackAction("ipip0") == 1);

        /* The decap term keeps the VPP tunnel, which no packet is routed back into now */
        EXIT_UNLESS(remove(SAI_OBJECT_TYPE_NEXT_HOP, nexthop) == SAI_STATUS_SUCCESS);
        EXIT_UNLESS(vppCallsTo("vpp_ipip_tunnel_del").empty());
        EXIT_UNLESS(vppLoopbackAction("ipip0") == 0);

        EXIT_UNLESS(remove(SAI_OBJECT_TYPE_TUNNEL_TERM_TABLE_ENTRY, term) == SAI_STATUS_SUCCESS);
        EXIT_UNLESS(vppCallIndex("vpp_ipip_tunnel_del", "ipip0") >= 0);
        EXIT_UNLESS(vppMock().loopbackCalls == 2);

        _exit(0);
    }, ::testing::ExitedWithCode(0), "");
}

TEST_F(SwitchVppIpIpTest, setAppliesToVppTunnelsAndKeepsPreviousActionOnFailure)
{
    ASSERT_EXIT({
        vppMock().loopbackEnabled = true;

        sai_object_id_t tunnel;
        sai_object_id_t nexthop;
        EXIT_UNLESS(createTunnel(tunnel) == SAI_STATUS_SUCCESS);
        EXIT_UNLESS(storedLoopbackAction(tunnel) == SAI_PACKET_ACTION_FORWARD);
        EXIT_UNLESS(createNexthop(nexthop, tunnel) == SAI_STATUS_SUCCESS);
        EXIT_UNLESS(vppMock().loopbackCalls == 0);

        vppMock().loopbackResult = -1;
        EXIT_UNLESS(setLoopbackAction(tunnel, SAI_PACKET_ACTION_DROP) == SAI_STATUS_FAILURE);
        EXIT_UNLESS(storedLoopbackAction(tunnel) == SAI_PACKET_ACTION_FORWARD);
        vppMock().loopbackResult = 0;

        EXIT_UNLESS(setLoopbackAction(tunnel, SAI_PACKET_ACTION_DROP) == SAI_STATUS_SUCCESS);
        EXIT_UNLESS(storedLoopbackAction(tunnel) == SAI_PACKET_ACTION_DROP);
        EXIT_UNLESS(vppLoopbackAction("ipip0") == 1);

        EXIT_UNLESS(setLoopbackAction(tunnel, SAI_PACKET_ACTION_TRAP) == SAI_STATUS_NOT_SUPPORTED);
        EXIT_UNLESS(storedLoopbackAction(tunnel) == SAI_PACKET_ACTION_DROP);

        EXIT_UNLESS(setLoopbackAction(tunnel, SAI_PACKET_ACTION_FORWARD) == SAI_STATUS_SUCCESS);
        EXIT_UNLESS(storedLoopbackAction(tunnel) == SAI_PACKET_ACTION_FORWARD);
        EXIT_UNLESS(vppLoopbackAction("ipip0") == 0);

        vppMock().loopbackResult = -1;
        EXIT_UNLESS(setLoopbackAction(tunnel, SAI_PACKET_ACTION_DROP) == SAI_STATUS_FAILURE);
        EXIT_UNLESS(storedLoopbackAction(tunnel) == SAI_PACKET_ACTION_FORWARD);
        vppMock().loopbackResult = 0;

        /* VPP still has FORWARD, so DROP is applied again */
        EXIT_UNLESS(setLoopbackAction(tunnel, SAI_PACKET_ACTION_DROP) == SAI_STATUS_SUCCESS);
        EXIT_UNLESS(vppLoopbackAction("ipip0") == 1);

        sai_object_id_t trapTunnel;
        EXIT_UNLESS(createTunnel(trapTunnel, {loopbackAction(SAI_PACKET_ACTION_TRAP)}) == SAI_STATUS_NOT_SUPPORTED);

        _exit(0);
    }, ::testing::ExitedWithCode(0), "");
}

TEST_F(SwitchVppIpIpTest, failedSetReturnsVppTunnelsToPreviousAction)
{
    ASSERT_EXIT({
        vppMock().loopbackEnabled = true;

        /* Next hops to two peers, so two VPP tunnels */
        sai_object_id_t tunnel;
        sai_object_id_t nexthop;
        sai_object_id_t otherNexthop;
        EXIT_UNLESS(createTunnel(tunnel) == SAI_STATUS_SUCCESS);
        EXIT_UNLESS(createNexthop(nexthop, tunnel) == SAI_STATUS_SUCCESS);
        EXIT_UNLESS(createNexthop(otherNexthop, tunnel, OTHER_PEER_IP) == SAI_STATUS_SUCCESS);
        EXIT_UNLESS(vppCallsTo("vpp_ipip_tunnel_add").size() == 2);

        /* The second VPP tunnel doesn't take DROP, so the first, which did, goes back to FORWARD */
        vppMock().loopbackFailures.emplace("ipip1", 1);
        EXIT_UNLESS(setLoopbackAction(tunnel, SAI_PACKET_ACTION_DROP) == SAI_STATUS_FAILURE);
        EXIT_UNLESS(storedLoopbackAction(tunnel) == SAI_PACKET_ACTION_FORWARD);
        EXIT_UNLESS(vppLoopbackAction("ipip0") == 0);
        EXIT_UNLESS(vppLoopbackAction("ipip1") == -1);

        /* If the first doesn't go back either, its next sync returns it to the stored action */
        vppMock().loopbackFailures.emplace("ipip0", 0);
        EXIT_UNLESS(setLoopbackAction(tunnel, SAI_PACKET_ACTION_DROP) == SAI_STATUS_FAILURE);
        EXIT_UNLESS(storedLoopbackAction(tunnel) == SAI_PACKET_ACTION_FORWARD);
        EXIT_UNLESS(vppLoopbackAction("ipip0") == 1);

        vppMock().loopbackFailures.clear();
        EXIT_UNLESS(setLoopbackAction(tunnel, SAI_PACKET_ACTION_FORWARD) == SAI_STATUS_SUCCESS);
        EXIT_UNLESS(vppLoopbackAction("ipip0") == 0);
        EXIT_UNLESS(vppLoopbackAction("ipip1") == -1);

        _exit(0);
    }, ::testing::ExitedWithCode(0), "");
}

TEST_F(SwitchVppIpIpTest, nexthopRemoveIsBestEffortAndNextSyncRetries)
{
    ASSERT_EXIT({
        vppMock().loopbackEnabled = true;

        /* Next hops of a DROP and a FORWARD tunnel to the same peer share a VPP tunnel */
        sai_object_id_t dropTunnel;
        sai_object_id_t forwardTunnel;
        sai_object_id_t dropNexthop;
        sai_object_id_t forwardNexthop;
        EXIT_UNLESS(createTunnel(dropTunnel, {loopbackAction(SAI_PACKET_ACTION_DROP)}) == SAI_STATUS_SUCCESS);
        EXIT_UNLESS(createTunnel(forwardTunnel) == SAI_STATUS_SUCCESS);
        EXIT_UNLESS(createNexthop(dropNexthop, dropTunnel) == SAI_STATUS_SUCCESS);
        EXIT_UNLESS(createNexthop(forwardNexthop, forwardTunnel) == SAI_STATUS_SUCCESS);
        EXIT_UNLESS(vppCallsTo("vpp_ipip_tunnel_add").size() == 1);
        EXIT_UNLESS(vppLoopbackAction("ipip0") == 1);

        /* The DROP tunnel's next hop is removed even if VPP doesn't take FORWARD */
        vppMock().loopbackFailures.emplace("ipip0", 0);
        EXIT_UNLESS(remove(SAI_OBJECT_TYPE_NEXT_HOP, dropNexthop) == SAI_STATUS_SUCCESS);
        EXIT_UNLESS(vppCallsTo("vpp_ipip_tunnel_del").empty());
        EXIT_UNLESS(vppLoopbackAction("ipip0") == 1);

        /* and the next sync of the VPP tunnel applies FORWARD */
        vppMock().loopbackFailures.clear();
        EXIT_UNLESS(setLoopbackAction(forwardTunnel, SAI_PACKET_ACTION_FORWARD) == SAI_STATUS_SUCCESS);
        EXIT_UNLESS(vppLoopbackAction("ipip0") == 0);

        _exit(0);
    }, ::testing::ExitedWithCode(0), "");
}

TEST_F(SwitchVppIpIpTest, vppTunnelVppFailsToDeleteKeepsItsAction)
{
    ASSERT_EXIT({
        vppMock().loopbackEnabled = true;

        sai_object_id_t tunnel;
        sai_object_id_t nexthop;
        EXIT_UNLESS(createTunnel(tunnel, {loopbackAction(SAI_PACKET_ACTION_DROP)}) == SAI_STATUS_SUCCESS);
        EXIT_UNLESS(createNexthop(nexthop, tunnel) == SAI_STATUS_SUCCESS);
        EXIT_UNLESS(vppLoopbackAction("ipip0") == 1);

        /* The next hop and the VPP tunnel, up and with DROP, stay */
        vppMock().ipipDelResult = -1;
        EXIT_UNLESS(remove(SAI_OBJECT_TYPE_NEXT_HOP, nexthop) == SAI_STATUS_FAILURE);
        EXIT_UNLESS(vppLoopbackAction("ipip0") == 1);
        EXIT_UNLESS(vppMock().isAdminUp("ipip0"));

        /* so a SET still reaches the VPP tunnel, and a new remove deletes it */
        EXIT_UNLESS(setLoopbackAction(tunnel, SAI_PACKET_ACTION_FORWARD) == SAI_STATUS_SUCCESS);
        EXIT_UNLESS(vppLoopbackAction("ipip0") == 0);

        vppMock().ipipDelResult = 0;
        EXIT_UNLESS(remove(SAI_OBJECT_TYPE_NEXT_HOP, nexthop) == SAI_STATUS_SUCCESS);
        EXIT_UNLESS(vppCallsTo("vpp_ipip_tunnel_del").size() == 2);
        EXIT_UNLESS(vppMock().swifNames.empty());

        _exit(0);
    }, ::testing::ExitedWithCode(0), "");
}

TEST_F(SwitchVppIpIpTest, dropIsBestEffortWithoutIfaceLoopback)
{
    ASSERT_EXIT({
        vppMock().loopbackEnabled = false;

        /* Rejected even with no VPP tunnel to apply it to yet, as for a RIF */
        sai_object_id_t tunnel;
        EXIT_UNLESS(createTunnel(tunnel) == SAI_STATUS_SUCCESS);
        EXIT_UNLESS(setLoopbackAction(tunnel, SAI_PACKET_ACTION_DROP) == SAI_STATUS_NOT_SUPPORTED);
        EXIT_UNLESS(storedLoopbackAction(tunnel) == SAI_PACKET_ACTION_FORWARD);

        /* orchagent creates the tunnel to the peer with DROP whatever the platform supports: it falls back to FORWARD */
        sai_object_id_t peerTunnel;
        sai_object_id_t nexthop;
        EXIT_UNLESS(createTunnel(peerTunnel, {loopbackAction(SAI_PACKET_ACTION_DROP)}) == SAI_STATUS_SUCCESS);
        EXIT_UNLESS(storedLoopbackAction(peerTunnel) == SAI_PACKET_ACTION_FORWARD);
        EXIT_UNLESS(createNexthop(nexthop, peerTunnel) == SAI_STATUS_SUCCESS);
        EXIT_UNLESS(vppCallsTo("vpp_ipip_tunnel_add").size() == 1);

        EXIT_UNLESS(setLoopbackAction(peerTunnel, SAI_PACKET_ACTION_FORWARD) == SAI_STATUS_SUCCESS);
        EXIT_UNLESS(remove(SAI_OBJECT_TYPE_NEXT_HOP, nexthop) == SAI_STATUS_SUCCESS);
        EXIT_UNLESS(vppMock().loopbackCalls == 0);

        _exit(0);
    }, ::testing::ExitedWithCode(0), "");
}

TEST_F(SwitchVppIpIpTest, loopbackCapabilityFollowsIfaceLoopback)
{
    for (bool enabled : {false, true})
    {
        ASSERT_EXIT({
            vppMock().loopbackEnabled = enabled;

            sai_attr_capability_t capability{};
            EXIT_UNLESS(m_sw->queryAttributeCapability(m_switchId, SAI_OBJECT_TYPE_TUNNEL,
                        SAI_TUNNEL_ATTR_LOOPBACK_PACKET_ACTION, &capability) == SAI_STATUS_SUCCESS);
            EXIT_UNLESS(capability.create_implemented == enabled);
            EXIT_UNLESS(capability.set_implemented == enabled);
            EXIT_UNLESS(capability.get_implemented == enabled);

            _exit(0);
        }, ::testing::ExitedWithCode(0), "");
    }
}

TEST_F(SwitchVppIpIpTest, pipeTunnelNexthopSetsEncapTtlOfItsVppTunnel)
{
    ASSERT_EXIT({
        vppMock().enabledFeatures.insert("tunnel-encap-ttl");

        /* As on a dual top-of-rack pair: a decap tunnel with the P2MP term, and the pipe tunnel to the peer */
        sai_object_id_t decapTunnel;
        sai_object_id_t term;
        EXIT_UNLESS(createTunnel(decapTunnel, {encapTtlMode(SAI_TUNNEL_TTL_MODE_PIPE_MODEL)}) == SAI_STATUS_SUCCESS);
        EXIT_UNLESS(createTerm(term, decapTunnel, SAI_TUNNEL_TERM_TABLE_ENTRY_TYPE_P2MP) == SAI_STATUS_SUCCESS);

        sai_object_id_t tunnel;
        sai_object_id_t nexthop;
        EXIT_UNLESS(createTunnel(tunnel, {encapTtlMode(SAI_TUNNEL_TTL_MODE_PIPE_MODEL)}) == SAI_STATUS_SUCCESS);
        EXIT_UNLESS(vppCallsTo("vpp_sonic_ext_tunnel_encap_ttl_set").empty());

        /* The VPP tunnel of the next hop gets the default pipe TTL; the decap term's, which doesn't encap, none */
        EXIT_UNLESS(createNexthop(nexthop, tunnel) == SAI_STATUS_SUCCESS);
        EXIT_UNLESS(vppCallsTo("vpp_ipip_tunnel_add").size() == 2);
        EXIT_UNLESS(vppEncapTtl("ipip1") == 255);
        EXIT_UNLESS(vppEncapTtl("ipip0") == 0);

        /* VPP resets the TTL of the tunnel it deletes */
        EXIT_UNLESS(remove(SAI_OBJECT_TYPE_NEXT_HOP, nexthop) == SAI_STATUS_SUCCESS);
        EXIT_UNLESS(vppCallIndex("vpp_ipip_tunnel_del", "ipip1") >= 0);
        EXIT_UNLESS(vppCallsTo("vpp_sonic_ext_tunnel_encap_ttl_set").size() == 1);

        /* so the next tunnel, which takes the same sw_if_index, needs it again */
        EXIT_UNLESS(createNexthop(nexthop, tunnel) == SAI_STATUS_SUCCESS);
        EXIT_UNLESS(vppEncapTtl("ipip1") == 255);
        EXIT_UNLESS(vppCallsTo("vpp_sonic_ext_tunnel_encap_ttl_set").size() == 2);

        _exit(0);
    }, ::testing::ExitedWithCode(0), "");
}

TEST_F(SwitchVppIpIpTest, encapTtlFollowsTtlModeAndValue)
{
    ASSERT_EXIT({
        vppMock().enabledFeatures.insert("tunnel-encap-ttl");

        /* Pipe model with a TTL */
        sai_object_id_t tunnel;
        sai_object_id_t nexthop;
        EXIT_UNLESS(createTunnel(tunnel, {encapTtlMode(SAI_TUNNEL_TTL_MODE_PIPE_MODEL), encapTtlVal(64)}) == SAI_STATUS_SUCCESS);
        EXIT_UNLESS(createNexthop(nexthop, tunnel) == SAI_STATUS_SUCCESS);
        EXIT_UNLESS(vppEncapTtl("ipip0") == 64);

        /* The uniform model, set or the SAI default, copies the inner TTL with the VPP tunnel flags instead */
        sai_object_id_t uniformTunnel;
        sai_object_id_t uniformNexthop;
        EXIT_UNLESS(createTunnel(uniformTunnel, {encapTtlMode(SAI_TUNNEL_TTL_MODE_UNIFORM_MODEL)}) == SAI_STATUS_SUCCESS);
        EXIT_UNLESS(createNexthop(uniformNexthop, uniformTunnel, OTHER_PEER_IP) == SAI_STATUS_SUCCESS);

        sai_object_id_t defaultTunnel;
        sai_object_id_t defaultNexthop;
        EXIT_UNLESS(createTunnel(defaultTunnel) == SAI_STATUS_SUCCESS);
        EXIT_UNLESS(createNexthop(defaultNexthop, defaultTunnel, "10.1.0.35") == SAI_STATUS_SUCCESS);

        EXIT_UNLESS(vppCallsTo("vpp_ipip_tunnel_add").size() == 3);
        EXIT_UNLESS(vppCallsTo("vpp_sonic_ext_tunnel_encap_ttl_set").size() == 1);
        EXIT_UNLESS(vppMock().encapTtls.size() == 1);
        EXIT_UNLESS(!vppCopiesInnerTtl("ipip0"));
        EXIT_UNLESS(vppCopiesInnerTtl("ipip1"));
        EXIT_UNLESS(vppCopiesInnerTtl("ipip2"));

        /* The plugin takes TTL 0 as none */
        sai_object_id_t zeroTunnel;
        EXIT_UNLESS(createTunnel(zeroTunnel, {encapTtlMode(SAI_TUNNEL_TTL_MODE_PIPE_MODEL), encapTtlVal(0)}) == SAI_STATUS_NOT_SUPPORTED);

        _exit(0);
    }, ::testing::ExitedWithCode(0), "");
}

TEST_F(SwitchVppIpIpTest, nexthopsOfVppTunnelAgreeOnEncapTtl)
{
    ASSERT_EXIT({
        vppMock().enabledFeatures.insert("tunnel-encap-ttl");

        /* A P2P decap term creates the VPP tunnel to the peer, which next hops of pipe tunnels then use. Its
         * tunnel is in the uniform model by default, so the VPP tunnel copies the inner TTL */
        sai_object_id_t decapTunnel;
        sai_object_id_t term;
        EXIT_UNLESS(createTunnel(decapTunnel) == SAI_STATUS_SUCCESS);
        EXIT_UNLESS(createTerm(term, decapTunnel) == SAI_STATUS_SUCCESS);
        EXIT_UNLESS(vppCopiesInnerTtl("ipip0"));

        sai_object_id_t tunnel;
        sai_object_id_t sameTtlTunnel;
        sai_object_id_t otherTtlTunnel;
        sai_object_id_t uniformTunnel;
        EXIT_UNLESS(createTunnel(tunnel, {encapTtlMode(SAI_TUNNEL_TTL_MODE_PIPE_MODEL), encapTtlVal(64)}) == SAI_STATUS_SUCCESS);
        EXIT_UNLESS(createTunnel(sameTtlTunnel, {encapTtlMode(SAI_TUNNEL_TTL_MODE_PIPE_MODEL), encapTtlVal(64)}) == SAI_STATUS_SUCCESS);
        EXIT_UNLESS(createTunnel(otherTtlTunnel, {encapTtlMode(SAI_TUNNEL_TTL_MODE_PIPE_MODEL), encapTtlVal(128)}) == SAI_STATUS_SUCCESS);
        EXIT_UNLESS(createTunnel(uniformTunnel, {encapTtlMode(SAI_TUNNEL_TTL_MODE_UNIFORM_MODEL)}) == SAI_STATUS_SUCCESS);

        sai_object_id_t nexthop;
        sai_object_id_t sameTtlNexthop;
        sai_object_id_t otherTtlNexthop;
        sai_object_id_t uniformNexthop;
        EXIT_UNLESS(createNexthop(nexthop, tunnel) == SAI_STATUS_SUCCESS);
        EXIT_UNLESS(vppEncapTtl("ipip0") == 64);

        /* The plugin gives the whole VPP tunnel the TTL: a next hop with another one can't use it, nor can a
         * uniform one, though the VPP tunnel copies the inner TTL */
        EXIT_UNLESS(createNexthop(otherTtlNexthop, otherTtlTunnel) == SAI_STATUS_NOT_SUPPORTED);
        EXIT_UNLESS(createNexthop(uniformNexthop, uniformTunnel) == SAI_STATUS_NOT_SUPPORTED);
        EXIT_UNLESS(vppEncapTtl("ipip0") == 64);
        EXIT_UNLESS(createNexthop(sameTtlNexthop, sameTtlTunnel) == SAI_STATUS_SUCCESS);
        EXIT_UNLESS(vppCallsTo("vpp_ipip_tunnel_add").size() == 1);
        EXIT_UNLESS(vppCallsTo("vpp_sonic_ext_tunnel_encap_ttl_set").size() == 1);

        /* nor can a SET give the next hops of one of the tunnels there another TTL */
        EXIT_UNLESS(setEncapTtl(tunnel, 128) == SAI_STATUS_NOT_SUPPORTED);
        EXIT_UNLESS(storedEncapTtl(tunnel) == 64);
        EXIT_UNLESS(vppEncapTtl("ipip0") == 64);

        /* once they are the only ones there, it can */
        EXIT_UNLESS(remove(SAI_OBJECT_TYPE_NEXT_HOP, sameTtlNexthop) == SAI_STATUS_SUCCESS);
        EXIT_UNLESS(setEncapTtl(tunnel, 128) == SAI_STATUS_SUCCESS);
        EXIT_UNLESS(vppEncapTtl("ipip0") == 128);
        EXIT_UNLESS(createNexthop(otherTtlNexthop, otherTtlTunnel) == SAI_STATUS_SUCCESS);

        /* The decap term keeps the VPP tunnel, which encapsulates nothing then: it loses the TTL */
        EXIT_UNLESS(remove(SAI_OBJECT_TYPE_NEXT_HOP, nexthop) == SAI_STATUS_SUCCESS);
        EXIT_UNLESS(vppEncapTtl("ipip0") == 128);
        EXIT_UNLESS(remove(SAI_OBJECT_TYPE_NEXT_HOP, otherTtlNexthop) == SAI_STATUS_SUCCESS);
        EXIT_UNLESS(vppCallsTo("vpp_ipip_tunnel_del").empty());
        EXIT_UNLESS(vppMock().callsTo("vpp_sonic_ext_tunnel_encap_ttl_set", "ipip0").back().sub_id == 0);
        EXIT_UNLESS(vppEncapTtl("ipip0") == 0);

        /* and takes a uniform next hop, as it copies the inner TTL */
        EXIT_UNLESS(createNexthop(uniformNexthop, uniformTunnel) == SAI_STATUS_SUCCESS);
        EXIT_UNLESS(remove(SAI_OBJECT_TYPE_NEXT_HOP, uniformNexthop) == SAI_STATUS_SUCCESS);

        /* The rejected next hops hold no reference to the VPP tunnel, so the term's removal deletes it */
        EXIT_UNLESS(remove(SAI_OBJECT_TYPE_TUNNEL_TERM_TABLE_ENTRY, term) == SAI_STATUS_SUCCESS);
        EXIT_UNLESS(vppCallIndex("vpp_ipip_tunnel_del", "ipip0") >= 0);

        _exit(0);
    }, ::testing::ExitedWithCode(0), "");
}

TEST_F(SwitchVppIpIpTest, uniformAndPipeNexthopsCannotShareVppTunnel)
{
    ASSERT_EXIT({
        vppMock().enabledFeatures.insert("tunnel-encap-ttl");

        sai_object_id_t uniformTunnel;
        sai_object_id_t pipeTunnel;
        EXIT_UNLESS(createTunnel(uniformTunnel) == SAI_STATUS_SUCCESS);
        EXIT_UNLESS(createTunnel(pipeTunnel, {encapTtlMode(SAI_TUNNEL_TTL_MODE_PIPE_MODEL)}) == SAI_STATUS_SUCCESS);

        /* The pipe TTL would replace the inner TTL the packets of a uniform next hop take */
        sai_object_id_t uniformNexthop;
        sai_object_id_t pipeNexthop;
        EXIT_UNLESS(createNexthop(uniformNexthop, uniformTunnel) == SAI_STATUS_SUCCESS);
        EXIT_UNLESS(createNexthop(pipeNexthop, pipeTunnel) == SAI_STATUS_NOT_SUPPORTED);
        EXIT_UNLESS(vppCallsTo("vpp_sonic_ext_tunnel_encap_ttl_set").empty());

        /* Uniform next hops share it, and a uniform tunnel has no TTL, whatever its value */
        sai_object_id_t otherUniformTunnel;
        sai_object_id_t otherUniformNexthop;
        EXIT_UNLESS(createTunnel(otherUniformTunnel, {encapTtlMode(SAI_TUNNEL_TTL_MODE_UNIFORM_MODEL)}) == SAI_STATUS_SUCCESS);
        EXIT_UNLESS(createNexthop(otherUniformNexthop, otherUniformTunnel) == SAI_STATUS_SUCCESS);
        EXIT_UNLESS(setEncapTtl(uniformTunnel, 64) == SAI_STATUS_SUCCESS);
        EXIT_UNLESS(vppCallsTo("vpp_sonic_ext_tunnel_encap_ttl_set").empty());

        /* The other way around, on the VPP tunnel to another peer */
        sai_object_id_t peerPipeNexthop;
        sai_object_id_t peerUniformNexthop;
        EXIT_UNLESS(createNexthop(peerPipeNexthop, pipeTunnel, OTHER_PEER_IP) == SAI_STATUS_SUCCESS);
        EXIT_UNLESS(vppEncapTtl("ipip1") == 255);
        EXIT_UNLESS(createNexthop(peerUniformNexthop, uniformTunnel, OTHER_PEER_IP) == SAI_STATUS_NOT_SUPPORTED);
        EXIT_UNLESS(vppEncapTtl("ipip1") == 255);
        EXIT_UNLESS(vppCallsTo("vpp_ipip_tunnel_add").size() == 2);

        _exit(0);
    }, ::testing::ExitedWithCode(0), "");
}

TEST_F(SwitchVppIpIpTest, uniformNexthopNeedsVppTunnelThatCopiesInnerTtl)
{
    ASSERT_EXIT({
        vppMock().enabledFeatures.insert("tunnel-encap-ttl");

        /* The next hop of a pipe tunnel creates the VPP tunnel to the peer, which a P2P decap term then uses too */
        sai_object_id_t pipeTunnel;
        sai_object_id_t pipeNexthop;
        EXIT_UNLESS(createTunnel(pipeTunnel, {encapTtlMode(SAI_TUNNEL_TTL_MODE_PIPE_MODEL)}) == SAI_STATUS_SUCCESS);
        EXIT_UNLESS(createNexthop(pipeNexthop, pipeTunnel) == SAI_STATUS_SUCCESS);
        EXIT_UNLESS(!vppCopiesInnerTtl("ipip0"));

        sai_object_id_t decapTunnel;
        sai_object_id_t term;
        EXIT_UNLESS(createTunnel(decapTunnel) == SAI_STATUS_SUCCESS);
        EXIT_UNLESS(createTerm(term, decapTunnel) == SAI_STATUS_SUCCESS);
        EXIT_UNLESS(vppCallsTo("vpp_ipip_tunnel_add").size() == 1);

        /* The term keeps it once the next hop goes: it loses the TTL, and still doesn't copy the inner one */
        EXIT_UNLESS(remove(SAI_OBJECT_TYPE_NEXT_HOP, pipeNexthop) == SAI_STATUS_SUCCESS);
        EXIT_UNLESS(vppCallsTo("vpp_ipip_tunnel_del").empty());
        EXIT_UNLESS(vppEncapTtl("ipip0") == 0);

        /* so no next hop in the uniform model, set or the SAI default, can use it */
        sai_object_id_t uniformTunnel;
        sai_object_id_t defaultTunnel;
        sai_object_id_t nexthop;
        EXIT_UNLESS(createTunnel(uniformTunnel, {encapTtlMode(SAI_TUNNEL_TTL_MODE_UNIFORM_MODEL)}) == SAI_STATUS_SUCCESS);
        EXIT_UNLESS(createTunnel(defaultTunnel) == SAI_STATUS_SUCCESS);
        EXIT_UNLESS(createNexthop(nexthop, uniformTunnel) == SAI_STATUS_NOT_SUPPORTED);
        EXIT_UNLESS(createNexthop(nexthop, defaultTunnel) == SAI_STATUS_NOT_SUPPORTED);

        /* A pipe one can, as the plugin gives it its TTL */
        EXIT_UNLESS(createNexthop(pipeNexthop, pipeTunnel) == SAI_STATUS_SUCCESS);
        EXIT_UNLESS(vppEncapTtl("ipip0") == 255);

        /* The rejected next hops hold no reference to the VPP tunnel */
        EXIT_UNLESS(remove(SAI_OBJECT_TYPE_NEXT_HOP, pipeNexthop) == SAI_STATUS_SUCCESS);
        EXIT_UNLESS(remove(SAI_OBJECT_TYPE_TUNNEL_TERM_TABLE_ENTRY, term) == SAI_STATUS_SUCCESS);
        EXIT_UNLESS(vppCallIndex("vpp_ipip_tunnel_del", "ipip0") >= 0);

        _exit(0);
    }, ::testing::ExitedWithCode(0), "");
}

TEST_F(SwitchVppIpIpTest, setEncapTtlAppliesAndKeepsPreviousOnFailure)
{
    ASSERT_EXIT({
        vppMock().enabledFeatures.insert("tunnel-encap-ttl");

        /* The VPP tunnel doesn't take the TTL, but the next hop is created: it's best effort */
        vppMock().encapTtlFailures.emplace("ipip0", 255);
        sai_object_id_t tunnel;
        sai_object_id_t nexthop;
        EXIT_UNLESS(createTunnel(tunnel, {encapTtlMode(SAI_TUNNEL_TTL_MODE_PIPE_MODEL)}) == SAI_STATUS_SUCCESS);
        EXIT_UNLESS(createNexthop(nexthop, tunnel) == SAI_STATUS_SUCCESS);
        EXIT_UNLESS(vppEncapTtl("ipip0") == 0);

        /* and the next sync of the VPP tunnel applies it */
        vppMock().encapTtlFailures.clear();
        EXIT_UNLESS(setEncapTtl(tunnel, 255) == SAI_STATUS_SUCCESS);
        EXIT_UNLESS(vppEncapTtl("ipip0") == 255);

        EXIT_UNLESS(setEncapTtl(tunnel, 128) == SAI_STATUS_SUCCESS);
        EXIT_UNLESS(storedEncapTtl(tunnel) == 128);
        EXIT_UNLESS(vppEncapTtl("ipip0") == 128);

        /* A TTL VPP fails to take is not stored */
        vppMock().encapTtlFailures.emplace("ipip0", 200);
        EXIT_UNLESS(setEncapTtl(tunnel, 200) == SAI_STATUS_FAILURE);
        EXIT_UNLESS(storedEncapTtl(tunnel) == 128);
        EXIT_UNLESS(vppEncapTtl("ipip0") == 128);

        /* nor is TTL 0, which the plugin takes as none */
        EXIT_UNLESS(setEncapTtl(tunnel, 0) == SAI_STATUS_NOT_SUPPORTED);
        EXIT_UNLESS(storedEncapTtl(tunnel) == 128);
        EXIT_UNLESS(vppEncapTtl("ipip0") == 128);

        _exit(0);
    }, ::testing::ExitedWithCode(0), "");
}

TEST_F(SwitchVppIpIpTest, encapTtlNeedsTunnelEncapTtlFeature)
{
    for (bool enabled : {false, true})
    {
        ASSERT_EXIT({
            if (enabled)
            {
                vppMock().enabledFeatures.insert("tunnel-encap-ttl");
            }

            sai_attr_capability_t capability{};
            EXIT_UNLESS(m_sw->queryAttributeCapability(m_switchId, SAI_OBJECT_TYPE_TUNNEL,
                        SAI_TUNNEL_ATTR_ENCAP_TTL_VAL, &capability) == SAI_STATUS_SUCCESS);
            EXIT_UNLESS(capability.create_implemented == enabled);
            EXIT_UNLESS(capability.set_implemented == enabled);
            EXIT_UNLESS(capability.get_implemented == enabled);

            /* orchagent creates the tunnel to the peer with the pipe model whatever the platform supports */
            sai_object_id_t tunnel;
            sai_object_id_t nexthop;
            EXIT_UNLESS(createTunnel(tunnel, {encapTtlMode(SAI_TUNNEL_TTL_MODE_PIPE_MODEL)}) == SAI_STATUS_SUCCESS);
            EXIT_UNLESS(createNexthop(nexthop, tunnel) == SAI_STATUS_SUCCESS);
            EXIT_UNLESS(vppEncapTtl("ipip0") == (enabled ? 255 : 0));
            EXIT_UNLESS(vppCallsTo("vpp_sonic_ext_tunnel_encap_ttl_set").size() == (enabled ? 1u : 0u));

            EXIT_UNLESS(setEncapTtl(tunnel, 64) == (enabled ? SAI_STATUS_SUCCESS : SAI_STATUS_NOT_SUPPORTED));
            EXIT_UNLESS(storedEncapTtl(tunnel) == (enabled ? 64 : -1));

            /* With or without the feature, VPP can't give each next hop on a VPP tunnel its own TTL */
            sai_object_id_t uniformTunnel;
            sai_object_id_t uniformNexthop;
            EXIT_UNLESS(createTunnel(uniformTunnel) == SAI_STATUS_SUCCESS);
            EXIT_UNLESS(createNexthop(uniformNexthop, uniformTunnel) == SAI_STATUS_NOT_SUPPORTED);

            sai_object_id_t otherTtlTunnel;
            sai_object_id_t otherTtlNexthop;
            EXIT_UNLESS(createTunnel(otherTtlTunnel, {encapTtlMode(SAI_TUNNEL_TTL_MODE_PIPE_MODEL), encapTtlVal(100)}) == SAI_STATUS_SUCCESS);
            EXIT_UNLESS(createNexthop(otherTtlNexthop, otherTtlTunnel) == SAI_STATUS_NOT_SUPPORTED);

            _exit(0);
        }, ::testing::ExitedWithCode(0), "");
    }
}

TEST_F(SwitchVppIpIpTest, encapTtlModeCannotChange)
{
    ASSERT_EXIT({
        vppMock().enabledFeatures.insert("tunnel-encap-ttl");

        sai_object_id_t tunnel;
        sai_object_id_t nexthop;
        EXIT_UNLESS(createTunnel(tunnel, {encapTtlMode(SAI_TUNNEL_TTL_MODE_PIPE_MODEL)}) == SAI_STATUS_SUCCESS);
        EXIT_UNLESS(createNexthop(nexthop, tunnel) == SAI_STATUS_SUCCESS);
        EXIT_UNLESS(vppEncapTtl("ipip0") == 255);

        /* VPP takes the model when it creates the VPP tunnel: a change is rejected, the model the tunnel has is taken */
        EXIT_UNLESS(setEncapTtlMode(tunnel, SAI_TUNNEL_TTL_MODE_UNIFORM_MODEL) == SAI_STATUS_NOT_SUPPORTED);
        EXIT_UNLESS(storedEncapTtlMode(tunnel) == SAI_TUNNEL_TTL_MODE_PIPE_MODEL);
        EXIT_UNLESS(vppEncapTtl("ipip0") == 255);
        EXIT_UNLESS(setEncapTtlMode(tunnel, SAI_TUNNEL_TTL_MODE_PIPE_MODEL) == SAI_STATUS_SUCCESS);

        /* also for the uniform model, the SAI default */
        sai_object_id_t uniformTunnel;
        EXIT_UNLESS(createTunnel(uniformTunnel) == SAI_STATUS_SUCCESS);
        EXIT_UNLESS(setEncapTtlMode(uniformTunnel, SAI_TUNNEL_TTL_MODE_PIPE_MODEL) == SAI_STATUS_NOT_SUPPORTED);
        EXIT_UNLESS(setEncapTtlMode(uniformTunnel, SAI_TUNNEL_TTL_MODE_UNIFORM_MODEL) == SAI_STATUS_SUCCESS);
        EXIT_UNLESS(storedEncapTtlMode(uniformTunnel) == SAI_TUNNEL_TTL_MODE_UNIFORM_MODEL);

        sai_attr_capability_t capability{};
        EXIT_UNLESS(m_sw->queryAttributeCapability(m_switchId, SAI_OBJECT_TYPE_TUNNEL,
                    SAI_TUNNEL_ATTR_ENCAP_TTL_MODE, &capability) == SAI_STATUS_SUCCESS);
        EXIT_UNLESS(capability.create_implemented && !capability.set_implemented && capability.get_implemented);

        _exit(0);
    }, ::testing::ExitedWithCode(0), "");
}

/*
 * MP2MP terms: subnet decap of the packets to a VLAN subnet, or a VIP within
 * it, from the subnet decap source prefix. Each is a sonic_ext subnet decap
 * entry on a decap-only MP2P VPP tunnel the terms of an address family share.
 */
namespace
{
    // TUNNEL_API_ENCAP_DECAP_FLAG_DECAP_COPY_ECN
    const uint8_t DECAP_COPY_ECN = 0x10;

    sai_attribute_t decapEcnCopyFromOuter()
    {
        SWSS_LOG_ENTER();

        sai_attribute_t attr{};
        attr.id = SAI_TUNNEL_ATTR_DECAP_ECN_MODE;
        attr.value.s32 = SAI_TUNNEL_DECAP_ECN_MODE_COPY_FROM_OUTER;

        return attr;
    }
}

TEST_F(SwitchVppIpIpTest, mp2mpTermsShareDecapTunnel)
{
    sai_object_id_t tunnel;
    ASSERT_EQ(SAI_STATUS_SUCCESS, createTunnel(tunnel, {decapEcnCopyFromOuter()}));

    /* The VLAN subnet, then a VIP within it */
    sai_object_id_t vlanTerm;
    sai_object_id_t vipTerm;
    ASSERT_EQ(SAI_STATUS_SUCCESS, createSubnetTerm(vlanTerm, tunnel,
                "192.168.0.0", "255.255.248.0", "20.20.20.0", "255.255.255.0"));
    ASSERT_EQ(SAI_STATUS_SUCCESS, createSubnetTerm(vipTerm, tunnel,
                "192.168.1.0", "255.255.255.0", "20.20.20.0", "255.255.255.0"));

    auto adds = vppCallsTo("vpp_ipip_tunnel_add");
    ASSERT_EQ(1u, adds.size());
    EXPECT_EQ(static_cast<uint32_t>(IpIpTunnelVPPData::TUNNEL_API_MODE_MP2P), adds[0].sub_id);
    uint32_t decapTunnel = adds[0].id;

    /* Only the ECN copy of the tunnel's flags means anything to a decap */
    EXPECT_EQ(std::make_pair(decapTunnel, DECAP_COPY_ECN), vppSubnetDecap("192.168.0.0/21", "20.20.20.0/24"));
    EXPECT_EQ(std::make_pair(decapTunnel, DECAP_COPY_ECN), vppSubnetDecap("192.168.1.0/24", "20.20.20.0/24"));
    EXPECT_EQ(2u, vppMock().subnetDecaps.size());

    /* The decap tunnel stays while a term uses it */
    ASSERT_EQ(SAI_STATUS_SUCCESS, remove(SAI_OBJECT_TYPE_TUNNEL_TERM_TABLE_ENTRY, vipTerm));
    EXPECT_EQ(~0u, vppSubnetDecap("192.168.1.0/24", "20.20.20.0/24").first);
    EXPECT_EQ(1u, vppMock().subnetDecaps.size());
    EXPECT_TRUE(vppCallsTo("vpp_ipip_tunnel_del").empty());

    ASSERT_EQ(SAI_STATUS_SUCCESS, remove(SAI_OBJECT_TYPE_TUNNEL_TERM_TABLE_ENTRY, vlanTerm));
    EXPECT_TRUE(vppMock().subnetDecaps.empty());
    auto dels = vppCallsTo("vpp_ipip_tunnel_del");
    ASSERT_EQ(1u, dels.size());
    EXPECT_EQ(decapTunnel, dels[0].id);

    /* The entry goes before the tunnel it is received on */
    ASSERT_FALSE(vppMock().subnetDecapCalls.empty());
    EXPECT_FALSE(vppMock().subnetDecapCalls.back().isAdd);
}

TEST_F(SwitchVppIpIpTest, mp2mpTermsOfEachFamilyHaveTheirDecapTunnel)
{
    sai_object_id_t tunnel;
    ASSERT_EQ(SAI_STATUS_SUCCESS, createTunnel(tunnel));

    sai_object_id_t v4Term;
    sai_object_id_t v6Term;
    ASSERT_EQ(SAI_STATUS_SUCCESS, createSubnetTerm(v4Term, tunnel,
                "192.168.0.0", "255.255.248.0", "20.20.20.0", "255.255.255.0"));
    ASSERT_EQ(SAI_STATUS_SUCCESS, createSubnetTerm(v6Term, tunnel,
                "fc02:1000::", "ffff:ffff:ffff:ffff::", "fc01::", "ffff:ffff:ffff:ffff:ffff:ffff:ffff:ff00"));

    auto adds = vppCallsTo("vpp_ipip_tunnel_add");
    ASSERT_EQ(2u, adds.size());
    EXPECT_NE(adds[0].id, adds[1].id);

    /* Without ECN copy_from_outer, the tunnel's decap flags are none */
    EXPECT_EQ(std::make_pair(adds[0].id, uint8_t(0)), vppSubnetDecap("192.168.0.0/21", "20.20.20.0/24"));
    EXPECT_EQ(std::make_pair(adds[1].id, uint8_t(0)), vppSubnetDecap("fc02:1000::/64", "fc01::/120"));

    ASSERT_EQ(SAI_STATUS_SUCCESS, remove(SAI_OBJECT_TYPE_TUNNEL_TERM_TABLE_ENTRY, v6Term));
    ASSERT_EQ(SAI_STATUS_SUCCESS, remove(SAI_OBJECT_TYPE_TUNNEL_TERM_TABLE_ENTRY, v4Term));
    EXPECT_TRUE(vppMock().subnetDecaps.empty());
    EXPECT_EQ(2u, vppCallsTo("vpp_ipip_tunnel_del").size());
}

TEST_F(SwitchVppIpIpTest, mp2mpTermDoesNotShareVppTunnelOfP2mpTerm)
{
    sai_object_id_t tunnel;
    sai_object_id_t p2mpTerm;
    sai_object_id_t subnetTerm;
    ASSERT_EQ(SAI_STATUS_SUCCESS, createTunnel(tunnel));
    ASSERT_EQ(SAI_STATUS_SUCCESS, createTerm(p2mpTerm, tunnel, SAI_TUNNEL_TERM_TABLE_ENTRY_TYPE_P2MP));
    ASSERT_EQ(SAI_STATUS_SUCCESS, createSubnetTerm(subnetTerm, tunnel,
                "192.168.0.0", "255.255.248.0", "20.20.20.0", "255.255.255.0"));

    auto adds = vppCallsTo("vpp_ipip_tunnel_add");
    ASSERT_EQ(2u, adds.size());
    EXPECT_EQ(adds[1].id, vppSubnetDecap("192.168.0.0/21", "20.20.20.0/24").first);

    /* Removing the subnet decap leaves the P2MP term's tunnel */
    ASSERT_EQ(SAI_STATUS_SUCCESS, remove(SAI_OBJECT_TYPE_TUNNEL_TERM_TABLE_ENTRY, subnetTerm));
    auto dels = vppCallsTo("vpp_ipip_tunnel_del");
    ASSERT_EQ(1u, dels.size());
    EXPECT_EQ(adds[1].id, dels[0].id);
}

TEST_F(SwitchVppIpIpTest, mp2mpTermNeedsPrefixesOfOneFamily)
{
    sai_object_id_t tunnel;
    sai_object_id_t term;
    ASSERT_EQ(SAI_STATUS_SUCCESS, createTunnel(tunnel));

    EXPECT_EQ(SAI_STATUS_MANDATORY_ATTRIBUTE_MISSING, createSubnetTerm(term, tunnel,
                "192.168.0.0", "", "20.20.20.0", "255.255.255.0"));
    EXPECT_EQ(SAI_STATUS_MANDATORY_ATTRIBUTE_MISSING, createSubnetTerm(term, tunnel,
                "192.168.0.0", "255.255.248.0", "20.20.20.0", ""));
    /* A mask that is not contiguous */
    EXPECT_EQ(SAI_STATUS_INVALID_PARAMETER, createSubnetTerm(term, tunnel,
                "192.168.0.0", "255.0.255.0", "20.20.20.0", "255.255.255.0"));
    EXPECT_EQ(SAI_STATUS_INVALID_PARAMETER, createSubnetTerm(term, tunnel,
                "fc02:1000::", "ffff:ff00:ffff::", "fc01::", "ffff::"));
    /* A mask of the other family, and a source of the other family */
    EXPECT_EQ(SAI_STATUS_INVALID_PARAMETER, createSubnetTerm(term, tunnel,
                "192.168.0.0", "ffff::", "20.20.20.0", "255.255.255.0"));
    EXPECT_EQ(SAI_STATUS_INVALID_PARAMETER, createSubnetTerm(term, tunnel,
                "192.168.0.0", "255.255.248.0", "fc01::", "ffff::"));

    EXPECT_TRUE(vppCallsTo("vpp_ipip_tunnel_add").empty());
    EXPECT_TRUE(vppMock().subnetDecapCalls.empty());
}

TEST_F(SwitchVppIpIpTest, failedMp2mpTermLeavesNoDecapTunnel)
{
    sai_object_id_t tunnel;
    sai_object_id_t term;
    ASSERT_EQ(SAI_STATUS_SUCCESS, createTunnel(tunnel));

    vppMock().subnetDecapFailures.insert("0 192.168.0.0/21 20.20.20.0/24");
    EXPECT_EQ(SAI_STATUS_FAILURE, createSubnetTerm(term, tunnel,
                "192.168.0.0", "255.255.248.0", "20.20.20.0", "255.255.255.0"));
    auto adds = vppCallsTo("vpp_ipip_tunnel_add");
    ASSERT_EQ(1u, adds.size());
    auto dels = vppCallsTo("vpp_ipip_tunnel_del");
    ASSERT_EQ(1u, dels.size());
    EXPECT_EQ(adds[0].id, dels[0].id);
    EXPECT_TRUE(vppMock().subnetDecaps.empty());

    /* The term can be created afresh */
    vppMock().subnetDecapFailures.clear();
    ASSERT_EQ(SAI_STATUS_SUCCESS, createSubnetTerm(term, tunnel,
                "192.168.0.0", "255.255.248.0", "20.20.20.0", "255.255.255.0"));
    EXPECT_EQ(2u, vppCallsTo("vpp_ipip_tunnel_add").size());
    EXPECT_EQ(1u, vppMock().subnetDecaps.size());
}

TEST_F(SwitchVppIpIpTest, failedMp2mpTermKeepsDecapTunnelOfOtherTerms)
{
    sai_object_id_t tunnel;
    sai_object_id_t vlanTerm;
    sai_object_id_t vipTerm;
    ASSERT_EQ(SAI_STATUS_SUCCESS, createTunnel(tunnel));
    ASSERT_EQ(SAI_STATUS_SUCCESS, createSubnetTerm(vlanTerm, tunnel,
                "192.168.0.0", "255.255.248.0", "20.20.20.0", "255.255.255.0"));

    vppMock().subnetDecapFailures.insert("0 192.168.1.0/24 20.20.20.0/24");
    EXPECT_EQ(SAI_STATUS_FAILURE, createSubnetTerm(vipTerm, tunnel,
                "192.168.1.0", "255.255.255.0", "20.20.20.0", "255.255.255.0"));
    EXPECT_TRUE(vppCallsTo("vpp_ipip_tunnel_del").empty());
    EXPECT_EQ(1u, vppMock().subnetDecaps.size());

    /* The reference the failed term took is released */
    ASSERT_EQ(SAI_STATUS_SUCCESS, remove(SAI_OBJECT_TYPE_TUNNEL_TERM_TABLE_ENTRY, vlanTerm));
    EXPECT_EQ(1u, vppCallsTo("vpp_ipip_tunnel_del").size());
}

TEST_F(SwitchVppIpIpTest, mp2mpTermNeedsSubnetDecapApi)
{
    sai_object_id_t tunnel;
    sai_object_id_t term;
    ASSERT_EQ(SAI_STATUS_SUCCESS, createTunnel(tunnel));

    vppMock().subnetDecapSupported = false;
    EXPECT_EQ(SAI_STATUS_NOT_SUPPORTED, createSubnetTerm(term, tunnel,
                "192.168.0.0", "255.255.248.0", "20.20.20.0", "255.255.255.0"));
    EXPECT_TRUE(vppCallsTo("vpp_ipip_tunnel_add").empty());
}

/* The feature state is kept process-wide, so the case runs as a death test */
TEST_F(SwitchVppIpIpTest, mp2mpTermNeedsSubnetDecapFeature)
{
    ASSERT_EXIT({
        vppMock().enabledFeatures.erase("subnet-decap");

        sai_object_id_t tunnel;
        sai_object_id_t term;
        EXIT_UNLESS(createTunnel(tunnel) == SAI_STATUS_SUCCESS);
        EXIT_UNLESS(createSubnetTerm(term, tunnel,
                    "192.168.0.0", "255.255.248.0", "20.20.20.0", "255.255.255.0") == SAI_STATUS_NOT_SUPPORTED);
        EXIT_UNLESS(vppCallsTo("vpp_ipip_tunnel_add").empty());
        EXIT_UNLESS(vppMock().subnetDecapCalls.empty());

        _exit(0);
    }, ::testing::ExitedWithCode(0), "");
}

TEST_F(SwitchVppIpIpTest, failedMp2mpTermRemoveKeepsEntry)
{
    sai_object_id_t tunnel;
    sai_object_id_t term;
    ASSERT_EQ(SAI_STATUS_SUCCESS, createTunnel(tunnel));
    ASSERT_EQ(SAI_STATUS_SUCCESS, createSubnetTerm(term, tunnel,
                "192.168.0.0", "255.255.248.0", "20.20.20.0", "255.255.255.0"));
    uint32_t decapTunnel = vppSubnetDecap("192.168.0.0/21", "20.20.20.0/24").first;

    /* VPP keeps the decap tunnel, so the entry is put back on it */
    vppMock().ipipDelResult = -1;
    EXPECT_NE(SAI_STATUS_SUCCESS, remove(SAI_OBJECT_TYPE_TUNNEL_TERM_TABLE_ENTRY, term));
    EXPECT_EQ(decapTunnel, vppSubnetDecap("192.168.0.0/21", "20.20.20.0/24").first);

    vppMock().ipipDelResult = 0;
    ASSERT_EQ(SAI_STATUS_SUCCESS, remove(SAI_OBJECT_TYPE_TUNNEL_TERM_TABLE_ENTRY, term));
    EXPECT_TRUE(vppMock().subnetDecaps.empty());
}

TEST_F(SwitchVppIpIpTest, p2mpTermWinsOverMp2mpTermItOverlaps)
{
    sai_object_id_t tunnel;
    sai_object_id_t p2mpTerm;
    sai_object_id_t subnetTerm;
    ASSERT_EQ(SAI_STATUS_SUCCESS, createTunnel(tunnel, {decapEcnCopyFromOuter()}));
    ASSERT_EQ(SAI_STATUS_SUCCESS, createTerm(p2mpTerm, tunnel, SAI_TUNNEL_TERM_TABLE_ENTRY_TYPE_P2MP));
    ASSERT_EQ(SAI_STATUS_SUCCESS, createSubnetTerm(subnetTerm, tunnel,
                "10.1.0.0", "255.255.255.0", "20.20.20.0", "255.255.255.0"));

    auto adds = vppCallsTo("vpp_ipip_tunnel_add");
    ASSERT_EQ(2u, adds.size());
    uint32_t p2mpTunnel = adds[0].id;
    uint32_t decapTunnel = adds[1].id;

    /* The P2MP term's address, from the MP2MP term's sources, goes to its own tunnel */
    EXPECT_EQ(std::make_pair(p2mpTunnel, DECAP_COPY_ECN), vppSubnetDecap("10.1.0.32/32", "20.20.20.0/24"));
    EXPECT_EQ(decapTunnel, vppSubnetDecap("10.1.0.0/24", "20.20.20.0/24").first);
    EXPECT_EQ(2u, vppMock().subnetDecaps.size());

    ASSERT_EQ(SAI_STATUS_SUCCESS, remove(SAI_OBJECT_TYPE_TUNNEL_TERM_TABLE_ENTRY, subnetTerm));
    EXPECT_TRUE(vppMock().subnetDecaps.empty());
    auto dels = vppCallsTo("vpp_ipip_tunnel_del");
    ASSERT_EQ(1u, dels.size());
    EXPECT_EQ(decapTunnel, dels[0].id);
}

TEST_F(SwitchVppIpIpTest, p2mpTermCreatedAfterMp2mpTermStillWins)
{
    sai_object_id_t tunnel;
    sai_object_id_t p2mpTerm;
    sai_object_id_t subnetTerm;
    ASSERT_EQ(SAI_STATUS_SUCCESS, createTunnel(tunnel));
    ASSERT_EQ(SAI_STATUS_SUCCESS, createSubnetTerm(subnetTerm, tunnel,
                "10.1.0.0", "255.255.255.0", "20.20.20.0", "255.255.255.0"));
    ASSERT_EQ(SAI_STATUS_SUCCESS, createTerm(p2mpTerm, tunnel, SAI_TUNNEL_TERM_TABLE_ENTRY_TYPE_P2MP));

    auto adds = vppCallsTo("vpp_ipip_tunnel_add");
    ASSERT_EQ(2u, adds.size());
    EXPECT_EQ(adds[1].id, vppSubnetDecap("10.1.0.32/32", "20.20.20.0/24").first);

    /* The overlap goes with the P2MP term; the MP2MP term's entry stays */
    ASSERT_EQ(SAI_STATUS_SUCCESS, remove(SAI_OBJECT_TYPE_TUNNEL_TERM_TABLE_ENTRY, p2mpTerm));
    EXPECT_EQ(~0u, vppSubnetDecap("10.1.0.32/32", "20.20.20.0/24").first);
    EXPECT_EQ(adds[0].id, vppSubnetDecap("10.1.0.0/24", "20.20.20.0/24").first);
    EXPECT_EQ(1u, vppMock().subnetDecaps.size());
}

TEST_F(SwitchVppIpIpTest, p2mpTermOutsideMp2mpTermDoesNotOverlap)
{
    sai_object_id_t tunnel;
    sai_object_id_t p2mpTerm;
    sai_object_id_t subnetTerm;
    ASSERT_EQ(SAI_STATUS_SUCCESS, createTunnel(tunnel));
    ASSERT_EQ(SAI_STATUS_SUCCESS, createTerm(p2mpTerm, tunnel, SAI_TUNNEL_TERM_TABLE_ENTRY_TYPE_P2MP));
    ASSERT_EQ(SAI_STATUS_SUCCESS, createSubnetTerm(subnetTerm, tunnel,
                "192.168.0.0", "255.255.248.0", "20.20.20.0", "255.255.255.0"));

    EXPECT_EQ(1u, vppMock().subnetDecaps.size());
}

TEST_F(SwitchVppIpIpTest, p2pTermOverlapsWhenItsPeerIsAnMp2mpSource)
{
    sai_object_id_t tunnel;
    sai_object_id_t p2pTerm;
    sai_object_id_t otherSources;
    sai_object_id_t peerSources;
    ASSERT_EQ(SAI_STATUS_SUCCESS, createTunnel(tunnel));
    ASSERT_EQ(SAI_STATUS_SUCCESS, createTerm(p2pTerm, tunnel));
    uint32_t p2pTunnel = vppCallsTo("vpp_ipip_tunnel_add")[0].id;

    ASSERT_EQ(SAI_STATUS_SUCCESS, createSubnetTerm(otherSources, tunnel,
                "10.1.0.0", "255.255.255.0", "20.20.20.0", "255.255.255.0"));
    EXPECT_EQ(1u, vppMock().subnetDecaps.size());

    ASSERT_EQ(SAI_STATUS_SUCCESS, createSubnetTerm(peerSources, tunnel,
                "10.1.0.0", "255.255.0.0", "10.1.0.0", "255.255.255.0"));
    EXPECT_EQ(p2pTunnel, vppSubnetDecap("10.1.0.32/32", "10.1.0.33/32").first);
    EXPECT_EQ(3u, vppMock().subnetDecaps.size());
}

TEST_F(SwitchVppIpIpTest, mp2mpTermsShareTheirOverlap)
{
    sai_object_id_t tunnel;
    sai_object_id_t p2mpTerm;
    sai_object_id_t wideTerm;
    sai_object_id_t narrowTerm;
    ASSERT_EQ(SAI_STATUS_SUCCESS, createTunnel(tunnel));
    ASSERT_EQ(SAI_STATUS_SUCCESS, createTerm(p2mpTerm, tunnel, SAI_TUNNEL_TERM_TABLE_ENTRY_TYPE_P2MP));
    uint32_t p2mpTunnel = vppCallsTo("vpp_ipip_tunnel_add")[0].id;
    ASSERT_EQ(SAI_STATUS_SUCCESS, createSubnetTerm(wideTerm, tunnel,
                "10.1.0.0", "255.255.255.0", "20.20.20.0", "255.255.255.0"));
    ASSERT_EQ(SAI_STATUS_SUCCESS, createSubnetTerm(narrowTerm, tunnel,
                "10.1.0.32", "255.255.255.224", "20.20.20.0", "255.255.255.0"));
    EXPECT_EQ(3u, vppMock().subnetDecaps.size());

    ASSERT_EQ(SAI_STATUS_SUCCESS, remove(SAI_OBJECT_TYPE_TUNNEL_TERM_TABLE_ENTRY, wideTerm));
    EXPECT_EQ(p2mpTunnel, vppSubnetDecap("10.1.0.32/32", "20.20.20.0/24").first);

    ASSERT_EQ(SAI_STATUS_SUCCESS, remove(SAI_OBJECT_TYPE_TUNNEL_TERM_TABLE_ENTRY, narrowTerm));
    EXPECT_TRUE(vppMock().subnetDecaps.empty());
}

TEST_F(SwitchVppIpIpTest, failedOverlapFailsMp2mpTerm)
{
    sai_object_id_t tunnel;
    sai_object_id_t p2mpTerm;
    sai_object_id_t subnetTerm;
    ASSERT_EQ(SAI_STATUS_SUCCESS, createTunnel(tunnel));
    ASSERT_EQ(SAI_STATUS_SUCCESS, createTerm(p2mpTerm, tunnel, SAI_TUNNEL_TERM_TABLE_ENTRY_TYPE_P2MP));

    vppMock().subnetDecapFailures.insert("0 10.1.0.32/32 20.20.20.0/24");
    EXPECT_EQ(SAI_STATUS_FAILURE, createSubnetTerm(subnetTerm, tunnel,
                "10.1.0.0", "255.255.255.0", "20.20.20.0", "255.255.255.0"));
    EXPECT_TRUE(vppMock().subnetDecaps.empty());
    auto adds = vppCallsTo("vpp_ipip_tunnel_add");
    auto dels = vppCallsTo("vpp_ipip_tunnel_del");
    ASSERT_EQ(2u, adds.size());
    ASSERT_EQ(1u, dels.size());
    EXPECT_EQ(adds[1].id, dels[0].id);
}

TEST_F(SwitchVppIpIpTest, failedOverlapFailsP2mpTerm)
{
    sai_object_id_t tunnel;
    sai_object_id_t p2mpTerm;
    sai_object_id_t subnetTerm;
    ASSERT_EQ(SAI_STATUS_SUCCESS, createTunnel(tunnel));
    ASSERT_EQ(SAI_STATUS_SUCCESS, createSubnetTerm(subnetTerm, tunnel,
                "10.1.0.0", "255.255.255.0", "20.20.20.0", "255.255.255.0"));

    vppMock().subnetDecapFailures.insert("0 10.1.0.32/32 20.20.20.0/24");
    EXPECT_EQ(SAI_STATUS_FAILURE, createTerm(p2mpTerm, tunnel, SAI_TUNNEL_TERM_TABLE_ENTRY_TYPE_P2MP));
    EXPECT_EQ(1u, vppMock().subnetDecaps.size());
    auto adds = vppCallsTo("vpp_ipip_tunnel_add");
    auto dels = vppCallsTo("vpp_ipip_tunnel_del");
    ASSERT_EQ(2u, adds.size());
    ASSERT_EQ(1u, dels.size());
    EXPECT_EQ(adds[1].id, dels[0].id);

    /* The MP2MP term's entry is untouched */
    vppMock().subnetDecapFailures.clear();
    ASSERT_EQ(SAI_STATUS_SUCCESS, remove(SAI_OBJECT_TYPE_TUNNEL_TERM_TABLE_ENTRY, subnetTerm));
    EXPECT_TRUE(vppMock().subnetDecaps.empty());
}
