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
