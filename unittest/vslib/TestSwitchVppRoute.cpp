#include "SwitchVppTestHarness.h"
#include "meta/sai_serialize.h"

#include <map>
#include <set>
#include <stdexcept>
#include <tuple>

using namespace saivs;
using namespace saivs_test;

class SwitchVppRouteTest : public SwitchVppTest, public ::testing::WithParamInterface<bool>
{
protected:
    void SetUp() override
    {
        SwitchVppTest::SetUp();
        m_sw->nbr_env_read = true;
        m_sw->nbr_active = true;

        auto port = m_mgr->allocateNewObjectId(SAI_OBJECT_TYPE_PORT, m_switchId);
        ASSERT_EQ(SAI_STATUS_SUCCESS, m_sw->create_internal(
                SAI_OBJECT_TYPE_PORT, sai_serialize_object_id(port), m_switchId, 0, nullptr));
        ASSERT_NE(nullptr, m_sw->m_ifaceRegistry.addPhysicalPort("bobm0", "Ethernet0", port));

        m_rif = m_mgr->allocateNewObjectId(SAI_OBJECT_TYPE_ROUTER_INTERFACE, m_switchId);
        sai_attribute_t rif_attrs[3] = {};
        rif_attrs[0].id = SAI_ROUTER_INTERFACE_ATTR_TYPE;
        rif_attrs[0].value.s32 = SAI_ROUTER_INTERFACE_TYPE_PORT;
        rif_attrs[1].id = SAI_ROUTER_INTERFACE_ATTR_PORT_ID;
        rif_attrs[1].value.oid = port;
        rif_attrs[2].id = SAI_ROUTER_INTERFACE_ATTR_VIRTUAL_ROUTER_ID;
        rif_attrs[2].value.oid = m_defaultVr;
        ASSERT_EQ(SAI_STATUS_SUCCESS, m_sw->create_internal(
                SAI_OBJECT_TYPE_ROUTER_INTERFACE, sai_serialize_object_id(m_rif), m_switchId, 3, rif_attrs));

        m_oldAddress = GetParam() ? "2001:db8::1" : "192.0.2.1";
        ASSERT_NO_FATAL_FAILURE(addNextHop(m_oldAddress, m_oldNextHop));
        m_newAddress = GetParam() ? "2001:db8::2" : "192.0.2.2";
        ASSERT_NO_FATAL_FAILURE(addNextHop(m_newAddress, m_newNextHop));

        sai_route_entry_t route = {};
        route.switch_id = m_switchId;
        route.vr_id = m_defaultVr;
        sai_deserialize_ip_prefix(GetParam() ? "2001:db8:1::1/128" : "198.51.100.1/32", route.destination);
        m_route = sai_serialize_route_entry(route);

        sai_attribute_t attrs[2] = {};
        attrs[0].id = SAI_ROUTE_ENTRY_ATTR_NEXT_HOP_ID;
        attrs[0].value.oid = m_oldNextHop;
        attrs[1].id = SAI_ROUTE_ENTRY_ATTR_PACKET_ACTION;
        attrs[1].value.s32 = SAI_PACKET_ACTION_FORWARD;
        ASSERT_EQ(SAI_STATUS_SUCCESS, m_sw->create_internal(
                SAI_OBJECT_TYPE_ROUTE_ENTRY, m_route, m_switchId, 2, attrs));
        m_sw->m_routeStatsIndexMap[m_route] = vppMock().routeStatsIndex;
        vppMock().routeCalls.clear();
    }

    void addNextHop(const std::string& address, sai_object_id_t& next_hop)
    {
        SWSS_LOG_ENTER();
        next_hop = m_mgr->allocateNewObjectId(SAI_OBJECT_TYPE_NEXT_HOP, m_switchId);
        sai_attribute_t attrs[3] = {};
        attrs[0].id = SAI_NEXT_HOP_ATTR_TYPE;
        attrs[0].value.s32 = SAI_NEXT_HOP_TYPE_IP;
        attrs[1].id = SAI_NEXT_HOP_ATTR_IP;
        sai_deserialize_ip_address(address, attrs[1].value.ipaddr);
        attrs[2].id = SAI_NEXT_HOP_ATTR_ROUTER_INTERFACE_ID;
        attrs[2].value.oid = m_rif;
        ASSERT_EQ(SAI_STATUS_SUCCESS, m_sw->create_internal(
                SAI_OBJECT_TYPE_NEXT_HOP, sai_serialize_object_id(next_hop), m_switchId, 3, attrs));
    }

    void addGroup(const std::vector<sai_object_id_t>& next_hops, sai_object_id_t& group)
    {
        SWSS_LOG_ENTER();
        group = m_mgr->allocateNewObjectId(SAI_OBJECT_TYPE_NEXT_HOP_GROUP, m_switchId);
        sai_attribute_t group_attr = {};
        group_attr.id = SAI_NEXT_HOP_GROUP_ATTR_TYPE;
        group_attr.value.s32 = SAI_NEXT_HOP_GROUP_TYPE_DYNAMIC_UNORDERED_ECMP;
        ASSERT_EQ(SAI_STATUS_SUCCESS, m_sw->create_internal(
                SAI_OBJECT_TYPE_NEXT_HOP_GROUP, sai_serialize_object_id(group), m_switchId, 1, &group_attr));

        for (auto next_hop : next_hops)
        {
            auto member = m_mgr->allocateNewObjectId(SAI_OBJECT_TYPE_NEXT_HOP_GROUP_MEMBER, m_switchId);
            sai_attribute_t attrs[2] = {};
            attrs[0].id = SAI_NEXT_HOP_GROUP_MEMBER_ATTR_NEXT_HOP_GROUP_ID;
            attrs[0].value.oid = group;
            attrs[1].id = SAI_NEXT_HOP_GROUP_MEMBER_ATTR_NEXT_HOP_ID;
            attrs[1].value.oid = next_hop;
            ASSERT_EQ(SAI_STATUS_SUCCESS, m_sw->create_internal(
                    SAI_OBJECT_TYPE_NEXT_HOP_GROUP_MEMBER, sai_serialize_object_id(member), m_switchId, 2, attrs));
        }
    }

    // Through set(), so a failure rolls back the request
    sai_status_t setRoute(const sai_attribute_t& attr)
    {
        SWSS_LOG_ENTER();
        return m_sw->set(SAI_OBJECT_TYPE_ROUTE_ENTRY, m_route, &attr);
    }

    sai_status_t setPacketAction(sai_int32_t packet_action)
    {
        SWSS_LOG_ENTER();
        sai_attribute_t attr = {};
        attr.id = SAI_ROUTE_ENTRY_ATTR_PACKET_ACTION;
        attr.value.s32 = packet_action;
        return setRoute(attr);
    }

    sai_status_t updateNextHop(sai_object_id_t next_hop)
    {
        SWSS_LOG_ENTER();
        sai_attribute_t attr = {};
        attr.id = SAI_ROUTE_ENTRY_ATTR_NEXT_HOP_ID;
        attr.value.oid = next_hop;
        return setRoute(attr);
    }

    sai_object_id_t addCounter()
    {
        SWSS_LOG_ENTER();
        auto counter = m_mgr->allocateNewObjectId(SAI_OBJECT_TYPE_COUNTER, m_switchId);
        sai_attribute_t attr = {};
        attr.id = SAI_COUNTER_ATTR_TYPE;
        attr.value.s32 = SAI_COUNTER_TYPE_REGULAR;
        EXPECT_EQ(SAI_STATUS_SUCCESS, m_sw->create_internal(
                SAI_OBJECT_TYPE_COUNTER, sai_serialize_object_id(counter), m_switchId, 1, &attr));
        return counter;
    }

    sai_status_t bindCounter(sai_object_id_t counter)
    {
        SWSS_LOG_ENTER();
        sai_attribute_t attr = {};
        attr.id = SAI_ROUTE_ENTRY_ATTR_COUNTER_ID;
        attr.value.oid = counter;
        return setRoute(attr);
    }

    sai_int32_t storedPacketAction()
    {
        SWSS_LOG_ENTER();
        sai_attribute_t attr = {};
        attr.id = SAI_ROUTE_ENTRY_ATTR_PACKET_ACTION;
        EXPECT_EQ(SAI_STATUS_SUCCESS, m_sw->get(
                SAI_OBJECT_TYPE_ROUTE_ENTRY, m_route, 1, &attr));
        return attr.value.s32;
    }

    void expectNextHop(sai_object_id_t next_hop)
    {
        SWSS_LOG_ENTER();
        sai_attribute_t attr = {};
        attr.id = SAI_ROUTE_ENTRY_ATTR_NEXT_HOP_ID;
        ASSERT_EQ(SAI_STATUS_SUCCESS, m_sw->get(
                SAI_OBJECT_TYPE_ROUTE_ENTRY, m_route, 1, &attr));
        EXPECT_EQ(next_hop, attr.value.oid);
        EXPECT_EQ(vppMock().routeStatsIndex, m_sw->m_routeStatsIndexMap.at(m_route));
    }

    sai_object_id_t m_rif = SAI_NULL_OBJECT_ID;
    sai_object_id_t m_oldNextHop = SAI_NULL_OBJECT_ID;
    sai_object_id_t m_newNextHop = SAI_NULL_OBJECT_ID;
    std::string m_route;
    std::string m_oldAddress;
    std::string m_newAddress;
};

