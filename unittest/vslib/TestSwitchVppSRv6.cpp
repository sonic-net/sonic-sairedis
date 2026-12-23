#include "SwitchVppTestHarness.h"

#include "meta/sai_serialize.h"

#include <arpa/inet.h>
#include <endian.h>

#include <array>
#include <cstring>
#include <initializer_list>
#include <limits>
#include <string>
#include <vector>

using namespace saivs_test;

namespace
{
constexpr char LocalSid[] = "2001:db8:100:1::1";
constexpr char FirstSegment[] = "2001:db8:200::1";
constexpr char SecondSegment[] = "2001:db8:300::2";
constexpr char EncapSource[] = "2001:db8:400::7";
constexpr char AdjacencyIp[] = "2001:db8:500::9";
constexpr char AdjacencyInterface[] = "bobm0.100";
constexpr uint16_t AdjacencyVlan = 100;
constexpr uint32_t SteeringTable = 42;

void expectAddress(const vpp_ip_addr_t& address, const char* expected, int family = AF_INET6)
{
    SWSS_LOG_ENTER();

    ASSERT_EQ(family, address.sa_family);
    const void* bytes = family == AF_INET
        ? static_cast<const void*>(&address.addr.ip4.sin_addr)
        : static_cast<const void*>(&address.addr.ip6.sin6_addr);
    char text[INET6_ADDRSTRLEN] = {};
    ASSERT_NE(nullptr, inet_ntop(family, bytes, text, sizeof(text)));
    EXPECT_STREQ(expected, text);
}

void expectBindingSid(const vpp_ip_addr_t& bsid, sai_object_id_t sidlist)
{
    SWSS_LOG_ENTER();

    ASSERT_EQ(AF_INET6, bsid.sa_family);
    EXPECT_EQ(AF_INET6, bsid.addr.ip6.sin6_family);
    std::array<uint8_t, sizeof(sai_ip6_t)> expected{0xfe, 0xc0};
    const uint64_t networkOid = htobe64(sidlist);
    std::memcpy(expected.data() + sizeof(networkOid), &networkOid, sizeof(networkOid));
    std::array<uint8_t, sizeof(sai_ip6_t)> actual;
    std::memcpy(actual.data(), bsid.addr.ip6.sin6_addr.s6_addr, actual.size());
    EXPECT_EQ(expected, actual);
}

class SwitchVppSrv6Test : public SwitchVppTest
{
protected:
    sai_status_t createObject(sai_object_type_t type, sai_object_id_t& oid,
            std::initializer_list<sai_attribute_t> attrs)
    {
        SWSS_LOG_ENTER();

        oid = m_mgr->allocateNewObjectId(type, m_switchId);
        return m_sw->create(type, sai_serialize_object_id(oid), m_switchId,
                static_cast<uint32_t>(attrs.size()), attrs.begin());
    }

    sai_status_t createSidlist(sai_object_id_t& oid, sai_srv6_sidlist_type_t type)
    {
        SWSS_LOG_ENTER();

        oid = m_mgr->allocateNewObjectId(SAI_OBJECT_TYPE_SRV6_SIDLIST, m_switchId);
        return createSidlist(sai_serialize_object_id(oid), type);
    }

    // The first two segments are FirstSegment and SecondSegment, the others ::
    sai_status_t createSidlist(const std::string& key, sai_srv6_sidlist_type_t type, uint32_t segmentCount = 2)
    {
        SWSS_LOG_ENTER();

        std::vector<sai_ip6_t> segments(segmentCount);
        std::memset(segments.data(), 0, segments.size() * sizeof(sai_ip6_t));
        sai_deserialize_ipv6(FirstSegment, segments[0]);
        sai_deserialize_ipv6(SecondSegment, segments[1]);

        sai_attribute_t attrs[2] = {};
        attrs[0].id = SAI_SRV6_SIDLIST_ATTR_TYPE;
        attrs[0].value.s32 = type;
        attrs[1].id = SAI_SRV6_SIDLIST_ATTR_SEGMENT_LIST;
        attrs[1].value.segmentlist = {segmentCount, segments.data()};
        return m_sw->create(SAI_OBJECT_TYPE_SRV6_SIDLIST, key, m_switchId, 2, attrs);
    }

