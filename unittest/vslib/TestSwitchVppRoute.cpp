#include "SwitchVppTestHarness.h"
#include "meta/sai_serialize.h"

#include <set>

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
        m_port = port;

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

    sai_status_t setPacketAction(sai_int32_t packet_action)
    {
        SWSS_LOG_ENTER();
        sai_attribute_t attr = {};
        attr.id = SAI_ROUTE_ENTRY_ATTR_PACKET_ACTION;
        attr.value.s32 = packet_action;
        return m_sw->updateIpRoute(m_route, &attr);
    }

    sai_status_t updateNextHop(sai_object_id_t next_hop)
    {
        SWSS_LOG_ENTER();
        sai_attribute_t attr = {};
        attr.id = SAI_ROUTE_ENTRY_ATTR_NEXT_HOP_ID;
        attr.value.oid = next_hop;
        return m_sw->updateIpRoute(m_route, &attr);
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

    // A virtual router, registered with VPP table table_id unless that is the
    // largest uint32_t, which leaves it without a table.
    void addVirtualRouter(uint32_t table_id, sai_object_id_t& vr)
    {
        SWSS_LOG_ENTER();
        vr = m_mgr->allocateNewObjectId(SAI_OBJECT_TYPE_VIRTUAL_ROUTER, m_switchId);
        ASSERT_EQ(SAI_STATUS_SUCCESS, m_sw->create_internal(
                SAI_OBJECT_TYPE_VIRTUAL_ROUTER, sai_serialize_object_id(vr), m_switchId, 0, nullptr));
        if (table_id != UINT32_MAX)
        {
            std::string name = "vrf_" + std::to_string(table_id);
            m_sw->vrf_objMap[vr] = std::make_shared<IpVrfInfo>(vr, table_id, name, false);
        }
    }

    void addRouterInterface(sai_object_id_t vr, sai_object_id_t& rif)
    {
        SWSS_LOG_ENTER();
        rif = m_mgr->allocateNewObjectId(SAI_OBJECT_TYPE_ROUTER_INTERFACE, m_switchId);
        sai_attribute_t attrs[3] = {};
        attrs[0].id = SAI_ROUTER_INTERFACE_ATTR_TYPE;
        attrs[0].value.s32 = SAI_ROUTER_INTERFACE_TYPE_PORT;
        attrs[1].id = SAI_ROUTER_INTERFACE_ATTR_PORT_ID;
        attrs[1].value.oid = m_port;
        attrs[2].id = SAI_ROUTER_INTERFACE_ATTR_VIRTUAL_ROUTER_ID;
        attrs[2].value.oid = vr;
        ASSERT_EQ(SAI_STATUS_SUCCESS, m_sw->create_internal(
                SAI_OBJECT_TYPE_ROUTER_INTERFACE, sai_serialize_object_id(rif), m_switchId, 3, attrs));
    }

    // A route to the address family's leaked prefix in vr, through next_hop,
    // stored without being programmed.
    std::string storeRoute(sai_object_id_t vr, sai_object_id_t next_hop)
    {
        SWSS_LOG_ENTER();
        sai_route_entry_t route = {};
        route.switch_id = m_switchId;
        route.vr_id = vr;
        sai_deserialize_ip_prefix(leakedPrefix(), route.destination);
        auto key = sai_serialize_route_entry(route);
        sai_attribute_t attrs[2] = {};
        attrs[0].id = SAI_ROUTE_ENTRY_ATTR_NEXT_HOP_ID;
        attrs[0].value.oid = next_hop;
        attrs[1].id = SAI_ROUTE_ENTRY_ATTR_PACKET_ACTION;
        attrs[1].value.s32 = SAI_PACKET_ACTION_FORWARD;
        EXPECT_EQ(SAI_STATUS_SUCCESS, m_sw->create_internal(
                SAI_OBJECT_TYPE_ROUTE_ENTRY, key, m_switchId, 2, attrs));
        return key;
    }

    std::string leakedPrefix() const
    {
        SWSS_LOG_ENTER();

        return GetParam() ? "2001:db8:44::/64" : "203.0.113.0/24";
    }

    // The one VPP path of call is a lookup in table_id, with no interface.
    void expectTableLookup(const VppRouteCall& call, uint32_t vrf_id, uint32_t table_id)
    {
        SWSS_LOG_ENTER();
        EXPECT_EQ(vrf_id, call.vrfId);
        ASSERT_EQ(1u, call.nextHopCount);
        ASSERT_EQ(1u, call.nextHopTypes.size());
        EXPECT_EQ(VPP_NEXTHOP_TABLE_LOOKUP, call.nextHopTypes[0]);
        EXPECT_EQ(UINT32_MAX, call.nextHopSwIfIndexes[0]);
        EXPECT_EQ(table_id, call.nextHopTableIds[0]);
    }

    sai_object_id_t m_port = SAI_NULL_OBJECT_ID;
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
    sai_attribute_t attr = {};
    attr.id = SAI_ROUTE_ENTRY_ATTR_PACKET_ACTION;
    attr.value.s32 = SAI_PACKET_ACTION_DROP;
    ASSERT_EQ(SAI_STATUS_SUCCESS, m_sw->updateIpRoute(m_route, &attr));
    ASSERT_EQ(2u, vppMock().routeCalls.size());
    EXPECT_FALSE(vppMock().routeCalls[0].isAdd);
    EXPECT_TRUE(vppMock().routeCalls[1].isAdd);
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
    auto counter = m_mgr->allocateNewObjectId(SAI_OBJECT_TYPE_COUNTER, m_switchId);
    sai_attribute_t attr = {};
    attr.id = SAI_COUNTER_ATTR_TYPE;
    attr.value.s32 = SAI_COUNTER_TYPE_REGULAR;
    ASSERT_EQ(SAI_STATUS_SUCCESS, m_sw->create_internal(
            SAI_OBJECT_TYPE_COUNTER, sai_serialize_object_id(counter), m_switchId, 1, &attr));

    auto& stats = vppMock().routeStats[vppMock().routeStatsIndex];
    stats.packets = 100;
    attr.id = SAI_ROUTE_ENTRY_ATTR_COUNTER_ID;
    attr.value.oid = counter;
    ASSERT_EQ(SAI_STATUS_SUCCESS, m_sw->updateIpRoute(m_route, &attr));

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

// A route leaked into a VRF through a router interface of another VRF is looked
// up again in that VRF's table: one path with no interface and no next hop
// address. Adding it replaces any paths, removing it takes out only that path.
TEST_P(SwitchVppRouteTest, CrossVrfRouterInterfaceRouteLooksUpTheOtherTable)
{
    sai_object_id_t vr_a = SAI_NULL_OBJECT_ID;
    sai_object_id_t vr_b = SAI_NULL_OBJECT_ID;
    sai_object_id_t rif_b = SAI_NULL_OBJECT_ID;
    ASSERT_NO_FATAL_FAILURE(addVirtualRouter(10, vr_a));
    ASSERT_NO_FATAL_FAILURE(addVirtualRouter(20, vr_b));
    ASSERT_NO_FATAL_FAILURE(addRouterInterface(vr_b, rif_b));

    sai_route_entry_t route = {};
    route.switch_id = m_switchId;
    route.vr_id = vr_a;
    sai_deserialize_ip_prefix(leakedPrefix(), route.destination);
    auto key = sai_serialize_route_entry(route);
    sai_attribute_t attrs[2] = {};
    attrs[0].id = SAI_ROUTE_ENTRY_ATTR_NEXT_HOP_ID;
    attrs[0].value.oid = rif_b;
    attrs[1].id = SAI_ROUTE_ENTRY_ATTR_PACKET_ACTION;
    attrs[1].value.s32 = SAI_PACKET_ACTION_FORWARD;
    ASSERT_EQ(SAI_STATUS_SUCCESS, m_sw->addIpRoute(key, m_switchId, 2, attrs));
    ASSERT_EQ(1u, vppMock().routeCalls.size());
    EXPECT_TRUE(vppMock().routeCalls[0].isAdd);
    EXPECT_FALSE(vppMock().routeCalls[0].isMultipath);
    expectTableLookup(vppMock().routeCalls[0], 10, 20);

    ASSERT_EQ(SAI_STATUS_SUCCESS, m_sw->removeIpRoute(key));
    ASSERT_EQ(2u, vppMock().routeCalls.size());
    EXPECT_FALSE(vppMock().routeCalls[1].isAdd);
    EXPECT_TRUE(vppMock().routeCalls[1].isMultipath);
    expectTableLookup(vppMock().routeCalls[1], 10, 20);
}

// A router interface in the route's own VRF is a connected route, which VPP
// already has from the interface address.
TEST_P(SwitchVppRouteTest, SameVrfRouterInterfaceRouteIsNotProgrammed)
{
    sai_object_id_t vr_b = SAI_NULL_OBJECT_ID;
    sai_object_id_t rif_b = SAI_NULL_OBJECT_ID;
    ASSERT_NO_FATAL_FAILURE(addVirtualRouter(20, vr_b));
    ASSERT_NO_FATAL_FAILURE(addRouterInterface(vr_b, rif_b));

    for (auto route : {storeRoute(vr_b, rif_b), storeRoute(m_defaultVr, m_rif)})
    {
        auto obj = m_sw->get_sai_object(SAI_OBJECT_TYPE_ROUTE_ENTRY, route);
        ASSERT_NE(nullptr, obj);
        EXPECT_EQ(SAI_STATUS_SUCCESS, m_sw->IpRouteAddRemove(obj.get(), true));
    }
    EXPECT_TRUE(vppMock().routeCalls.empty());
}

// The default virtual router is table 0 even without a table of its own. A
// virtual router with no table is never taken for table 0.
TEST_P(SwitchVppRouteTest, CrossVrfRouteToTheDefaultTableButNotToAnUnknownOne)
{
    sai_object_id_t vr_a = SAI_NULL_OBJECT_ID;
    sai_object_id_t vr_c = SAI_NULL_OBJECT_ID;
    sai_object_id_t rif_c = SAI_NULL_OBJECT_ID;
    ASSERT_NO_FATAL_FAILURE(addVirtualRouter(10, vr_a));
    ASSERT_NO_FATAL_FAILURE(addVirtualRouter(UINT32_MAX, vr_c));
    ASSERT_NO_FATAL_FAILURE(addRouterInterface(vr_c, rif_c));

    auto to_default = m_sw->get_sai_object(SAI_OBJECT_TYPE_ROUTE_ENTRY, storeRoute(vr_a, m_rif));
    ASSERT_NE(nullptr, to_default);
    ASSERT_EQ(SAI_STATUS_SUCCESS, m_sw->IpRouteAddRemove(to_default.get(), true));
    ASSERT_EQ(1u, vppMock().routeCalls.size());
    expectTableLookup(vppMock().routeCalls[0], 10, 0);

    vppMock().routeCalls.clear();
    auto to_unknown = m_sw->get_sai_object(SAI_OBJECT_TYPE_ROUTE_ENTRY, storeRoute(m_defaultVr, rif_c));
    ASSERT_NE(nullptr, to_unknown);
    EXPECT_EQ(SAI_STATUS_SUCCESS, m_sw->IpRouteAddRemove(to_unknown.get(), true));
    EXPECT_TRUE(vppMock().routeCalls.empty());
}

// A route moving between a next hop and a router interface of another VRF
// swaps its paths in one add, in both directions, and a failed swap keeps the
// committed route.
TEST_P(SwitchVppRouteTest, ReplacesNextHopWithCrossVrfRouterInterfaceInPlace)
{
    sai_object_id_t vr_b = SAI_NULL_OBJECT_ID;
    sai_object_id_t rif_b = SAI_NULL_OBJECT_ID;
    ASSERT_NO_FATAL_FAILURE(addVirtualRouter(20, vr_b));
    ASSERT_NO_FATAL_FAILURE(addRouterInterface(vr_b, rif_b));

    vppMock().routeResults = {-1};
    EXPECT_EQ(SAI_STATUS_FAILURE, updateNextHop(rif_b));
    ASSERT_EQ(1u, vppMock().routeCalls.size());
    EXPECT_TRUE(vppMock().routeCalls[0].isAdd);
    expectNextHop(m_oldNextHop);

    vppMock().routeResults.clear();
    vppMock().routeCalls.clear();
    ASSERT_EQ(SAI_STATUS_SUCCESS, updateNextHop(rif_b));
    ASSERT_EQ(1u, vppMock().routeCalls.size());
    EXPECT_TRUE(vppMock().routeCalls[0].isAdd);
    EXPECT_FALSE(vppMock().routeCalls[0].isMultipath);
    expectTableLookup(vppMock().routeCalls[0], 0, 20);
    expectNextHop(rif_b);

    vppMock().routeCalls.clear();
    ASSERT_EQ(SAI_STATUS_SUCCESS, updateNextHop(m_newNextHop));
    ASSERT_EQ(1u, vppMock().routeCalls.size());
    const auto& call = vppMock().routeCalls[0];
    EXPECT_TRUE(call.isAdd);
    EXPECT_FALSE(call.isMultipath);
    EXPECT_EQ(std::vector<std::string>{m_newAddress}, call.nextHops);
    EXPECT_EQ(std::vector<vpp_nexthop_type_e>{VPP_NEXTHOP_NORMAL}, call.nextHopTypes);
    expectNextHop(m_newNextHop);
}

INSTANTIATE_TEST_SUITE_P(AddressFamilies, SwitchVppRouteTest, ::testing::Bool());