TEST_P(SwitchVppRouteTest, ReplacesNextHopWithoutWithdrawingRoute)
{
    ASSERT_EQ(SAI_STATUS_SUCCESS, updateNextHop(m_newNextHop));
    ASSERT_EQ(1u, vppMock().routeCalls.size());
    const auto& call = vppMock().routeCalls.front();
    EXPECT_TRUE(call.isAdd);
    EXPECT_FALSE(call.isMultipath);
    EXPECT_EQ(1u, call.nextHopCount);
    EXPECT_EQ(std::vector<std::string>{m_newAddress}, call.nextHops);
    expectNextHop(m_newNextHop);
}

TEST_P(SwitchVppRouteTest, FailedReplacementKeepsCommittedRoute)
{
    vppMock().routeResults = {-1};
    EXPECT_EQ(SAI_STATUS_FAILURE, updateNextHop(m_newNextHop));
    ASSERT_EQ(1u, vppMock().routeCalls.size());
    EXPECT_TRUE(vppMock().routeCalls.front().isAdd);
    expectNextHop(m_oldNextHop);
}

TEST_P(SwitchVppRouteTest, PacketActionChangeKeepsDeleteAddPath)
{
    ASSERT_EQ(SAI_STATUS_SUCCESS, setPacketAction(SAI_PACKET_ACTION_DROP));
    ASSERT_EQ(2u, vppMock().routeCalls.size());
    EXPECT_FALSE(vppMock().routeCalls[0].isAdd);
    EXPECT_TRUE(vppMock().routeCalls[1].isAdd);
}

// The old route is deleted before the new one is added. When the add fails,
// the request's rollback adds the old route back.
TEST_P(SwitchVppRouteTest, FailedAddAfterDeleteRestoresOldRoute)
{
    vppMock().routeResults = {0, -1};
    EXPECT_NE(SAI_STATUS_SUCCESS, setPacketAction(SAI_PACKET_ACTION_DROP));

    const auto& calls = vppMock().routeCalls;
    ASSERT_EQ(3u, calls.size());
    EXPECT_FALSE(calls[0].isAdd);
    EXPECT_TRUE(calls[1].isAdd);
    EXPECT_TRUE(calls[2].isAdd);
    EXPECT_EQ(std::vector<std::string>{m_oldAddress}, calls[2].nextHops);
    EXPECT_EQ(SAI_PACKET_ACTION_FORWARD, storedPacketAction());
    expectNextHop(m_oldNextHop);
}

// A route with a counter needs a stats index. When the replacing add returns
// none, the rollback swaps the old next hop back in and keeps the old index.
TEST_P(SwitchVppRouteTest, ReplacementWithoutStatsIndexSwapsOldRouteBack)
{
    auto counter = addCounter();
    ASSERT_EQ(SAI_STATUS_SUCCESS, bindCounter(counter));
    const uint32_t old_stats_index = vppMock().routeStatsIndex;

    vppMock().routeStatsIndex = UINT32_MAX;
    EXPECT_EQ(SAI_STATUS_NOT_SUPPORTED, updateNextHop(m_newNextHop));

    const auto& calls = vppMock().routeCalls;
    ASSERT_EQ(2u, calls.size());
    for (const auto& call : calls)
    {
        EXPECT_TRUE(call.isAdd);
        EXPECT_FALSE(call.isMultipath);
    }
    EXPECT_EQ(std::vector<std::string>{m_newAddress}, calls[0].nextHops);
    EXPECT_EQ(std::vector<std::string>{m_oldAddress}, calls[1].nextHops);
    EXPECT_EQ(old_stats_index, m_sw->m_routeStatsIndexMap.at(m_route));
    EXPECT_EQ(1u, m_sw->m_routeCounterStatsBaseMap.count(counter));

    sai_attribute_t attr = {};
    attr.id = SAI_ROUTE_ENTRY_ATTR_NEXT_HOP_ID;
    ASSERT_EQ(SAI_STATUS_SUCCESS, m_sw->get(SAI_OBJECT_TYPE_ROUTE_ENTRY, m_route, 1, &attr));
    EXPECT_EQ(m_oldNextHop, attr.value.oid);
}

// A new route with a counter that VPP gives no stats index is removed again,
// and leaves no stats index or counter base behind.
TEST_P(SwitchVppRouteTest, CreateWithoutStatsIndexRemovesTheRoute)
{
    auto counter = addCounter();

    sai_route_entry_t route = {};
    route.switch_id = m_switchId;
    route.vr_id = m_defaultVr;
    sai_deserialize_ip_prefix(GetParam() ? "2001:db8:2::1/128" : "198.51.100.2/32", route.destination);
    const std::string id = sai_serialize_route_entry(route);

    sai_attribute_t attrs[2] = {};
    attrs[0].id = SAI_ROUTE_ENTRY_ATTR_NEXT_HOP_ID;
    attrs[0].value.oid = m_oldNextHop;
    attrs[1].id = SAI_ROUTE_ENTRY_ATTR_COUNTER_ID;
    attrs[1].value.oid = counter;

    vppMock().routeStatsIndex = UINT32_MAX;
    EXPECT_EQ(SAI_STATUS_NOT_SUPPORTED, m_sw->create(SAI_OBJECT_TYPE_ROUTE_ENTRY, id, m_switchId, 2, attrs));

    const auto& calls = vppMock().routeCalls;
    ASSERT_EQ(2u, calls.size());
    EXPECT_TRUE(calls[0].isAdd);
    EXPECT_FALSE(calls[1].isAdd);
    EXPECT_EQ(nullptr, m_sw->get_sai_object(SAI_OBJECT_TYPE_ROUTE_ENTRY, id));
    EXPECT_EQ(0u, m_sw->m_routeStatsIndexMap.count(id));
    EXPECT_EQ(0u, m_sw->m_routeCounterStatsBaseMap.count(counter));
}

// The route moves to 4 next hops, then shrinks to 3 and to 1 like the default
// route as its next hops go down. Each change swaps all its paths in one add,
// so VPP never withdraws it.
TEST_P(SwitchVppRouteTest, ShrinksEcmpRouteWithoutWithdrawingIt)
{
    std::vector<std::string> addresses = {m_oldAddress, m_newAddress};
    std::vector<sai_object_id_t> next_hops = {m_oldNextHop, m_newNextHop};
    for (auto last : {"3", "4"})
    {
        addresses.push_back((GetParam() ? "2001:db8::" : "192.0.2.") + std::string(last));
        sai_object_id_t next_hop = SAI_NULL_OBJECT_ID;
        ASSERT_NO_FATAL_FAILURE(addNextHop(addresses.back(), next_hop));
        next_hops.push_back(next_hop);
    }
    sai_object_id_t four = SAI_NULL_OBJECT_ID;
    sai_object_id_t three = SAI_NULL_OBJECT_ID;
    ASSERT_NO_FATAL_FAILURE(addGroup(next_hops, four));
    ASSERT_NO_FATAL_FAILURE(addGroup({next_hops[0], next_hops[1], next_hops[2]}, three));

    ASSERT_EQ(SAI_STATUS_SUCCESS, updateNextHop(four));
    ASSERT_EQ(SAI_STATUS_SUCCESS, updateNextHop(three));
    ASSERT_EQ(SAI_STATUS_SUCCESS, updateNextHop(m_oldNextHop));

    const auto& calls = vppMock().routeCalls;
    ASSERT_EQ(3u, calls.size());
    for (const auto& call : calls)
    {
        EXPECT_TRUE(call.isAdd);
        EXPECT_FALSE(call.isMultipath);
    }
    using Paths = std::set<std::string>;
    EXPECT_EQ(Paths(addresses.begin(), addresses.end()),
            Paths(calls[0].nextHops.begin(), calls[0].nextHops.end()));
    EXPECT_EQ(Paths(addresses.begin(), addresses.begin() + 3),
            Paths(calls[1].nextHops.begin(), calls[1].nextHops.end()));
    EXPECT_EQ(std::vector<std::string>{m_oldAddress}, calls[2].nextHops);
    expectNextHop(m_oldNextHop);
}

TEST_P(SwitchVppRouteTest, OversizedEcmpUsesMultipathWhenReplacingRoute)
{
    std::vector<sai_object_id_t> next_hops;
    for (unsigned int i = 0; i <= UINT8_MAX; ++i)
    {
        sai_object_id_t next_hop = SAI_NULL_OBJECT_ID;
        const auto address = (GetParam() ? "2001:db8:2::" : "192.0.3.") + std::to_string(i);
        ASSERT_NO_FATAL_FAILURE(addNextHop(address, next_hop));
        next_hops.push_back(next_hop);
    }
    sai_object_id_t group = SAI_NULL_OBJECT_ID;
    ASSERT_NO_FATAL_FAILURE(addGroup(next_hops, group));

    ASSERT_EQ(SAI_STATUS_SUCCESS, updateNextHop(group));
    ASSERT_EQ(2u, vppMock().routeCalls.size());
    EXPECT_FALSE(vppMock().routeCalls[0].isAdd);
    EXPECT_TRUE(vppMock().routeCalls[1].isAdd);
    EXPECT_TRUE(vppMock().routeCalls[1].isMultipath);
    EXPECT_EQ(next_hops.size(), vppMock().routeCalls[1].nextHopCount);
    expectNextHop(group);

    vppMock().routeCalls.clear();
    ASSERT_EQ(SAI_STATUS_SUCCESS, updateNextHop(m_newNextHop));
    ASSERT_EQ(2u, vppMock().routeCalls.size());
    EXPECT_FALSE(vppMock().routeCalls[0].isAdd);
    EXPECT_EQ(next_hops.size(), vppMock().routeCalls[0].nextHopCount);
    EXPECT_TRUE(vppMock().routeCalls[1].isAdd);
    EXPECT_FALSE(vppMock().routeCalls[1].isMultipath);
    expectNextHop(m_newNextHop);
}