    std::string mySidKey() const
    {
        SWSS_LOG_ENTER();

        sai_my_sid_entry_t entry = {};
        entry.switch_id = m_switchId;
        entry.vr_id = m_defaultVr;
        entry.locator_block_len = 32;
        entry.locator_node_len = 16;
        entry.function_len = 16;
        sai_deserialize_ipv6(LocalSid, entry.sid);
        return sai_serialize_my_sid_entry(entry);
    }

    sai_status_t createMySid(const std::string& key)
    {
        SWSS_LOG_ENTER();

        sai_attribute_t attr = {};
        attr.id = SAI_MY_SID_ENTRY_ATTR_ENDPOINT_BEHAVIOR;
        attr.value.s32 = SAI_MY_SID_ENTRY_ENDPOINT_BEHAVIOR_DT6;
        return m_sw->create(SAI_OBJECT_TYPE_MY_SID_ENTRY, key, m_switchId, 1, &attr);
    }

    void createSteeringNextHop(sai_object_id_t sidlist, const char* source, sai_object_id_t& nextHop)
    {
        SWSS_LOG_ENTER();

        sai_object_id_t rif = SAI_NULL_OBJECT_ID;
        sai_attribute_t rifType = {};
        rifType.id = SAI_ROUTER_INTERFACE_ATTR_TYPE;
        rifType.value.s32 = SAI_ROUTER_INTERFACE_TYPE_LOOPBACK;
        sai_attribute_t vr = {};
        vr.id = SAI_ROUTER_INTERFACE_ATTR_VIRTUAL_ROUTER_ID;
        vr.value.oid = m_defaultVr;
        ASSERT_EQ(SAI_STATUS_SUCCESS, createObject(SAI_OBJECT_TYPE_ROUTER_INTERFACE, rif, {rifType, vr}));

        sai_object_id_t tunnel = SAI_NULL_OBJECT_ID;
        sai_attribute_t tunnelType = {};
        tunnelType.id = SAI_TUNNEL_ATTR_TYPE;
        tunnelType.value.s32 = SAI_TUNNEL_TYPE_SRV6;
        sai_attribute_t underlay = {};
        underlay.id = SAI_TUNNEL_ATTR_UNDERLAY_INTERFACE;
        underlay.value.oid = rif;
        if (source)
        {
            sai_attribute_t encapSource = {};
            encapSource.id = SAI_TUNNEL_ATTR_ENCAP_SRC_IP;
            sai_deserialize_ip_address(source, encapSource.value.ipaddr);
            ASSERT_EQ(SAI_STATUS_SUCCESS,
                    createObject(SAI_OBJECT_TYPE_TUNNEL, tunnel, {tunnelType, underlay, encapSource}));
        }
        else
        {
            ASSERT_EQ(SAI_STATUS_SUCCESS, createObject(SAI_OBJECT_TYPE_TUNNEL, tunnel, {tunnelType, underlay}));
        }

        sai_attribute_t attrs[3] = {};
        attrs[0].id = SAI_NEXT_HOP_ATTR_TYPE;
        attrs[0].value.s32 = SAI_NEXT_HOP_TYPE_SRV6_SIDLIST;
        attrs[1].id = SAI_NEXT_HOP_ATTR_SRV6_SIDLIST_ID;
        attrs[1].value.oid = sidlist;
        attrs[2].id = SAI_NEXT_HOP_ATTR_TUNNEL_ID;
        attrs[2].value.oid = tunnel;
        ASSERT_EQ(SAI_STATUS_SUCCESS, createObject(SAI_OBJECT_TYPE_NEXT_HOP, nextHop, {attrs[0], attrs[1], attrs[2]}));
    }

    std::string routeKey(sai_object_id_t vr, const char* prefix) const
    {
        SWSS_LOG_ENTER();

        sai_route_entry_t route = {};
        route.switch_id = m_switchId;
        route.vr_id = vr;
        sai_deserialize_ip_prefix(prefix, route.destination);
        return sai_serialize_route_entry(route);
    }