// orchagent sets PACKET_ACTION=FORWARD before each default route next hop
// change, and NEXT_HOP_ID=NULL after PACKET_ACTION=DROP when it withdraws the
// default route. Neither changes how VPP forwards.
TEST_P(SwitchVppRouteTest, UnchangedForwardingLeavesVppAlone)
{
    ASSERT_EQ(SAI_STATUS_SUCCESS, setPacketAction(SAI_PACKET_ACTION_FORWARD));
    ASSERT_EQ(SAI_STATUS_SUCCESS, updateNextHop(m_oldNextHop));
    EXPECT_TRUE(vppMock().routeCalls.empty());
    expectNextHop(m_oldNextHop);

    ASSERT_EQ(SAI_STATUS_SUCCESS, setPacketAction(SAI_PACKET_ACTION_DROP));
    vppMock().routeCalls.clear();
    ASSERT_EQ(SAI_STATUS_SUCCESS, updateNextHop(SAI_NULL_OBJECT_ID));
    EXPECT_TRUE(vppMock().routeCalls.empty());
    expectNextHop(SAI_NULL_OBJECT_ID);
}

// A route updated in place keeps its VPP counters, so its bound counter loses
// nothing, not even the packets VPP counts during the update.
TEST_P(SwitchVppRouteTest, InPlaceUpdateKeepsRouteCounter)
{
    auto counter = addCounter();

    auto& stats = vppMock().routeStats[vppMock().routeStatsIndex];
    stats.packets = 100;
    ASSERT_EQ(SAI_STATUS_SUCCESS, bindCounter(counter));

    sai_object_id_t group = SAI_NULL_OBJECT_ID;
    ASSERT_NO_FATAL_FAILURE(addGroup({m_oldNextHop, m_newNextHop}, group));
    stats.packets = 150;
    vppMock().routeHook = [&stats]() { stats.packets += 7; };
    ASSERT_EQ(SAI_STATUS_SUCCESS, updateNextHop(group));
    stats.packets = 160;

    sai_stat_id_t id = SAI_COUNTER_STAT_PACKETS;
    uint64_t packets = 0;
    ASSERT_EQ(SAI_STATUS_SUCCESS, m_sw->getStatsExt(
            SAI_OBJECT_TYPE_COUNTER, counter, 1, &id, SAI_STATS_MODE_READ, &packets));
    EXPECT_EQ(60u, packets);
}

INSTANTIATE_TEST_SUITE_P(AddressFamilies, SwitchVppRouteTest, ::testing::Bool());

class SwitchVppSharedVxlanEncapTest : public SwitchVppTest
{
protected:
    void SetUp() override
    {
        SwitchVppTest::SetUp();

        sai_attribute_t sw_mac_attr = {};
        sw_mac_attr.id = SAI_SWITCH_ATTR_SRC_MAC_ADDRESS;
        const sai_mac_t sw_mac = {0x00, 0x11, 0x22, 0x33, 0x44, 0x55};
        memcpy(sw_mac_attr.value.mac, sw_mac, sizeof(sai_mac_t));
        ASSERT_EQ(SAI_STATUS_SUCCESS, m_sw->set_internal(
                SAI_OBJECT_TYPE_SWITCH, sai_serialize_object_id(m_switchId), &sw_mac_attr));

        vppMock().rejectDuplicateVxlanTunnels = true;
        vppMock().calls.clear();
    }

    sai_object_id_t addVxlanTunnel(
            const std::string& srcIp,
            sai_object_id_t encapMapper = SAI_NULL_OBJECT_ID,
            bool p2p = false)
    {
        SWSS_LOG_ENTER();
        auto tunnel = m_mgr->allocateNewObjectId(SAI_OBJECT_TYPE_TUNNEL, m_switchId);
        sai_attribute_t attrs[5] = {};
        uint32_t count = 2;
        attrs[0].id = SAI_TUNNEL_ATTR_TYPE;
        attrs[0].value.s32 = SAI_TUNNEL_TYPE_VXLAN;
        attrs[1].id = SAI_TUNNEL_ATTR_ENCAP_SRC_IP;
        sai_deserialize_ip_address(srcIp, attrs[1].value.ipaddr);
        if (encapMapper != SAI_NULL_OBJECT_ID)
        {
            attrs[count].id = SAI_TUNNEL_ATTR_ENCAP_MAPPERS;
            attrs[count].value.objlist.count = 1;
            attrs[count].value.objlist.list = &encapMapper;
            count++;
        }
        if (p2p)
        {
            attrs[count].id = SAI_TUNNEL_ATTR_PEER_MODE;
            attrs[count].value.s32 = SAI_TUNNEL_PEER_MODE_P2P;
            count++;
            attrs[count].id = SAI_TUNNEL_ATTR_ENCAP_DST_IP;
            sai_deserialize_ip_address("192.168.102.13", attrs[count].value.ipaddr);
            count++;
        }
        EXPECT_EQ(SAI_STATUS_SUCCESS, m_sw->create(
                SAI_OBJECT_TYPE_TUNNEL, sai_serialize_object_id(tunnel), m_switchId, count, attrs));
        return tunnel;
    }

    sai_object_id_t addEncapNextHop(
            sai_object_id_t tunnel,
            const std::string& dstIp,
            const sai_mac_t mac,
            uint32_t vni = 0)
    {
        SWSS_LOG_ENTER();
        auto nh = m_mgr->allocateNewObjectId(SAI_OBJECT_TYPE_NEXT_HOP, m_switchId);
        sai_attribute_t attrs[5] = {};
        uint32_t count = 4;
        attrs[0].id = SAI_NEXT_HOP_ATTR_TYPE;
        attrs[0].value.s32 = SAI_NEXT_HOP_TYPE_TUNNEL_ENCAP;
        attrs[1].id = SAI_NEXT_HOP_ATTR_TUNNEL_ID;
        attrs[1].value.oid = tunnel;
        attrs[2].id = SAI_NEXT_HOP_ATTR_IP;
        sai_deserialize_ip_address(dstIp, attrs[2].value.ipaddr);
        attrs[3].id = SAI_NEXT_HOP_ATTR_TUNNEL_MAC;
        memcpy(attrs[3].value.mac, mac, sizeof(sai_mac_t));
        if (vni != 0)
        {
            attrs[4].id = SAI_NEXT_HOP_ATTR_TUNNEL_VNI;
            attrs[4].value.u32 = vni;
            count = 5;
        }
        EXPECT_EQ(SAI_STATUS_SUCCESS, m_sw->create(
                SAI_OBJECT_TYPE_NEXT_HOP, sai_serialize_object_id(nh), m_switchId, count, attrs));
        return nh;
    }

    // a VR-to-VNI encap mapper whose next hops carry a VRF decap; with no
    // VNI, the mapper has no entry yet
    sai_object_id_t addVrfEncapMapper(sai_object_id_t* outVrf = nullptr, uint32_t vni = 4000)
    {
        SWSS_LOG_ENTER();
        auto vrf = m_mgr->allocateNewObjectId(SAI_OBJECT_TYPE_VIRTUAL_ROUTER, m_switchId);
        if (outVrf)
        {
            *outVrf = vrf;
        }
        EXPECT_EQ(SAI_STATUS_SUCCESS, m_sw->create_internal(
                SAI_OBJECT_TYPE_VIRTUAL_ROUTER, sai_serialize_object_id(vrf), m_switchId, 0, nullptr));
        // what the VRF's first router interface records
        EXPECT_EQ(0, m_sw->vpp_add_ip_vrf(vrf, 1001));

        auto mapper = m_mgr->allocateNewObjectId(SAI_OBJECT_TYPE_TUNNEL_MAP, m_switchId);
        sai_attribute_t mattr = {};
        mattr.id = SAI_TUNNEL_MAP_ATTR_TYPE;
        mattr.value.s32 = SAI_TUNNEL_MAP_TYPE_VIRTUAL_ROUTER_ID_TO_VNI;
        EXPECT_EQ(SAI_STATUS_SUCCESS, m_sw->create(
                SAI_OBJECT_TYPE_TUNNEL_MAP, sai_serialize_object_id(mapper), m_switchId, 1, &mattr));

        if (vni != 0)
        {
            addVrfEncapMapEntry(mapper, vrf, vni);
        }

        return mapper;
    }

    sai_object_id_t addVrfEncapMapEntry(
            sai_object_id_t mapper,
            sai_object_id_t vrf,
            uint32_t vni,
            sai_status_t expected = SAI_STATUS_SUCCESS)
    {
        SWSS_LOG_ENTER();
        auto mapEntry = m_mgr->allocateNewObjectId(SAI_OBJECT_TYPE_TUNNEL_MAP_ENTRY, m_switchId);
        sai_attribute_t eattrs[4] = {};
        eattrs[0].id = SAI_TUNNEL_MAP_ENTRY_ATTR_TUNNEL_MAP_TYPE;
        eattrs[0].value.s32 = SAI_TUNNEL_MAP_TYPE_VIRTUAL_ROUTER_ID_TO_VNI;
        eattrs[1].id = SAI_TUNNEL_MAP_ENTRY_ATTR_TUNNEL_MAP;
        eattrs[1].value.oid = mapper;
        eattrs[2].id = SAI_TUNNEL_MAP_ENTRY_ATTR_VIRTUAL_ROUTER_ID_KEY;
        eattrs[2].value.oid = vrf;
        eattrs[3].id = SAI_TUNNEL_MAP_ENTRY_ATTR_VNI_ID_VALUE;
        eattrs[3].value.u32 = vni;
        EXPECT_EQ(expected, m_sw->create(
                SAI_OBJECT_TYPE_TUNNEL_MAP_ENTRY, sai_serialize_object_id(mapEntry), m_switchId, 4, eattrs));
        return mapEntry;
    }

    const TunnelManager::VxlanEncapEntry& encapEntry(sai_object_id_t nh, uint32_t vni)
    {
        SWSS_LOG_ENTER();
        for (const auto& entry : m_sw->m_tunnel_mgr.m_tunnel_encap_nexthop_map.at(nh))
        {
            if (entry.req.vni == vni)
            {
                return entry;
            }
        }
        throw std::out_of_range("no encap entry for VNI " + std::to_string(vni));
    }
};

TEST_F(SwitchVppSharedVxlanEncapTest, SharesTunnelAcrossEncapNextHopsWithDistinctTunnelMacs)
{
    const sai_mac_t mac1 = {0x02, 0x00, 0x00, 0x00, 0x01, 0x01};
    const sai_mac_t mac2 = {0x02, 0x00, 0x00, 0x00, 0x01, 0x02};
    auto tunnel = addVxlanTunnel("192.168.101.13");

    auto nh1 = addEncapNextHop(tunnel, "192.168.102.13", mac1, 3000);
    auto nh2 = addEncapNextHop(tunnel, "192.168.102.13", mac2, 3000);

    auto tcalls = vppCallsTo("vpp_vxlan_tunnel_add_del");
    ASSERT_EQ(1u, tcalls.size());
    EXPECT_TRUE(tcalls[0].flag);
    EXPECT_EQ(3000u, tcalls[0].id);

    uint32_t swif1 = ~0u;
    uint32_t swif2 = ~0u;
    sai_ip_address_t nbr1{};
    sai_ip_address_t nbr2{};
    ASSERT_EQ(SAI_STATUS_SUCCESS, m_sw->m_tunnel_mgr.get_tunnel_if(nh1, m_defaultVr, swif1, false, &nbr1));
    ASSERT_EQ(SAI_STATUS_SUCCESS, m_sw->m_tunnel_mgr.get_tunnel_if(nh2, m_defaultVr, swif2, false, &nbr2));
    EXPECT_EQ(swif1, swif2);
    EXPECT_NE(nbr1.addr.ip4, nbr2.addr.ip4);

    auto ncalls = vppCallsTo("ip4_nbr_add_del");
    ASSERT_EQ(2u, ncalls.size());
    EXPECT_EQ("02:00:00:00:01:01", ncalls[0].name);
    EXPECT_EQ(nbr1.addr.ip4, ncalls[0].id);
    EXPECT_TRUE(ncalls[0].flag);
    EXPECT_EQ("02:00:00:00:01:02", ncalls[1].name);
    EXPECT_EQ(nbr2.addr.ip4, ncalls[1].id);
    EXPECT_TRUE(ncalls[1].flag);

    // Removing the second owner keeps the shared tunnel and drops only its own
    // neighbor rewrite, leaving the first next hop's rewrite untouched.
    vppMock().calls.clear();
    ASSERT_EQ(SAI_STATUS_SUCCESS, m_sw->remove(SAI_OBJECT_TYPE_NEXT_HOP, sai_serialize_object_id(nh2)));
    EXPECT_TRUE(vppCallsTo("vpp_vxlan_tunnel_add_del").empty());
    ncalls = vppCallsTo("ip4_nbr_add_del");
    ASSERT_EQ(1u, ncalls.size());
    EXPECT_EQ("02:00:00:00:01:02", ncalls[0].name);
    EXPECT_EQ(nbr2.addr.ip4, ncalls[0].id);
    EXPECT_FALSE(ncalls[0].flag);

    // Removing the final owner tears down the VPP tunnel and its neighbor
    vppMock().calls.clear();
    ASSERT_EQ(SAI_STATUS_SUCCESS, m_sw->remove(SAI_OBJECT_TYPE_NEXT_HOP, sai_serialize_object_id(nh1)));
    tcalls = vppCallsTo("vpp_vxlan_tunnel_add_del");
    ASSERT_EQ(1u, tcalls.size());
    EXPECT_FALSE(tcalls[0].flag);
    ncalls = vppCallsTo("ip4_nbr_add_del");
    ASSERT_EQ(1u, ncalls.size());
    EXPECT_EQ("02:00:00:00:01:01", ncalls[0].name);
    EXPECT_EQ(nbr1.addr.ip4, ncalls[0].id);
    EXPECT_FALSE(ncalls[0].flag);
}

TEST_F(SwitchVppSharedVxlanEncapTest, FailedLastOwnerTunnelDeleteKeepsEntryForRetry)
{
    const sai_mac_t mac1 = {0x02, 0x00, 0x00, 0x00, 0x01, 0x01};
    auto tunnel = addVxlanTunnel("192.168.101.13");
    auto nh1 = addEncapNextHop(tunnel, "192.168.102.13", mac1, 3000);

    vppMock().vxlanTunnelDelResult = -1;
    EXPECT_EQ(SAI_STATUS_FAILURE, m_sw->remove(SAI_OBJECT_TYPE_NEXT_HOP, sai_serialize_object_id(nh1)));
    EXPECT_EQ(1u, m_sw->m_objectHash.at(SAI_OBJECT_TYPE_NEXT_HOP).count(sai_serialize_object_id(nh1)));

    vppMock().vxlanTunnelDelResult = 0;
    EXPECT_EQ(SAI_STATUS_SUCCESS, m_sw->remove(SAI_OBJECT_TYPE_NEXT_HOP, sai_serialize_object_id(nh1)));
    EXPECT_EQ(0u, m_sw->m_objectHash.at(SAI_OBJECT_TYPE_NEXT_HOP).count(sai_serialize_object_id(nh1)));
}

TEST_F(SwitchVppSharedVxlanEncapTest, FailedLastOwnerTunnelDeleteRestoresVrfDecap)
{
    sai_object_id_t vrf = SAI_NULL_OBJECT_ID;
    auto mapper = addVrfEncapMapper(&vrf);
    auto tunnel = addVxlanTunnel("192.168.101.13", mapper);
    const sai_mac_t mac1 = {0x02, 0x00, 0x00, 0x00, 0x03, 0x01};
    auto nh1 = addEncapNextHop(tunnel, "192.168.102.13", mac1);
    uint32_t sw_if_index = ~0u;
    ASSERT_EQ(SAI_STATUS_SUCCESS, m_sw->m_tunnel_mgr.get_tunnel_if(nh1, vrf, sw_if_index, true));
    ASSERT_EQ(1u, vppMock().interfaces.size());

    vppMock().vxlanTunnelDelResult = -1;
    EXPECT_EQ(SAI_STATUS_FAILURE, m_sw->remove(SAI_OBJECT_TYPE_NEXT_HOP, sai_serialize_object_id(nh1)));
    EXPECT_EQ(1u, m_sw->m_objectHash.at(SAI_OBJECT_TYPE_NEXT_HOP).count(sai_serialize_object_id(nh1)));
    EXPECT_EQ(1u, vppMock().interfaces.size());

    vppMock().vxlanTunnelDelResult = 0;
    EXPECT_EQ(SAI_STATUS_SUCCESS, m_sw->remove(SAI_OBJECT_TYPE_NEXT_HOP, sai_serialize_object_id(nh1)));
    EXPECT_EQ(0u, m_sw->m_objectHash.at(SAI_OBJECT_TYPE_NEXT_HOP).count(sai_serialize_object_id(nh1)));
    EXPECT_TRUE(vppMock().interfaces.empty());
}