    sai_status_t createRoute(const std::string& key, sai_object_id_t nextHop)
    {
        SWSS_LOG_ENTER();

        m_sw->nbr_env_read = true;
        m_sw->nbr_active = true;

        sai_attribute_t attr = {};
        attr.id = SAI_ROUTE_ENTRY_ATTR_NEXT_HOP_ID;
        attr.value.oid = nextHop;
        return m_sw->create(SAI_OBJECT_TYPE_ROUTE_ENTRY, key, m_switchId, 1, &attr);
    }
};

struct EndpointCase
{
    const char* name;
    sai_my_sid_entry_endpoint_behavior_t behavior;
    sai_my_sid_entry_endpoint_behavior_flavor_t flavor = SAI_MY_SID_ENTRY_ENDPOINT_BEHAVIOR_FLAVOR_NONE;
    bool psp = false;
};

class SwitchVppSrv6MySidTest : public SwitchVppSrv6Test, public ::testing::WithParamInterface<EndpointCase>
{
protected:
    void createAdjacency(sai_object_id_t& nextHop)
    {
        SWSS_LOG_ENTER();

        // Local SID resolution needs the RIF attributes and the port's VPP interface mapping.
        const auto port = m_mgr->allocateNewObjectId(SAI_OBJECT_TYPE_PORT, m_switchId);
        ASSERT_EQ(SAI_STATUS_SUCCESS, m_sw->create_internal(
                SAI_OBJECT_TYPE_PORT, sai_serialize_object_id(port), m_switchId, 0, nullptr));
        ASSERT_NE(nullptr, m_sw->m_ifaceRegistry.addPhysicalPort("bobm0", "Ethernet0", port));

        const auto rif = m_mgr->allocateNewObjectId(SAI_OBJECT_TYPE_ROUTER_INTERFACE, m_switchId);
        sai_attribute_t rifAttrs[4] = {};
        rifAttrs[0].id = SAI_ROUTER_INTERFACE_ATTR_TYPE;
        rifAttrs[0].value.s32 = SAI_ROUTER_INTERFACE_TYPE_SUB_PORT;
        rifAttrs[1].id = SAI_ROUTER_INTERFACE_ATTR_PORT_ID;
        rifAttrs[1].value.oid = port;
        rifAttrs[2].id = SAI_ROUTER_INTERFACE_ATTR_VIRTUAL_ROUTER_ID;
        rifAttrs[2].value.oid = m_defaultVr;
        rifAttrs[3].id = SAI_ROUTER_INTERFACE_ATTR_OUTER_VLAN_ID;
        rifAttrs[3].value.u16 = AdjacencyVlan;
        ASSERT_EQ(SAI_STATUS_SUCCESS, m_sw->create_internal(
                SAI_OBJECT_TYPE_ROUTER_INTERFACE, sai_serialize_object_id(rif), m_switchId, 4, rifAttrs));

        sai_attribute_t type = {};
        type.id = SAI_NEXT_HOP_ATTR_TYPE;
        type.value.s32 = SAI_NEXT_HOP_TYPE_IP;
        sai_attribute_t ip = {};
        ip.id = SAI_NEXT_HOP_ATTR_IP;
        sai_deserialize_ip_address(AdjacencyIp, ip.value.ipaddr);
        sai_attribute_t rifId = {};
        rifId.id = SAI_NEXT_HOP_ATTR_ROUTER_INTERFACE_ID;
        rifId.value.oid = rif;
        ASSERT_EQ(SAI_STATUS_SUCCESS, createObject(SAI_OBJECT_TYPE_NEXT_HOP, nextHop, {type, ip, rifId}));
    }
};

TEST_P(SwitchVppSrv6MySidTest, AddsAndRemovesLocalSid)
{
    const auto& endpoint = GetParam();
    sai_my_sid_entry_t entry = {};
    entry.switch_id = m_switchId;
    entry.vr_id = m_defaultVr;
    entry.locator_block_len = 32;
    entry.locator_node_len = 16;
    entry.function_len = 16;
    entry.args_len = 64;
    sai_deserialize_ipv6(LocalSid, entry.sid);
    const auto key = sai_serialize_my_sid_entry(entry);

    sai_attribute_t attrs[3] = {};
    uint32_t count = 1;
    attrs[0].id = SAI_MY_SID_ENTRY_ATTR_ENDPOINT_BEHAVIOR;
    attrs[0].value.s32 = endpoint.behavior;
    if (endpoint.flavor != SAI_MY_SID_ENTRY_ENDPOINT_BEHAVIOR_FLAVOR_NONE)
    {
        attrs[count].id = SAI_MY_SID_ENTRY_ATTR_ENDPOINT_BEHAVIOR_FLAVOR;
        attrs[count++].value.s32 = endpoint.flavor;
    }
    const bool hasAdjacency = endpoint.behavior == SAI_MY_SID_ENTRY_ENDPOINT_BEHAVIOR_UA;
    if (hasAdjacency)
    {
        sai_object_id_t nextHop = SAI_NULL_OBJECT_ID;
        ASSERT_NO_FATAL_FAILURE(createAdjacency(nextHop));
        attrs[count].id = SAI_MY_SID_ENTRY_ATTR_NEXT_HOP_ID;
        attrs[count++].value.oid = nextHop;
    }

    const auto& calls = vppMock().mySidCalls;
    ASSERT_EQ(SAI_STATUS_SUCCESS, m_sw->create(SAI_OBJECT_TYPE_MY_SID_ENTRY, key, m_switchId, count, attrs));
    ASSERT_EQ(1u, calls.size());
    EXPECT_NE(nullptr, m_sw->get_sai_object(SAI_OBJECT_TYPE_MY_SID_ENTRY, key));
    ASSERT_EQ(SAI_STATUS_SUCCESS, m_sw->remove(SAI_OBJECT_TYPE_MY_SID_ENTRY, key));
    ASSERT_EQ(2u, calls.size());
    EXPECT_FALSE(calls.front().isDelete);
    EXPECT_TRUE(calls.back().isDelete);
    EXPECT_EQ(nullptr, m_sw->get_sai_object(SAI_OBJECT_TYPE_MY_SID_ENTRY, key));

    for (const auto& call : calls)
    {
        const auto& sid = call.entry;
        expectAddress(sid.localsid, LocalSid);
        EXPECT_EQ(static_cast<uint32_t>(endpoint.behavior), sid.behavior);
        EXPECT_EQ(endpoint.psp, sid.end_psp);
        EXPECT_EQ(entry.locator_block_len, sid.locator_block_len);
        EXPECT_EQ(entry.locator_node_len, sid.locator_node_len);
        EXPECT_EQ(entry.function_len, sid.function_len);
        EXPECT_EQ(entry.args_len, sid.args_len);
        EXPECT_EQ(0u, sid.fib_table);
        if (hasAdjacency)
        {
            expectAddress(sid.nh_addr, AdjacencyIp);
            EXPECT_EQ(0, std::memcmp(AdjacencyInterface, sid.hwif_name, sizeof(AdjacencyInterface)));
            EXPECT_EQ(AdjacencyVlan, sid.vlan_index);
        }
    }
}

INSTANTIATE_TEST_SUITE_P(EndpointBehaviors, SwitchVppSrv6MySidTest,
        ::testing::Values(
            EndpointCase{"End", SAI_MY_SID_ENTRY_ENDPOINT_BEHAVIOR_E, SAI_MY_SID_ENTRY_ENDPOINT_BEHAVIOR_FLAVOR_PSP, true},
            EndpointCase{"EndT", SAI_MY_SID_ENTRY_ENDPOINT_BEHAVIOR_T, SAI_MY_SID_ENTRY_ENDPOINT_BEHAVIOR_FLAVOR_USP},
            EndpointCase{"EndDT4", SAI_MY_SID_ENTRY_ENDPOINT_BEHAVIOR_DT4},
            EndpointCase{"EndDT6", SAI_MY_SID_ENTRY_ENDPOINT_BEHAVIOR_DT6},
            EndpointCase{"EndUDT4", SAI_MY_SID_ENTRY_ENDPOINT_BEHAVIOR_UDT4},
            EndpointCase{"EndUDT6", SAI_MY_SID_ENTRY_ENDPOINT_BEHAVIOR_UDT6},
            EndpointCase{"EndUN", SAI_MY_SID_ENTRY_ENDPOINT_BEHAVIOR_UN},
            EndpointCase{"EndUA", SAI_MY_SID_ENTRY_ENDPOINT_BEHAVIOR_UA}),
        [](const ::testing::TestParamInfo<EndpointCase>& testParam) { return testParam.param.name; });

struct SidlistCase
{
    const char* name;
    sai_srv6_sidlist_type_t type;
    bool isEncap;
};

class SwitchVppSrv6SidlistTest : public SwitchVppSrv6Test, public ::testing::WithParamInterface<SidlistCase>
{
};

TEST_P(SwitchVppSrv6SidlistTest, AddsOrderedSegmentsAndRemovesByBindingSid)
{
    const auto& mode = GetParam();
    sai_object_id_t sidlist = SAI_NULL_OBJECT_ID;
    ASSERT_EQ(SAI_STATUS_SUCCESS, createSidlist(sidlist, mode.type));
    const auto key = sai_serialize_object_id(sidlist);
    EXPECT_NE(nullptr, m_sw->get_sai_object(SAI_OBJECT_TYPE_SRV6_SIDLIST, key));

    const auto& mock = vppMock();
    ASSERT_EQ(1u, mock.sidlistAdds.size());
    const auto& added = mock.sidlistAdds.front();
    ASSERT_EQ(2u, added.sids.num_sids);
    expectAddress(added.sids.sids[0], FirstSegment);
    expectAddress(added.sids.sids[1], SecondSegment);
    expectBindingSid(added.bsid, sidlist);
    expectAddress(added.encap_src, "::");
    EXPECT_EQ(mode.isEncap, added.is_encap);
    EXPECT_EQ(std::numeric_limits<uint32_t>::max(), added.weight);
    EXPECT_EQ(std::numeric_limits<uint32_t>::max(), added.fib_table);
    EXPECT_EQ(0u, added.type);

    ASSERT_EQ(SAI_STATUS_SUCCESS, m_sw->remove(SAI_OBJECT_TYPE_SRV6_SIDLIST, key));
    ASSERT_EQ(1u, mock.sidlistDeletes.size());
    expectBindingSid(mock.sidlistDeletes.front(), sidlist);
    EXPECT_EQ(nullptr, m_sw->get_sai_object(SAI_OBJECT_TYPE_SRV6_SIDLIST, key));
}

INSTANTIATE_TEST_SUITE_P(HeadendModes, SwitchVppSrv6SidlistTest,
        ::testing::Values(
            SidlistCase{"Insert", SAI_SRV6_SIDLIST_TYPE_INSERT, false},
            SidlistCase{"InsertReduced", SAI_SRV6_SIDLIST_TYPE_INSERT_RED, false},
            SidlistCase{"Encaps", SAI_SRV6_SIDLIST_TYPE_ENCAPS, true},
            SidlistCase{"EncapsReduced", SAI_SRV6_SIDLIST_TYPE_ENCAPS_RED, true}),
        [](const ::testing::TestParamInfo<SidlistCase>& testParam) { return testParam.param.name; });

TEST_F(SwitchVppSrv6Test, BindingSidEncodesAllObjectIdBytesInNetworkOrder)
{
    const auto first = m_sw->m_tunnel_mgr_srv6.generate_bsid(0x0123456789abcdefULL);
    expectAddress(first, "fec0::123:4567:89ab:cdef");
    const auto second = m_sw->m_tunnel_mgr_srv6.generate_bsid(0x0123456789abcdeeULL);
    expectAddress(second, "fec0::123:4567:89ab:cdee");
}

struct SteeringCase
{
    const char* name;
    const char* prefix;
    const char* address;
    uint8_t prefixLength;
    int family;
    const char* encapSource;
};

class SwitchVppSrv6SteeringTest : public SwitchVppSrv6Test, public ::testing::WithParamInterface<SteeringCase>
{
};

TEST_P(SwitchVppSrv6SteeringTest, AddsAndRemovesSteeringForSidlistRoute)
{
    const auto& route = GetParam();
    sai_object_id_t sidlist = SAI_NULL_OBJECT_ID;
    ASSERT_EQ(SAI_STATUS_SUCCESS, createSidlist(sidlist, SAI_SRV6_SIDLIST_TYPE_ENCAPS));
    sai_object_id_t nextHop = SAI_NULL_OBJECT_ID;
    ASSERT_NO_FATAL_FAILURE(createSteeringNextHop(sidlist, route.encapSource, nextHop));

    sai_object_id_t vr = SAI_NULL_OBJECT_ID;
    ASSERT_EQ(SAI_STATUS_SUCCESS, createObject(SAI_OBJECT_TYPE_VIRTUAL_ROUTER, vr, {}));
    // The tap-free fixture does not provision VPP tables when it creates a VR.
    ASSERT_EQ(0, m_sw->vpp_add_ip_vrf(vr, SteeringTable));
    const auto key = routeKey(vr, route.prefix);
    auto& mock = vppMock();
    mock.calls.clear();

    ASSERT_EQ(SAI_STATUS_SUCCESS, createRoute(key, nextHop));
    ASSERT_EQ(1u, mock.srSteerCalls.size());
    EXPECT_NE(nullptr, m_sw->get_sai_object(SAI_OBJECT_TYPE_ROUTE_ENTRY, key));
    if (route.encapSource)
    {
        ASSERT_EQ(1u, mock.srEncapSources.size());
        expectAddress(mock.srEncapSources.front(), route.encapSource);
        const int sourceCall = vppCallIndex("vpp_sr_set_encap_source", "");
        ASSERT_GE(sourceCall, 0);
        EXPECT_LT(sourceCall, vppCallIndex("vpp_sr_steer_add_del", ""));
    }

    ASSERT_EQ(SAI_STATUS_SUCCESS, m_sw->remove(SAI_OBJECT_TYPE_ROUTE_ENTRY, key));
    ASSERT_EQ(2u, mock.srSteerCalls.size());
    EXPECT_FALSE(mock.srSteerCalls.front().isDelete);
    EXPECT_TRUE(mock.srSteerCalls.back().isDelete);
    EXPECT_EQ(nullptr, m_sw->get_sai_object(SAI_OBJECT_TYPE_ROUTE_ENTRY, key));
    EXPECT_TRUE(mock.routeCalls.empty());
    for (const auto& call : mock.srSteerCalls)
    {
        expectBindingSid(call.steer.bsid, sidlist);
        expectAddress(call.steer.prefix.address, route.address, route.family);
        EXPECT_EQ(route.prefixLength, call.steer.prefix.prefix_len);
        EXPECT_EQ(SteeringTable, call.steer.fib_table);
    }
    if (!route.encapSource)
    {
        EXPECT_TRUE(mock.srEncapSources.empty());
    }
}

INSTANTIATE_TEST_SUITE_P(Prefixes, SwitchVppSrv6SteeringTest,
        ::testing::Values(
            SteeringCase{"IPv4", "198.51.100.128/25", "198.51.100.128", 25, AF_INET, EncapSource},
            SteeringCase{"IPv6", "2001:db8:600:0:8000::/65", "2001:db8:600:0:8000::", 65, AF_INET6, EncapSource},
            SteeringCase{"DefaultSource", "2001:db8:600::/48", "2001:db8:600::", 48, AF_INET6, nullptr}),
        [](const ::testing::TestParamInfo<SteeringCase>& testParam) { return testParam.param.name; });

TEST_F(SwitchVppSrv6Test, EncapSourceFailurePreventsSteering)
{
    sai_object_id_t sidlist = SAI_NULL_OBJECT_ID;
    ASSERT_EQ(SAI_STATUS_SUCCESS, createSidlist(sidlist, SAI_SRV6_SIDLIST_TYPE_ENCAPS));
    sai_object_id_t nextHop = SAI_NULL_OBJECT_ID;
    ASSERT_NO_FATAL_FAILURE(createSteeringNextHop(sidlist, EncapSource, nextHop));
    const auto key = routeKey(m_defaultVr, "198.51.100.0/24");

    auto& mock = vppMock();
    mock.srEncapSourceResult = -1;
    EXPECT_EQ(SAI_STATUS_FAILURE, createRoute(key, nextHop));
    ASSERT_EQ(1u, mock.srEncapSources.size());
    expectAddress(mock.srEncapSources.front(), EncapSource);
    EXPECT_TRUE(mock.srSteerCalls.empty());
    EXPECT_EQ(nullptr, m_sw->get_sai_object(SAI_OBJECT_TYPE_ROUTE_ENTRY, key));
}

TEST_F(SwitchVppSrv6Test, LocalSidIsRemovedFromVppWhenItsSaiObjectCannotBeCreated)
{
    const auto key = mySidKey();
    const auto& calls = vppMock().mySidCalls;

    ASSERT_EQ(SAI_STATUS_SUCCESS, createMySid(key));

    // the same object again: VPP adds the entry, the SAI object is not created
    EXPECT_NE(SAI_STATUS_SUCCESS, createMySid(key));

    ASSERT_EQ(3u, calls.size());
    EXPECT_FALSE(calls[1].isDelete);
    EXPECT_TRUE(calls[2].isDelete);
    expectAddress(calls[2].entry.localsid, LocalSid);
    EXPECT_EQ(static_cast<uint32_t>(SAI_MY_SID_ENTRY_ENDPOINT_BEHAVIOR_DT6), calls[2].entry.behavior);
}

TEST_F(SwitchVppSrv6Test, SidlistWithTooManySegmentsIsNotAdded)
{
    const auto sidlist = m_mgr->allocateNewObjectId(SAI_OBJECT_TYPE_SRV6_SIDLIST, m_switchId);
    const auto key = sai_serialize_object_id(sidlist);

    EXPECT_EQ(SAI_STATUS_FAILURE, createSidlist(key, SAI_SRV6_SIDLIST_TYPE_ENCAPS, 17));

    EXPECT_TRUE(vppMock().sidlistAdds.empty());
    EXPECT_EQ(nullptr, m_sw->get_sai_object(SAI_OBJECT_TYPE_SRV6_SIDLIST, key));
}

TEST_F(SwitchVppSrv6Test, SidlistIsRemovedFromVppWhenItsSaiObjectCannotBeCreated)
{
    const auto sidlist = m_mgr->allocateNewObjectId(SAI_OBJECT_TYPE_SRV6_SIDLIST, m_switchId);
    const auto key = sai_serialize_object_id(sidlist);
    const auto& mock = vppMock();

    ASSERT_EQ(SAI_STATUS_SUCCESS, createSidlist(key, SAI_SRV6_SIDLIST_TYPE_ENCAPS));

    // the same object again: VPP adds the SID list, the SAI object is not created
    EXPECT_NE(SAI_STATUS_SUCCESS, createSidlist(key, SAI_SRV6_SIDLIST_TYPE_ENCAPS));

    EXPECT_EQ(2u, mock.sidlistAdds.size());
    ASSERT_EQ(1u, mock.sidlistDeletes.size());
    expectBindingSid(mock.sidlistDeletes.front(), sidlist);
}

TEST_F(SwitchVppSrv6Test, SteeringVppFailsToRemoveKeepsTheRoute)
{
    sai_object_id_t sidlist = SAI_NULL_OBJECT_ID;
    ASSERT_EQ(SAI_STATUS_SUCCESS, createSidlist(sidlist, SAI_SRV6_SIDLIST_TYPE_ENCAPS));
    sai_object_id_t nextHop = SAI_NULL_OBJECT_ID;
    ASSERT_NO_FATAL_FAILURE(createSteeringNextHop(sidlist, nullptr, nextHop));
    const auto key = routeKey(m_defaultVr, "198.51.100.0/24");
    ASSERT_EQ(SAI_STATUS_SUCCESS, createRoute(key, nextHop));

    auto& mock = vppMock();
    mock.srSteerResult = -1;

    EXPECT_EQ(SAI_STATUS_FAILURE, m_sw->remove(SAI_OBJECT_TYPE_ROUTE_ENTRY, key));
    EXPECT_NE(nullptr, m_sw->get_sai_object(SAI_OBJECT_TYPE_ROUTE_ENTRY, key));

    mock.srSteerResult = 0;

    EXPECT_EQ(SAI_STATUS_SUCCESS, m_sw->remove(SAI_OBJECT_TYPE_ROUTE_ENTRY, key));
    EXPECT_EQ(nullptr, m_sw->get_sai_object(SAI_OBJECT_TYPE_ROUTE_ENTRY, key));
}
}