TEST_F(SwitchVppSharedVxlanEncapTest, RefcountsVrfDecapAcrossSharedMapperNextHops)
{
    sai_object_id_t vrf = SAI_NULL_OBJECT_ID;
    auto mapper = addVrfEncapMapper(&vrf);
    auto tunnel = addVxlanTunnel("192.168.101.13", mapper);
    vppMock().calls.clear();
    vppMock().interfaceCreates = 0;

    const sai_mac_t mac1 = {0x02, 0x00, 0x00, 0x00, 0x02, 0x01};
    const sai_mac_t mac2 = {0x02, 0x00, 0x00, 0x00, 0x02, 0x02};
    auto nh1 = addEncapNextHop(tunnel, "192.168.102.13", mac1);
    auto nh2 = addEncapNextHop(tunnel, "192.168.102.13", mac2);
    uint32_t sw_if_index = ~0u;
    ASSERT_EQ(SAI_STATUS_SUCCESS, m_sw->m_tunnel_mgr.get_tunnel_if(nh1, vrf, sw_if_index, true));
    ASSERT_EQ(SAI_STATUS_SUCCESS, m_sw->m_tunnel_mgr.get_tunnel_if(nh2, vrf, sw_if_index, true));

    EXPECT_EQ(1u, vppCallsTo("vpp_vxlan_tunnel_add_del").size());
    EXPECT_EQ(1u, vppMock().interfaceCreates);
    EXPECT_EQ(1u, vppMock().interfaces.size());

    vppMock().calls.clear();
    ASSERT_EQ(SAI_STATUS_SUCCESS, m_sw->remove(SAI_OBJECT_TYPE_NEXT_HOP, sai_serialize_object_id(nh1)));
    EXPECT_EQ(1u, vppMock().interfaces.size());
    EXPECT_TRUE(vppCallsTo("vpp_vxlan_tunnel_add_del").empty());

    ASSERT_EQ(SAI_STATUS_SUCCESS, m_sw->remove(SAI_OBJECT_TYPE_NEXT_HOP, sai_serialize_object_id(nh2)));
    EXPECT_TRUE(vppMock().interfaces.empty());
    ASSERT_EQ(1u, vppCallsTo("vpp_vxlan_tunnel_add_del").size());
    EXPECT_FALSE(vppCallsTo("vpp_vxlan_tunnel_add_del")[0].flag);
}

TEST_F(SwitchVppSharedVxlanEncapTest, FailedMacRestoreKeepsSharedVrfDecapForRetry)
{
    auto encapTunnel = addVxlanTunnel("192.168.101.13");
    auto mapper = addVrfEncapMapper();
    auto vrfTunnel = addVxlanTunnel("192.168.101.13", mapper, true);

    const sai_mac_t mac1 = {0x02, 0x00, 0x00, 0x00, 0x04, 0x01};
    const sai_mac_t mac2 = {0x02, 0x00, 0x00, 0x00, 0x04, 0x02};
    auto nh1 = addEncapNextHop(encapTunnel, "192.168.102.13", mac1, 4000);
    auto nh2 = addEncapNextHop(vrfTunnel, "192.168.102.13", mac2);
    ASSERT_EQ(1u, vppMock().interfaces.size());

    vppMock().nbrAddDelResult = -1;
    EXPECT_EQ(SAI_STATUS_FAILURE, m_sw->remove(SAI_OBJECT_TYPE_NEXT_HOP, sai_serialize_object_id(nh2)));
    EXPECT_EQ(1u, vppMock().interfaces.size());

    vppMock().nbrAddDelResult = 0;
    EXPECT_EQ(SAI_STATUS_SUCCESS, m_sw->remove(SAI_OBJECT_TYPE_NEXT_HOP, sai_serialize_object_id(nh2)));
    EXPECT_TRUE(vppMock().interfaces.empty());
    EXPECT_EQ(SAI_STATUS_SUCCESS, m_sw->remove(SAI_OBJECT_TYPE_NEXT_HOP, sai_serialize_object_id(nh1)));
}

/*
 * Two explicit-VNI next hops share a P2MP tunnel with different inner
 * destination MAC addresses, and only one of their tunnels uses the encap
 * mapper. When the VNI is mapped, the shared tunnel is recreated with
 * decap_any, which first removes the extra inner MAC neighbor. A failure there
 * fails the map entry and leaves the tunnel and both neighbors as they were; a
 * retry installs the decap.
 */
TEST_F(SwitchVppSharedVxlanEncapTest, FailedExtraNeighborDeleteFailsLateMapEntryAndRetryInstallsDecap)
{
    sai_object_id_t vrf = SAI_NULL_OBJECT_ID;
    auto mapper = addVrfEncapMapper(&vrf, 0);
    auto plainTunnel = addVxlanTunnel("192.168.101.13");
    auto mappedTunnel = addVxlanTunnel("192.168.101.13", mapper);

    const sai_mac_t mac1 = {0x02, 0x00, 0x00, 0x00, 0x09, 0x01};
    const sai_mac_t mac2 = {0x02, 0x00, 0x00, 0x00, 0x09, 0x02};
    auto plainNh = addEncapNextHop(plainTunnel, "192.168.102.13", mac1, 4000);
    auto mappedNh = addEncapNextHop(mappedTunnel, "192.168.102.13", mac2, 4000);
    ASSERT_EQ(1u, vppCallsTo("vpp_vxlan_tunnel_add_del").size());

    uint32_t plainSwIf = ~0u;
    uint32_t mappedSwIf = ~0u;
    sai_ip_address_t plainNbr{};
    sai_ip_address_t mappedNbr{};
    ASSERT_EQ(SAI_STATUS_SUCCESS, m_sw->m_tunnel_mgr.get_tunnel_if(plainNh, m_defaultVr, plainSwIf, false, &plainNbr));
    ASSERT_EQ(SAI_STATUS_SUCCESS, m_sw->m_tunnel_mgr.get_tunnel_if(mappedNh, m_defaultVr, mappedSwIf, false, &mappedNbr));
    ASSERT_EQ(plainSwIf, mappedSwIf);
    ASSERT_NE(plainNbr.addr.ip4, mappedNbr.addr.ip4);

    // the recreate removes every neighbor but the first before the tunnel
    const auto& shared = m_sw->m_tunnel_mgr.m_shared_encap_tunnels;
    ASSERT_EQ(1u, shared.size());
    const auto& owners = shared.begin()->second.owner_neighbors;
    ASSERT_EQ(2u, owners.size());
    const uint32_t extraNbr = std::next(owners.begin())->second.nbr_ip.addr.ip4;

    vppMock().ip4NbrFailures.insert(std::make_tuple(extraNbr, plainSwIf, false));
    vppMock().calls.clear();

    auto failedEntry = addVrfEncapMapEntry(mapper, vrf, 4000, SAI_STATUS_FAILURE);

    EXPECT_EQ(nullptr, m_sw->get_sai_object(SAI_OBJECT_TYPE_TUNNEL_MAP_ENTRY, sai_serialize_object_id(failedEntry)));
    EXPECT_TRUE(vppCallsTo("vpp_vxlan_tunnel_add_del").empty());
    EXPECT_TRUE(vppCallsTo("create_bvi_interface").empty());

    auto nbrCalls = vppCallsTo("ip4_nbr_add_del");
    ASSERT_EQ(1u, nbrCalls.size());
    EXPECT_EQ(extraNbr, nbrCalls[0].id);
    EXPECT_EQ(plainSwIf, nbrCalls[0].sub_id);
    EXPECT_FALSE(nbrCalls[0].flag);

    ASSERT_EQ(2u, owners.size());
    for (auto nh : {plainNh, mappedNh})
    {
        const auto& entry = encapEntry(nh, 4000);
        EXPECT_FALSE(entry.has_decap);
        EXPECT_FALSE(entry.req.decap_any);
        EXPECT_EQ(nullptr, entry.tunnel_data.ip_vrf);
        EXPECT_EQ(plainSwIf, entry.tunnel_data.sw_if_index);
    }

    uint32_t swIf = ~0u;
    sai_ip_address_t nbr{};
    ASSERT_EQ(SAI_STATUS_SUCCESS, m_sw->m_tunnel_mgr.get_tunnel_if(plainNh, m_defaultVr, swIf, false, &nbr));
    EXPECT_EQ(plainSwIf, swIf);
    EXPECT_EQ(plainNbr.addr.ip4, nbr.addr.ip4);
    ASSERT_EQ(SAI_STATUS_SUCCESS, m_sw->m_tunnel_mgr.get_tunnel_if(mappedNh, m_defaultVr, swIf, false, &nbr));
    EXPECT_EQ(plainSwIf, swIf);
    EXPECT_EQ(mappedNbr.addr.ip4, nbr.addr.ip4);

    vppMock().ip4NbrFailures.clear();
    vppMock().calls.clear();

    auto retriedEntry = addVrfEncapMapEntry(mapper, vrf, 4000);

    auto tunnels = vppCallsTo("vpp_vxlan_tunnel_add_del");
    ASSERT_EQ(2u, tunnels.size());
    EXPECT_FALSE(tunnels[0].flag);
    EXPECT_TRUE(tunnels[1].flag);
    const uint32_t recreatedSwIf = tunnels[1].sub_id;
    EXPECT_NE(plainSwIf, recreatedSwIf);
    EXPECT_EQ(1u, vppCallsTo("create_bvi_interface").size());

    const auto& mappedEntry = encapEntry(mappedNh, 4000);
    EXPECT_TRUE(mappedEntry.has_decap);
    EXPECT_TRUE(mappedEntry.req.decap_any);
    ASSERT_NE(nullptr, mappedEntry.tunnel_data.ip_vrf);
    EXPECT_NE(0u, mappedEntry.tunnel_data.bd_id);
    EXPECT_FALSE(encapEntry(plainNh, 4000).has_decap);

    ASSERT_EQ(SAI_STATUS_SUCCESS, m_sw->m_tunnel_mgr.get_tunnel_if(plainNh, m_defaultVr, swIf, false, &nbr));
    EXPECT_EQ(recreatedSwIf, swIf);
    EXPECT_EQ(plainNbr.addr.ip4, nbr.addr.ip4);
    ASSERT_EQ(SAI_STATUS_SUCCESS, m_sw->m_tunnel_mgr.get_tunnel_if(mappedNh, m_defaultVr, swIf, false, &nbr));
    EXPECT_EQ(recreatedSwIf, swIf);
    EXPECT_EQ(mappedNbr.addr.ip4, nbr.addr.ip4);

    EXPECT_EQ(SAI_STATUS_SUCCESS, m_sw->remove(SAI_OBJECT_TYPE_TUNNEL_MAP_ENTRY, sai_serialize_object_id(retriedEntry)));
    EXPECT_EQ(SAI_STATUS_SUCCESS, m_sw->remove(SAI_OBJECT_TYPE_NEXT_HOP, sai_serialize_object_id(mappedNh)));
    EXPECT_EQ(SAI_STATUS_SUCCESS, m_sw->remove(SAI_OBJECT_TYPE_NEXT_HOP, sai_serialize_object_id(plainNh)));
    EXPECT_TRUE(vppMock().interfaces.empty());
}

/*
 * A map entry whose VNI two mapper next hops wait on, each on its own shared
 * tunnel, fails on the second one: the decap already attached to the first is
 * undone with it.
 */
TEST_F(SwitchVppSharedVxlanEncapTest, FailedSecondLateDecapUndoesTheFirst)
{
    sai_object_id_t vrf = SAI_NULL_OBJECT_ID;
    auto mapper = addVrfEncapMapper(&vrf, 0);
    auto plainTunnel = addVxlanTunnel("192.168.101.13");
    auto mappedTunnel = addVxlanTunnel("192.168.101.13", mapper);

    // each mapper next hop shares its VPP tunnel with a next hop the mapper doesn't reach
    std::map<std::string, sai_object_id_t> mappedNhs;
    uint8_t last = 0;
    for (const std::string dst : {"192.168.102.13", "192.168.102.14"})
    {
        const sai_mac_t plainMac = {0x02, 0x00, 0x00, 0x00, 0x0a, ++last};
        const sai_mac_t mappedMac = {0x02, 0x00, 0x00, 0x00, 0x0a, ++last};
        addEncapNextHop(plainTunnel, dst, plainMac, 4000);
        mappedNhs[dst] = addEncapNextHop(mappedTunnel, dst, mappedMac, 4000);
    }
    ASSERT_EQ(2u, vppCallsTo("vpp_vxlan_tunnel_add_del").size());

    // fail the tunnel recreate of whichever mapper next hop the map entry reaches last
    std::vector<sai_object_id_t> order;
    for (const auto& kv : m_sw->m_tunnel_mgr.m_tunnel_encap_nexthop_map)
    {
        for (const auto& mapped : mappedNhs)
        {
            if (mapped.second == kv.first)
            {
                order.push_back(kv.first);
            }
        }
    }
    ASSERT_EQ(2u, order.size());
    const auto first = order[0];
    const auto second = order[1];

    uint32_t firstSwIf = ~0u;
    uint32_t secondSwIf = ~0u;
    ASSERT_EQ(SAI_STATUS_SUCCESS, m_sw->m_tunnel_mgr.get_tunnel_if(first, m_defaultVr, firstSwIf));
    ASSERT_EQ(SAI_STATUS_SUCCESS, m_sw->m_tunnel_mgr.get_tunnel_if(second, m_defaultVr, secondSwIf));

    const auto& secondKey = encapEntry(second, 4000).key;
    const auto& owners = m_sw->m_tunnel_mgr.m_shared_encap_tunnels.at(secondKey).owner_neighbors;
    ASSERT_EQ(2u, owners.size());
    vppMock().ip4NbrFailures.insert(std::make_tuple(std::next(owners.begin())->second.nbr_ip.addr.ip4, secondSwIf, false));
    vppMock().calls.clear();

    auto failedEntry = addVrfEncapMapEntry(mapper, vrf, 4000, SAI_STATUS_FAILURE);
    vppMock().ip4NbrFailures.clear();

    EXPECT_EQ(nullptr, m_sw->get_sai_object(SAI_OBJECT_TYPE_TUNNEL_MAP_ENTRY, sai_serialize_object_id(failedEntry)));

    // the first got its decap BVI and a decap_any tunnel, then lost both
    auto bvis = vppCallsTo("create_bvi_interface");
    ASSERT_EQ(1u, bvis.size());
    EXPECT_EQ(1u, vppMock().callsTo("delete_bvi_interface", "bvi" + std::to_string(bvis[0].id)).size());
    EXPECT_TRUE(vppMock().interfaces.empty());

    uint32_t swIf = ~0u;
    ASSERT_EQ(SAI_STATUS_SUCCESS, m_sw->m_tunnel_mgr.get_tunnel_if(second, m_defaultVr, swIf));
    EXPECT_EQ(secondSwIf, swIf);
    ASSERT_EQ(SAI_STATUS_SUCCESS, m_sw->m_tunnel_mgr.get_tunnel_if(first, m_defaultVr, swIf));
    EXPECT_NE(firstSwIf, swIf);

    for (auto nh : {first, second})
    {
        const auto& entry = encapEntry(nh, 4000);
        EXPECT_FALSE(entry.has_decap);
        EXPECT_FALSE(entry.req.decap_any);
        EXPECT_EQ(nullptr, entry.tunnel_data.ip_vrf);
    }

    vppMock().calls.clear();
    addVrfEncapMapEntry(mapper, vrf, 4000);
    EXPECT_EQ(1u, vppCallsTo("create_bvi_interface").size());
    EXPECT_EQ(encapEntry(first, 4000).tunnel_data.bd_id,
              encapEntry(second, 4000).tunnel_data.bd_id);
    EXPECT_TRUE(encapEntry(first, 4000).has_decap);
    EXPECT_TRUE(encapEntry(second, 4000).has_decap);
}

TEST_F(SwitchVppSharedVxlanEncapTest, PortChangeCreatesDistinctSharedEncapTunnel)
{
    const sai_mac_t mac1 = {0x02, 0x00, 0x00, 0x00, 0x05, 0x01};
    auto tunnel = addVxlanTunnel("192.168.101.13");

    auto nh1 = addEncapNextHop(tunnel, "192.168.102.13", mac1, 3000);

    sai_attribute_t port_attr{};
    port_attr.id = SAI_SWITCH_ATTR_VXLAN_DEFAULT_PORT;
    port_attr.value.u16 = 4790;
    ASSERT_EQ(SAI_STATUS_SUCCESS, m_sw->set(SAI_OBJECT_TYPE_SWITCH, m_switchId, &port_attr));

    auto nh2 = addEncapNextHop(tunnel, "192.168.102.13", mac1, 3000);

    auto tcalls = vppCallsTo("vpp_vxlan_tunnel_add_del");
    ASSERT_EQ(2u, tcalls.size());

    uint32_t swif1 = ~0u;
    uint32_t swif2 = ~0u;
    ASSERT_EQ(SAI_STATUS_SUCCESS, m_sw->m_tunnel_mgr.get_tunnel_if(nh1, m_defaultVr, swif1));
    ASSERT_EQ(SAI_STATUS_SUCCESS, m_sw->m_tunnel_mgr.get_tunnel_if(nh2, m_defaultVr, swif2));
    EXPECT_NE(swif1, swif2);

    ASSERT_EQ(SAI_STATUS_SUCCESS, m_sw->remove(SAI_OBJECT_TYPE_NEXT_HOP, sai_serialize_object_id(nh1)));
    ASSERT_EQ(SAI_STATUS_SUCCESS, m_sw->remove(SAI_OBJECT_TYPE_NEXT_HOP, sai_serialize_object_id(nh2)));
}

TEST_F(SwitchVppSharedVxlanEncapTest, RebuildPreservesAllSharedNextHopMacsAndDropsRemovedMac)
{
    auto vrf = m_mgr->allocateNewObjectId(SAI_OBJECT_TYPE_VIRTUAL_ROUTER, m_switchId);
    ASSERT_EQ(SAI_STATUS_SUCCESS, m_sw->create_internal(
            SAI_OBJECT_TYPE_VIRTUAL_ROUTER, sai_serialize_object_id(vrf), m_switchId, 0, nullptr));
    ASSERT_EQ(0, m_sw->vpp_add_ip_vrf(vrf, 1002));

    auto mapper = m_mgr->allocateNewObjectId(SAI_OBJECT_TYPE_TUNNEL_MAP, m_switchId);
    sai_attribute_t mattr{};
    mattr.id = SAI_TUNNEL_MAP_ATTR_TYPE;
    mattr.value.s32 = SAI_TUNNEL_MAP_TYPE_VIRTUAL_ROUTER_ID_TO_VNI;
    ASSERT_EQ(SAI_STATUS_SUCCESS, m_sw->create(
            SAI_OBJECT_TYPE_TUNNEL_MAP, sai_serialize_object_id(mapper), m_switchId, 1, &mattr));

    auto tunnel = addVxlanTunnel("192.168.101.13", mapper);

    const sai_mac_t mac1 = {0x02, 0x00, 0x00, 0x00, 0x06, 0x01};
    const sai_mac_t mac2 = {0x02, 0x00, 0x00, 0x00, 0x06, 0x02};
    auto nh1 = addEncapNextHop(tunnel, "192.168.102.13", mac1, 4000);
    auto nh2 = addEncapNextHop(tunnel, "192.168.102.13", mac2, 4000);

    uint32_t oldSwif = ~0u;
    sai_ip_address_t nbr1{};
    sai_ip_address_t nbr2{};
    ASSERT_EQ(SAI_STATUS_SUCCESS, m_sw->m_tunnel_mgr.get_tunnel_if(nh1, m_defaultVr, oldSwif, false, &nbr1));
    uint32_t oldSwif2 = ~0u;
    ASSERT_EQ(SAI_STATUS_SUCCESS, m_sw->m_tunnel_mgr.get_tunnel_if(nh2, m_defaultVr, oldSwif2, false, &nbr2));
    ASSERT_EQ(oldSwif, oldSwif2);

    // Late VR-to-VNI map entry rebuilds the shared tunnel with decap_any=true.
    // Both active next-hop MAC rewrites must be restored on the rebuilt tunnel.
    vppMock().calls.clear();
    auto mapEntry = m_mgr->allocateNewObjectId(SAI_OBJECT_TYPE_TUNNEL_MAP_ENTRY, m_switchId);
    sai_attribute_t eattrs[4] = {};
    eattrs[0].id = SAI_TUNNEL_MAP_ENTRY_ATTR_TUNNEL_MAP_TYPE;
    eattrs[0].value.s32 = SAI_TUNNEL_MAP_TYPE_VIRTUAL_ROUTER_ID_TO_VNI;
    eattrs[1].id = SAI_TUNNEL_MAP_ENTRY_ATTR_TUNNEL_MAP;
    eattrs[1].value.oid = mapper;
    eattrs[2].id = SAI_TUNNEL_MAP_ENTRY_ATTR_VIRTUAL_ROUTER_ID_KEY;
    eattrs[2].value.oid = vrf;
    eattrs[3].id = SAI_TUNNEL_MAP_ENTRY_ATTR_VNI_ID_VALUE;
    eattrs[3].value.u32 = 4000;
    ASSERT_EQ(SAI_STATUS_SUCCESS, m_sw->create(
            SAI_OBJECT_TYPE_TUNNEL_MAP_ENTRY, sai_serialize_object_id(mapEntry), m_switchId, 4, eattrs));

    uint32_t newSwif = ~0u;
    ASSERT_EQ(SAI_STATUS_SUCCESS, m_sw->m_tunnel_mgr.get_tunnel_if(nh2, m_defaultVr, newSwif));
    EXPECT_NE(oldSwif, newSwif);

    bool addedMac1 = false;
    bool addedMac2 = false;
    for (const auto& c : vppCallsTo("ip4_nbr_add_del"))
    {
        if (c.flag && c.sub_id == newSwif)
        {
            if (c.name == "02:00:00:00:06:01" && c.id == nbr1.addr.ip4) addedMac1 = true;
            if (c.name == "02:00:00:00:06:02" && c.id == nbr2.addr.ip4) addedMac2 = true;
        }
    }
    EXPECT_TRUE(addedMac1);
    EXPECT_TRUE(addedMac2);

    // Remove the first next hop, then remove the map entry to trigger another
    // rebuild; only the remaining next hop's active MAC must be programmed.
    ASSERT_EQ(SAI_STATUS_SUCCESS, m_sw->remove(SAI_OBJECT_TYPE_NEXT_HOP, sai_serialize_object_id(nh1)));
    vppMock().calls.clear();
    ASSERT_EQ(SAI_STATUS_SUCCESS, m_sw->remove(SAI_OBJECT_TYPE_TUNNEL_MAP_ENTRY, sai_serialize_object_id(mapEntry)));

    uint32_t finalSwif = ~0u;
    ASSERT_EQ(SAI_STATUS_SUCCESS, m_sw->m_tunnel_mgr.get_tunnel_if(nh2, m_defaultVr, finalSwif));
    EXPECT_NE(newSwif, finalSwif);

    bool rebuiltMac1 = false;
    bool rebuiltMac2 = false;
    for (const auto& c : vppCallsTo("ip4_nbr_add_del"))
    {
        if (c.flag && c.sub_id == finalSwif)
        {
            if (c.name == "02:00:00:00:06:01") rebuiltMac1 = true;
            if (c.name == "02:00:00:00:06:02" && c.id == nbr2.addr.ip4) rebuiltMac2 = true;
        }
    }
    EXPECT_FALSE(rebuiltMac1);
    EXPECT_TRUE(rebuiltMac2);

    ASSERT_EQ(SAI_STATUS_SUCCESS, m_sw->remove(SAI_OBJECT_TYPE_NEXT_HOP, sai_serialize_object_id(nh2)));
}

TEST_F(SwitchVppSharedVxlanEncapTest, SameKeySameMacNextHopsKeepDistinctPathsInEcmp)
{
    sai_object_id_t vrf = SAI_NULL_OBJECT_ID;
    auto mapper = addVrfEncapMapper(&vrf);
    auto tunnel = addVxlanTunnel("192.168.101.13", mapper);

    const sai_mac_t sharedMac = {0x02, 0x00, 0x00, 0x00, 0x07, 0x01};
    // A mapper-derived next hop and an explicit-VNI next hop sharing the same
    // tunnel, VNI, and inner MAC must still get distinct neighbor IP identities.
    auto mappedNh = addEncapNextHop(tunnel, "192.168.102.13", sharedMac);
    auto explicitNh = addEncapNextHop(tunnel, "192.168.102.13", sharedMac, 4000);

    uint32_t swif1 = ~0u;
    uint32_t swif2 = ~0u;
    sai_ip_address_t nbr1{};
    sai_ip_address_t nbr2{};
    ASSERT_EQ(SAI_STATUS_SUCCESS, m_sw->m_tunnel_mgr.get_tunnel_if(mappedNh, vrf, swif1, true, &nbr1));
    ASSERT_EQ(SAI_STATUS_SUCCESS, m_sw->m_tunnel_mgr.get_tunnel_if(explicitNh, vrf, swif2, false, &nbr2));
    EXPECT_EQ(swif1, swif2);
    EXPECT_NE(nbr1.addr.ip4, nbr2.addr.ip4);

    // An ECMP route over both next hops must program two distinct paths.
    auto group = m_mgr->allocateNewObjectId(SAI_OBJECT_TYPE_NEXT_HOP_GROUP, m_switchId);
    sai_attribute_t gattr{};
    gattr.id = SAI_NEXT_HOP_GROUP_ATTR_TYPE;
    gattr.value.s32 = SAI_NEXT_HOP_GROUP_TYPE_DYNAMIC_UNORDERED_ECMP;
    ASSERT_EQ(SAI_STATUS_SUCCESS, m_sw->create(
            SAI_OBJECT_TYPE_NEXT_HOP_GROUP, sai_serialize_object_id(group), m_switchId, 1, &gattr));

    std::vector<sai_object_id_t> members;
    for (auto nh : {mappedNh, explicitNh})
    {
        auto member = m_mgr->allocateNewObjectId(SAI_OBJECT_TYPE_NEXT_HOP_GROUP_MEMBER, m_switchId);
        sai_attribute_t mattrs[2] = {};
        mattrs[0].id = SAI_NEXT_HOP_GROUP_MEMBER_ATTR_NEXT_HOP_GROUP_ID;
        mattrs[0].value.oid = group;
        mattrs[1].id = SAI_NEXT_HOP_GROUP_MEMBER_ATTR_NEXT_HOP_ID;
        mattrs[1].value.oid = nh;
        ASSERT_EQ(SAI_STATUS_SUCCESS, m_sw->create(
                SAI_OBJECT_TYPE_NEXT_HOP_GROUP_MEMBER, sai_serialize_object_id(member), m_switchId, 2, mattrs));
        members.push_back(member);
    }

    sai_route_entry_t routeEntry{};
    routeEntry.switch_id = m_switchId;
    routeEntry.vr_id = vrf;
    sai_deserialize_ip_prefix("198.51.100.0/24", routeEntry.destination);
    auto route = sai_serialize_route_entry(routeEntry);
    sai_attribute_t rattrs[2] = {};
    rattrs[0].id = SAI_ROUTE_ENTRY_ATTR_NEXT_HOP_ID;
    rattrs[0].value.oid = group;
    rattrs[1].id = SAI_ROUTE_ENTRY_ATTR_PACKET_ACTION;
    rattrs[1].value.s32 = SAI_PACKET_ACTION_FORWARD;
    vppMock().routeCalls.clear();
    ASSERT_EQ(SAI_STATUS_SUCCESS, m_sw->create(
            SAI_OBJECT_TYPE_ROUTE_ENTRY, route, m_switchId, 2, rattrs));
    ASSERT_EQ(1u, vppMock().routeCalls.size());
    const auto& rcall = vppMock().routeCalls.front();
    EXPECT_TRUE(rcall.isAdd);
    EXPECT_EQ(2u, rcall.nextHopCount);
    EXPECT_EQ((std::set<std::string>{sai_serialize_ip_address(nbr1), sai_serialize_ip_address(nbr2)}),
            std::set<std::string>(rcall.nextHops.begin(), rcall.nextHops.end()));

    ASSERT_EQ(SAI_STATUS_SUCCESS, m_sw->remove(SAI_OBJECT_TYPE_ROUTE_ENTRY, route));
    for (auto member : members)
    {
        ASSERT_EQ(SAI_STATUS_SUCCESS, m_sw->remove(
                SAI_OBJECT_TYPE_NEXT_HOP_GROUP_MEMBER, sai_serialize_object_id(member)));
    }
    ASSERT_EQ(SAI_STATUS_SUCCESS, m_sw->remove(SAI_OBJECT_TYPE_NEXT_HOP_GROUP, sai_serialize_object_id(group)));

    // Removing the first next hop deletes only its own neighbor IP and leaves
    // the surviving next hop's tunnel and neighbor path intact.
    vppMock().calls.clear();
    ASSERT_EQ(SAI_STATUS_SUCCESS, m_sw->remove(SAI_OBJECT_TYPE_NEXT_HOP, sai_serialize_object_id(mappedNh)));
    EXPECT_TRUE(vppCallsTo("vpp_vxlan_tunnel_add_del").empty());
    auto ncalls = vppCallsTo("ip4_nbr_add_del");
    ASSERT_EQ(1u, ncalls.size());
    EXPECT_FALSE(ncalls[0].flag);
    EXPECT_EQ(nbr1.addr.ip4, ncalls[0].id);

    uint32_t survivingSwif = ~0u;
    sai_ip_address_t survivingNbr{};
    ASSERT_EQ(SAI_STATUS_SUCCESS, m_sw->m_tunnel_mgr.get_tunnel_if(explicitNh, vrf, survivingSwif, false, &survivingNbr));
    EXPECT_EQ(swif2, survivingSwif);
    EXPECT_EQ(nbr2.addr.ip4, survivingNbr.addr.ip4);

    // Removing the last next hop tears down the shared tunnel.
    vppMock().calls.clear();
    ASSERT_EQ(SAI_STATUS_SUCCESS, m_sw->remove(SAI_OBJECT_TYPE_NEXT_HOP, sai_serialize_object_id(explicitNh)));
    auto tcalls = vppCallsTo("vpp_vxlan_tunnel_add_del");
    ASSERT_EQ(1u, tcalls.size());
    EXPECT_FALSE(tcalls[0].flag);
}

TEST_F(SwitchVppSharedVxlanEncapTest, PartialMultiVniRemoveRollsBackSharedOwnersAndVppState)
{
    auto vrf1 = m_mgr->allocateNewObjectId(SAI_OBJECT_TYPE_VIRTUAL_ROUTER, m_switchId);
    auto vrf2 = m_mgr->allocateNewObjectId(SAI_OBJECT_TYPE_VIRTUAL_ROUTER, m_switchId);
    ASSERT_EQ(SAI_STATUS_SUCCESS, m_sw->create_internal(
            SAI_OBJECT_TYPE_VIRTUAL_ROUTER, sai_serialize_object_id(vrf1), m_switchId, 0, nullptr));
    ASSERT_EQ(SAI_STATUS_SUCCESS, m_sw->create_internal(
            SAI_OBJECT_TYPE_VIRTUAL_ROUTER, sai_serialize_object_id(vrf2), m_switchId, 0, nullptr));
    ASSERT_EQ(0, m_sw->vpp_add_ip_vrf(vrf1, 1011));
    ASSERT_EQ(0, m_sw->vpp_add_ip_vrf(vrf2, 1012));

    auto mapper = m_mgr->allocateNewObjectId(SAI_OBJECT_TYPE_TUNNEL_MAP, m_switchId);
    sai_attribute_t mattr{};
    mattr.id = SAI_TUNNEL_MAP_ATTR_TYPE;
    mattr.value.s32 = SAI_TUNNEL_MAP_TYPE_VIRTUAL_ROUTER_ID_TO_VNI;
    ASSERT_EQ(SAI_STATUS_SUCCESS, m_sw->create(
            SAI_OBJECT_TYPE_TUNNEL_MAP, sai_serialize_object_id(mapper), m_switchId, 1, &mattr));

    auto addMapEntry = [&](sai_object_id_t vr, uint32_t vni) {
        auto entry = m_mgr->allocateNewObjectId(SAI_OBJECT_TYPE_TUNNEL_MAP_ENTRY, m_switchId);
        sai_attribute_t eattrs[4] = {};
        eattrs[0].id = SAI_TUNNEL_MAP_ENTRY_ATTR_TUNNEL_MAP_TYPE;
        eattrs[0].value.s32 = SAI_TUNNEL_MAP_TYPE_VIRTUAL_ROUTER_ID_TO_VNI;
        eattrs[1].id = SAI_TUNNEL_MAP_ENTRY_ATTR_TUNNEL_MAP;
        eattrs[1].value.oid = mapper;
        eattrs[2].id = SAI_TUNNEL_MAP_ENTRY_ATTR_VIRTUAL_ROUTER_ID_KEY;
        eattrs[2].value.oid = vr;
        eattrs[3].id = SAI_TUNNEL_MAP_ENTRY_ATTR_VNI_ID_VALUE;
        eattrs[3].value.u32 = vni;
        EXPECT_EQ(SAI_STATUS_SUCCESS, m_sw->create(
                SAI_OBJECT_TYPE_TUNNEL_MAP_ENTRY, sai_serialize_object_id(entry), m_switchId, 4, eattrs));
    };
    addMapEntry(vrf1, 4100);
    addMapEntry(vrf2, 4200);

    auto encapTunnel = addVxlanTunnel("192.168.101.13");
    auto vrfTunnel = addVxlanTunnel("192.168.101.13", mapper, true);

    const sai_mac_t mac1 = {0x02, 0x00, 0x00, 0x00, 0x08, 0x01};
    const sai_mac_t mac2 = {0x02, 0x00, 0x00, 0x00, 0x08, 0x02};
    // One explicit next hop shares VNI 4200, while the mapper next hop owns
    // both VNI 4100 (sole owner) and VNI 4200 (shared owner).
    auto sharedOther = addEncapNextHop(encapTunnel, "192.168.102.13", mac1, 4200);
    auto multiNh = addEncapNextHop(vrfTunnel, "192.168.102.13", mac2);
    ASSERT_EQ(2u, vppMock().interfaces.size());

    // Failing tunnel deletion while removing the mapper next hop must roll
    // back both the VPP changes and the shared-owner bookkeeping on VNI 4200.
    vppMock().calls.clear();
    vppMock().vxlanTunnelDelResult = -1;
    EXPECT_EQ(SAI_STATUS_FAILURE, m_sw->remove(SAI_OBJECT_TYPE_NEXT_HOP, sai_serialize_object_id(multiNh)));
    EXPECT_EQ(1u, m_sw->m_objectHash.at(SAI_OBJECT_TYPE_NEXT_HOP).count(sai_serialize_object_id(multiNh)));
    EXPECT_EQ(2u, vppMock().interfaces.size());

    // Removing the other sharer must keep the shared VNI 4200 tunnel alive,
    // proving the failed multi-VNI remove restored the mapper next hop's owner.
    vppMock().calls.clear();
    vppMock().vxlanTunnelDelResult = 0;
    ASSERT_EQ(SAI_STATUS_SUCCESS, m_sw->remove(SAI_OBJECT_TYPE_NEXT_HOP, sai_serialize_object_id(sharedOther)));
    EXPECT_TRUE(vppCallsTo("vpp_vxlan_tunnel_add_del").empty());
    EXPECT_EQ(2u, vppMock().interfaces.size());

    // Retrying the mapper next hop removal now deletes both tunnels and BVI interfaces.
    vppMock().calls.clear();
    ASSERT_EQ(SAI_STATUS_SUCCESS, m_sw->remove(SAI_OBJECT_TYPE_NEXT_HOP, sai_serialize_object_id(multiNh)));
    EXPECT_EQ(0u, m_sw->m_objectHash.at(SAI_OBJECT_TYPE_NEXT_HOP).count(sai_serialize_object_id(multiNh)));
    EXPECT_TRUE(vppMock().interfaces.empty());
    EXPECT_EQ(2u, vppCallsTo("vpp_vxlan_tunnel_add_del").size());
}

TEST_F(SwitchVppSharedVxlanEncapTest, DistinctRemoteEndpointsShareAVrfDecapBridge)
{
    auto mapper = addVrfEncapMapper();
    auto tunnel = addVxlanTunnel("192.168.101.13", mapper);
    const sai_mac_t mac = {0x02, 0x00, 0x00, 0x00, 0x05, 0x01};
    auto nh1 = addEncapNextHop(tunnel, "192.168.102.13", mac, 4000);
    auto nh2 = addEncapNextHop(tunnel, "192.168.102.14", mac, 4000);

    ASSERT_EQ(2u, vppCallsTo("vpp_vxlan_tunnel_add_del").size());
    ASSERT_EQ(1u, vppMock().interfaces.size());
    auto joins = vppCallsTo("set_sw_interface_l2_bridge_shg_by_index");
    ASSERT_EQ(2u, joins.size());
    EXPECT_EQ(joins[0].id, joins[1].id);
    EXPECT_NE(0u, joins[0].sub_id);
    EXPECT_EQ(joins[0].sub_id, joins[1].sub_id);

    ASSERT_EQ(SAI_STATUS_SUCCESS, m_sw->remove(SAI_OBJECT_TYPE_NEXT_HOP, sai_serialize_object_id(nh1)));
    EXPECT_TRUE(vppCallsTo("delete_bvi_interface").empty());
    ASSERT_EQ(SAI_STATUS_SUCCESS, m_sw->remove(SAI_OBJECT_TYPE_NEXT_HOP, sai_serialize_object_id(nh2)));
    EXPECT_EQ(1u, vppCallsTo("delete_bvi_interface").size());
    EXPECT_TRUE(vppMock().interfaces.empty());
}
