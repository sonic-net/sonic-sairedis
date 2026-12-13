#include "MockVppXlate.h"
#include "SwitchVppTestHarness.h"
#include "vpp/EventPayloadVppEvent.h"
#include "vpp/SwitchVppUtils.h"
#include "vpp/vppxlate/SaiIntfStats.h"
#include "vpp/vppxlate/SaiVppXlate.h"
#include "ContextConfigContainer.h"
#include "EventPayloadNotification.h"
#include "HostInterfaceInfo.h"
#include "SwitchConfigContainer.h"
#include "meta/DummySaiInterface.h"
#include "meta/Meta.h"
#include "meta/sai_serialize.h"
#include "saivs.h"

#include <gtest/gtest.h>

#include <arpa/inet.h>

#include <algorithm>
#include <array>
#include <cerrno>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <deque>
#include <map>
#include <memory>
#include <string>
#include <set>
#include <tuple>
#include <vector>
#include <unistd.h>

using namespace saivs;

namespace
{
    /*
     * The classify tables, sessions and interface bindings SwitchVpp creates,
     * so a test can ask what VPP would do with a given frame.
     */
    struct ClassifyTable
    {
        uint32_t skip;
        uint32_t match;
        uint32_t next_table;
        std::vector<uint8_t> mask;
        std::map<std::vector<uint8_t>, uint32_t> sessions; // masked key -> hit next
    };

    std::map<uint32_t, ClassifyTable> g_tables;
    uint32_t g_nextTableIndex = 0;

    // interface -> l2 input tables {ip4, ip6, other}
    std::map<std::string, std::array<uint32_t, 3>> g_l2Tables;

    const uint32_t MISS = ~0u;

    std::vector<uint8_t> maskedKey(
            const ClassifyTable& t,
            const uint8_t *data,
            size_t len)
    {
        SWSS_LOG_ENTER();

        std::vector<uint8_t> key(t.match * 16, 0);

        for (size_t i = 0; i < key.size(); i++)
        {
            size_t off = t.skip * 16 + i;

            key[i] = (uint8_t)((off < len ? data[off] : 0) & t.mask[i]);
        }

        return key;
    }

    // Walks a classify chain the way VPP does: the first hit's next index, or MISS.
    uint32_t classify(
            uint32_t table,
            const std::vector<uint8_t>& frame)
    {
        SWSS_LOG_ENTER();

        while (table != ~0u)
        {
            auto it = g_tables.find(table);

            if (it == g_tables.end())
            {
                return MISS;
            }

            auto s = it->second.sessions.find(maskedKey(it->second, frame.data(), frame.size()));

            if (s != it->second.sessions.end())
            {
                return s->second;
            }

            table = it->second.next_table;
        }

        return MISS;
    }

    // IPv4 API routes VPP holds: (table, prefix) -> next hop type. Tests can
    // inject a sequence of API failures before route state is changed.
    std::map<std::pair<uint32_t, std::string>, int> g_ip4Routes;
    std::vector<int> g_ip4RouteResults;

    // the IP2ME address set: the destinations the IP2ME policer meters on the punt path
    std::set<std::string> g_ip2meAddrs;

    // IPv6 multicast routes VPP holds. Accept paths are keyed by interface;
    // the shared local Forward path is keyed only by table and group. Tests can
    // inject a sequence of API results before state is changed.
    std::set<std::tuple<uint32_t, std::string, std::string>> g_ip6LocalMroutes;
    std::set<std::pair<uint32_t, std::string>> g_ip6LocalForwardMroutes;
    std::vector<int> g_ip6MrouteResults;

    uint32_t g_nextSwIfIndex = 100;
    int g_l2fibByIndexDelResult = 0;

    // destination address of each VXLAN tunnel the stub created, by sw_if_index
    std::map<uint32_t, std::string> g_vxlanTunnelDst;
    std::map<uint32_t, bool> g_vxlanTunnelDecapAny;
    // results of the next VXLAN tunnel creates; a failed one creates nothing
    std::vector<int> g_vxlanTunnelAddResults;

    std::string macStr(
            const uint8_t *mac)
    {
        SWSS_LOG_ENTER();

        char buf[18];

        snprintf(buf, sizeof(buf), "%02x:%02x:%02x:%02x:%02x:%02x",
                mac[0], mac[1], mac[2], mac[3], mac[4], mac[5]);

        return buf;
    }

    // position of the first recorded call matching api and name, or -1
    int vppCallIndex(
            const std::string& api,
            const std::string& name)
    {
        SWSS_LOG_ENTER();

        for (size_t i = 0; i < vppMock().calls.size(); i++)
        {
            if (vppMock().calls[i].api == api && vppMock().calls[i].name == name)
            {
                return (int)i;
            }
        }

        return -1;
    }

    std::vector<VppCall> vppCallsTo(
            const std::string& api)
    {
        SWSS_LOG_ENTER();

        std::vector<VppCall> calls;

        for (auto& call: vppMock().calls)
        {
            if (call.api == api)
            {
                calls.push_back(call);
            }
        }

        return calls;
    }

    std::vector<VppCall> vppCallsTo(
            const std::string& api,
            const std::string& name)
    {
        SWSS_LOG_ENTER();

        return vppMock().callsTo(api, name);
    }
}

extern "C" {

int __wrap_vpp_classify_table_create(uint32_t nbuckets, uint32_t memory_size,
                                     uint32_t skip_n_vectors, uint32_t match_n_vectors,
                                     uint32_t next_table_index, uint32_t miss_next_index,
                                     const uint8_t *mask, uint32_t mask_len,
                                     uint32_t *new_table_index)
{
    SWSS_LOG_ENTER();

    EXPECT_EQ(match_n_vectors * 16, mask_len);

    ClassifyTable t;

    t.skip = skip_n_vectors;
    t.match = match_n_vectors;
    t.next_table = next_table_index;
    t.mask.assign(mask, mask + mask_len);

    *new_table_index = g_nextTableIndex++;
    g_tables[*new_table_index] = t;
    return 0;
}

int __wrap_vpp_classify_table_delete(uint32_t table_index)
{
    SWSS_LOG_ENTER();

    // VPP would classify the interface's L2 output against the freed table
    for (const auto& kv: vppMock().l2OutputTables)
    {
        for (uint32_t bound: kv.second)
        {
            EXPECT_NE(table_index, bound) << "table deleted while bound to sw_if_index " << kv.first;
        }
    }
    g_tables.erase(table_index);
    return 0;
}

int __wrap_vpp_classify_session_add(uint32_t table_index, uint32_t hit_next_index,
                                    const uint8_t *match, uint32_t match_len,
                                    uint32_t opaque_index, int32_t advance, uint8_t action)
{
    SWSS_LOG_ENTER();

    vppMock().classifySessions.push_back({table_index, hit_next_index,
            std::vector<uint8_t>(match, match + match_len)});

    auto& t = g_tables.at(table_index);

    t.sessions[maskedKey(t, match, match_len)] = hit_next_index;
    return 0;
}

int __wrap_vpp_classify_session_del(uint32_t table_index, const uint8_t *match, uint32_t match_len)
{
    SWSS_LOG_ENTER();

    auto& t = g_tables.at(table_index);

    // VPP fails the delete of a session that is not there
    return t.sessions.erase(maskedKey(t, match, match_len)) == 1 ? 0 : -1;
}

int __wrap_vpp_classify_set_interface_l2_tables(const char *hwif_name, uint32_t ip4_table_index,
        uint32_t ip6_table_index, uint32_t other_table_index, bool is_input)
{
    SWSS_LOG_ENTER();

    g_l2Tables[hwif_name] = {ip4_table_index, ip6_table_index, other_table_index};
    return 0;
}

int __wrap_vpp_classify_set_interface_l2_tables_by_index(uint32_t sw_if_index, uint32_t ip4_table_index,
        uint32_t ip6_table_index, uint32_t other_table_index, bool is_input)
{
    SWSS_LOG_ENTER();

    if (is_input)
    {
        ADD_FAILURE() << "no L2 input classify by index is expected";
        return -1;
    }
    auto t = vppMock().vxlanTunnels.find(sw_if_index);
    const std::string src = t != vppMock().vxlanTunnels.end() ? t->second.src : "";

    if (ip4_table_index == ~0u && ip6_table_index == ~0u && other_table_index == ~0u)
    {
        if (vppMock().outputGuardUnbindFailSrcs.erase(src))
        {
            return -99;
        }
        vppMock().l2OutputTables.erase(sw_if_index);
    }
    else
    {
        if (vppMock().outputGuardBindFailSrcs.erase(src))
        {
            return -1;
        }
        vppMock().l2OutputTables[sw_if_index] = {ip4_table_index, ip6_table_index, other_table_index};
        if (vppMock().outputGuardBindReplyLostSrcs.erase(src))
        {
            return vppMock().outputGuardBindReplyLostRv;
        }
    }
    return 0;
}

int __wrap_ip_route_add_del(vpp_ip_route_t *route, bool is_add)
{
    SWSS_LOG_ENTER();

    if (route->prefix_addr.sa_family != AF_INET || route->nexthop_cnt < 1)
    {
        return 0;
    }

    char addr[INET_ADDRSTRLEN];

    inet_ntop(AF_INET, &route->prefix_addr.addr.ip4.sin_addr, addr, sizeof(addr));

    std::string prefix = std::string(addr) + "/" + std::to_string(route->prefix_len);

    vppMock().calls.push_back({"ip_route_add_del", prefix, route->vrf_id, 0, is_add});

    if (!vppMock().ipRouteResults.empty())
    {
        int result = vppMock().ipRouteResults.front();
        vppMock().ipRouteResults.erase(vppMock().ipRouteResults.begin());
        if (result != 0)
        {
            return result;
        }
    }

    if (!g_ip4RouteResults.empty())
    {
        int result = g_ip4RouteResults.front();
        g_ip4RouteResults.erase(g_ip4RouteResults.begin());
        if (result != 0)
        {
            return result;
        }
    }

    // VPP has no table to add the route to, or no route to delete (table 0 always exists)
    if (route->vrf_id != 0 && vppMock().vrfTables.count(route->vrf_id) == 0)
    {
        return -1;
    }

    auto key = std::make_pair(route->vrf_id, prefix);

    if (is_add)
    {
        g_ip4Routes[key] = route->nexthop[0].type;
        return 0;
    }

    return g_ip4Routes.erase(key) == 1 ? 0 : -1;
}

int __wrap_ip6_mroute_local_add_del(uint32_t table_id, const uint8_t grp[16], uint8_t grp_len,
                                    const char *accept_hwif, bool with_local_path, bool is_add)
{
    SWSS_LOG_ENTER();

    if (!g_ip6MrouteResults.empty())
    {
        int result = g_ip6MrouteResults.front();
        g_ip6MrouteResults.erase(g_ip6MrouteResults.begin());
        if (result != 0)
        {
            return result;
        }
    }

    char addr[INET6_ADDRSTRLEN];

    inet_ntop(AF_INET6, grp, addr, sizeof(addr));

    const std::string prefix = std::string(addr) + "/" + std::to_string(grp_len);
    auto key = std::make_tuple(table_id, prefix, std::string(accept_hwif));
    auto forward = std::make_pair(table_id, prefix);

    if (is_add)
    {
        g_ip6LocalMroutes.insert(key);
        if (with_local_path)
        {
            g_ip6LocalForwardMroutes.insert(forward);
        }
        return 0;
    }

    // VPP fails the removal of paths that are not there.
    if (g_ip6LocalMroutes.erase(key) != 1)
    {
        return -1;
    }
    if (with_local_path)
    {
        g_ip6LocalForwardMroutes.erase(forward);
    }
    return 0;
}

int __wrap_vpp_sonic_ext_copp_ip2me_addr_add_del(uint32_t addr, bool is_add)
{
    SWSS_LOG_ENTER();

    char text[INET_ADDRSTRLEN];

    inet_ntop(AF_INET, &addr, text, sizeof(text));

    // a set: adding an address twice or deleting a missing one is a no-op
    if (is_add)
    {
        g_ip2meAddrs.insert(text);
    }
    else
    {
        g_ip2meAddrs.erase(text);
    }

    return 0;
}

int __wrap_l2fib_add_del(const char *hwif_name, const uint8_t *mac, uint32_t bd_id, bool is_add, bool is_static_mac)
{
    SWSS_LOG_ENTER();

    vppMock().calls.push_back({"l2fib_add_del", std::string(hwif_name ? hwif_name : "") + " " + macStr(mac), bd_id, is_static_mac, is_add});
    return is_add ? 0 : vppMock().l2fibDelResult;
}

int __wrap_l2fib_flush_all()
{
    SWSS_LOG_ENTER();

    vppMock().calls.push_back({"l2fib_flush_all", "", 0, 0, false});
    return 0;
}

int __wrap_l2fib_flush_int(const char *hwif_name)
{
    SWSS_LOG_ENTER();

    vppMock().calls.push_back({"l2fib_flush_int", hwif_name ? hwif_name : "", 0, 0, false});
    return 0;
}

int __wrap_l2fib_flush_bd(uint32_t bd_id)
{
    SWSS_LOG_ENTER();

    vppMock().calls.push_back({"l2fib_flush_bd", "", bd_id, 0, false});
    return 0;
}

/*
 * L2 VXLAN tunnels: name is the sw_if_index, id the bridge domain, sub_id the
 * split horizon group, flag enable. vpp_vxlan_tunnel_add_del: id is the VNI,
 * sub_id the sw_if_index a create hands out.
 */
int __wrap_vpp_vxlan_tunnel_add_del(vpp_vxlan_tunnel_t *tunnel, bool is_add, uint32_t *sw_if_index)
{
    SWSS_LOG_ENTER();

    char src[INET6_ADDRSTRLEN];
    char dst[INET6_ADDRSTRLEN];
    vpp_ip_addr_t_to_string(&tunnel->src_address, src, sizeof(src));
    vpp_ip_addr_t_to_string(&tunnel->dst_address, dst, sizeof(dst));
    // vxlanTunnelDelFailKeys entries are src|dst|vni
    std::string delFailKey = std::string(src) + "|" + dst + "|" + std::to_string(tunnel->vni);
    std::string key = std::string(src) + "|" + dst + "|" +
        std::to_string(tunnel->src_port) + "|" +
        std::to_string(tunnel->dst_port) + "|" +
        std::to_string(tunnel->vni);

    auto& mock = vppMock();
    if (is_add && mock.vxlanTunnelAddFailures > 0)
    {
        mock.vxlanTunnelAddFailures--;
        mock.failedVxlanTunnelAddDecapAny.push_back(tunnel->decap_any);
        return -1;
    }
    if (!is_add && mock.vxlanTunnelDelFailKeys.count(delFailKey))
    {
        return -1; // VNET_API_ERROR_UNSPECIFIED: VPP keeps the tunnel
    }
    if (mock.modelVxlanTunnelKeys)
    {
        // VPP makes and keys a tunnel with port 0 on the default port
        const uint16_t port = tunnel->src_port ? tunnel->src_port : 4789;
        const std::string vppKey = VppMock::vxlanTunnelKey(src, dst, tunnel->vni, port);

        if (is_add)
        {
            if (mock.vxlanTunnelKeys.count(vppKey))
            {
                mock.refusedVxlanTunnelAdds++;
                if (mock.vxlanTunnelRefusalRepliesLost > 0)
                {
                    mock.vxlanTunnelRefusalRepliesLost--;
                    return -99;
                }
                return -75; // VNET_API_ERROR_TUNNEL_EXIST
            }
            *sw_if_index = g_nextSwIfIndex++;
            g_vxlanTunnelDst[*sw_if_index] = dst;
            g_vxlanTunnelDecapAny[*sw_if_index] = tunnel->decap_any;
            mock.vxlanTunnels[*sw_if_index] = {src, dst, tunnel->vni, tunnel->decap_any, port};
            mock.vxlanTunnelKeys[vppKey] = *sw_if_index;
            if (tunnel->decap_any)
            {
                mock.vxlanTunnelKeys[VppMock::vxlanWildcardKey(src, tunnel->vni, port)] = *sw_if_index;
            }
            if (mock.vxlanTunnelAddReplyLostSrcs.erase(src))
            {
                return -99;
            }
        }
        else
        {
            if (mock.vxlanTunnelDelResult != 0)
            {
                return mock.vxlanTunnelDelResult;
            }
            auto key_it = mock.vxlanTunnelKeys.find(vppKey);
            if (key_it == mock.vxlanTunnelKeys.end())
            {
                // VNET_API_ERROR_NO_SUCH_ENTRY, which vpp_normalize_ret
                // turns into success
                return 0;
            }
            const uint32_t deleted = key_it->second;
            mock.vxlanTunnelKeys.erase(key_it);
            auto t_it = mock.vxlanTunnels.find(deleted);
            if (t_it != mock.vxlanTunnels.end())
            {
                const auto t = t_it->second;
                mock.vxlanTunnels.erase(t_it);
                if (t.decapAny)
                {
                    const std::string wildcard = VppMock::vxlanWildcardKey(t.src, t.vni, t.port);
                    mock.vxlanTunnelKeys.erase(wildcard);
                    for (const auto& kv : mock.vxlanTunnels)
                    {
                        if (kv.second.decapAny && kv.second.src == t.src && kv.second.vni == t.vni &&
                            kv.second.port == t.port)
                        {
                            mock.vxlanTunnelKeys[wildcard] = kv.first;
                            break;
                        }
                    }
                }
            }
            mock.deletedVxlanTunnels.push_back(deleted);
        }

        mock.calls.push_back({"vpp_vxlan_tunnel_add_del", "", tunnel->vni, is_add ? *sw_if_index : 0, is_add});
        return 0;
    }

    if (is_add)
    {
        if (!g_vxlanTunnelAddResults.empty())
        {
            int result = g_vxlanTunnelAddResults.front();
            g_vxlanTunnelAddResults.erase(g_vxlanTunnelAddResults.begin());
            if (result != 0)
            {
                return result;
            }
        }

        if (vppMock().rejectDuplicateVxlanTunnels && vppMock().activeVxlanTunnels.count(key))
        {
            return -13;
        }
        *sw_if_index = g_nextSwIfIndex++;
        g_vxlanTunnelDst[*sw_if_index] = dst;
        g_vxlanTunnelDecapAny[*sw_if_index] = tunnel->decap_any;
        vppMock().activeVxlanTunnels.insert(key);
    }
    else
    {
        if (vppMock().vxlanTunnelDelResult != 0)
        {
            return vppMock().vxlanTunnelDelResult;
        }
        vppMock().activeVxlanTunnels.erase(key);
    }

    vppMock().calls.push_back({"vpp_vxlan_tunnel_add_del", "", tunnel->vni, is_add ? *sw_if_index : 0, is_add});
    return 0;
}

int __wrap_set_sw_interface_l2_bridge_by_index(uint32_t sw_if_index, uint32_t bridge_id, bool l2_enable, uint32_t port_type)
{
    SWSS_LOG_ENTER();

    // split horizon group 0
    vppMock().calls.push_back({"set_sw_interface_l2_bridge_shg_by_index", std::to_string(sw_if_index), bridge_id, 0, l2_enable});
    return l2_enable && vppMock().joinByIndexReplyLost ? -99 : 0;
}

int __wrap_set_sw_interface_l2_bridge_shg_by_index(uint32_t sw_if_index, uint32_t bridge_id, bool l2_enable, uint32_t port_type, uint8_t shg)
{
    SWSS_LOG_ENTER();

    vppMock().calls.push_back({"set_sw_interface_l2_bridge_shg_by_index", std::to_string(sw_if_index), bridge_id, shg, l2_enable});
    return l2_enable && vppMock().shgJoinRepliesLost.count(sw_if_index) ? -99 : 0;
}

int __wrap_set_l2_interface_flags_by_index(uint32_t sw_if_index, vpp_bd_flags_t flags, bool enable)
{
    SWSS_LOG_ENTER();

    vppMock().calls.push_back({"set_l2_interface_flags_by_index", std::to_string(sw_if_index), (uint32_t)flags, 0, enable});
    return 0;
}

int __wrap_l2fib_add_del_by_index(uint32_t sw_if_index, const uint8_t *mac, uint32_t bd_id, bool is_add, bool is_static_mac)
{
    SWSS_LOG_ENTER();

    vppMock().calls.push_back({"l2fib_add_del_by_index", std::to_string(sw_if_index) + " " + macStr(mac), bd_id, is_static_mac, is_add});
    return is_add ? 0 : g_l2fibByIndexDelResult;
}

}

TEST(SwitchVpp, getLagMemberEgressDisableAction)
{
    using Action = SwitchVpp::LagMemberEgressDisableAction;

    EXPECT_EQ(Action::NONE, SwitchVpp::getLagMemberEgressDisableAction(false, true, false));
    EXPECT_EQ(Action::DISABLE, SwitchVpp::getLagMemberEgressDisableAction(true, true, false));
    EXPECT_EQ(Action::ENABLE, SwitchVpp::getLagMemberEgressDisableAction(false, true, true));
    EXPECT_EQ(Action::NONE, SwitchVpp::getLagMemberEgressDisableAction(true, true, true));
    EXPECT_EQ(Action::NONE, SwitchVpp::getLagMemberEgressDisableAction(false, false, false));
    EXPECT_EQ(Action::DISABLE, SwitchVpp::getLagMemberEgressDisableAction(true, false, false));
}

/*
 * Two front panel ports, SONiC's Ethernet4 and Ethernet40 on VPP interfaces
 * PORT_HWIF and OTHER_PORT_HWIF, the first name a prefix of the second, each
 * behind a bridge port, and VLAN 100. A tagged member of the VLAN
 * is VPP sub-interface <port>.100 in bridge domain 100. A sub-port router
 * interface on VLAN 200 is <port>.200. Both ports start admin down in VPP, as
 * they do before orchagent sets SAI_PORT_ATTR_ADMIN_STATE.
 *
 * The unit tests are built with access control checking disabled, so the
 * fixture reaches the protected and private SwitchVpp members directly.
 */
class SwitchVppSubIfAdminState : public ::testing::Test
{
    protected:

        void SetUp() override
        {
            vppMock().reset();
            auto sc = std::make_shared<SwitchConfig>(0, "");

            sc->m_saiSwitchType = SAI_SWITCH_TYPE_NPU;
            sc->m_switchType = SAI_VS_SWITCH_TYPE_VPP;
            sc->m_bootType = SAI_VS_BOOT_TYPE_COLD;
            sc->m_useTapDevice = false;
            sc->m_profileMap[SAI_KEY_VS_PORT_CONFIG_FILE] = "/dev/null";
            sc->m_laneMap = LaneMap::getDefaultLaneMap(0);
            sc->m_eventQueue = std::make_shared<EventQueue>(std::make_shared<Signal>());

            auto scc = std::make_shared<SwitchConfigContainer>();

            scc->insert(sc);

            m_mgr = std::make_shared<RealObjectIdManager>(0, scc);
            m_sw = std::make_shared<TestableSwitchVpp>(m_switchId, m_mgr, sc);

            sc->m_useTapDevice = true;

            m_vlan = m_mgr->allocateNewObjectId(SAI_OBJECT_TYPE_VLAN, m_switchId);

            sai_attribute_t vattr;

            vattr.id = SAI_VLAN_ATTR_VLAN_ID;
            vattr.value.u16 = VLAN_ID;

            ASSERT_EQ(SAI_STATUS_SUCCESS,
                    m_sw->create_internal(SAI_OBJECT_TYPE_VLAN, sai_serialize_object_id(m_vlan), m_switchId, 1, &vattr));

            addPort(PORT_HWIF, "Ethernet4", m_port, m_bridgePort);
            addPort(OTHER_PORT_HWIF, "Ethernet40", m_otherPort, m_otherBridgePort);

            vppMock().calls.clear();
            vppMock().adminUp.clear();
            vppMock().interfaces.clear();
        }

        void TearDown() override
        {
            m_sw->m_switchConfig->m_useTapDevice = false;
            m_sw.reset();
        }

        void addPort(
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
                    m_sw->create_internal(SAI_OBJECT_TYPE_PORT, sai_serialize_object_id(port), m_switchId, 1, &pattr));

            // what resolving the port by its lanes records
            ASSERT_NE(nullptr, m_sw->m_ifaceRegistry.addPhysicalPort(hwif, osif, port));

            bridgePort = m_mgr->allocateNewObjectId(SAI_OBJECT_TYPE_BRIDGE_PORT, m_switchId);

            sai_attribute_t battrs[2];

            battrs[0].id = SAI_BRIDGE_PORT_ATTR_TYPE;
            battrs[0].value.s32 = SAI_BRIDGE_PORT_TYPE_PORT;
            battrs[1].id = SAI_BRIDGE_PORT_ATTR_PORT_ID;
            battrs[1].value.oid = port;

            ASSERT_EQ(SAI_STATUS_SUCCESS,
                    m_sw->create_internal(SAI_OBJECT_TYPE_BRIDGE_PORT, sai_serialize_object_id(bridgePort), m_switchId, 2, battrs));
        }

        // orchagent adds the port to the VLAN as a tagged member
        sai_object_id_t addTaggedMember(
                sai_object_id_t bridgePort)
        {
            SWSS_LOG_ENTER();

            auto member = m_mgr->allocateNewObjectId(SAI_OBJECT_TYPE_VLAN_MEMBER, m_switchId);

            sai_attribute_t attrs[3];

            attrs[0].id = SAI_VLAN_MEMBER_ATTR_VLAN_ID;
            attrs[0].value.oid = m_vlan;
            attrs[1].id = SAI_VLAN_MEMBER_ATTR_BRIDGE_PORT_ID;
            attrs[1].value.oid = bridgePort;
            attrs[2].id = SAI_VLAN_MEMBER_ATTR_VLAN_TAGGING_MODE;
            attrs[2].value.s32 = SAI_VLAN_TAGGING_MODE_TAGGED;

            EXPECT_EQ(SAI_STATUS_SUCCESS, m_sw->createVlanMember(member, m_switchId, 3, attrs));

            return member;
        }

        void prepareUnregisteredPort()
        {
            SWSS_LOG_ENTER();

            ASSERT_EQ(1u, m_sw->m_ifaceRegistry.remove(PORT_HWIF));
            uint32_t lane = 4;
            sai_attribute_t attr = {};
            attr.id = SAI_PORT_ATTR_HW_LANE_LIST;
            attr.value.u32list.count = 1;
            attr.value.u32list.list = &lane;
            ASSERT_EQ(SAI_STATUS_SUCCESS, m_sw->set_internal(SAI_OBJECT_TYPE_PORT,
                        sai_serialize_object_id(m_port), &attr));

            m_sw->m_portConfigMap = std::make_shared<PortConfigMap>();
            ASSERT_TRUE(m_sw->m_portConfigMap->add({lane}, "Ethernet4"));
            m_sw->m_ifaceRegistry.m_osIfToHwIf["Ethernet4"] = PORT_HWIF;
            m_sw->m_ifaceRegistry.m_ifMapLoaded = true;
        }

        sai_object_id_t addDefaultUntaggedMember()
        {
            SWSS_LOG_ENTER();

            sai_attribute_t vlan = {};
            vlan.id = SAI_VLAN_ATTR_VLAN_ID;
            vlan.value.u16 = 1;
            EXPECT_EQ(SAI_STATUS_SUCCESS, m_sw->set_internal(SAI_OBJECT_TYPE_VLAN,
                        sai_serialize_object_id(m_vlan), &vlan));

            auto member = m_mgr->allocateNewObjectId(SAI_OBJECT_TYPE_VLAN_MEMBER, m_switchId);
            sai_attribute_t attrs[3] = {};
            attrs[0].id = SAI_VLAN_MEMBER_ATTR_VLAN_ID;
            attrs[0].value.oid = m_vlan;
            attrs[1].id = SAI_VLAN_MEMBER_ATTR_BRIDGE_PORT_ID;
            attrs[1].value.oid = m_bridgePort;
            attrs[2].id = SAI_VLAN_MEMBER_ATTR_VLAN_TAGGING_MODE;
            attrs[2].value.s32 = SAI_VLAN_TAGGING_MODE_UNTAGGED;
            // Factory VLAN members are created in SAI before VPP programming.
            EXPECT_EQ(SAI_STATUS_SUCCESS, m_sw->create_internal(SAI_OBJECT_TYPE_VLAN_MEMBER,
                        sai_serialize_object_id(member), m_switchId, 3, attrs));
            return member;
        }

        void expectDefaultMemberRetained(sai_object_id_t member)
        {
            SWSS_LOG_ENTER();

            EXPECT_EQ(1u, m_sw->m_objectHash[SAI_OBJECT_TYPE_VLAN_MEMBER].count(
                        sai_serialize_object_id(member)));
            EXPECT_EQ(nullptr, m_sw->m_ifaceRegistry.findByOid(m_port));
            EXPECT_EQ((std::set<std::string>{PORT_HWIF}), vppMock().bridgePorts);
            EXPECT_TRUE(vppMock().calls.empty());
            EXPECT_TRUE(vppMock().aclListCalls.empty());
        }

        // orchagent sets SAI_PORT_ATTR_ADMIN_STATE
        void setPortAdminState(
                sai_object_id_t port,
                bool is_up)
        {
            SWSS_LOG_ENTER();

            sai_attribute_t attr;

            attr.id = SAI_PORT_ATTR_ADMIN_STATE;
            attr.value.booldata = is_up;

            EXPECT_EQ(SAI_STATUS_SUCCESS, m_sw->setPort(port, &attr));
        }

        // a sub-port router interface on VLAN 200 sets its admin state
        void setSubPortAdminState(
                bool is_up)
        {
            SWSS_LOG_ENTER();

            EXPECT_EQ(SAI_STATUS_SUCCESS, m_sw->vpp_set_interface_state(m_port, SUB_PORT_VLAN_ID, is_up));
        }

        void installMemberAclPolicy()
        {
            SWSS_LOG_ENTER();

            auto ingress = m_mgr->allocateNewObjectId(SAI_OBJECT_TYPE_ACL_TABLE, m_switchId);
            auto egress = m_mgr->allocateNewObjectId(SAI_OBJECT_TYPE_ACL_TABLE, m_switchId);
            m_sw->m_acl_swindex_map[ingress] = 100;
            m_sw->m_acl_swindex_map[egress] = 101;
            m_sw->m_acl_default_created = true;
            m_sw->m_acl_default_swindex = 102;
            SwitchVpp::PortAclTables policy;
            policy.updateTable(ingress, true, true);
            policy.updateTable(egress, false, true);
            policy.ingressDefault = policy.egressDefault = true;
            ASSERT_EQ(SAI_STATUS_SUCCESS, m_sw->aclApplyInterfacePolicy(MEMBER_HWIF, policy));
            vppMock().aclListCalls.clear();
            vppMock().aclListAdminUp.clear();
        }

        void expectMemberAclPolicy(bool present)
        {
            SWSS_LOG_ENTER();

            const auto &actual = vppMock().aclLists.at(MEMBER_HWIF);
            EXPECT_EQ(present ? (std::vector<uint32_t>{100, 102}) : std::vector<uint32_t>{},
                    actual.ingress);
            EXPECT_EQ(present ? (std::vector<uint32_t>{101, 102}) : std::vector<uint32_t>{},
                    actual.egress);
        }

        void expectMemberRetained(sai_object_id_t member)
        {
            SWSS_LOG_ENTER();

            EXPECT_EQ(1u, m_sw->m_objectHash[SAI_OBJECT_TYPE_VLAN_MEMBER].count(
                        sai_serialize_object_id(member)));
            EXPECT_NE(nullptr, m_sw->m_ifaceRegistry.findByHwif(MEMBER_HWIF));
            EXPECT_TRUE(vppMock().callsTo("delete_sub_interface", PORT_HWIF).empty());
        }

        static constexpr uint16_t VLAN_ID = 100;
        static constexpr uint16_t SUB_PORT_VLAN_ID = 200;
        static constexpr const char *PORT_HWIF = "bobm1";
        static constexpr const char *OTHER_PORT_HWIF = "bobm10";
        static constexpr const char *MEMBER_HWIF = "bobm1.100";
        static constexpr const char *OTHER_MEMBER_HWIF = "bobm10.100";
        static constexpr const char *SUB_PORT_HWIF = "bobm1.200";

        const sai_object_id_t m_switchId = 0x2100000000;

        std::shared_ptr<RealObjectIdManager> m_mgr;

        std::shared_ptr<SwitchVpp> m_sw;

        sai_object_id_t m_vlan = SAI_NULL_OBJECT_ID;
        sai_object_id_t m_port = SAI_NULL_OBJECT_ID;
        sai_object_id_t m_bridgePort = SAI_NULL_OBJECT_ID;
        sai_object_id_t m_otherPort = SAI_NULL_OBJECT_ID;
        sai_object_id_t m_otherBridgePort = SAI_NULL_OBJECT_ID;
};

constexpr uint16_t SwitchVppSubIfAdminState::VLAN_ID;
constexpr uint16_t SwitchVppSubIfAdminState::SUB_PORT_VLAN_ID;
constexpr const char *SwitchVppSubIfAdminState::PORT_HWIF;
constexpr const char *SwitchVppSubIfAdminState::OTHER_PORT_HWIF;
constexpr const char *SwitchVppSubIfAdminState::MEMBER_HWIF;
constexpr const char *SwitchVppSubIfAdminState::OTHER_MEMBER_HWIF;
constexpr const char *SwitchVppSubIfAdminState::SUB_PORT_HWIF;

TEST_F(SwitchVppSubIfAdminState, DefaultMemberRemovalResolvesPortFromStoredLanes)
{
    prepareUnregisteredPort();
    auto member = addDefaultUntaggedMember();
    ASSERT_EQ(nullptr, m_sw->m_ifaceRegistry.findByOid(m_port));
    EXPECT_TRUE(vppMock().bridgePorts.empty());

    ASSERT_EQ(SAI_STATUS_SUCCESS, m_sw->removeVlanMember(member));

    EXPECT_EQ(0u, m_sw->m_objectHash[SAI_OBJECT_TYPE_VLAN_MEMBER].count(
                sai_serialize_object_id(member)));
    EXPECT_EQ(PORT_HWIF, m_sw->m_ifaceRegistry.resolveHwIfName(m_port, 0));
    EXPECT_EQ("Ethernet4", m_sw->m_ifaceRegistry.resolveOsIf(m_port));
    EXPECT_TRUE(vppMock().aclListCalls.empty());
}

TEST_F(SwitchVppSubIfAdminState, DefaultMemberRemovalRejectsUnmappedLanes)
{
    prepareUnregisteredPort();
    m_sw->m_portConfigMap = std::make_shared<PortConfigMap>();
    auto member = addDefaultUntaggedMember();
    vppMock().bridgePorts.insert(PORT_HWIF);

    EXPECT_EQ(SAI_STATUS_FAILURE, m_sw->removeVlanMember(member));

    expectDefaultMemberRetained(member);
}

TEST_F(SwitchVppSubIfAdminState, DefaultMemberRemovalRejectsMissingVppPort)
{
    prepareUnregisteredPort();
    auto member = addDefaultUntaggedMember();
    vppMock().missingInterfaces.insert(PORT_HWIF);
    vppMock().bridgePorts.insert(PORT_HWIF);

    EXPECT_EQ(SAI_STATUS_FAILURE, m_sw->removeVlanMember(member));

    expectDefaultMemberRetained(member);
}

TEST_F(SwitchVppSubIfAdminState, DefaultMemberRemovalRejectsUnregisteredLag)
{
    prepareUnregisteredPort();
    auto lag = m_mgr->allocateNewObjectId(SAI_OBJECT_TYPE_LAG, m_switchId);
    ASSERT_EQ(SAI_STATUS_SUCCESS, m_sw->create_internal(SAI_OBJECT_TYPE_LAG,
                sai_serialize_object_id(lag), m_switchId, 0, nullptr));
    sai_attribute_t attr = {};
    attr.id = SAI_BRIDGE_PORT_ATTR_PORT_ID;
    attr.value.oid = lag;
    ASSERT_EQ(SAI_STATUS_SUCCESS, m_sw->set_internal(SAI_OBJECT_TYPE_BRIDGE_PORT,
                sai_serialize_object_id(m_bridgePort), &attr));
    auto member = addDefaultUntaggedMember();
    vppMock().bridgePorts.insert(PORT_HWIF);

    EXPECT_EQ(SAI_STATUS_FAILURE, m_sw->removeVlanMember(member));

    expectDefaultMemberRetained(member);
    EXPECT_EQ(nullptr, m_sw->m_ifaceRegistry.findByOid(lag));
}

/*
 * A tagged member added while its port is still admin down: VPP refuses the
 * sub-interface's admin up, and nothing brought it up when the port came up,
 * so the member stayed down in VPP while CONFIG_DB, APPL_DB and STATE_DB all
 * said up.
 */
TEST_F(SwitchVppSubIfAdminState, TaggedMemberAddedWhileThePortIsDownComesUpWithThePort)
{
    addTaggedMember(m_bridgePort);

    auto calls = vppMock().callsTo("interface_set_state", MEMBER_HWIF);

    ASSERT_EQ(1u, calls.size());
    EXPECT_TRUE(calls[0].flag);
    EXPECT_NE(0u, calls[0].sub_id);
    EXPECT_FALSE(vppMock().isAdminUp(MEMBER_HWIF));

    setPortAdminState(m_port, true);

    EXPECT_TRUE(vppMock().isAdminUp(PORT_HWIF));
    EXPECT_TRUE(vppMock().isAdminUp(MEMBER_HWIF));

    calls = vppMock().callsTo("interface_set_state", MEMBER_HWIF);

    ASSERT_EQ(2u, calls.size());
    EXPECT_TRUE(calls[1].flag);
    EXPECT_EQ(0u, calls[1].sub_id);

    // applied once: a later port flap doesn't set it again
    setPortAdminState(m_port, false);
    setPortAdminState(m_port, true);

    EXPECT_EQ(2u, vppMock().callsTo("interface_set_state", MEMBER_HWIF).size());
}

TEST_F(SwitchVppSubIfAdminState, TaggedMemberAddedWhileThePortIsUpIsSetUpOnce)
{
    setPortAdminState(m_port, true);

    addTaggedMember(m_bridgePort);

    auto calls = vppMock().callsTo("interface_set_state", MEMBER_HWIF);

    ASSERT_EQ(1u, calls.size());
    EXPECT_TRUE(calls[0].flag);
    EXPECT_EQ(0u, calls[0].sub_id);
    EXPECT_TRUE(vppMock().isAdminUp(MEMBER_HWIF));

    // VPP keeps the sub-interface admin up across a port flap on its own
    setPortAdminState(m_port, false);
    setPortAdminState(m_port, true);

    EXPECT_EQ(1u, vppMock().callsTo("interface_set_state", MEMBER_HWIF).size());
    EXPECT_TRUE(vppMock().isAdminUp(MEMBER_HWIF));
}

TEST_F(SwitchVppSubIfAdminState, TaggedMemberRemovedBeforeThePortComesUpIsNotSetUp)
{
    auto member = addTaggedMember(m_bridgePort);

    EXPECT_FALSE(vppMock().isAdminUp(MEMBER_HWIF));

    EXPECT_EQ(SAI_STATUS_SUCCESS, m_sw->removeVlanMember(member));

    ASSERT_EQ(1u, vppMock().callsTo("delete_sub_interface", PORT_HWIF).size());

    vppMock().calls.clear();

    setPortAdminState(m_port, true);

    EXPECT_TRUE(vppMock().isAdminUp(PORT_HWIF));
    EXPECT_TRUE(vppMock().callsTo("interface_set_state", MEMBER_HWIF).empty());
}

TEST_F(SwitchVppSubIfAdminState, FailedMemberAclRemovalRestoresPolicyBeforeAdminUp)
{
    setPortAdminState(m_port, true);
    auto member = addTaggedMember(m_bridgePort);
    installMemberAclPolicy();
    // Model a lost reply after both ACL lists were cleared, then a successful restore.
    vppMock().aclListResults = {{-1, true}, {0, false}};

    EXPECT_EQ(SAI_STATUS_FAILURE, m_sw->removeVlanMember(member));

    expectMemberRetained(member);
    expectMemberAclPolicy(true);
    EXPECT_TRUE(vppMock().isAdminUp(MEMBER_HWIF));
    EXPECT_EQ(0u, m_sw->m_sub_if_admin_up_pending.count(MEMBER_HWIF));
    ASSERT_EQ(2u, vppMock().aclListCalls.size());
    EXPECT_TRUE(vppMock().aclListCalls.front().ingress.empty());
    EXPECT_TRUE(vppMock().aclListCalls.front().egress.empty());
    EXPECT_EQ((std::vector<bool>{false, false}), vppMock().aclListAdminUp);
}

TEST_F(SwitchVppSubIfAdminState, RejectedMemberAclRemovalRestoresAdminWithoutRebinding)
{
    setPortAdminState(m_port, true);
    auto member = addTaggedMember(m_bridgePort);
    installMemberAclPolicy();
    vppMock().aclListResult = -1;

    EXPECT_EQ(SAI_STATUS_FAILURE, m_sw->removeVlanMember(member));

    expectMemberRetained(member);
    expectMemberAclPolicy(true);
    EXPECT_TRUE(vppMock().isAdminUp(MEMBER_HWIF));
    EXPECT_EQ(1u, vppMock().aclListCalls.size());
}

TEST_F(SwitchVppSubIfAdminState, FailedMemberAclRemovalPreservesDeferredActivation)
{
    auto member = addTaggedMember(m_bridgePort);
    installMemberAclPolicy();
    vppMock().aclListResults = {{-1, true}, {0, false}};

    EXPECT_EQ(SAI_STATUS_FAILURE, m_sw->removeVlanMember(member));

    expectMemberRetained(member);
    expectMemberAclPolicy(true);
    EXPECT_FALSE(vppMock().isAdminUp(MEMBER_HWIF));
    EXPECT_EQ(1u, m_sw->m_sub_if_admin_up_pending.count(MEMBER_HWIF));
    EXPECT_EQ((std::vector<bool>{false, false}), vppMock().aclListAdminUp);
    setPortAdminState(m_port, true);
    EXPECT_TRUE(vppMock().isAdminUp(MEMBER_HWIF));
    expectMemberAclPolicy(true);
}

TEST_F(SwitchVppSubIfAdminState, FailedMemberAclRollbackCancelsDeferredActivation)
{
    auto member = addTaggedMember(m_bridgePort);
    installMemberAclPolicy();
    vppMock().aclListResults = {{-1, true}, {-1, false}};

    EXPECT_EQ(SAI_STATUS_FAILURE, m_sw->removeVlanMember(member));

    expectMemberRetained(member);
    expectMemberAclPolicy(false);
    EXPECT_FALSE(vppMock().isAdminUp(MEMBER_HWIF));
    EXPECT_EQ(0u, m_sw->m_sub_if_admin_up_pending.count(MEMBER_HWIF));
    setPortAdminState(m_port, true);
    EXPECT_FALSE(vppMock().isAdminUp(MEMBER_HWIF));
    expectMemberAclPolicy(false);
}

TEST_F(SwitchVppSubIfAdminState, FailedMemberAclRemovalPreservesExplicitAdminDown)
{
    setPortAdminState(m_port, true);
    auto member = addTaggedMember(m_bridgePort);
    ASSERT_EQ(0, m_sw->vpp_set_sub_interface_state(MEMBER_HWIF, false));
    installMemberAclPolicy();
    vppMock().aclListResults = {{-1, true}, {0, false}};

    EXPECT_EQ(SAI_STATUS_FAILURE, m_sw->removeVlanMember(member));

    expectMemberRetained(member);
    expectMemberAclPolicy(true);
    EXPECT_FALSE(vppMock().isAdminUp(MEMBER_HWIF));
    EXPECT_EQ(0u, m_sw->m_sub_if_admin_up_pending.count(MEMBER_HWIF));
}

TEST_F(SwitchVppSubIfAdminState, FailedMemberAclRollbackNeverActivatesUnverifiedPolicy)
{
    setPortAdminState(m_port, true);
    auto member = addTaggedMember(m_bridgePort);
    installMemberAclPolicy();
    vppMock().aclListResults = {{-1, true}, {-1, false}};
    vppMock().aclListReadResult = -1;

    EXPECT_EQ(SAI_STATUS_FAILURE, m_sw->removeVlanMember(member));

    expectMemberRetained(member);
    expectMemberAclPolicy(false);
    EXPECT_EQ(1u, m_sw->m_acl_interface_state_unknown.count(MEMBER_HWIF));
    EXPECT_FALSE(vppMock().isAdminUp(MEMBER_HWIF));
    EXPECT_EQ(0u, m_sw->m_sub_if_admin_up_pending.count(MEMBER_HWIF));
    setPortAdminState(m_port, false);
    setPortAdminState(m_port, true);
    EXPECT_FALSE(vppMock().isAdminUp(MEMBER_HWIF));
}

TEST_F(SwitchVppSubIfAdminState, FailedMemberAdminDownPreservesPolicyAndPendingActivation)
{
    auto member = addTaggedMember(m_bridgePort);
    installMemberAclPolicy();
    vppMock().adminResult = -1;

    EXPECT_EQ(SAI_STATUS_FAILURE, m_sw->removeVlanMember(member));

    expectMemberRetained(member);
    expectMemberAclPolicy(true);
    EXPECT_TRUE(vppMock().aclListCalls.empty());
    EXPECT_EQ(1u, m_sw->m_sub_if_admin_up_pending.count(MEMBER_HWIF));
    setPortAdminState(m_port, true);
    EXPECT_TRUE(vppMock().isAdminUp(MEMBER_HWIF));
}

TEST_F(SwitchVppSubIfAdminState, FailedMemberStateReadDoesNotChangePolicyOrAdmin)
{
    setPortAdminState(m_port, true);
    auto member = addTaggedMember(m_bridgePort);
    installMemberAclPolicy();
    vppMock().calls.clear();
    vppMock().settingsResult = -1;

    EXPECT_EQ(SAI_STATUS_FAILURE, m_sw->removeVlanMember(member));

    expectMemberRetained(member);
    expectMemberAclPolicy(true);
    EXPECT_TRUE(vppMock().isAdminUp(MEMBER_HWIF));
    EXPECT_TRUE(vppMock().aclListCalls.empty());
    EXPECT_TRUE(vppMock().callsTo("interface_set_state", MEMBER_HWIF).empty());
}

TEST_F(SwitchVppSubIfAdminState, FailedUnknownMemberPolicyReadCancelsDeferredActivation)
{
    auto member = addTaggedMember(m_bridgePort);
    installMemberAclPolicy();
    m_sw->m_acl_interface_state_unknown.insert(MEMBER_HWIF);
    vppMock().aclListReadResult = -1;

    EXPECT_EQ(SAI_STATUS_FAILURE, m_sw->removeVlanMember(member));

    expectMemberRetained(member);
    expectMemberAclPolicy(true);
    EXPECT_TRUE(vppMock().aclListCalls.empty());
    EXPECT_EQ(1u, m_sw->m_acl_interface_state_unknown.count(MEMBER_HWIF));
    EXPECT_EQ(0u, m_sw->m_sub_if_admin_up_pending.count(MEMBER_HWIF));
    setPortAdminState(m_port, true);
    EXPECT_FALSE(vppMock().isAdminUp(MEMBER_HWIF));
}

TEST_F(SwitchVppSubIfAdminState, FailedUnknownMemberAdminReadCancelsDeferredActivation)
{
    auto member = addTaggedMember(m_bridgePort);
    installMemberAclPolicy();
    m_sw->m_acl_interface_state_unknown.insert(MEMBER_HWIF);
    vppMock().settingsResult = -1;

    EXPECT_EQ(SAI_STATUS_FAILURE, m_sw->removeVlanMember(member));

    expectMemberRetained(member);
    expectMemberAclPolicy(true);
    EXPECT_TRUE(vppMock().aclListCalls.empty());
    EXPECT_EQ(1u, m_sw->m_acl_interface_state_unknown.count(MEMBER_HWIF));
    EXPECT_EQ(0u, m_sw->m_sub_if_admin_up_pending.count(MEMBER_HWIF));
    setPortAdminState(m_port, true);
    EXPECT_FALSE(vppMock().isAdminUp(MEMBER_HWIF));
}

/*
 * A port coming up must not touch the sub-interfaces of another port whose
 * name it is a prefix of.
 */
TEST_F(SwitchVppSubIfAdminState, OnlyThePortThatComesUpBringsItsMembersUp)
{
    addTaggedMember(m_bridgePort);
    addTaggedMember(m_otherBridgePort);

    setPortAdminState(m_port, true);

    EXPECT_TRUE(vppMock().isAdminUp(MEMBER_HWIF));
    EXPECT_FALSE(vppMock().isAdminUp(OTHER_MEMBER_HWIF));
    EXPECT_EQ(1u, vppMock().callsTo("interface_set_state", OTHER_MEMBER_HWIF).size());

    setPortAdminState(m_otherPort, true);

    EXPECT_TRUE(vppMock().isAdminUp(OTHER_MEMBER_HWIF));
}

/*
 * The router interface path: SAI_ROUTER_INTERFACE_ATTR_ADMIN_V4_STATE or
 * ADMIN_V6_STATE on a sub-port.
 */
TEST_F(SwitchVppSubIfAdminState, SubPortSetUpWhileThePortIsDownComesUpWithThePort)
{
    setSubPortAdminState(true);

    EXPECT_FALSE(vppMock().isAdminUp(SUB_PORT_HWIF));

    setPortAdminState(m_port, true);

    EXPECT_TRUE(vppMock().isAdminUp(SUB_PORT_HWIF));
}

TEST_F(SwitchVppSubIfAdminState, SubPortSetDownBeforeThePortComesUpStaysDown)
{
    setSubPortAdminState(true);
    setSubPortAdminState(false);

    auto calls = vppMock().callsTo("interface_set_state", SUB_PORT_HWIF);

    ASSERT_EQ(2u, calls.size());
    EXPECT_FALSE(calls[1].flag);
    EXPECT_EQ(0u, calls[1].sub_id);

    setPortAdminState(m_port, true);

    EXPECT_EQ(2u, vppMock().callsTo("interface_set_state", SUB_PORT_HWIF).size());
    EXPECT_FALSE(vppMock().isAdminUp(SUB_PORT_HWIF));
}

/*
 * The L2 punt classify sessions trap DHCPv4, ARP and IPv6 multicast to the
 * control plane. With sonic-ext's l2-trap-learn on, they send the frame to
 * sonic-ext-l2-trap-learn, so that VPP learns its source MAC, as an ASIC does;
 * LLDP's session never does. The first VLAN member sets up the sessions of
 * untagged and tagged members alike, once per process, and
 * sonicExtFeatureEnabled() keeps what VPP reports, so each case runs in a
 * process of its own.
 */
class SwitchVppL2TrapLearn : public SwitchVppSubIfAdminState
{
    protected:

        // the next index of each node a punt session can send a frame to
        enum : uint32_t
        {
            PUNT = 1,       // linux-cp-punt
            TRAP_FIXUP,     // sonic-ext-l2-trap-fixup
            VLAN_FILTER,    // sonic-ext-l2-vlan-filter
            TRAP_LEARN,     // sonic-ext-l2-trap-learn
        };

        // the nexts of the punt sessions, by what they match
        using Nexts = std::map<std::string, std::vector<uint32_t>>;

        // What a punt session matches: the ethertype of a tagged frame
        // follows its 802.1Q tag
        static std::string matched(
                const std::vector<uint8_t>& match)
        {
            SWSS_LOG_ENTER();

            auto u16 = [&match](size_t at) {
                return at + 1 < match.size() ? (match[at] << 8) | match[at + 1] : 0;
            };

            bool tagged = u16(16) != 0;
            std::string member = tagged ? "tagged " : "untagged ";

            if (u16(0) == 0x3333 && u16(2) == 0x0001 && u16(4) == 0x0002)
            {
                return member + "DHCPv6";
            }

            if (u16(0) == 0x3333)
            {
                return member + "IPv6 multicast";
            }

            switch (tagged ? u16(16) : u16(12))
            {
                case 0x0800:
                    return member + "DHCPv4";
                case 0x0806:
                    return member + "ARP";
                case 0x88cc:
                    return "LLDP";
                case 0x8100:
                    return "VLAN filter";
                default:
                    return "other";
            }
        }

        static Nexts puntNexts()
        {
            SWSS_LOG_ENTER();

            Nexts nexts;

            for (const auto& session: vppMock().classifySessions)
            {
                nexts[matched(session.match)].push_back(session.hit_next_index);
            }

            return nexts;
        }

        // the nexts, by the name of each node
        std::string str(
                const Nexts& nexts) const
        {
            SWSS_LOG_ENTER();

            std::map<uint32_t, std::string> names;

            for (const auto& node: NODES)
            {
                names[node.second] = node.first;
            }

            std::string s;

            for (const auto& kv: nexts)
            {
                s += "  " + kv.first + ":";

                for (auto next: kv.second)
                {
                    s += " " + (names.count(next) ? names[next] : std::to_string(next));
                }

                s += "\n";
            }

            return s;
        }

        // The punt sessions the first VLAN member sets up have the nexts
        // expected, with these sonic-ext features on and these nodes in VPP
        void expectPuntNexts(
                const std::set<std::string>& features,
                const std::map<std::string, uint32_t>& nodes,
                const Nexts& expected)
        {
            SWSS_LOG_ENTER();

            ::testing::FLAGS_gtest_death_test_style = "threadsafe";
            ASSERT_EXIT({
                vppMock().enabledFeatures = features;
                vppMock().nodeNexts = nodes;

                // This fixture verifies where active trap sessions point. A
                // DHCPv6 session exists only while a DHCPv6 TRAP is active.
                EXPECT_EQ(SAI_STATUS_SUCCESS,
                        m_sw->vpp_set_dhcp6_trap_state(true, false));
                addTaggedMember(m_bridgePort);

                auto nexts = puntNexts();

                if (nexts != expected)
                {
                    fprintf(stderr, "punt session nexts:\n%sexpected:\n%s",
                            str(nexts).c_str(), str(expected).c_str());
                }

                _exit(nexts == expected && !::testing::Test::HasFailure() ? 0 : 1);
            }, ::testing::ExitedWithCode(0), "");
        }

        const std::set<std::string> FEATURES = {"l2-trap-fixup", "l2-trap-learn", "l2-vlan-filter"};

        const std::map<std::string, uint32_t> NODES = {
            {"linux-cp-punt", PUNT},
            {"sonic-ext-l2-trap-fixup", TRAP_FIXUP},
            {"sonic-ext-l2-vlan-filter", VLAN_FILTER},
            {"sonic-ext-l2-trap-learn", TRAP_LEARN},
        };

        // the nexts without sonic-ext-l2-trap-learn, as before it; tagged
        // IPv6 multicast has a session in each of its two tables
        const Nexts NEXTS_WITHOUT_TRAP_LEARN = {
            {"untagged DHCPv4", {PUNT}},
            {"untagged DHCPv6", {PUNT}},
            {"untagged ARP", {PUNT}},
            {"untagged IPv6 multicast", {PUNT}},
            {"tagged DHCPv4", {TRAP_FIXUP}},
            {"tagged DHCPv6", {TRAP_FIXUP}},
            {"tagged ARP", {TRAP_FIXUP}},
            {"tagged IPv6 multicast", {TRAP_FIXUP, TRAP_FIXUP}},
            {"LLDP", {PUNT}},
            {"VLAN filter", {VLAN_FILTER}},
        };
};

TEST_F(SwitchVppL2TrapLearn, TrapsGoToTrapLearnWhenItIsOn)
{
    expectPuntNexts(FEATURES, NODES, {
        {"untagged DHCPv4", {TRAP_LEARN}},
        {"untagged DHCPv6", {TRAP_LEARN}},
        {"untagged ARP", {TRAP_LEARN}},
        {"untagged IPv6 multicast", {TRAP_LEARN}},
        {"tagged DHCPv4", {TRAP_LEARN}},
        {"tagged DHCPv6", {TRAP_LEARN}},
        {"tagged ARP", {TRAP_LEARN}},
        {"tagged IPv6 multicast", {TRAP_LEARN, TRAP_LEARN}},
        {"LLDP", {PUNT}},
        {"VLAN filter", {VLAN_FILTER}},
    });
}

TEST_F(SwitchVppL2TrapLearn, TrapsKeepTheirNextsWhenTrapLearnIsOff)
{
    expectPuntNexts({"l2-trap-fixup", "l2-vlan-filter"}, NODES, NEXTS_WITHOUT_TRAP_LEARN);
}

/*
 * A sonic-ext plugin that reports l2-trap-learn on without having its node.
 */
TEST_F(SwitchVppL2TrapLearn, TrapsKeepTheirNextsWhenVppHasNoTrapLearnNode)
{
    auto nodes = NODES;

    nodes.erase("sonic-ext-l2-trap-learn");

    expectPuntNexts(FEATURES, nodes, NEXTS_WITHOUT_TRAP_LEARN);
}

/*
 * sonic-ext-l2-trap-learn sends its copy of the frame to
 * sonic-ext-l2-trap-fixup, so it is not used without it.
 */
TEST_F(SwitchVppL2TrapLearn, TrapsDoNotGoToTrapLearnWithoutTrapFixup)
{
    expectPuntNexts({"l2-trap-learn", "l2-vlan-filter"}, NODES, {
        {"untagged DHCPv4", {PUNT}},
        {"untagged DHCPv6", {PUNT}},
        {"untagged ARP", {PUNT}},
        {"untagged IPv6 multicast", {PUNT}},
        {"LLDP", {PUNT}},
        {"VLAN filter", {VLAN_FILTER}},
    });
}

TEST(SwitchVpp, bfdStateEventAppliedOnEventQueueThread)
{
    auto sc = std::make_shared<SwitchConfig>(0, "");

    sc->m_saiSwitchType = SAI_SWITCH_TYPE_NPU;
    sc->m_switchType = SAI_VS_SWITCH_TYPE_VPP;
    sc->m_bootType = SAI_VS_BOOT_TYPE_COLD;
    sc->m_useTapDevice = false;
    sc->m_laneMap = LaneMap::getDefaultLaneMap();
    sc->m_eventQueue = std::make_shared<EventQueue>(std::make_shared<Signal>());

    auto scc = std::make_shared<SwitchConfigContainer>();
    scc->insert(sc);

    auto ridmgr = std::make_shared<RealObjectIdManager>(0, scc);
    auto swid = ridmgr->allocateNewSwitchObjectId("");

    SwitchVpp sw(swid, ridmgr, sc);

    // BFD notifications go to the switch's BFD session state change callback
    sai_attribute_t attr;
    attr.id = SAI_SWITCH_ATTR_BFD_SESSION_STATE_CHANGE_NOTIFY;
    attr.value.ptr = reinterpret_cast<void *>(0x1);

    ASSERT_EQ(SAI_STATUS_SUCCESS, sw.create_internal(SAI_OBJECT_TYPE_SWITCH,
                sai_serialize_object_id(swid), swid, 1, &attr));

    // A BFD session that is DOWN
    auto bfdOid = ridmgr->allocateNewObjectId(SAI_OBJECT_TYPE_BFD_SESSION, swid);

    attr.id = SAI_BFD_SESSION_ATTR_STATE;
    attr.value.s32 = SAI_BFD_SESSION_STATE_DOWN;

    ASSERT_EQ(SAI_STATUS_SUCCESS, sw.create_internal(SAI_OBJECT_TYPE_BFD_SESSION,
                sai_serialize_object_id(bfdOid), swid, 1, &attr));

    auto bfdState = [&sw, bfdOid]()
    {
        sai_attribute_t stateAttr;
        stateAttr.id = SAI_BFD_SESSION_ATTR_STATE;

        EXPECT_EQ(SAI_STATUS_SUCCESS, sw.get(SAI_OBJECT_TYPE_BFD_SESSION, bfdOid, 1, &stateAttr));

        return static_cast<sai_bfd_session_state_t>(stateAttr.value.s32);
    };

    // VPP reports the session UP
    auto *ev = static_cast<vpp_event_info_t *>(calloc(1, sizeof(vpp_event_info_t)));

    ASSERT_NE(nullptr, ev);

    auto &notif = ev->data.bfd_notif;

    ev->type = VPP_BFD_STATE_CHANGE;
    notif.state = VPP_API_BFD_STATE_UP;
    notif.local_addr.sa_family = AF_INET;
    notif.peer_addr.sa_family = AF_INET;

    ASSERT_EQ(1, inet_pton(AF_INET, "10.0.0.1", &notif.local_addr.addr.ip4.sin_addr));
    ASSERT_EQ(1, inet_pton(AF_INET, "10.0.0.2", &notif.peer_addr.addr.ip4.sin_addr));

    SwitchVpp::vpp_bfd_info_t key;
    memset(&key, 0, sizeof(key));
    vpp_ip_addr_t_to_sai_ip_address_t(notif.local_addr, key.local_addr);
    vpp_ip_addr_t_to_sai_ip_address_t(notif.peer_addr, key.peer_addr);
    sw.m_bfd_info_map[key] = bfdOid;

    // The VPP events thread takes the event (and frees it)
    deliverVppEvents({ev});

    ASSERT_TRUE(waitForVppEventsTaken());

    // It touches neither Meta nor the switch state, which need m_apimutex: it
    // only posts the event, for the vslib event queue thread to apply
    EXPECT_EQ(SAI_BFD_SESSION_STATE_DOWN, bfdState());

    ASSERT_EQ(1u, sc->m_eventQueue->size());

    auto event = sc->m_eventQueue->dequeue();

    ASSERT_EQ(EVENT_TYPE_PLATFORM_EVENT, event->getType());

    auto payload = std::dynamic_pointer_cast<EventPayloadVppEvent>(event->getPayload());

    ASSERT_NE(nullptr, payload);
    EXPECT_EQ(swid, payload->getSwitchId());
    EXPECT_EQ(VPP_BFD_STATE_CHANGE, payload->getEvent().type);
    EXPECT_EQ(nullptr, payload->getEvent().next);

    // The event queue thread applies it (with m_apimutex held)
    sw.syncOnPlatformEvent(payload);

    EXPECT_EQ(SAI_BFD_SESSION_STATE_UP, bfdState());

    ASSERT_EQ(1u, sc->m_eventQueue->size());

    event = sc->m_eventQueue->dequeue();

    ASSERT_EQ(EVENT_TYPE_NOTIFICATION, event->getType());

    auto ntf = std::dynamic_pointer_cast<EventPayloadNotification>(event->getPayload())->getNotification();

    EXPECT_EQ(SAI_SWITCH_NOTIFICATION_TYPE_BFD_SESSION_STATE_CHANGE, ntf->getNotificationType());
    EXPECT_NE(std::string::npos, ntf->getSerializedNotification().find("SAI_BFD_SESSION_STATE_UP"));
}

TEST(SwitchVpp, syncOnPlatformEventDropsUnusableEvents)
{
    auto sc = std::make_shared<SwitchConfig>(0, "");

    sc->m_saiSwitchType = SAI_SWITCH_TYPE_NPU;
    sc->m_switchType = SAI_VS_SWITCH_TYPE_VPP;
    sc->m_bootType = SAI_VS_BOOT_TYPE_COLD;
    sc->m_useTapDevice = false;
    sc->m_laneMap = LaneMap::getDefaultLaneMap();
    sc->m_eventQueue = std::make_shared<EventQueue>(std::make_shared<Signal>());

    auto scc = std::make_shared<SwitchConfigContainer>();
    scc->insert(sc);

    auto ridmgr = std::make_shared<RealObjectIdManager>(0, scc);
    auto swid = ridmgr->allocateNewSwitchObjectId("");

    SwitchVpp sw(swid, ridmgr, sc);

    sai_attribute_t attr;
    attr.id = SAI_SWITCH_ATTR_PORT_STATE_CHANGE_NOTIFY;
    attr.value.ptr = reinterpret_cast<void *>(0x1);

    ASSERT_EQ(SAI_STATUS_SUCCESS, sw.create_internal(SAI_OBJECT_TYPE_SWITCH,
                sai_serialize_object_id(swid), swid, 1, &attr));

    // A platform event that is not a VPP event
    sw.syncOnPlatformEvent(std::make_shared<EventPayloadPlatformEvent>(swid));

    // A link event for an interface that is not a port
    vpp_event_info_t ev;
    memset(&ev, 0, sizeof(ev));

    ev.type = VPP_INTF_LINK_STATUS;
    strncpy(ev.data.intf_status.hwif_name, "bvi1000", sizeof(ev.data.intf_status.hwif_name) - 1);
    ev.data.intf_status.link_up = true;

    sw.syncOnPlatformEvent(std::make_shared<EventPayloadVppEvent>(swid, ev));

    EXPECT_EQ(0u, sc->m_eventQueue->size());
}

/*
 * Link events VPP sent while the event socket was down are lost, so a reconnect
 * queues a link state resync behind the events read before the failure. A stale
 * DOWN read before the failure must not win over that resync, which reads the
 * link back UP. And the resync compares with what SONiC was last told, not with
 * what an earlier resync read.
 */
TEST(SwitchVpp, linkResyncFollowsQueuedLinkEvents)
{
    vppMock().reset();

    auto sc = std::make_shared<SwitchConfig>(0, "");

    sc->m_saiSwitchType = SAI_SWITCH_TYPE_NPU;
    sc->m_switchType = SAI_VS_SWITCH_TYPE_VPP;
    sc->m_bootType = SAI_VS_BOOT_TYPE_COLD;
    sc->m_useTapDevice = false;
    sc->m_laneMap = LaneMap::getDefaultLaneMap();
    sc->m_eventQueue = std::make_shared<EventQueue>(std::make_shared<Signal>());

    auto scc = std::make_shared<SwitchConfigContainer>();
    scc->insert(sc);

    auto ridmgr = std::make_shared<RealObjectIdManager>(0, scc);
    auto swid = ridmgr->allocateNewSwitchObjectId("");

    SwitchVpp sw(swid, ridmgr, sc);

    sai_attribute_t attr;
    attr.id = SAI_SWITCH_ATTR_PORT_STATE_CHANGE_NOTIFY;
    attr.value.ptr = reinterpret_cast<void *>(0x1);

    ASSERT_EQ(SAI_STATUS_SUCCESS, sw.create_internal(SAI_OBJECT_TYPE_SWITCH,
                sai_serialize_object_id(swid), swid, 1, &attr));

    // Port Ethernet4 is UP, with its host interface and its VPP interface
    auto port = ridmgr->allocateNewObjectId(SAI_OBJECT_TYPE_PORT, swid);

    attr.id = SAI_PORT_ATTR_OPER_STATUS;
    attr.value.s32 = SAI_PORT_OPER_STATUS_UP;

    ASSERT_EQ(SAI_STATUS_SUCCESS, sw.create_internal(SAI_OBJECT_TYPE_PORT,
                sai_serialize_object_id(port), swid, 1, &attr));

    ASSERT_NE(nullptr, sw.m_ifaceRegistry.addPhysicalPort("bobm1", "Ethernet4", port));

    // what sonic_vpp_ifmap.ini maps the host interface to
    sw.m_ifaceRegistry.m_osIfToHwIf["Ethernet4"] = "bobm1";
    sw.m_ifaceRegistry.m_ifMapLoaded = true;

    sw.m_hostif_info_map["Ethernet4"] = std::make_shared<HostInterfaceInfo>(0, -1, -1, "Ethernet4", port, sc->m_eventQueue);

    vppMock().linkUp["bobm1"] = true;

    auto operStatus = [&sw, port]()
    {
        sai_attribute_t statusAttr;
        statusAttr.id = SAI_PORT_ATTR_OPER_STATUS;

        EXPECT_EQ(SAI_STATUS_SUCCESS, sw.get(SAI_OBJECT_TYPE_PORT, port, 1, &statusAttr));

        return static_cast<sai_port_oper_status_t>(statusAttr.value.s32);
    };

    auto vppEvent = [](vpp_event_type_e type)
    {
        auto *ev = static_cast<vpp_event_info_t *>(calloc(1, sizeof(vpp_event_info_t)));

        ev->type = type;

        return ev;
    };

    auto *linkDown = vppEvent(VPP_INTF_LINK_STATUS);

    snprintf(linkDown->data.intf_status.hwif_name, sizeof(linkDown->data.intf_status.hwif_name), "%s", "bobm1");
    linkDown->data.intf_status.link_up = false;

    // An earlier reconnect's resync finds nothing to fix. Then the event thread
    // reads a link DOWN, the event socket fails, the link comes back UP while it
    // is down, and the reconnect queues a resync behind the DOWN.
    deliverVppEvents({vppEvent(VPP_INTF_LINK_RESYNC), linkDown, vppEvent(VPP_INTF_LINK_RESYNC)});

    ASSERT_TRUE(waitForVppEventsTaken());

    // The event thread posts them in that order...
    std::vector<std::shared_ptr<EventPayloadVppEvent>> posted;

    while (auto event = sc->m_eventQueue->dequeue())
    {
        ASSERT_EQ(EVENT_TYPE_PLATFORM_EVENT, event->getType());

        posted.push_back(std::dynamic_pointer_cast<EventPayloadVppEvent>(event->getPayload()));
    }

    ASSERT_EQ(3u, posted.size());
    EXPECT_EQ(VPP_INTF_LINK_RESYNC, posted[0]->getEvent().type);
    EXPECT_EQ(VPP_INTF_LINK_STATUS, posted[1]->getEvent().type);
    EXPECT_EQ(VPP_INTF_LINK_RESYNC, posted[2]->getEvent().type);

    // ...and the event queue thread applies them in that order
    std::vector<std::string> notified;

    auto apply = [&sw, &sc, &notified](std::shared_ptr<EventPayloadVppEvent> payload)
    {
        sw.syncOnPlatformEvent(payload);

        while (auto event = sc->m_eventQueue->dequeue())
        {
            EXPECT_EQ(EVENT_TYPE_NOTIFICATION, event->getType());

            auto ntf = std::dynamic_pointer_cast<EventPayloadNotification>(event->getPayload())->getNotification();

            EXPECT_EQ(SAI_SWITCH_NOTIFICATION_TYPE_PORT_STATE_CHANGE, ntf->getNotificationType());

            notified.push_back(ntf->getSerializedNotification());
        }
    };

    apply(posted[0]);

    EXPECT_TRUE(notified.empty());
    EXPECT_EQ(SAI_PORT_OPER_STATUS_UP, operStatus());

    apply(posted[1]);

    EXPECT_EQ(SAI_PORT_OPER_STATUS_DOWN, operStatus());

    apply(posted[2]);

    EXPECT_EQ(SAI_PORT_OPER_STATUS_UP, operStatus());

    ASSERT_EQ(2u, notified.size());
    EXPECT_NE(std::string::npos, notified[0].find("SAI_PORT_OPER_STATUS_DOWN"));
    EXPECT_NE(std::string::npos, notified[1].find("SAI_PORT_OPER_STATUS_UP"));
}

namespace
{
    std::shared_ptr<SwitchConfig> vppSwitchConfig()
    {
        SWSS_LOG_ENTER();

        auto sc = std::make_shared<SwitchConfig>(0, "");

        sc->m_saiSwitchType = SAI_SWITCH_TYPE_NPU;
        sc->m_switchType = SAI_VS_SWITCH_TYPE_VPP;
        sc->m_bootType = SAI_VS_BOOT_TYPE_COLD;
        sc->m_useTapDevice = false;
        sc->m_laneMap = LaneMap::getDefaultLaneMap();
        sc->m_eventQueue = std::make_shared<EventQueue>(std::make_shared<Signal>());

        return sc;
    }
}

/*
 * The event thread reads what VPP has sent as soon as it wakes up for it, and
 * pings VPP, to check the event socket, only after an interval with nothing to
 * read.
 */
TEST(SwitchVpp, eventThreadPingsOnlyAfterAQuietInterval)
{
    resetVppEventCalls();

    // An event is waiting when the event thread starts
    auto *ev = static_cast<vpp_event_info_t *>(calloc(1, sizeof(vpp_event_info_t)));

    ASSERT_NE(nullptr, ev);

    ev->type = VPP_INTF_LINK_RESYNC;

    deliverVppEvents({ev});

    {
        auto sc = vppSwitchConfig();
        auto scc = std::make_shared<SwitchConfigContainer>();
        scc->insert(sc);

        auto ridmgr = std::make_shared<RealObjectIdManager>(0, scc);

        SwitchVpp sw(ridmgr->allocateNewSwitchObjectId(""), ridmgr, sc);

        ASSERT_TRUE(waitForVppEventsTaken());
    }

    // The switch is gone, and its event thread with it
    auto calls = vppEventCalls();

    unsigned int drains = 0;
    unsigned int pings = 0;

    for (size_t i = 0; i < calls.size(); i++)
    {
        if (calls[i].api != "vpp_wait_for_events")
        {
            continue;
        }

        ASSERT_LT(i + 1, calls.size());

        if (calls[i].result > 0)
        {
            EXPECT_EQ("vpp_drain_events", calls[i + 1].api);
            drains++;
        }
        else
        {
            EXPECT_EQ("vpp_sync_for_events", calls[i + 1].api);
            pings++;
        }
    }

    EXPECT_EQ(1u, drains);
    EXPECT_LE(1u, pings);
}

/*
 * A failure of the event socket reconnects it. Were the next attempt to follow
 * at once, a socket that keeps failing would make the event thread spin: it
 * tries again only an interval later.
 */
TEST(SwitchVpp, eventThreadRetriesAFailedSocketAnIntervalLater)
{
    // The first ping fails
    resetVppEventCalls(1);

    auto calls = vppEventCalls();

    auto failed = [&calls]()
    {
        return std::find_if(calls.begin(), calls.end(),
                [](const VppEventCall& call) { return call.result < 0; });
    };

    {
        auto sc = vppSwitchConfig();
        auto scc = std::make_shared<SwitchConfigContainer>();
        scc->insert(sc);

        auto ridmgr = std::make_shared<RealObjectIdManager>(0, scc);

        SwitchVpp sw(ridmgr->allocateNewSwitchObjectId(""), ridmgr, sc);

        // Until the event thread makes its next call after the failure
        for (int i = 0; i < 500; i++)
        {
            calls = vppEventCalls();

            auto it = failed();

            if (it != calls.end() && it + 1 != calls.end())
            {
                break;
            }

            usleep(10 * 1000);
        }
    }

    auto it = failed();

    ASSERT_NE(calls.end(), it);
    ASSERT_NE(calls.end(), it + 1);

    // It pings again, which reconnects the socket if it is still down, an
    // interval later and without waiting on the socket in between
    EXPECT_EQ("vpp_sync_for_events", (it + 1)->api);
    EXPECT_LE(std::chrono::milliseconds(1900), (it + 1)->time - it->time);
}

/*
 * BFD events lost with the event socket, sent while it was down or still
 * buffered on it when it failed, leave a session's state stale: the reconnect
 * queues a BFD state resync, which reports the sessions whose state VPP has
 * changed since. If VPP's sessions can't be dumped, the FDB aging pass retries.
 */
TEST(SwitchVpp, bfdResyncReportsStateChangesLostWithTheEventSocket)
{
    vppMock().reset();

    auto sc = vppSwitchConfig();
    auto scc = std::make_shared<SwitchConfigContainer>();
    scc->insert(sc);

    auto ridmgr = std::make_shared<RealObjectIdManager>(0, scc);
    auto swid = ridmgr->allocateNewSwitchObjectId("");

    SwitchVpp sw(swid, ridmgr, sc);

    sai_attribute_t attr;
    attr.id = SAI_SWITCH_ATTR_BFD_SESSION_STATE_CHANGE_NOTIFY;
    attr.value.ptr = reinterpret_cast<void *>(0x1);

    ASSERT_EQ(SAI_STATUS_SUCCESS, sw.create_internal(SAI_OBJECT_TYPE_SWITCH,
                sai_serialize_object_id(swid), swid, 1, &attr));

    // A BFD session, UP in SONiC or without a state change yet, and how VPP reports it
    auto addSession = [&](const char *peer, bool up, vpp_api_bfd_state_e vppState)
    {
        auto oid = ridmgr->allocateNewObjectId(SAI_OBJECT_TYPE_BFD_SESSION, swid);

        sai_attribute_t stateAttr;
        stateAttr.id = SAI_BFD_SESSION_ATTR_STATE;
        stateAttr.value.s32 = SAI_BFD_SESSION_STATE_UP;

        EXPECT_EQ(SAI_STATUS_SUCCESS, sw.create_internal(SAI_OBJECT_TYPE_BFD_SESSION,
                    sai_serialize_object_id(oid), swid, up ? 1 : 0, &stateAttr));

        vpp_bfd_state_notif_t session;
        memset(&session, 0, sizeof(session));

        session.multihop = true;
        session.sw_if_index = ~0u;
        session.state = vppState;
        session.local_addr.sa_family = AF_INET;
        session.peer_addr.sa_family = AF_INET;

        EXPECT_EQ(1, inet_pton(AF_INET, "10.0.0.1", &session.local_addr.addr.ip4.sin_addr));
        EXPECT_EQ(1, inet_pton(AF_INET, peer, &session.peer_addr.addr.ip4.sin_addr));

        SwitchVpp::vpp_bfd_info_t key;
        memset(&key, 0, sizeof(key));
        key.multihop = true;
        vpp_ip_addr_t_to_sai_ip_address_t(session.local_addr, key.local_addr);
        vpp_ip_addr_t_to_sai_ip_address_t(session.peer_addr, key.peer_addr);
        sw.m_bfd_info_map[key] = oid;

        vppMock().bfdSessions.push_back(session);

        return oid;
    };

    // While the event socket was down, VPP took a session DOWN and a new one
    // UP. It still has another session UP, and a new one DOWN.
    auto wentDown = addSession("10.0.0.2", true, VPP_API_BFD_STATE_DOWN);
    auto stayedUp = addSession("10.0.0.3", true, VPP_API_BFD_STATE_UP);
    auto cameUp = addSession("10.0.0.4", false, VPP_API_BFD_STATE_UP);
    auto stayedDown = addSession("10.0.0.5", false, VPP_API_BFD_STATE_DOWN);

    auto bfdState = [&sw](sai_object_id_t oid)
    {
        sai_attribute_t stateAttr;
        stateAttr.id = SAI_BFD_SESSION_ATTR_STATE;

        EXPECT_EQ(SAI_STATUS_SUCCESS, sw.get(SAI_OBJECT_TYPE_BFD_SESSION, oid, 1, &stateAttr));

        return static_cast<sai_bfd_session_state_t>(stateAttr.value.s32);
    };

    vpp_event_info_t resync;
    memset(&resync, 0, sizeof(resync));
    resync.type = VPP_BFD_RESYNC;

    // If the session dump fails, nothing changes, and the next FDB aging pass
    // tries again
    vppMock().bfdDumpResult = -1;

    sw.syncOnPlatformEvent(std::make_shared<EventPayloadVppEvent>(swid, resync));

    EXPECT_EQ(1u, vppMock().bfdDumpCalls);
    EXPECT_EQ(SAI_BFD_SESSION_STATE_UP, bfdState(wentDown));
    EXPECT_EQ(0u, sc->m_eventQueue->size());

    sw.processFdbEntriesForAging();

    EXPECT_EQ(2u, vppMock().bfdDumpCalls);
    EXPECT_EQ(SAI_BFD_SESSION_STATE_UP, bfdState(wentDown));
    EXPECT_EQ(0u, sc->m_eventQueue->size());

    // Once the dump succeeds, the resync reports the sessions whose state
    // changed, and only those
    vppMock().bfdDumpResult = 0;

    sw.processFdbEntriesForAging();

    EXPECT_EQ(3u, vppMock().bfdDumpCalls);
    EXPECT_EQ(SAI_BFD_SESSION_STATE_DOWN, bfdState(wentDown));
    EXPECT_EQ(SAI_BFD_SESSION_STATE_UP, bfdState(stayedUp));
    EXPECT_EQ(SAI_BFD_SESSION_STATE_UP, bfdState(cameUp));

    std::vector<std::string> notified;

    while (auto event = sc->m_eventQueue->dequeue())
    {
        ASSERT_EQ(EVENT_TYPE_NOTIFICATION, event->getType());

        auto ntf = std::dynamic_pointer_cast<EventPayloadNotification>(event->getPayload())->getNotification();

        EXPECT_EQ(SAI_SWITCH_NOTIFICATION_TYPE_BFD_SESSION_STATE_CHANGE, ntf->getNotificationType());

        notified.push_back(ntf->getSerializedNotification());
    }

    ASSERT_EQ(2u, notified.size());
    EXPECT_NE(std::string::npos, notified[0].find(sai_serialize_object_id(wentDown)));
    EXPECT_NE(std::string::npos, notified[0].find("SAI_BFD_SESSION_STATE_DOWN"));
    EXPECT_NE(std::string::npos, notified[1].find(sai_serialize_object_id(cameUp)));
    EXPECT_NE(std::string::npos, notified[1].find("SAI_BFD_SESSION_STATE_UP"));

    for (const auto& ntf: notified)
    {
        EXPECT_EQ(std::string::npos, ntf.find(sai_serialize_object_id(stayedDown)));
    }

    // Done: the aging pass doesn't resync again
    sw.processFdbEntriesForAging();

    EXPECT_EQ(3u, vppMock().bfdDumpCalls);
    EXPECT_EQ(0u, sc->m_eventQueue->size());
}

/*
 * SAI_HOSTIF_TRAP_TYPE_DHCP packet action on VLAN 100: an untagged member on
 * one port, a tagged one on another, and the VLAN's BVI. Each test asks what
 * VPP would do with a DHCPv4 client broadcast on a member (punted by the l2
 * input classifier, or let through to the flood) and with the BVI's flood
 * copy (received, if the BVI's table has 255.255.255.255/32 as a local
 * route, or dropped by the route VPP installs there by default).
 *
 * The classify tables live in VPP, so they outlive a SwitchVpp instance just
 * as the stubbed tables outlive a test. The tests only look at the end state.
 *
 * The unit tests are built with access control checking disabled, so the
 * fixture reaches the protected SwitchVpp members directly.
 */
class SwitchVppDhcpTrap : public ::testing::Test
{
    protected:

        enum : uint32_t
        {
            PUNT = 1,
            TRAP_FIXUP = 2,
            VLAN_FILTER = 3,
        };

        void SetUp() override
        {
            auto sc = std::make_shared<SwitchConfig>(0, "");

            sc->m_saiSwitchType = SAI_SWITCH_TYPE_NPU;
            sc->m_switchType = SAI_VS_SWITCH_TYPE_VPP;
            sc->m_bootType = SAI_VS_BOOT_TYPE_COLD;
            sc->m_useTapDevice = false;
            sc->m_laneMap = LaneMap::getDefaultLaneMap(0);
            sc->m_eventQueue = std::make_shared<EventQueue>(std::make_shared<Signal>());

            auto scc = std::make_shared<SwitchConfigContainer>();

            scc->insert(sc);

            m_mgr = std::make_shared<RealObjectIdManager>(0, scc);
            m_sw = std::make_shared<SwitchVpp>(m_switchId, m_mgr, sc);

            m_vlan = m_mgr->allocateNewObjectId(SAI_OBJECT_TYPE_VLAN, m_switchId);

            sai_attribute_t vattrs[2];

            vattrs[0].id = SAI_VLAN_ATTR_VLAN_ID;
            vattrs[0].value.u16 = VLAN_ID;
            // proxy ARP on the VLAN, so the members also punt broadcast ARP
            vattrs[1].id = SAI_VLAN_ATTR_BROADCAST_FLOOD_CONTROL_TYPE;
            vattrs[1].value.s32 = SAI_VLAN_FLOOD_CONTROL_TYPE_NONE;

            ASSERT_EQ(SAI_STATUS_SUCCESS,
                    m_sw->create_internal(SAI_OBJECT_TYPE_VLAN, sai_serialize_object_id(m_vlan), m_switchId, 2, vattrs));

            // what switch initialization records, and the BVI path reads
            m_defaultVr = m_mgr->allocateNewObjectId(SAI_OBJECT_TYPE_VIRTUAL_ROUTER, m_switchId);

            sai_attribute_t sattr;

            sattr.id = SAI_SWITCH_ATTR_DEFAULT_VIRTUAL_ROUTER_ID;
            sattr.value.oid = m_defaultVr;

            ASSERT_EQ(SAI_STATUS_SUCCESS,
                    m_sw->create_internal(SAI_OBJECT_TYPE_SWITCH, sai_serialize_object_id(m_switchId), m_switchId, 1, &sattr));

            vppMock().reset();
            vppMock().enabledFeatures = {"copp", "l2-trap-fixup", "l2-vlan-filter"};
            vppMock().nodeNexts = {
                {"linux-cp-punt", PUNT},
                {"sonic-ext-l2-trap-fixup", TRAP_FIXUP},
                {"sonic-ext-l2-vlan-filter", VLAN_FILTER},
            };
            g_l2Tables.clear();
            g_ip4Routes.clear();
            g_ip4RouteResults.clear();
            g_ip2meAddrs.clear();
            g_ip6LocalMroutes.clear();
            g_ip6LocalForwardMroutes.clear();
            g_ip6MrouteResults.clear();
        }

        void TearDown() override
        {
            m_sw.reset();

            vppMock().reset();
        }

        sai_object_id_t createTrap(
                sai_packet_action_t action,
                sai_hostif_trap_type_t trap_type = SAI_HOSTIF_TRAP_TYPE_DHCP,
                sai_object_id_t trap_group = SAI_NULL_OBJECT_ID)
        {
            SWSS_LOG_ENTER();

            auto oid = m_mgr->allocateNewObjectId(SAI_OBJECT_TYPE_HOSTIF_TRAP, m_switchId);

            sai_attribute_t attrs[3];

            attrs[0].id = SAI_HOSTIF_TRAP_ATTR_TRAP_TYPE;
            attrs[0].value.s32 = trap_type;
            attrs[1].id = SAI_HOSTIF_TRAP_ATTR_PACKET_ACTION;
            attrs[1].value.s32 = action;
            attrs[2].id = SAI_HOSTIF_TRAP_ATTR_TRAP_GROUP;
            attrs[2].value.oid = trap_group;

            EXPECT_EQ(SAI_STATUS_SUCCESS,
                    m_sw->create(SAI_OBJECT_TYPE_HOSTIF_TRAP, sai_serialize_object_id(oid), m_switchId,
                            trap_group == SAI_NULL_OBJECT_ID ? 2 : 3, attrs));

            return oid;
        }

        sai_object_id_t createTrapGroup(
                sai_object_id_t policer)
        {
            SWSS_LOG_ENTER();

            auto group = m_mgr->allocateNewObjectId(SAI_OBJECT_TYPE_HOSTIF_TRAP_GROUP, m_switchId);
            sai_attribute_t attr;
            attr.id = SAI_HOSTIF_TRAP_GROUP_ATTR_POLICER;
            attr.value.oid = policer;

            EXPECT_EQ(SAI_STATUS_SUCCESS,
                    m_sw->create(SAI_OBJECT_TYPE_HOSTIF_TRAP_GROUP,
                            sai_serialize_object_id(group), m_switchId, 1, &attr));
            return group;
        }

        void setTrapGroup(
                sai_object_id_t trap,
                sai_object_id_t group)
        {
            SWSS_LOG_ENTER();

            sai_attribute_t attr;
            attr.id = SAI_HOSTIF_TRAP_ATTR_TRAP_GROUP;
            attr.value.oid = group;

            EXPECT_EQ(SAI_STATUS_SUCCESS,
                    m_sw->set(SAI_OBJECT_TYPE_HOSTIF_TRAP,
                            sai_serialize_object_id(trap), &attr));
        }

        sai_object_id_t addRoutedRif(
                const char *hwif,
                uint32_t table_id)
        {
            SWSS_LOG_ENTER();

            auto port = m_mgr->allocateNewObjectId(SAI_OBJECT_TYPE_PORT, m_switchId);
            EXPECT_NE(nullptr, m_sw->m_ifaceRegistry.addPhysicalPort(hwif, hwif, port));
            vppMock().interfaceVrfs[hwif] = vppMock().interfaceVrfs6[hwif] = table_id;

            auto rif = m_mgr->allocateNewObjectId(SAI_OBJECT_TYPE_ROUTER_INTERFACE, m_switchId);
            sai_attribute_t attrs[3];
            attrs[0].id = SAI_ROUTER_INTERFACE_ATTR_TYPE;
            attrs[0].value.s32 = SAI_ROUTER_INTERFACE_TYPE_PORT;
            attrs[1].id = SAI_ROUTER_INTERFACE_ATTR_PORT_ID;
            attrs[1].value.oid = port;
            attrs[2].id = SAI_ROUTER_INTERFACE_ATTR_ADMIN_V6_STATE;
            attrs[2].value.booldata = true;

            EXPECT_EQ(SAI_STATUS_SUCCESS,
                    m_sw->create_internal(SAI_OBJECT_TYPE_ROUTER_INTERFACE,
                            sai_serialize_object_id(rif), m_switchId, 3, attrs));
            return rif;
        }

        void setTrapAction(
                sai_object_id_t trap,
                sai_packet_action_t action)
        {
            SWSS_LOG_ENTER();

            sai_attribute_t attr;

            attr.id = SAI_HOSTIF_TRAP_ATTR_PACKET_ACTION;
            attr.value.s32 = action;

            EXPECT_EQ(SAI_STATUS_SUCCESS,
                    m_sw->set(SAI_OBJECT_TYPE_HOSTIF_TRAP, sai_serialize_object_id(trap), &attr));
        }

        void removeTrap(
                sai_object_id_t trap)
        {
            SWSS_LOG_ENTER();

            EXPECT_EQ(SAI_STATUS_SUCCESS,
                    m_sw->remove(SAI_OBJECT_TYPE_HOSTIF_TRAP, sai_serialize_object_id(trap)));
        }

        void addMember(
                const char *hwif,
                bool tagged)
        {
            SWSS_LOG_ENTER();

            auto port = m_mgr->allocateNewObjectId(SAI_OBJECT_TYPE_PORT, m_switchId);

            ASSERT_NE(nullptr, m_sw->m_ifaceRegistry.addPhysicalPort(hwif, std::string("os_") + hwif, port));

            auto bridgePort = m_mgr->allocateNewObjectId(SAI_OBJECT_TYPE_BRIDGE_PORT, m_switchId);

            sai_attribute_t battrs[2];

            battrs[0].id = SAI_BRIDGE_PORT_ATTR_TYPE;
            battrs[0].value.s32 = SAI_BRIDGE_PORT_TYPE_PORT;
            battrs[1].id = SAI_BRIDGE_PORT_ATTR_PORT_ID;
            battrs[1].value.oid = port;

            ASSERT_EQ(SAI_STATUS_SUCCESS,
                    m_sw->create_internal(SAI_OBJECT_TYPE_BRIDGE_PORT, sai_serialize_object_id(bridgePort), m_switchId, 2, battrs));

            sai_attribute_t mattrs[3];

            mattrs[0].id = SAI_VLAN_MEMBER_ATTR_VLAN_ID;
            mattrs[0].value.oid = m_vlan;
            mattrs[1].id = SAI_VLAN_MEMBER_ATTR_BRIDGE_PORT_ID;
            mattrs[1].value.oid = bridgePort;
            mattrs[2].id = SAI_VLAN_MEMBER_ATTR_VLAN_TAGGING_MODE;
            mattrs[2].value.s32 = tagged ? SAI_VLAN_TAGGING_MODE_TAGGED : SAI_VLAN_TAGGING_MODE_UNTAGGED;

            ASSERT_EQ(SAI_STATUS_SUCCESS, m_sw->vpp_create_vlan_member(3, mattrs));
        }

        void addMembers()
        {
            SWSS_LOG_ENTER();

            addMember("bobm0", false);
            addMember("bobm1", true);
        }

        void createBvi(
                bool admin_v6 = true)
        {
            SWSS_LOG_ENTER();

            m_rif = m_mgr->allocateNewObjectId(SAI_OBJECT_TYPE_ROUTER_INTERFACE, m_switchId);

            sai_attribute_t attrs[5];

            attrs[0].id = SAI_ROUTER_INTERFACE_ATTR_TYPE;
            attrs[0].value.s32 = SAI_ROUTER_INTERFACE_TYPE_VLAN;
            attrs[1].id = SAI_ROUTER_INTERFACE_ATTR_VLAN_ID;
            attrs[1].value.oid = m_vlan;
            attrs[2].id = SAI_ROUTER_INTERFACE_ATTR_SRC_MAC_ADDRESS;
            memcpy(attrs[2].value.mac, BVI_MAC, sizeof(sai_mac_t));
            attrs[3].id = SAI_ROUTER_INTERFACE_ATTR_VIRTUAL_ROUTER_ID;
            attrs[3].value.oid = m_defaultVr;
            attrs[4].id = SAI_ROUTER_INTERFACE_ATTR_ADMIN_V6_STATE;
            attrs[4].value.booldata = admin_v6;

            SwitchVpp::RifCreateState state;

            ASSERT_EQ(SAI_STATUS_SUCCESS,
                    m_sw->create_internal(SAI_OBJECT_TYPE_ROUTER_INTERFACE, sai_serialize_object_id(m_rif), m_switchId, 5, attrs));
            ASSERT_EQ(SAI_STATUS_SUCCESS, m_sw->vpp_create_bvi_interface(5, attrs, state));
        }

        static std::vector<uint8_t> ip4Udp(
                uint8_t dst_last_octet_or_bcast,
                uint16_t dport)
        {
            SWSS_LOG_ENTER();

            std::vector<uint8_t> ip(28, 0);

            ip[0] = 0x45;                                   // IPv4, header length 5
            ip[9] = 17;                                     // UDP
            ip[16] = ip[17] = ip[18] = 0xff;                // destination 255.255.255.x
            ip[19] = dst_last_octet_or_bcast;
            ip[20] = 0; ip[21] = 68;                        // sport 68
            ip[22] = (uint8_t)(dport >> 8);
            ip[23] = (uint8_t)(dport & 0xff);

            return ip;
        }

        // a DHCPv4 client broadcast (DISCOVER or REQUEST) as it arrives on a member
        static std::vector<uint8_t> dhcpOnWire(
                bool tagged)
        {
            SWSS_LOG_ENTER();

            std::vector<uint8_t> f = {0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0x02, 0, 0, 0, 0, 0x01};

            if (tagged)
            {
                f.insert(f.end(), {0x81, 0x00, 0x00, (uint8_t)VLAN_ID});
            }

            f.insert(f.end(), {0x08, 0x00});

            auto ip = ip4Udp(0xff, 67);

            f.insert(f.end(), ip.begin(), ip.end());

            return f;
        }

        // a broadcast ARP request as it arrives on a member
        static std::vector<uint8_t> arpOnWire(
                bool tagged)
        {
            SWSS_LOG_ENTER();

            std::vector<uint8_t> f = {0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0x02, 0, 0, 0, 0, 0x01};

            if (tagged)
            {
                f.insert(f.end(), {0x81, 0x00, 0x00, (uint8_t)VLAN_ID});
            }

            f.insert(f.end(), {0x08, 0x06});
            f.resize(f.size() + 28, 0);

            return f;
        }

        // l2-input-classify's verdict on a frame: the hit next, or MISS (bridged and flooded)
        static uint32_t onMember(
                const char *hwif,
                bool tagged,
                const std::vector<uint8_t>& frame)
        {
            SWSS_LOG_ENTER();

            auto it = g_l2Tables.find(hwif);

            if (it == g_l2Tables.end())
            {
                return MISS;
            }

            bool ip4 = !tagged && frame[12] == 0x08 && frame[13] == 0x00;
            bool ip6 = !tagged && frame[12] == 0x86 && frame[13] == 0xdd;

            // an untagged IPv4 or IPv6 frame selects the ip4 or ip6 slot, any
            // tagged frame the other slot
            return classify(ip4 ? it->second[0] : ip6 ? it->second[1] : it->second[2], frame);
        }

        // whether table vrf_id receives a limited broadcast, rather than dropping it
        static bool receivesLimitedBroadcast(
                uint32_t vrf_id)
        {
            SWSS_LOG_ENTER();

            if (vrf_id != 0 && vppMock().vrfTables.count(vrf_id) == 0)
            {
                return false;
            }

            auto it = g_ip4Routes.find({vrf_id, "255.255.255.255/32"});

            return it != g_ip4Routes.end() && it->second == VPP_NEXTHOP_LOCAL;
        }

        // whether the IP2ME policer meters limited broadcasts punted to the CPU
        static bool policesLimitedBroadcast()
        {
            SWSS_LOG_ENTER();

            return g_ip2meAddrs.count("255.255.255.255") == 1;
        }

        static uint32_t memberPunt()
        {
            SWSS_LOG_ENTER();

            return PUNT;
        }

        static uint32_t tagFixup()
        {
            SWSS_LOG_ENTER();

            return TRAP_FIXUP;
        }

        // TRAP: punted on both members. An active trap also receives limited
        // broadcasts that arrive on a routed interface; without a trap VPP's
        // default drop remains.
        void expectTrap(
                bool routed_receive = true)
        {
            SWSS_LOG_ENTER();

            EXPECT_EQ(memberPunt(), onMember("bobm0", false, dhcpOnWire(false)));
            EXPECT_EQ(tagFixup(), onMember("bobm1.100", true, dhcpOnWire(true)));
            EXPECT_EQ(routed_receive, receivesLimitedBroadcast(0));
        }

        // COPY: flooded on both members, and the BVI's copy received, under the IP2ME policer
        void expectCopy()
        {
            SWSS_LOG_ENTER();

            EXPECT_EQ(MISS, onMember("bobm0", false, dhcpOnWire(false)));
            EXPECT_EQ(MISS, onMember("bobm1.100", true, dhcpOnWire(true)));
            EXPECT_TRUE(receivesLimitedBroadcast(0));
            EXPECT_TRUE(policesLimitedBroadcast());
        }

        static constexpr uint16_t VLAN_ID = 100;
        static constexpr uint32_t VRF_TABLE = 1001;
        static constexpr uint8_t BVI_MAC[6] = { 0x02, 0x00, 0x00, 0x00, 0x01, 0x00 };

        const sai_object_id_t m_switchId = 0x2100000000;

        std::shared_ptr<RealObjectIdManager> m_mgr;

        std::shared_ptr<SwitchVpp> m_sw;

        sai_object_id_t m_vlan = SAI_NULL_OBJECT_ID;
        sai_object_id_t m_defaultVr = SAI_NULL_OBJECT_ID;
        sai_object_id_t m_rif = SAI_NULL_OBJECT_ID;
};

constexpr uint16_t SwitchVppDhcpTrap::VLAN_ID;
constexpr uint32_t SwitchVppDhcpTrap::VRF_TABLE;
constexpr uint8_t SwitchVppDhcpTrap::BVI_MAC[6];

// The first test to create classify tables, so it also covers a COPY trap that predates them.
TEST_F(SwitchVppDhcpTrap, CopyBeforeAnyMemberFloodsAndTheBviCopyIsReceived)
{
    createTrap(SAI_PACKET_ACTION_COPY);
    addMembers();
    createBvi();

    expectCopy();
}

TEST_F(SwitchVppDhcpTrap, TrapPuntsOnTheMembers)
{
    createTrap(SAI_PACKET_ACTION_TRAP);
    addMembers();
    createBvi();

    expectTrap();
}

TEST_F(SwitchVppDhcpTrap, NoDhcpTrapDefaultsToTrap)
{
    addMembers();
    createBvi();

    expectTrap(false);
}

TEST_F(SwitchVppDhcpTrap, SetAttributeSwitchesBetweenTrapAndCopyOnExistingMembersAndBvi)
{
    auto trap = createTrap(SAI_PACKET_ACTION_TRAP);
    addMembers();
    createBvi();
    expectTrap();

    setTrapAction(trap, SAI_PACKET_ACTION_COPY);
    expectCopy();

    setTrapAction(trap, SAI_PACKET_ACTION_TRAP);
    expectTrap();

    setTrapAction(trap, SAI_PACKET_ACTION_COPY);
    expectCopy();
}

TEST_F(SwitchVppDhcpTrap, OtherActionsKeepTheTrapBehavior)
{
    auto trap = createTrap(SAI_PACKET_ACTION_COPY);
    addMembers();
    createBvi();

    setTrapAction(trap, SAI_PACKET_ACTION_FORWARD);
    expectTrap(false);

    setTrapAction(trap, SAI_PACKET_ACTION_DROP);
    expectTrap(false);
}

TEST_F(SwitchVppDhcpTrap, RemovingTheCopyTrapRevertsToTrap)
{
    auto trap = createTrap(SAI_PACKET_ACTION_COPY);
    addMembers();
    createBvi();
    expectCopy();

    removeTrap(trap);
    expectTrap(false);
}

TEST_F(SwitchVppDhcpTrap, SemanticBindingFollowsCreateSetAndRemove)
{
    auto policer = m_mgr->allocateNewObjectId(SAI_OBJECT_TYPE_POLICER, m_switchId);
    auto group = createTrapGroup(policer);
    auto trap = createTrap(SAI_PACKET_ACTION_TRAP);

    ASSERT_EQ(1u, vppMock().coppDhcpBindCalls.size());
    EXPECT_EQ("", vppMock().coppDhcpBindCalls.back().policerName);
    EXPECT_FALSE(vppMock().coppDhcpBindCalls.back().isIpv6);
    EXPECT_TRUE(vppMock().coppDhcpBindCalls.back().isBind);

    setTrapGroup(trap, group);

    ASSERT_EQ(2u, vppMock().coppDhcpBindCalls.size());
    char expected_name[64];
    snprintf(expected_name, sizeof(expected_name), "copp-policer-0x%lx",
            (unsigned long)policer);
    EXPECT_EQ(expected_name, vppMock().coppDhcpBindCalls.back().policerName);
    EXPECT_TRUE(vppMock().coppDhcpBindCalls.back().isBind);

    setTrapAction(trap, SAI_PACKET_ACTION_DROP);
    ASSERT_EQ(3u, vppMock().coppDhcpBindCalls.size());
    EXPECT_FALSE(vppMock().coppDhcpBindCalls.back().isBind);

    setTrapAction(trap, SAI_PACKET_ACTION_COPY);
    ASSERT_EQ(4u, vppMock().coppDhcpBindCalls.size());
    EXPECT_TRUE(vppMock().coppDhcpBindCalls.back().isBind);

    removeTrap(trap);
    ASSERT_EQ(5u, vppMock().coppDhcpBindCalls.size());
    EXPECT_FALSE(vppMock().coppDhcpBindCalls.back().isBind);
}

TEST_F(SwitchVppDhcpTrap, DhcpSemanticBindingsAreIndependentByFamily)
{
    auto dhcp4 = createTrap(SAI_PACKET_ACTION_TRAP);
    auto dhcp6 = createTrap(SAI_PACKET_ACTION_TRAP, SAI_HOSTIF_TRAP_TYPE_DHCPV6);

    ASSERT_EQ(2u, vppMock().coppDhcpBindCalls.size());
    EXPECT_FALSE(vppMock().coppDhcpBindCalls[0].isIpv6);
    EXPECT_TRUE(vppMock().coppDhcpBindCalls[1].isIpv6);

    removeTrap(dhcp4);
    ASSERT_EQ(3u, vppMock().coppDhcpBindCalls.size());
    EXPECT_FALSE(vppMock().coppDhcpBindCalls.back().isIpv6);
    EXPECT_FALSE(vppMock().coppDhcpBindCalls.back().isBind);

    removeTrap(dhcp6);
    ASSERT_EQ(4u, vppMock().coppDhcpBindCalls.size());
    EXPECT_TRUE(vppMock().coppDhcpBindCalls.back().isIpv6);
    EXPECT_FALSE(vppMock().coppDhcpBindCalls.back().isBind);
}

TEST(SwitchVpp, DisabledCoppKeepsDhcpDeliveryWithoutProgrammingSemanticRows)
{
    // sonicExtFeatureEnabled() caches startup state process-wide. Re-exec this
    // case so it observes a clean cache with control-plane policing absent.
    ::testing::FLAGS_gtest_death_test_style = "threadsafe";
    ASSERT_EXIT({
        auto sc = std::make_shared<SwitchConfig>(0, "");
        sc->m_saiSwitchType = SAI_SWITCH_TYPE_NPU;
        sc->m_switchType = SAI_VS_SWITCH_TYPE_VPP;
        sc->m_bootType = SAI_VS_BOOT_TYPE_COLD;
        sc->m_useTapDevice = false;
        sc->m_laneMap = LaneMap::getDefaultLaneMap(0);
        sc->m_eventQueue = std::make_shared<EventQueue>(std::make_shared<Signal>());
        auto scc = std::make_shared<SwitchConfigContainer>();
        scc->insert(sc);
        auto mgr = std::make_shared<RealObjectIdManager>(0, scc);
        const sai_object_id_t switch_id = 0x2100000000;
        auto sw = std::make_shared<SwitchVpp>(switch_id, mgr, sc);

        vppMock().reset();
        vppMock().enabledFeatures.insert("l2-trap-fixup");
        vppMock().enabledFeatures.insert("l2-vlan-filter");
        const auto trap = mgr->allocateNewObjectId(SAI_OBJECT_TYPE_HOSTIF_TRAP, switch_id);
        sai_attribute_t attrs[2]{};
        attrs[0].id = SAI_HOSTIF_TRAP_ATTR_TRAP_TYPE;
        attrs[0].value.s32 = SAI_HOSTIF_TRAP_TYPE_DHCP;
        attrs[1].id = SAI_HOSTIF_TRAP_ATTR_PACKET_ACTION;
        attrs[1].value.s32 = SAI_PACKET_ACTION_TRAP;

        const auto status = sw->create(SAI_OBJECT_TYPE_HOSTIF_TRAP,
                sai_serialize_object_id(trap), switch_id, 2, attrs);
        _exit(status == SAI_STATUS_SUCCESS && sw->m_dhcp_trap_active &&
                sw->m_trap_map.count(trap) == 1 &&
                sw->m_semantic_trap_binding_owner.at(SAI_HOSTIF_TRAP_TYPE_DHCP) == trap &&
                vppMock().queriedFeature == "copp" &&
                vppMock().coppDhcpBindCalls.empty() ? 0 : 1);
    }, ::testing::ExitedWithCode(0), "");
}

TEST_F(SwitchVppDhcpTrap, NeighborMissUsesItsSemanticBinding)
{
    auto policer = m_mgr->allocateNewObjectId(SAI_OBJECT_TYPE_POLICER, m_switchId);
    auto group = createTrapGroup(policer);
    auto trap = createTrap(SAI_PACKET_ACTION_TRAP, SAI_HOSTIF_TRAP_TYPE_NEIGHBOR_MISS);

    ASSERT_EQ(1u, vppMock().coppNeighborMissBindCalls.size());
    EXPECT_EQ("", vppMock().coppNeighborMissBindCalls.back().policerName);
    EXPECT_TRUE(vppMock().coppNeighborMissBindCalls.back().isBind);

    setTrapGroup(trap, group);
    ASSERT_EQ(2u, vppMock().coppNeighborMissBindCalls.size());
    EXPECT_TRUE(vppMock().coppNeighborMissBindCalls.back().isBind);

    removeTrap(trap);
    ASSERT_EQ(3u, vppMock().coppNeighborMissBindCalls.size());
    EXPECT_FALSE(vppMock().coppNeighborMissBindCalls.back().isBind);
}

TEST_F(SwitchVppDhcpTrap, ReplacementCopyTrapWinsOnlyOnceTheOldTrapIsGone)
{
    auto oldTrap = createTrap(SAI_PACKET_ACTION_TRAP);
    addMembers();
    createBvi();

    createTrap(SAI_PACKET_ACTION_COPY);
    expectTrap();

    removeTrap(oldTrap);
    expectCopy();
}

TEST_F(SwitchVppDhcpTrap, CopyLeavesTheOtherPuntsAlone)
{
    createTrap(SAI_PACKET_ACTION_COPY);
    addMembers();

    // broadcast ARP is still punted on both members (proxy ARP VLAN), through the
    // tagged member's chain that also holds the DHCP table
    EXPECT_EQ(memberPunt(), onMember("bobm0", false, arpOnWire(false)));
    EXPECT_EQ(tagFixup(), onMember("bobm1.100", true, arpOnWire(true)));

    // and LLDP on the untagged member
    std::vector<uint8_t> lldp = {0x01, 0x80, 0xc2, 0, 0, 0x0e, 0x02, 0, 0, 0, 0, 0x01, 0x88, 0xcc};
    lldp.resize(64, 0);
    EXPECT_EQ(memberPunt(), onMember("bobm0", false, lldp));
}

/*
 * The local 255.255.255.255/32 route is installed while the DHCP trap is
 * active so routed ingress reaches the CPU under either TRAP or COPY. The
 * VLAN-member classifier still distinguishes TRAP from COPY delivery.
 */
TEST_F(SwitchVppDhcpTrap, RouteFailuresRollBackTrapCreateSetAndRemove)
{
    ASSERT_EQ(0, m_sw->vpp_add_ip_vrf(m_defaultVr, 0));

    auto trap = m_mgr->allocateNewObjectId(SAI_OBJECT_TYPE_HOSTIF_TRAP, m_switchId);
    sai_attribute_t attrs[2]{};
    attrs[0].id = SAI_HOSTIF_TRAP_ATTR_TRAP_TYPE;
    attrs[0].value.s32 = SAI_HOSTIF_TRAP_TYPE_DHCP;
    attrs[1].id = SAI_HOSTIF_TRAP_ATTR_PACKET_ACTION;
    attrs[1].value.s32 = SAI_PACKET_ACTION_TRAP;

    g_ip4RouteResults = {-1};
    EXPECT_EQ(SAI_STATUS_FAILURE,
            m_sw->create(SAI_OBJECT_TYPE_HOSTIF_TRAP, sai_serialize_object_id(trap),
                    m_switchId, 2, attrs));
    EXPECT_FALSE(m_sw->m_dhcp_trap_active);
    EXPECT_FALSE(receivesLimitedBroadcast(0));
    EXPECT_EQ(0u, m_sw->m_trap_map.count(trap));

    ASSERT_EQ(SAI_STATUS_SUCCESS,
            m_sw->create(SAI_OBJECT_TYPE_HOSTIF_TRAP, sai_serialize_object_id(trap),
                    m_switchId, 2, attrs));
    EXPECT_TRUE(m_sw->m_dhcp_trap_active);
    EXPECT_TRUE(receivesLimitedBroadcast(0));

    sai_attribute_t action{};
    action.id = SAI_HOSTIF_TRAP_ATTR_PACKET_ACTION;
    action.value.s32 = SAI_PACKET_ACTION_DROP;
    g_ip4RouteResults = {-1};
    EXPECT_EQ(SAI_STATUS_FAILURE,
            m_sw->set(SAI_OBJECT_TYPE_HOSTIF_TRAP, sai_serialize_object_id(trap), &action));
    EXPECT_TRUE(m_sw->m_dhcp_trap_active);
    EXPECT_TRUE(receivesLimitedBroadcast(0));

    sai_attribute_t stored{};
    stored.id = SAI_HOSTIF_TRAP_ATTR_PACKET_ACTION;
    ASSERT_EQ(SAI_STATUS_SUCCESS,
            m_sw->get(SAI_OBJECT_TYPE_HOSTIF_TRAP, trap, 1, &stored));
    EXPECT_EQ(SAI_PACKET_ACTION_TRAP, stored.value.s32);

    ASSERT_EQ(SAI_STATUS_SUCCESS,
            m_sw->set(SAI_OBJECT_TYPE_HOSTIF_TRAP, sai_serialize_object_id(trap), &action));
    EXPECT_FALSE(m_sw->m_dhcp_trap_active);
    EXPECT_FALSE(receivesLimitedBroadcast(0));

    action.value.s32 = SAI_PACKET_ACTION_TRAP;
    g_ip4RouteResults = {-1};
    EXPECT_EQ(SAI_STATUS_FAILURE,
            m_sw->set(SAI_OBJECT_TYPE_HOSTIF_TRAP, sai_serialize_object_id(trap), &action));
    EXPECT_FALSE(m_sw->m_dhcp_trap_active);
    EXPECT_FALSE(receivesLimitedBroadcast(0));

    ASSERT_EQ(SAI_STATUS_SUCCESS,
            m_sw->set(SAI_OBJECT_TYPE_HOSTIF_TRAP, sai_serialize_object_id(trap), &action));
    EXPECT_TRUE(m_sw->m_dhcp_trap_active);
    EXPECT_TRUE(receivesLimitedBroadcast(0));

    g_ip4RouteResults = {-1};
    EXPECT_EQ(SAI_STATUS_FAILURE,
            m_sw->remove(SAI_OBJECT_TYPE_HOSTIF_TRAP, sai_serialize_object_id(trap)));
    EXPECT_EQ(1u, m_sw->m_trap_map.count(trap));
    EXPECT_TRUE(m_sw->m_dhcp_trap_active);
    EXPECT_TRUE(receivesLimitedBroadcast(0));

    ASSERT_EQ(SAI_STATUS_SUCCESS,
            m_sw->remove(SAI_OBJECT_TYPE_HOSTIF_TRAP, sai_serialize_object_id(trap)));
    EXPECT_FALSE(m_sw->m_dhcp_trap_active);
    EXPECT_FALSE(receivesLimitedBroadcast(0));
}

TEST_F(SwitchVppDhcpTrap, FailedVrfRouteIsNotCachedAndCanRetry)
{
    createTrap(SAI_PACKET_ACTION_TRAP);
    auto vrf = m_mgr->allocateNewObjectId(SAI_OBJECT_TYPE_VIRTUAL_ROUTER, m_switchId);

    g_ip4RouteResults = {-1};
    EXPECT_EQ(-1, m_sw->vpp_add_ip_vrf(vrf, VRF_TABLE));
    EXPECT_EQ(0u, m_sw->vrf_objMap.count(vrf));
    // ip_vrf_add() may have created the table or found it already present.
    // The failed caller must not delete shared table state it does not own.
    EXPECT_EQ(1u, vppMock().vrfTables.count(VRF_TABLE));
    EXPECT_FALSE(receivesLimitedBroadcast(VRF_TABLE));

    ASSERT_EQ(0, m_sw->vpp_add_ip_vrf(vrf, VRF_TABLE));
    EXPECT_EQ(1u, m_sw->vrf_objMap.count(vrf));
    EXPECT_TRUE(receivesLimitedBroadcast(VRF_TABLE));
}

TEST_F(SwitchVppDhcpTrap, ActiveTrapReceivesRoutedLimitedBroadcasts)
{
    auto trap = createTrap(SAI_PACKET_ACTION_TRAP);
    addMembers();

    // No IPv4 table has been registered yet, so the route is installed when
    // the BVI/RIF creates that table below.
    EXPECT_FALSE(receivesLimitedBroadcast(0));
    EXPECT_FALSE(policesLimitedBroadcast());

    createBvi();

    expectTrap();
    EXPECT_TRUE(policesLimitedBroadcast());

    setTrapAction(trap, SAI_PACKET_ACTION_COPY);
    expectCopy();

    // the route stays with the table, not the BVI, while the trap is active
    ASSERT_EQ(SAI_STATUS_SUCCESS, m_sw->vpp_delete_bvi_interface(m_rif));

    EXPECT_TRUE(receivesLimitedBroadcast(0));
    EXPECT_TRUE(policesLimitedBroadcast());

    setTrapAction(trap, SAI_PACKET_ACTION_TRAP);

    EXPECT_TRUE(receivesLimitedBroadcast(0));
    EXPECT_TRUE(policesLimitedBroadcast());

    setTrapAction(trap, SAI_PACKET_ACTION_DROP);

    EXPECT_FALSE(receivesLimitedBroadcast(0));
    EXPECT_TRUE(policesLimitedBroadcast());
}

TEST_F(SwitchVppDhcpTrap, AVrfTableReceivesLimitedBroadcastsUntilItIsRemoved)
{
    auto vrf = m_mgr->allocateNewObjectId(SAI_OBJECT_TYPE_VIRTUAL_ROUTER, m_switchId);

    // Without an active DHCP trap, a VRF table keeps VPP's default drop while
    // 255.255.255.255 is registered in the IP2ME address set.
    ASSERT_EQ(0, m_sw->vpp_add_ip_vrf(vrf, VRF_TABLE));
    EXPECT_FALSE(receivesLimitedBroadcast(VRF_TABLE));
    EXPECT_TRUE(policesLimitedBroadcast());
    ASSERT_EQ(0, m_sw->vpp_del_ip_vrf(vrf));

    createTrap(SAI_PACKET_ACTION_TRAP);

    ASSERT_EQ(0, m_sw->vpp_add_ip_vrf(vrf, VRF_TABLE));

    EXPECT_TRUE(receivesLimitedBroadcast(VRF_TABLE));
    EXPECT_FALSE(receivesLimitedBroadcast(0));
    EXPECT_TRUE(policesLimitedBroadcast());

    // a second router interface in the VRF finds it there and adds nothing
    vppMock().calls.clear();

    ASSERT_EQ(0, m_sw->vpp_add_ip_vrf(vrf, VRF_TABLE));

    EXPECT_TRUE(vppMock().calls.empty());

    // the route goes before the table
    ASSERT_EQ(0, m_sw->vpp_del_ip_vrf(vrf));

    ASSERT_EQ(3u, vppMock().calls.size());
    EXPECT_EQ("ip_route_add_del", vppMock().calls[0].api);
    EXPECT_EQ("255.255.255.255/32", vppMock().calls[0].name);
    EXPECT_EQ(VRF_TABLE, vppMock().calls[0].id);
    EXPECT_FALSE(vppMock().calls[0].flag);
    EXPECT_EQ("ip_vrf_del", vppMock().calls[1].api);
    EXPECT_EQ("ip_vrf_del", vppMock().calls[2].api);
    EXPECT_FALSE(receivesLimitedBroadcast(VRF_TABLE));

    // the address set is switch-wide and stays once added
    EXPECT_TRUE(policesLimitedBroadcast());
}

/*
 * Table 0 outlives every VRF object, so removing one leaves its route in
 * place while the DHCP trap is active.
 */
TEST_F(SwitchVppDhcpTrap, TheDefaultTableKeepsItsRouteWhenAVrfObjectGoesAway)
{
    createTrap(SAI_PACKET_ACTION_TRAP);

    ASSERT_EQ(0, m_sw->vpp_add_ip_vrf(m_defaultVr, 0));

    EXPECT_TRUE(receivesLimitedBroadcast(0));

    ASSERT_EQ(0, m_sw->vpp_del_ip_vrf(m_defaultVr));

    EXPECT_TRUE(receivesLimitedBroadcast(0));
}

/*
 * SAI_HOSTIF_TRAP_TYPE_DHCPV6 packet action, on the same VLAN. Each test asks
 * what VPP would do with a DHCPv6 client message, sent to ff02::1:2, on a
 * member (punted by the l2 input classifier, or let through to the flood) and
 * with the BVI's flood copy (received, if the BVI's IPv6 table has ff02::1:2
 * accepting on the BVI and forwarding to local, or dropped).
 */
class SwitchVppDhcp6Trap : public SwitchVppDhcpTrap
{
    protected:

        // an IPv6 UDP packet as it arrives on a member, to group 33:33:<mac_tail>
        static std::vector<uint8_t> ip6UdpOnWire(
                bool tagged,
                const std::array<uint8_t, 4>& mac_tail,
                uint16_t dport)
        {
            SWSS_LOG_ENTER();

            std::vector<uint8_t> f = {0x33, 0x33, mac_tail[0], mac_tail[1], mac_tail[2], mac_tail[3],
                                      0x02, 0, 0, 0, 0, 0x01};

            if (tagged)
            {
                f.insert(f.end(), {0x81, 0x00, 0x00, (uint8_t)VLAN_ID});
            }

            f.insert(f.end(), {0x86, 0xdd});

            std::vector<uint8_t> ip(48, 0);

            ip[0] = 0x60;                                   // IPv6
            ip[5] = 8;                                      // payload length
            ip[6] = 17;                                     // UDP
            ip[7] = 1;                                      // hop limit
            ip[8] = 0xfe; ip[9] = 0x80; ip[23] = 0x01;      // source fe80::1
            ip[24] = 0xff; ip[25] = 0x02;                   // destination ff02::<mac_tail>
            memcpy(&ip[36], mac_tail.data(), mac_tail.size());
            ip[40] = (uint8_t)(546 >> 8);                   // sport 546
            ip[41] = (uint8_t)(546 & 0xff);
            ip[42] = (uint8_t)(dport >> 8);
            ip[43] = (uint8_t)(dport & 0xff);

            f.insert(f.end(), ip.begin(), ip.end());

            return f;
        }

        // a DHCPv6 client message (SOLICIT, REQUEST, ...) to ff02::1:2
        static std::vector<uint8_t> dhcp6OnWire(
                bool tagged)
        {
            SWSS_LOG_ENTER();

            return ip6UdpOnWire(tagged, {0x00, 0x01, 0x00, 0x02}, 547);
        }

        // whether the BVI's flood copy of a DHCPv6 client message is received,
        // in IPv6 table table_id
        static bool bviReceivesDhcp6(
                uint32_t table_id = 0)
        {
            SWSS_LOG_ENTER();

            return g_ip6LocalMroutes.count(std::make_tuple(table_id, std::string("ff02::1:2/128"),
                                                           std::string("bvi100"))) == 1;
        }

        static bool hasDhcp6LocalForward(
                uint32_t table_id = 0)
        {
            SWSS_LOG_ENTER();

            return g_ip6LocalForwardMroutes.count(
                    std::make_pair(table_id, std::string("ff02::1:2/128"))) == 1;
        }

        // TRAP: punted on both members, so the BVI never sees it and needs no route
        void expectTrap6()
        {
            SWSS_LOG_ENTER();

            EXPECT_EQ(memberPunt(), onMember("bobm0", false, dhcp6OnWire(false)));
            EXPECT_EQ(tagFixup(), onMember("bobm1.100", true, dhcp6OnWire(true)));
            EXPECT_TRUE(g_ip6LocalMroutes.empty());
        }

        // COPY: flooded on both members, and the BVI's copy received
        void expectCopy6()
        {
            SWSS_LOG_ENTER();

            EXPECT_EQ(MISS, onMember("bobm0", false, dhcp6OnWire(false)));
            EXPECT_EQ(MISS, onMember("bobm1.100", true, dhcp6OnWire(true)));
            EXPECT_TRUE(bviReceivesDhcp6());
        }

        // No trap: normal bridge flooding, without a BVI receive route.
        void expectNoTrap6()
        {
            SWSS_LOG_ENTER();

            EXPECT_EQ(MISS, onMember("bobm0", false, dhcp6OnWire(false)));
            EXPECT_EQ(MISS, onMember("bobm1.100", true, dhcp6OnWire(true)));
            EXPECT_TRUE(g_ip6LocalMroutes.empty());
        }
};

TEST_F(SwitchVppDhcp6Trap, TrapPuntsOnTheMembersWithNoRoute)
{
    createTrap(SAI_PACKET_ACTION_TRAP, SAI_HOSTIF_TRAP_TYPE_DHCPV6);
    addMembers();
    createBvi();

    expectTrap6();
}

TEST_F(SwitchVppDhcp6Trap, NoDhcp6TrapFloodsWithoutBviReceive)
{
    addMembers();
    createBvi();

    expectNoTrap6();
}

TEST_F(SwitchVppDhcp6Trap, CopyBeforeAnyMemberFloodsAndTheBviCopyIsReceived)
{
    createTrap(SAI_PACKET_ACTION_COPY, SAI_HOSTIF_TRAP_TYPE_DHCPV6);
    addMembers();
    createBvi();

    expectCopy6();
}

TEST_F(SwitchVppDhcp6Trap, SetAttributeSwitchesBetweenTrapAndCopyOnExistingMembersAndBvi)
{
    auto trap = createTrap(SAI_PACKET_ACTION_TRAP, SAI_HOSTIF_TRAP_TYPE_DHCPV6);
    addMembers();
    createBvi();
    expectTrap6();

    setTrapAction(trap, SAI_PACKET_ACTION_COPY);
    expectCopy6();

    setTrapAction(trap, SAI_PACKET_ACTION_TRAP);
    expectTrap6();

    setTrapAction(trap, SAI_PACKET_ACTION_COPY);
    expectCopy6();
}

TEST_F(SwitchVppDhcp6Trap, InactiveActionsRestoreDefaultFlooding)
{
    auto trap = createTrap(SAI_PACKET_ACTION_COPY, SAI_HOSTIF_TRAP_TYPE_DHCPV6);
    addMembers();
    createBvi();

    setTrapAction(trap, SAI_PACKET_ACTION_FORWARD);
    expectNoTrap6();

    setTrapAction(trap, SAI_PACKET_ACTION_DROP);
    expectNoTrap6();
}

TEST_F(SwitchVppDhcp6Trap, RemovingTheCopyTrapRestoresDefaultFlooding)
{
    auto trap = createTrap(SAI_PACKET_ACTION_COPY, SAI_HOSTIF_TRAP_TYPE_DHCPV6);
    addMembers();
    createBvi();
    expectCopy6();

    removeTrap(trap);
    expectNoTrap6();
}

TEST_F(SwitchVppDhcp6Trap, ReplacementCopyTrapWinsOnlyOnceTheOldTrapIsGone)
{
    auto oldTrap = createTrap(SAI_PACKET_ACTION_TRAP, SAI_HOSTIF_TRAP_TYPE_DHCPV6);
    addMembers();
    createBvi();

    createTrap(SAI_PACKET_ACTION_COPY, SAI_HOSTIF_TRAP_TYPE_DHCPV6);
    expectTrap6();

    removeTrap(oldTrap);
    expectCopy6();
}

TEST_F(SwitchVppDhcp6Trap, BviGetsTheRouteInItsIpv6TableAndLosesItWhenDeleted)
{
    createTrap(SAI_PACKET_ACTION_COPY, SAI_HOSTIF_TRAP_TYPE_DHCPV6);

    // the BVI's IPv6 table, whatever its router interface's VRF
    vppMock().interfaceVrfs6["bvi100"] = 7;

    createBvi();

    EXPECT_TRUE(bviReceivesDhcp6(7));
    EXPECT_EQ(1u, g_ip6LocalMroutes.size());

    ASSERT_EQ(SAI_STATUS_SUCCESS, m_sw->vpp_delete_bvi_interface(m_rif));

    EXPECT_TRUE(g_ip6LocalMroutes.empty());
}

TEST_F(SwitchVppDhcp6Trap, RoutedReceivePersistsAcrossTrapCopyTransitions)
{
    // Share table 0 with the BVI so the route keeps its local Forward path
    // while individual Accept interfaces come and go.
    addRoutedRif("Ethernet42", 0);
    auto trap = createTrap(SAI_PACKET_ACTION_TRAP, SAI_HOSTIF_TRAP_TYPE_DHCPV6);

    EXPECT_EQ(1u, g_ip6LocalMroutes.count(
            std::make_tuple(0u, std::string("ff02::1:2/128"), std::string("Ethernet42"))));
    EXPECT_TRUE(hasDhcp6LocalForward());

    createBvi();
    EXPECT_FALSE(bviReceivesDhcp6());
    EXPECT_TRUE(hasDhcp6LocalForward());

    setTrapAction(trap, SAI_PACKET_ACTION_COPY);
    EXPECT_TRUE(bviReceivesDhcp6());
    EXPECT_TRUE(hasDhcp6LocalForward());
    EXPECT_EQ(1u, g_ip6LocalMroutes.count(
            std::make_tuple(0u, std::string("ff02::1:2/128"), std::string("Ethernet42"))));

    setTrapAction(trap, SAI_PACKET_ACTION_TRAP);
    EXPECT_FALSE(bviReceivesDhcp6());
    EXPECT_TRUE(hasDhcp6LocalForward());
    EXPECT_EQ(1u, g_ip6LocalMroutes.count(
            std::make_tuple(0u, std::string("ff02::1:2/128"), std::string("Ethernet42"))));

    removeTrap(trap);
    EXPECT_TRUE(g_ip6LocalMroutes.empty());
    EXPECT_TRUE(g_ip6LocalForwardMroutes.empty());
}

TEST_F(SwitchVppDhcp6Trap, ReceiveRouteFailuresRollBackCreateSetAndRemove)
{
    addMembers();
    createBvi();

    auto trap = m_mgr->allocateNewObjectId(SAI_OBJECT_TYPE_HOSTIF_TRAP, m_switchId);
    sai_attribute_t attrs[2];
    attrs[0].id = SAI_HOSTIF_TRAP_ATTR_TRAP_TYPE;
    attrs[0].value.s32 = SAI_HOSTIF_TRAP_TYPE_DHCPV6;
    attrs[1].id = SAI_HOSTIF_TRAP_ATTR_PACKET_ACTION;
    attrs[1].value.s32 = SAI_PACKET_ACTION_COPY;

    g_ip6MrouteResults = {-1};
    EXPECT_EQ(SAI_STATUS_FAILURE,
            m_sw->create(SAI_OBJECT_TYPE_HOSTIF_TRAP, sai_serialize_object_id(trap),
                    m_switchId, 2, attrs));
    EXPECT_EQ(0u, m_sw->m_trap_map.count(trap));
    auto stored_traps = m_sw->m_objectHash.find(SAI_OBJECT_TYPE_HOSTIF_TRAP);
    EXPECT_TRUE(stored_traps == m_sw->m_objectHash.end() ||
            stored_traps->second.count(sai_serialize_object_id(trap)) == 0);
    expectNoTrap6();

    ASSERT_EQ(SAI_STATUS_SUCCESS,
            m_sw->create(SAI_OBJECT_TYPE_HOSTIF_TRAP, sai_serialize_object_id(trap),
                    m_switchId, 2, attrs));
    expectCopy6();

    sai_attribute_t action{};
    action.id = SAI_HOSTIF_TRAP_ATTR_PACKET_ACTION;
    action.value.s32 = SAI_PACKET_ACTION_TRAP;
    g_ip6MrouteResults = {-1};
    EXPECT_EQ(SAI_STATUS_FAILURE,
            m_sw->set(SAI_OBJECT_TYPE_HOSTIF_TRAP, sai_serialize_object_id(trap), &action));
    expectCopy6();

    sai_attribute_t stored{};
    stored.id = SAI_HOSTIF_TRAP_ATTR_PACKET_ACTION;
    ASSERT_EQ(SAI_STATUS_SUCCESS,
            m_sw->get(SAI_OBJECT_TYPE_HOSTIF_TRAP, trap, 1, &stored));
    EXPECT_EQ(SAI_PACKET_ACTION_COPY, stored.value.s32);

    ASSERT_EQ(SAI_STATUS_SUCCESS,
            m_sw->set(SAI_OBJECT_TYPE_HOSTIF_TRAP, sai_serialize_object_id(trap), &action));
    expectTrap6();

    action.value.s32 = SAI_PACKET_ACTION_COPY;
    ASSERT_EQ(SAI_STATUS_SUCCESS,
            m_sw->set(SAI_OBJECT_TYPE_HOSTIF_TRAP, sai_serialize_object_id(trap), &action));
    expectCopy6();

    g_ip6MrouteResults = {-1};
    EXPECT_EQ(SAI_STATUS_FAILURE,
            m_sw->remove(SAI_OBJECT_TYPE_HOSTIF_TRAP, sai_serialize_object_id(trap)));
    EXPECT_EQ(1u, m_sw->m_trap_map.count(trap));
    expectCopy6();

    ASSERT_EQ(SAI_STATUS_SUCCESS,
            m_sw->remove(SAI_OBJECT_TYPE_HOSTIF_TRAP, sai_serialize_object_id(trap)));
    expectNoTrap6();
}

TEST_F(SwitchVppDhcp6Trap, FailedOverlappingTransitionsRestoreThePreviousPolicer)
{
    addMembers();
    createBvi();

    const auto policerA = m_mgr->allocateNewObjectId(SAI_OBJECT_TYPE_POLICER, m_switchId);
    const auto policerB = m_mgr->allocateNewObjectId(SAI_OBJECT_TYPE_POLICER, m_switchId);
    const auto groupA = createTrapGroup(policerA);
    const auto groupB = createTrapGroup(policerB);
    const auto oldTrap = createTrap(
            SAI_PACKET_ACTION_TRAP, SAI_HOSTIF_TRAP_TYPE_DHCPV6, groupA);
    const auto replacement = createTrap(
            SAI_PACKET_ACTION_COPY, SAI_HOSTIF_TRAP_TYPE_DHCPV6, groupB);

    char expectedB[64];
    snprintf(expectedB, sizeof(expectedB), "copp-policer-0x%lx",
            (unsigned long)policerB);
    ASSERT_FALSE(vppMock().coppDhcpBindCalls.empty());
    EXPECT_EQ(expectedB, vppMock().coppDhcpBindCalls.back().policerName);
    EXPECT_EQ(replacement,
            m_sw->m_semantic_trap_binding_owner.at(SAI_HOSTIF_TRAP_TYPE_DHCPV6));

    // Removing the old TRAP would expose COPY and add the BVI receive route.
    // If that route update fails, the provider row must remain owned by the
    // replacement trap and policer B, not be rebound to the old policer A.
    g_ip6MrouteResults = {-1};
    EXPECT_EQ(SAI_STATUS_FAILURE,
            m_sw->remove(SAI_OBJECT_TYPE_HOSTIF_TRAP, sai_serialize_object_id(oldTrap)));
    ASSERT_FALSE(vppMock().coppDhcpBindCalls.empty());
    EXPECT_TRUE(vppMock().coppDhcpBindCalls.back().isBind);
    EXPECT_TRUE(vppMock().coppDhcpBindCalls.back().isIpv6);
    EXPECT_EQ(expectedB, vppMock().coppDhcpBindCalls.back().policerName);
    EXPECT_EQ(replacement,
            m_sw->m_semantic_trap_binding_owner.at(SAI_HOSTIF_TRAP_TYPE_DHCPV6));

    // The same invariant holds when deactivating the old owner through SET.
    sai_attribute_t action{};
    action.id = SAI_HOSTIF_TRAP_ATTR_PACKET_ACTION;
    action.value.s32 = SAI_PACKET_ACTION_DROP;
    g_ip6MrouteResults = {-1};
    EXPECT_EQ(SAI_STATUS_FAILURE,
            m_sw->set(SAI_OBJECT_TYPE_HOSTIF_TRAP,
                    sai_serialize_object_id(oldTrap), &action));
    ASSERT_FALSE(vppMock().coppDhcpBindCalls.empty());
    EXPECT_TRUE(vppMock().coppDhcpBindCalls.back().isBind);
    EXPECT_EQ(expectedB, vppMock().coppDhcpBindCalls.back().policerName);
    EXPECT_EQ(replacement,
            m_sw->m_semantic_trap_binding_owner.at(SAI_HOSTIF_TRAP_TYPE_DHCPV6));
}

TEST_F(SwitchVppDhcp6Trap, AdminDownBviDoesNotReceiveDhcp6Copy)
{
    createTrap(SAI_PACKET_ACTION_COPY, SAI_HOSTIF_TRAP_TYPE_DHCPV6);
    addMembers();
    createBvi(false);

    EXPECT_FALSE(bviReceivesDhcp6());
}

TEST_F(SwitchVppDhcp6Trap, OnlyDhcp6IsPuntedAmongIpv6Multicast)
{
    addMembers();

    // all-nodes multicast is flooded as before
    EXPECT_EQ(MISS, onMember("bobm0", false, ip6UdpOnWire(false, {0x00, 0x00, 0x00, 0x01}, 547)));
    EXPECT_EQ(MISS, onMember("bobm1.100", true, ip6UdpOnWire(true, {0x00, 0x00, 0x00, 0x01}, 547)));
}

TEST_F(SwitchVppDhcp6Trap, Dhcp6AndDhcp4ActionsAreIndependent)
{
    createTrap(SAI_PACKET_ACTION_TRAP);
    createTrap(SAI_PACKET_ACTION_COPY, SAI_HOSTIF_TRAP_TYPE_DHCPV6);
    addMembers();
    createBvi();

    expectCopy6();
    expectTrap();

    // broadcast ARP is still punted on the tagged member, whose chain ends in the DHCPv6 table
    EXPECT_EQ(tagFixup(), onMember("bobm1.100", true, arpOnWire(true)));
}

/*
 * A LAG in a VLAN: SONiC's PortChannel24 is VPP's BondEthernet24, an untagged
 * member of bridge domain 905, behind a bridge port whose PORT_ID is the LAG.
 * A MAC VPP learns on the bond reaches SAI through the L2 MAC event queue that
 * processFdbEntriesForAging() drains.
 *
 * The unit tests are built with access control checking disabled, so the
 * fixture reaches the protected and private SwitchVpp members directly.
 */
class SwitchVppLagFdb : public ::testing::Test
{
    protected:

        void SetUp() override
        {
            auto sc = std::make_shared<SwitchConfig>(0, "");

            sc->m_saiSwitchType = SAI_SWITCH_TYPE_NPU;
            sc->m_switchType = SAI_VS_SWITCH_TYPE_VPP;
            sc->m_bootType = SAI_VS_BOOT_TYPE_COLD;
            vppMock().reset();
            sc->m_useTapDevice = false;
            sc->m_profileMap[SAI_KEY_VS_PORT_CONFIG_FILE] = "/dev/null";
            sc->m_laneMap = LaneMap::getDefaultLaneMap(0);
            sc->m_eventQueue = std::make_shared<EventQueue>(std::make_shared<Signal>());

            auto scc = std::make_shared<SwitchConfigContainer>();

            scc->insert(sc);

            m_mgr = std::make_shared<RealObjectIdManager>(0, scc);
            m_sw = std::make_shared<SwitchVpp>(m_switchId, m_mgr, sc);
            sc->m_useTapDevice = true;

            m_vlan = m_mgr->allocateNewObjectId(SAI_OBJECT_TYPE_VLAN, m_switchId);

            sai_attribute_t vattr;

            vattr.id = SAI_VLAN_ATTR_VLAN_ID;
            vattr.value.u16 = VLAN_ID;

            ASSERT_EQ(SAI_STATUS_SUCCESS,
                    m_sw->create_internal(SAI_OBJECT_TYPE_VLAN, sai_serialize_object_id(m_vlan), m_switchId, 1, &vattr));

            m_lag = m_mgr->allocateNewObjectId(SAI_OBJECT_TYPE_LAG, m_switchId);

#ifdef SAI_LAG_ATTR_PORT_VLAN_ID
            sai_attribute_t lattr;

            lattr.id = SAI_LAG_ATTR_PORT_VLAN_ID;
            lattr.value.u16 = VLAN_ID;

            ASSERT_EQ(SAI_STATUS_SUCCESS,
                    m_sw->create_internal(SAI_OBJECT_TYPE_LAG, sai_serialize_object_id(m_lag), m_switchId, 1, &lattr));
#else
            ASSERT_EQ(SAI_STATUS_SUCCESS,
                    m_sw->create_internal(SAI_OBJECT_TYPE_LAG, sai_serialize_object_id(m_lag), m_switchId, 0, nullptr));
#endif

            // what vpp_create_lag() and vpp_create_vlan_member() record
            ASSERT_NE(nullptr, m_sw->m_ifaceRegistry.addLag(BOND_ID, BOND_SW_IF_INDEX, m_lag));
            ASSERT_TRUE(m_sw->m_ifaceRegistry.setBdId(BOND_HWIF, VLAN_ID));

            m_bridgePort = m_mgr->allocateNewObjectId(SAI_OBJECT_TYPE_BRIDGE_PORT, m_switchId);

            sai_attribute_t battrs[2];

            battrs[0].id = SAI_BRIDGE_PORT_ATTR_TYPE;
            battrs[0].value.s32 = SAI_BRIDGE_PORT_TYPE_PORT;
            battrs[1].id = SAI_BRIDGE_PORT_ATTR_PORT_ID;
            battrs[1].value.oid = m_lag;

            ASSERT_EQ(SAI_STATUS_SUCCESS,
                    m_sw->create_internal(SAI_OBJECT_TYPE_BRIDGE_PORT, sai_serialize_object_id(m_bridgePort), m_switchId, 2, battrs));

            vppMock().calls.clear();
        }

        void TearDown() override
        {
            m_sw->m_switchConfig->m_useTapDevice = false;
            m_sw.reset();
        }

        // VPP reports a MAC event on the bond, and the FDB aging thread drains it
        void vppMacEvent(
                uint8_t action)
        {
            SWSS_LOG_ENTER();

            vpp_mac_event_t ev;

            memcpy(ev.mac, MAC, sizeof(ev.mac));
            ev.sw_if_index = BOND_SW_IF_INDEX;
            ev.action = action;

            SwitchVpp::staticMacEventCb(&ev, 1, m_sw.get());

            m_sw->processFdbEntriesForAging();
        }

        // the SAI FDB entry of MAC in the VLAN, as ASIC_DB sees it, or null
        std::shared_ptr<SaiAttrWrap> fdbBridgePort()
        {
            SWSS_LOG_ENTER();

            auto& fdbs = m_sw->m_objectHash.at(SAI_OBJECT_TYPE_FDB_ENTRY);

            for (auto& kv: fdbs)
            {
                sai_fdb_entry_t fdb;

                sai_deserialize_fdb_entry(kv.first, fdb);

                if (fdb.bv_id == m_vlan && memcmp(fdb.mac_address, MAC, sizeof(sai_mac_t)) == 0)
                {
                    return kv.second.at("SAI_FDB_ENTRY_ATTR_BRIDGE_PORT_ID");
                }
            }

            return nullptr;
        }

        /*
         * What VirtualSwitchSaiInterface::flushFdbEntries() does around the VPP
         * switch: drop the matching SAI entries and their m_fdb_info_set
         * records (the FLUSHED notification then clears ASIC_DB and STATE_DB),
         * and hand the flush to vpp_fdbentry_flush(). Its result is not
         * checked there, so neither can a failure undo the SAI side.
         */
        sai_status_t flushBridgePort()
        {
            SWSS_LOG_ENTER();

            m_sw->m_objectHash.at(SAI_OBJECT_TYPE_FDB_ENTRY).clear();
            m_sw->m_fdb_info_set.clear();

            sai_attribute_t attrs[2];

            attrs[0].id = SAI_FDB_FLUSH_ATTR_BRIDGE_PORT_ID;
            attrs[0].value.oid = m_bridgePort;
            attrs[1].id = SAI_FDB_FLUSH_ATTR_ENTRY_TYPE;
            attrs[1].value.s32 = SAI_FDB_FLUSH_ENTRY_TYPE_DYNAMIC;

            return m_sw->vpp_fdbentry_flush(m_switchId, 2, attrs);
        }

        std::string fdbSid()
        {
            SWSS_LOG_ENTER();

            sai_fdb_entry_t fdb;

            memset(&fdb, 0, sizeof(fdb));
            fdb.switch_id = m_switchId;
            fdb.bv_id = m_vlan;
            memcpy(fdb.mac_address, MAC, sizeof(sai_mac_t));

            return sai_serialize_fdb_entry(fdb);
        }

        static constexpr uint16_t VLAN_ID = 905;
        static constexpr uint32_t BOND_ID = 24;
        static constexpr uint32_t BOND_SW_IF_INDEX = 124;
        static constexpr const char *BOND_HWIF = "BondEthernet24";
        static constexpr uint8_t MAC[6] = { 0x00, 0x50, 0x56, 0xac, 0xb2, 0x02 };

        const sai_object_id_t m_switchId = 0x2100000000;

        std::shared_ptr<RealObjectIdManager> m_mgr;

        std::shared_ptr<SwitchVpp> m_sw;

        sai_object_id_t m_vlan = SAI_NULL_OBJECT_ID;
        sai_object_id_t m_lag = SAI_NULL_OBJECT_ID;
        sai_object_id_t m_bridgePort = SAI_NULL_OBJECT_ID;
};

constexpr uint16_t SwitchVppLagFdb::VLAN_ID;
constexpr uint32_t SwitchVppLagFdb::BOND_ID;
constexpr uint32_t SwitchVppLagFdb::BOND_SW_IF_INDEX;
constexpr const char *SwitchVppLagFdb::BOND_HWIF;
constexpr uint8_t SwitchVppLagFdb::MAC[6];

/*
 * EVPN on a VLAN: a P2P VXLAN tunnel to each remote VTEP that advertised the
 * VLAN's VNI, created by orchagent, a tunnel bridge port for each,
 * and the remote MAC addresses as FDB entries on those bridge ports. The
 * fixture's LAG in the same VLAN is the local side.
 */
class SwitchVppEvpnRemoteMac : public SwitchVppLagFdb
{
    protected:

        void SetUp() override
        {
            SwitchVppLagFdb::SetUp();

            if (HasFatalFailure())
            {
                return;
            }

            m_mapper = m_mgr->allocateNewObjectId(SAI_OBJECT_TYPE_TUNNEL_MAP, m_switchId);

            sai_attribute_t mattr;

            mattr.id = SAI_TUNNEL_MAP_ATTR_TYPE;
            mattr.value.s32 = SAI_TUNNEL_MAP_TYPE_VNI_TO_VLAN_ID;

            ASSERT_EQ(SAI_STATUS_SUCCESS,
                    m_sw->create_internal(SAI_OBJECT_TYPE_TUNNEL_MAP, sai_serialize_object_id(m_mapper), m_switchId, 1, &mattr));

            vppMock().calls.clear();
            g_nextSwIfIndex = 100;
            g_l2fibByIndexDelResult = 0;
            g_vxlanTunnelDst.clear();
            g_vxlanTunnelAddResults.clear();
        }

        void addMapEntry()
        {
            SWSS_LOG_ENTER();

            ASSERT_EQ(SAI_STATUS_SUCCESS, createMapEntry());
        }

        sai_status_t createMapEntry()
        {
            SWSS_LOG_ENTER();

            m_mapEntry = m_mgr->allocateNewObjectId(SAI_OBJECT_TYPE_TUNNEL_MAP_ENTRY, m_switchId);

            sai_attribute_t eattrs[4];

            eattrs[0].id = SAI_TUNNEL_MAP_ENTRY_ATTR_TUNNEL_MAP_TYPE;
            eattrs[0].value.s32 = SAI_TUNNEL_MAP_TYPE_VNI_TO_VLAN_ID;
            eattrs[1].id = SAI_TUNNEL_MAP_ENTRY_ATTR_TUNNEL_MAP;
            eattrs[1].value.oid = m_mapper;
            eattrs[2].id = SAI_TUNNEL_MAP_ENTRY_ATTR_VNI_ID_KEY;
            eattrs[2].value.u32 = VNI;
            eattrs[3].id = SAI_TUNNEL_MAP_ENTRY_ATTR_VLAN_ID_VALUE;
            eattrs[3].value.u16 = VLAN_ID;

            return m_sw->create(SAI_OBJECT_TYPE_TUNNEL_MAP_ENTRY, sai_serialize_object_id(m_mapEntry), m_switchId, 4, eattrs);
        }

        static sai_ip_address_t ipv4(
                const char *addr)
        {
            SWSS_LOG_ENTER();

            sai_ip_address_t ip;

            memset(&ip, 0, sizeof(ip));
            ip.addr_family = SAI_IP_ADDR_FAMILY_IPV4;

            EXPECT_EQ(1, inet_pton(AF_INET, addr, &ip.addr.ip4));

            return ip;
        }

        // orchagent's P2P tunnel to a remote VTEP, and its tunnel bridge port
        sai_object_id_t addRemoteVtep(
                const char *dst,
                sai_object_id_t *bridgePort = nullptr)
        {
            SWSS_LOG_ENTER();

            auto tunnel = m_mgr->allocateNewObjectId(SAI_OBJECT_TYPE_TUNNEL, m_switchId);

            sai_attribute_t tattrs[4];

            tattrs[0].id = SAI_TUNNEL_ATTR_TYPE;
            tattrs[0].value.s32 = SAI_TUNNEL_TYPE_VXLAN;
            tattrs[1].id = SAI_TUNNEL_ATTR_ENCAP_SRC_IP;
            tattrs[1].value.ipaddr = ipv4(LOCAL_VTEP);
            tattrs[2].id = SAI_TUNNEL_ATTR_ENCAP_DST_IP;
            tattrs[2].value.ipaddr = ipv4(dst);
            tattrs[3].id = SAI_TUNNEL_ATTR_DECAP_MAPPERS;
            tattrs[3].value.objlist.count = 1;
            tattrs[3].value.objlist.list = &m_mapper;

            EXPECT_EQ(SAI_STATUS_SUCCESS,
                    m_sw->create(SAI_OBJECT_TYPE_TUNNEL, sai_serialize_object_id(tunnel), m_switchId, 4, tattrs));

            auto bp = m_mgr->allocateNewObjectId(SAI_OBJECT_TYPE_BRIDGE_PORT, m_switchId);

            sai_attribute_t battrs[2];

            battrs[0].id = SAI_BRIDGE_PORT_ATTR_TYPE;
            battrs[0].value.s32 = SAI_BRIDGE_PORT_TYPE_TUNNEL;
            battrs[1].id = SAI_BRIDGE_PORT_ATTR_TUNNEL_ID;
            battrs[1].value.oid = tunnel;

            EXPECT_EQ(SAI_STATUS_SUCCESS,
                    m_sw->create_internal(SAI_OBJECT_TYPE_BRIDGE_PORT, sai_serialize_object_id(bp), m_switchId, 2, battrs));

            if (bridgePort)
            {
                *bridgePort = bp;
            }

            return tunnel;
        }

        // the sw_if_index of the VXLAN tunnel the stub created to a VTEP, or ~0
        static uint32_t tunnelTo(
                const char *dst)
        {
            SWSS_LOG_ENTER();

            for (auto& kv: g_vxlanTunnelDst)
            {
                if (kv.second == dst)
                {
                    return kv.first;
                }
            }

            return ~0u;
        }

        static std::string onTunnel(
                uint32_t sw_if_index)
        {
            SWSS_LOG_ENTER();

            return std::to_string(sw_if_index) + " " + macStr(REMOTE_MAC);
        }

        std::string remoteSid()
        {
            SWSS_LOG_ENTER();

            sai_fdb_entry_t fdb;

            memset(&fdb, 0, sizeof(fdb));
            fdb.switch_id = m_switchId;
            fdb.bv_id = m_vlan;
            memcpy(fdb.mac_address, REMOTE_MAC, sizeof(sai_mac_t));

            return sai_serialize_fdb_entry(fdb);
        }

        /*
         * What orchagent creates for a type-2 route from a remote VTEP:
         * STATIC, on the VTEP's tunnel bridge port, with the VTEP as the
         * endpoint, and allowed to move unless the route was sticky.
         */
        sai_status_t addRemoteMac(
                sai_object_id_t bridgePort,
                const char *endpoint,
                bool allowMove = true)
        {
            SWSS_LOG_ENTER();

            sai_attribute_t attrs[4];
            uint32_t count = 3;

            attrs[0].id = SAI_FDB_ENTRY_ATTR_TYPE;
            attrs[0].value.s32 = SAI_FDB_ENTRY_TYPE_STATIC;
            attrs[1].id = SAI_FDB_ENTRY_ATTR_BRIDGE_PORT_ID;
            attrs[1].value.oid = bridgePort;
            attrs[2].id = SAI_FDB_ENTRY_ATTR_ENDPOINT_IP;
            attrs[2].value.ipaddr = ipv4(endpoint);

            if (allowMove)
            {
                attrs[3].id = SAI_FDB_ENTRY_ATTR_ALLOW_MAC_MOVE;
                attrs[3].value.booldata = true;
                count = 4;
            }

            return m_sw->create(SAI_OBJECT_TYPE_FDB_ENTRY, remoteSid(), m_switchId, count, attrs);
        }

        sai_status_t setRemoteMac(
                sai_attr_id_t id,
                sai_object_id_t bridgePort,
                const char *endpoint = nullptr)
        {
            SWSS_LOG_ENTER();

            sai_attribute_t attr;

            memset(&attr, 0, sizeof(attr));
            attr.id = id;

            if (id == SAI_FDB_ENTRY_ATTR_BRIDGE_PORT_ID)
            {
                attr.value.oid = bridgePort;
            }
            else
            {
                attr.value.ipaddr = ipv4(endpoint);
            }

            return m_sw->set(SAI_OBJECT_TYPE_FDB_ENTRY, remoteSid(), &attr);
        }

        static constexpr uint32_t VNI = 1905;
        static constexpr const char *LOCAL_VTEP = "10.0.0.1";
        static constexpr const char *VTEP_A = "10.0.0.2";
        static constexpr const char *VTEP_B = "10.0.0.3";
        static constexpr const char *VTEP_C = "10.0.0.4";
        static constexpr uint8_t REMOTE_MAC[6] = { 0x00, 0x50, 0x56, 0xac, 0xb0, 0x02 };

        sai_object_id_t m_mapper = SAI_NULL_OBJECT_ID;
        sai_object_id_t m_mapEntry = SAI_NULL_OBJECT_ID;
};

constexpr uint32_t SwitchVppEvpnRemoteMac::VNI;
constexpr const char *SwitchVppEvpnRemoteMac::LOCAL_VTEP;
constexpr const char *SwitchVppEvpnRemoteMac::VTEP_A;
constexpr const char *SwitchVppEvpnRemoteMac::VTEP_B;
constexpr const char *SwitchVppEvpnRemoteMac::VTEP_C;
constexpr uint8_t SwitchVppEvpnRemoteMac::REMOTE_MAC[6];

/*
 * VPP tells VXLAN tunnels apart by source, destination and VNI. Every remote
 * VTEP of a VNI needs its own, or VPP drops what the others send and the
 * switch can send to only one of them.
 */
TEST_F(SwitchVppEvpnRemoteMac, EveryRemoteVtepOfAVniGetsItsOwnTunnel)
{
    addMapEntry();
    addRemoteVtep(VTEP_A);
    addRemoteVtep(VTEP_B);
    addRemoteVtep(VTEP_C);

    auto adds = vppCallsTo("vpp_vxlan_tunnel_add_del");

    ASSERT_EQ(3u, adds.size());

    for (auto& add: adds)
    {
        EXPECT_TRUE(add.flag);
        EXPECT_EQ(VNI, add.id);
    }

    EXPECT_NE(~0u, tunnelTo(VTEP_A));
    EXPECT_NE(~0u, tunnelTo(VTEP_B));
    EXPECT_NE(~0u, tunnelTo(VTEP_C));
}

/*
 * Each VTEP floods BUM traffic to all of its peers itself (head-end
 * replication), so a frame from one tunnel must not go out the others: the
 * tunnels share a split horizon group other than the local ports' 0. MAC
 * addresses behind a tunnel come from EVPN, not from data-plane learning.
 */
TEST_F(SwitchVppEvpnRemoteMac, TunnelsJoinTheVlanInSplitHorizonGroupOneWithLearningOff)
{
    addMapEntry();
    addRemoteVtep(VTEP_A);
    addRemoteVtep(VTEP_B);

    for (auto dst: {VTEP_A, VTEP_B})
    {
        auto swif = std::to_string(tunnelTo(dst));

        int join = vppCallIndex("set_sw_interface_l2_bridge_shg_by_index", swif);

        ASSERT_NE(-1, join) << dst;
        EXPECT_EQ((uint32_t)VLAN_ID, vppMock().calls[join].id);
        EXPECT_EQ(1u, vppMock().calls[join].sub_id) << "split horizon group of the tunnel to " << dst;
        EXPECT_TRUE(vppMock().calls[join].flag);

        int learn = vppCallIndex("set_l2_interface_flags_by_index", swif);

        ASSERT_NE(-1, learn) << dst;
        EXPECT_EQ((uint32_t)VPP_BD_FLAG_LEARN, vppMock().calls[learn].id);
        EXPECT_FALSE(vppMock().calls[learn].flag);
        // joining the bridge domain turns learning on, so it goes off after
        EXPECT_LT(join, learn);
    }
}

TEST_F(SwitchVppEvpnRemoteMac, RemoteMacIsProgrammedOnTheTunnelToItsVtep)
{
    addMapEntry();

    sai_object_id_t bpA, bpB;

    addRemoteVtep(VTEP_A, &bpA);
    addRemoteVtep(VTEP_B, &bpB);

    vppMock().calls.clear();

    ASSERT_EQ(SAI_STATUS_SUCCESS, addRemoteMac(bpB, VTEP_B));

    auto adds = vppCallsTo("l2fib_add_del_by_index");

    ASSERT_EQ(1u, adds.size());
    EXPECT_EQ(onTunnel(tunnelTo(VTEP_B)), adds[0].name);
    EXPECT_EQ((uint32_t)VLAN_ID, adds[0].id);
    EXPECT_TRUE(adds[0].flag);
    // not static: a host that moves here is learned on the local port
    EXPECT_EQ(0u, adds[0].sub_id);

    vppMock().calls.clear();

    ASSERT_EQ(SAI_STATUS_SUCCESS, m_sw->remove(SAI_OBJECT_TYPE_FDB_ENTRY, remoteSid()));

    auto dels = vppCallsTo("l2fib_add_del_by_index");

    ASSERT_EQ(1u, dels.size());
    EXPECT_EQ(onTunnel(tunnelTo(VTEP_B)), dels[0].name);
    EXPECT_EQ((uint32_t)VLAN_ID, dels[0].id);
    EXPECT_FALSE(dels[0].flag);
}

/* a sticky MAC address (no move allowed) stays static in VPP */
TEST_F(SwitchVppEvpnRemoteMac, StickyRemoteMacIsStatic)
{
    addMapEntry();

    sai_object_id_t bpA;

    addRemoteVtep(VTEP_A, &bpA);

    vppMock().calls.clear();

    ASSERT_EQ(SAI_STATUS_SUCCESS, addRemoteMac(bpA, VTEP_A, false));

    auto adds = vppCallsTo("l2fib_add_del_by_index");

    ASSERT_EQ(1u, adds.size());
    EXPECT_EQ(onTunnel(tunnelTo(VTEP_A)), adds[0].name);
    EXPECT_EQ(1u, adds[0].sub_id);
}

/* SAI_FDB_ENTRY_ATTR_ENDPOINT_IP picks the VTEP, not the bridge port's tunnel */
TEST_F(SwitchVppEvpnRemoteMac, EndpointIpPicksTheTunnel)
{
    addMapEntry();

    sai_object_id_t bpA;

    addRemoteVtep(VTEP_A, &bpA);
    addRemoteVtep(VTEP_B);

    vppMock().calls.clear();

    ASSERT_EQ(SAI_STATUS_SUCCESS, addRemoteMac(bpA, VTEP_B));

    auto adds = vppCallsTo("l2fib_add_del_by_index");

    ASSERT_EQ(1u, adds.size());
    EXPECT_EQ(onTunnel(tunnelTo(VTEP_B)), adds[0].name);
}

/*
 * Every VTEP with a gateway on the VLAN advertises the gateway MAC, an anycast
 * one included. It stays on the local BVI: VPP routes a frame to it only
 * through the BVI's L2FIB entry, which an entry on a tunnel would replace.
 */
TEST_F(SwitchVppEvpnRemoteMac, GatewayMacOfTheVlanIsNotPointedAtATunnel)
{
    addMapEntry();

    sai_object_id_t bpA;

    addRemoteVtep(VTEP_A, &bpA);

    auto rif = m_mgr->allocateNewObjectId(SAI_OBJECT_TYPE_ROUTER_INTERFACE, m_switchId);

    sai_attribute_t rattrs[4];

    rattrs[0].id = SAI_ROUTER_INTERFACE_ATTR_TYPE;
    rattrs[0].value.s32 = SAI_ROUTER_INTERFACE_TYPE_VLAN;
    rattrs[1].id = SAI_ROUTER_INTERFACE_ATTR_VIRTUAL_ROUTER_ID;
    rattrs[1].value.oid = m_mgr->allocateNewObjectId(SAI_OBJECT_TYPE_VIRTUAL_ROUTER, m_switchId);
    rattrs[2].id = SAI_ROUTER_INTERFACE_ATTR_VLAN_ID;
    rattrs[2].value.oid = m_vlan;
    rattrs[3].id = SAI_ROUTER_INTERFACE_ATTR_SRC_MAC_ADDRESS;
    memcpy(rattrs[3].value.mac, REMOTE_MAC, sizeof(sai_mac_t));

    // the SAI object is enough; creating it through create() would build the BVI
    ASSERT_EQ(SAI_STATUS_SUCCESS,
            m_sw->create_internal(SAI_OBJECT_TYPE_ROUTER_INTERFACE, sai_serialize_object_id(rif), m_switchId, 4, rattrs));

    vppMock().calls.clear();

    ASSERT_EQ(SAI_STATUS_SUCCESS, addRemoteMac(bpA, VTEP_A));

    EXPECT_TRUE(vppCallsTo("l2fib_add_del_by_index").empty());
}

/*
 * orchagent moves a remote MAC address to another VTEP by setting the bridge
 * port, then the endpoint, one at a time. VPP has to end up with it on the
 * new VTEP's tunnel, and replacing the entry in place leaves no gap in which
 * VPP drops frames to it.
 */
TEST_F(SwitchVppEvpnRemoteMac, RemoteToRemoteMoveRepointsTheMac)
{
    addMapEntry();

    sai_object_id_t bpA, bpB;

    addRemoteVtep(VTEP_A, &bpA);
    addRemoteVtep(VTEP_B, &bpB);

    ASSERT_EQ(SAI_STATUS_SUCCESS, addRemoteMac(bpA, VTEP_A));

    vppMock().calls.clear();

    ASSERT_EQ(SAI_STATUS_SUCCESS, setRemoteMac(SAI_FDB_ENTRY_ATTR_BRIDGE_PORT_ID, bpB));
    ASSERT_EQ(SAI_STATUS_SUCCESS, setRemoteMac(SAI_FDB_ENTRY_ATTR_ENDPOINT_IP, SAI_NULL_OBJECT_ID, VTEP_B));

    auto calls = vppCallsTo("l2fib_add_del_by_index");

    ASSERT_EQ(1u, calls.size());
    EXPECT_EQ(onTunnel(tunnelTo(VTEP_B)), calls[0].name);
    EXPECT_TRUE(calls[0].flag);

    vppMock().calls.clear();

    ASSERT_EQ(SAI_STATUS_SUCCESS, m_sw->remove(SAI_OBJECT_TYPE_FDB_ENTRY, remoteSid()));

    auto dels = vppCallsTo("l2fib_add_del_by_index");

    ASSERT_EQ(1u, dels.size());
    EXPECT_EQ(onTunnel(tunnelTo(VTEP_B)), dels[0].name);
    EXPECT_FALSE(dels[0].flag);
}

/*
 * A host that moves from a remote VTEP to a local port: VPP moves the entry
 * itself, since it is not static, and reports the move. SONiC has the MAC
 * address already, as a remote one, so that has to reach orchagent as a move
 * to the local bridge port, which it turns into a local MAC.
 */
TEST_F(SwitchVppEvpnRemoteMac, RemoteMacThatMovesToALocalPortIsReportedThere)
{
    addMapEntry();

    sai_object_id_t bpA;

    addRemoteVtep(VTEP_A, &bpA);

    ASSERT_EQ(SAI_STATUS_SUCCESS, addRemoteMac(bpA, VTEP_A));

    // VPP's L2FIB has the MAC on the local port now
    vpp_l2fib_entry_t row = {};

    memcpy(row.mac, REMOTE_MAC, sizeof(row.mac));
    row.bd_id = VLAN_ID;
    row.sw_if_index = BOND_SW_IF_INDEX;

    vppMock().l2fib = {row};

    vpp_mac_event_t ev;

    memcpy(ev.mac, REMOTE_MAC, sizeof(ev.mac));
    ev.sw_if_index = BOND_SW_IF_INDEX;
    ev.action = VPP_MAC_ACTION_MOVE;

    SwitchVpp::staticMacEventCb(&ev, 1, m_sw.get());

    m_sw->processFdbEntriesForAging();

    auto& entry = m_sw->m_objectHash.at(SAI_OBJECT_TYPE_FDB_ENTRY).at(remoteSid());

    EXPECT_EQ(m_bridgePort, entry.at("SAI_FDB_ENTRY_ATTR_BRIDGE_PORT_ID")->getAttr()->value.oid);
    EXPECT_EQ(SAI_FDB_ENTRY_TYPE_DYNAMIC, entry.at("SAI_FDB_ENTRY_ATTR_TYPE")->getAttr()->value.s32);
}

/*
 * orchagent removes a VTEP's P2P tunnel when the VTEP leaves. Its VPP
 * tunnels go with it, and the tunnels to every other VTEP stay.
 */
TEST_F(SwitchVppEvpnRemoteMac, RemovingTheSaiTunnelRemovesItsL2Tunnels)
{
    addMapEntry();

    sai_object_id_t bpA;

    auto tunnelA = addRemoteVtep(VTEP_A, &bpA);
    addRemoteVtep(VTEP_B);

    ASSERT_EQ(SAI_STATUS_SUCCESS, addRemoteMac(bpA, VTEP_A));

    uint32_t swifA = tunnelTo(VTEP_A);

    vppMock().calls.clear();

    ASSERT_EQ(SAI_STATUS_SUCCESS, m_sw->remove(SAI_OBJECT_TYPE_TUNNEL, sai_serialize_object_id(tunnelA)));

    auto dels = vppCallsTo("vpp_vxlan_tunnel_add_del");

    ASSERT_EQ(1u, dels.size());
    EXPECT_FALSE(dels[0].flag);
    EXPECT_EQ(VNI, dels[0].id);

    int leave = vppCallIndex("set_sw_interface_l2_bridge_shg_by_index", std::to_string(swifA));

    ASSERT_NE(-1, leave);
    EXPECT_FALSE(vppMock().calls[leave].flag);

    // VPP keeps a provisioned L2FIB entry after its interface is gone
    auto macDels = vppCallsTo("l2fib_add_del_by_index");

    ASSERT_EQ(1u, macDels.size());
    EXPECT_EQ(onTunnel(swifA), macDels[0].name);
    EXPECT_FALSE(macDels[0].flag);
}

/*
 * The VNI-to-VLAN map entry can come after the tunnels (and their remote MAC
 * addresses). Every VTEP gets its tunnel then, and the MAC addresses waiting
 * for one are programmed on it.
 */
TEST_F(SwitchVppEvpnRemoteMac, LateMapEntryCreatesEveryTunnelAndProgramsWaitingMacs)
{
    sai_object_id_t bpB;

    addRemoteVtep(VTEP_A);
    addRemoteVtep(VTEP_B, &bpB);

    ASSERT_EQ(SAI_STATUS_SUCCESS, addRemoteMac(bpB, VTEP_B));

    EXPECT_TRUE(vppCallsTo("vpp_vxlan_tunnel_add_del").empty());
    EXPECT_TRUE(vppCallsTo("l2fib_add_del_by_index").empty());

    addMapEntry();

    EXPECT_EQ(2u, vppCallsTo("vpp_vxlan_tunnel_add_del").size());

    auto adds = vppCallsTo("l2fib_add_del_by_index");

    ASSERT_EQ(1u, adds.size());
    EXPECT_EQ(onTunnel(tunnelTo(VTEP_B)), adds[0].name);
    EXPECT_TRUE(adds[0].flag);
}

TEST_F(SwitchVppEvpnRemoteMac, RemovingTheMapEntryRemovesTheTunnelsOfItsVni)
{
    addMapEntry();
    addRemoteVtep(VTEP_A);
    addRemoteVtep(VTEP_B);

    vppMock().calls.clear();

    ASSERT_EQ(SAI_STATUS_SUCCESS, m_sw->remove(SAI_OBJECT_TYPE_TUNNEL_MAP_ENTRY, sai_serialize_object_id(m_mapEntry)));

    auto dels = vppCallsTo("vpp_vxlan_tunnel_add_del");

    ASSERT_EQ(2u, dels.size());

    for (auto& del: dels)
    {
        EXPECT_FALSE(del.flag);
        EXPECT_EQ(VNI, del.id);
    }
}

/*
 * A late map entry whose second tunnel fails fails as a whole: the first
 * tunnel goes again, with the MAC addresses it programmed, and those wait for
 * the next attempt.
 */
TEST_F(SwitchVppEvpnRemoteMac, FailedLateMapEntryRemovesTheTunnelsItCreated)
{
    sai_object_id_t bpA;
    sai_object_id_t bpB;

    auto tunnelA = addRemoteVtep(VTEP_A, &bpA);
    addRemoteVtep(VTEP_B, &bpB);

    auto mapper = m_sw->get_sai_object(SAI_OBJECT_TYPE_TUNNEL_MAP, sai_serialize_object_id(m_mapper));

    ASSERT_NE(nullptr, mapper);

    auto children = mapper->get_child_objs(SAI_OBJECT_TYPE_TUNNEL);

    ASSERT_NE(nullptr, children);

    // the map entry creates the tunnels in this order; the remote MAC goes on the first
    const bool aFirst = children->begin()->first == sai_serialize_object_id(tunnelA);
    const char *first = aFirst ? VTEP_A : VTEP_B;

    ASSERT_EQ(SAI_STATUS_SUCCESS, addRemoteMac(aFirst ? bpA : bpB, first));

    vppMock().calls.clear();
    g_vxlanTunnelAddResults = {0, -1};

    EXPECT_NE(SAI_STATUS_SUCCESS, createMapEntry());

    EXPECT_EQ(nullptr, m_sw->get_sai_object(SAI_OBJECT_TYPE_TUNNEL_MAP_ENTRY, sai_serialize_object_id(m_mapEntry)));
    EXPECT_TRUE(m_sw->m_tunnel_mgr.m_l2_tunnel_map.empty());

    auto tunnels = vppCallsTo("vpp_vxlan_tunnel_add_del");

    ASSERT_EQ(2u, tunnels.size());
    EXPECT_TRUE(tunnels[0].flag);
    EXPECT_FALSE(tunnels[1].flag);

    const uint32_t swifFirst = tunnels[0].sub_id;

    ASSERT_EQ(first, g_vxlanTunnelDst.at(swifFirst));

    auto bridged = vppCallsTo("set_sw_interface_l2_bridge_shg_by_index", std::to_string(swifFirst));

    ASSERT_EQ(2u, bridged.size());
    EXPECT_TRUE(bridged[0].flag);
    EXPECT_FALSE(bridged[1].flag);

    // VPP keeps a provisioned L2FIB entry after its interface is gone
    auto macs = vppCallsTo("l2fib_add_del_by_index");

    ASSERT_EQ(2u, macs.size());
    EXPECT_EQ(onTunnel(swifFirst), macs[0].name);
    EXPECT_TRUE(macs[0].flag);
    EXPECT_EQ(onTunnel(swifFirst), macs[1].name);
    EXPECT_FALSE(macs[1].flag);

    int macDel = -1;
    int tunnelDel = -1;

    for (size_t i = 0; i < vppMock().calls.size(); i++)
    {
        const auto& call = vppMock().calls[i];

        if (!call.flag && call.api == "l2fib_add_del_by_index")
        {
            macDel = (int)i;
        }
        if (!call.flag && call.api == "vpp_vxlan_tunnel_add_del")
        {
            tunnelDel = (int)i;
        }
    }

    EXPECT_LT(macDel, tunnelDel);

    vppMock().calls.clear();
    g_vxlanTunnelDst.clear();

    ASSERT_EQ(SAI_STATUS_SUCCESS, createMapEntry());
    EXPECT_EQ(2u, vppCallsTo("vpp_vxlan_tunnel_add_del").size());

    auto adds = vppCallsTo("l2fib_add_del_by_index");

    ASSERT_EQ(1u, adds.size());
    EXPECT_EQ(onTunnel(tunnelTo(first)), adds[0].name);
    EXPECT_TRUE(adds[0].flag);
}

/*
 * A late map entry that fails, and whose rollback cannot delete the MAC
 * address it programmed: VPP keeps that entry on the deleted tunnel. The
 * next attempt programs the MAC address on the new tunnel, which replaces it.
 */
TEST_F(SwitchVppEvpnRemoteMac, MacTheRollbackFailedToDeleteIsProgrammedOnTheRecreatedTunnel)
{
    sai_object_id_t bpA;
    sai_object_id_t bpB;

    auto tunnelA = addRemoteVtep(VTEP_A, &bpA);
    addRemoteVtep(VTEP_B, &bpB);

    auto mapper = m_sw->get_sai_object(SAI_OBJECT_TYPE_TUNNEL_MAP, sai_serialize_object_id(m_mapper));

    ASSERT_NE(nullptr, mapper);

    auto children = mapper->get_child_objs(SAI_OBJECT_TYPE_TUNNEL);

    ASSERT_NE(nullptr, children);

    // the map entry creates the tunnels in this order; the remote MAC goes on the first
    const bool aFirst = children->begin()->first == sai_serialize_object_id(tunnelA);
    const char *first = aFirst ? VTEP_A : VTEP_B;

    ASSERT_EQ(SAI_STATUS_SUCCESS, addRemoteMac(aFirst ? bpA : bpB, first));

    vppMock().calls.clear();
    g_vxlanTunnelAddResults = {0, -1};
    g_l2fibByIndexDelResult = -1;

    EXPECT_NE(SAI_STATUS_SUCCESS, createMapEntry());
    EXPECT_TRUE(m_sw->m_tunnel_mgr.m_l2_tunnel_map.empty());

    auto tunnels = vppCallsTo("vpp_vxlan_tunnel_add_del");

    ASSERT_EQ(2u, tunnels.size());

    const uint32_t swifOld = tunnels[0].sub_id;

    ASSERT_EQ(1u, m_sw->m_remote_fdb.count(remoteSid()));
    EXPECT_EQ(swifOld, m_sw->m_remote_fdb.at(remoteSid()).sw_if_index);

    vppMock().calls.clear();
    g_vxlanTunnelDst.clear();
    g_l2fibByIndexDelResult = 0;

    ASSERT_EQ(SAI_STATUS_SUCCESS, createMapEntry());

    const uint32_t swifNew = tunnelTo(first);

    ASSERT_NE(swifOld, swifNew);

    auto adds = vppCallsTo("l2fib_add_del_by_index");

    ASSERT_EQ(1u, adds.size());
    EXPECT_EQ(onTunnel(swifNew), adds[0].name);
    EXPECT_TRUE(adds[0].flag);
    EXPECT_EQ(swifNew, m_sw->m_remote_fdb.at(remoteSid()).sw_if_index);
}

/*
 * L2 tunnels do not learn, so a flush of a tunnel bridge port has nothing to
 * take out of VPP. It must not flush the MAC addresses learned on local ports.
 */
TEST_F(SwitchVppEvpnRemoteMac, FlushOfATunnelBridgePortLeavesLocalMacsAlone)
{
    addMapEntry();

    sai_object_id_t bpA;

    addRemoteVtep(VTEP_A, &bpA);

    vppMacEvent(VPP_MAC_ACTION_ADD);

    ASSERT_NE(nullptr, fdbBridgePort());

    vppMock().calls.clear();

    sai_attribute_t attrs[2];

    attrs[0].id = SAI_FDB_FLUSH_ATTR_BRIDGE_PORT_ID;
    attrs[0].value.oid = bpA;
    attrs[1].id = SAI_FDB_FLUSH_ATTR_ENTRY_TYPE;
    attrs[1].value.s32 = SAI_FDB_FLUSH_ENTRY_TYPE_DYNAMIC;

    EXPECT_EQ(SAI_STATUS_SUCCESS, m_sw->vpp_fdbentry_flush(m_switchId, 2, attrs));

    EXPECT_TRUE(vppCallsTo("l2fib_flush_all").empty());
    EXPECT_TRUE(vppCallsTo("l2fib_add_del").empty());
    EXPECT_FALSE(m_sw->m_vpp_fdb_entries.empty());
}

/* a flush that dropped a remote MAC address on the SAI side deletes it from VPP */
TEST_F(SwitchVppEvpnRemoteMac, FlushedRemoteMacIsDeletedFromVpp)
{
    addMapEntry();

    sai_object_id_t bpA;

    addRemoteVtep(VTEP_A, &bpA);

    ASSERT_EQ(SAI_STATUS_SUCCESS, addRemoteMac(bpA, VTEP_A));

    // what VirtualSwitchSaiInterface::flushFdbEntries() does before calling in
    m_sw->m_objectHash.at(SAI_OBJECT_TYPE_FDB_ENTRY).erase(remoteSid());

    vppMock().calls.clear();

    sai_attribute_t attrs[2];

    attrs[0].id = SAI_FDB_FLUSH_ATTR_BRIDGE_PORT_ID;
    attrs[0].value.oid = bpA;
    attrs[1].id = SAI_FDB_FLUSH_ATTR_ENTRY_TYPE;
    attrs[1].value.s32 = SAI_FDB_FLUSH_ENTRY_TYPE_ALL;

    m_sw->vpp_fdbentry_flush(m_switchId, 2, attrs);

    auto dels = vppCallsTo("l2fib_add_del_by_index");

    ASSERT_EQ(1u, dels.size());
    EXPECT_EQ(onTunnel(tunnelTo(VTEP_A)), dels[0].name);
    EXPECT_FALSE(dels[0].flag);
}

TEST_F(SwitchVppEvpnRemoteMac, FailedRemoteMacDeleteKeepsTheEntryForRetry)
{
    addMapEntry();

    sai_object_id_t bpA;

    addRemoteVtep(VTEP_A, &bpA);

    ASSERT_EQ(SAI_STATUS_SUCCESS, addRemoteMac(bpA, VTEP_A));

    vppMock().calls.clear();
    g_l2fibByIndexDelResult = -1;

    EXPECT_EQ(SAI_STATUS_FAILURE, m_sw->remove(SAI_OBJECT_TYPE_FDB_ENTRY, remoteSid()));
    EXPECT_EQ(1u, m_sw->m_remote_fdb.count(remoteSid()));
    EXPECT_EQ(1u, m_sw->m_objectHash.at(SAI_OBJECT_TYPE_FDB_ENTRY).count(remoteSid()));

    vppMock().calls.clear();
    g_l2fibByIndexDelResult = 0;

    EXPECT_EQ(SAI_STATUS_SUCCESS, m_sw->remove(SAI_OBJECT_TYPE_FDB_ENTRY, remoteSid()));
    EXPECT_EQ(0u, m_sw->m_remote_fdb.count(remoteSid()));

    auto dels = vppCallsTo("l2fib_add_del_by_index");

    ASSERT_EQ(1u, dels.size());
    EXPECT_EQ(onTunnel(tunnelTo(VTEP_A)), dels[0].name);
    EXPECT_FALSE(dels[0].flag);
}

TEST_F(SwitchVppEvpnRemoteMac, FailedTunnelTeardownKeepsTheLastOwnerForRetry)
{
    addMapEntry();

    sai_object_id_t bpA;

    auto tunnelA = addRemoteVtep(VTEP_A, &bpA);

    ASSERT_EQ(SAI_STATUS_SUCCESS, addRemoteMac(bpA, VTEP_A));

    uint32_t swifA = tunnelTo(VTEP_A);

    vppMock().calls.clear();
    g_l2fibByIndexDelResult = -1;

    EXPECT_EQ(SAI_STATUS_FAILURE, m_sw->remove(SAI_OBJECT_TYPE_TUNNEL, sai_serialize_object_id(tunnelA)));
    EXPECT_TRUE(vppCallsTo("vpp_vxlan_tunnel_add_del").empty());
    EXPECT_EQ(1u, m_sw->m_objectHash.at(SAI_OBJECT_TYPE_TUNNEL).count(sai_serialize_object_id(tunnelA)));

    vppMock().calls.clear();
    g_l2fibByIndexDelResult = 0;

    EXPECT_EQ(SAI_STATUS_SUCCESS, m_sw->remove(SAI_OBJECT_TYPE_TUNNEL, sai_serialize_object_id(tunnelA)));

    auto dels = vppCallsTo("vpp_vxlan_tunnel_add_del");

    ASSERT_EQ(1u, dels.size());
    EXPECT_FALSE(dels[0].flag);
    EXPECT_EQ(VNI, dels[0].id);

    auto macDels = vppCallsTo("l2fib_add_del_by_index");

    ASSERT_EQ(1u, macDels.size());
    EXPECT_EQ(onTunnel(swifA), macDels[0].name);
    EXPECT_FALSE(macDels[0].flag);
}

/*
 * A switch with its default virtual router. The fixture reaches the protected
 * and private SwitchVpp members directly, like SwitchVppSubIfAdminState.
 */
class SwitchVppVrf : public ::testing::Test
{
    protected:

        void SetUp() override
        {
            auto sc = std::make_shared<SwitchConfig>(0, "");

            sc->m_saiSwitchType = SAI_SWITCH_TYPE_NPU;
            sc->m_switchType = SAI_VS_SWITCH_TYPE_VPP;
            sc->m_bootType = SAI_VS_BOOT_TYPE_COLD;
            vppMock().reset();
            // every VTEP address in these tests is a local interface address
            vppMock().findByIpResult = 0;
            sc->m_useTapDevice = false;
            sc->m_profileMap[SAI_KEY_VS_PORT_CONFIG_FILE] = "/dev/null";
            sc->m_laneMap = LaneMap::getDefaultLaneMap(0);
            sc->m_eventQueue = std::make_shared<EventQueue>(std::make_shared<Signal>());

            auto scc = std::make_shared<SwitchConfigContainer>();

            scc->insert(sc);

            m_mgr = std::make_shared<RealObjectIdManager>(0, scc);
            m_sw = makeSwitch(sc);
            sc->m_useTapDevice = true;

            ASSERT_EQ(SAI_STATUS_SUCCESS, m_sw->create_default_virtual_router());

            sai_attribute_t attr;

            attr.id = SAI_SWITCH_ATTR_DEFAULT_VIRTUAL_ROUTER_ID;

            ASSERT_EQ(SAI_STATUS_SUCCESS, m_sw->get(SAI_OBJECT_TYPE_SWITCH, sai_serialize_object_id(m_switchId), 1, &attr));

            m_defaultVr = attr.value.oid;

            vppMock().calls.clear();
        }

        virtual std::shared_ptr<SwitchVpp> makeSwitch(
                const std::shared_ptr<SwitchConfig>& sc)
        {
            SWSS_LOG_ENTER();

            return std::make_shared<SwitchVpp>(m_switchId, m_mgr, sc);
        }

        void TearDown() override
        {
            m_sw->m_switchConfig->m_useTapDevice = false;
            m_sw.reset();
        }

        sai_object_id_t createVr()
        {
            SWSS_LOG_ENTER();

            auto vr = m_mgr->allocateNewObjectId(SAI_OBJECT_TYPE_VIRTUAL_ROUTER, m_switchId);

            EXPECT_EQ(SAI_STATUS_SUCCESS,
                    m_sw->create(SAI_OBJECT_TYPE_VIRTUAL_ROUTER, sai_serialize_object_id(vr), m_switchId, 0, nullptr));

            return vr;
        }

        // A virtual router that exists in SAI but was never given a VPP table.
        sai_object_id_t createVrWithoutTable()
        {
            SWSS_LOG_ENTER();

            auto vr = m_mgr->allocateNewObjectId(SAI_OBJECT_TYPE_VIRTUAL_ROUTER, m_switchId);

            EXPECT_EQ(SAI_STATUS_SUCCESS,
                    m_sw->create_internal(SAI_OBJECT_TYPE_VIRTUAL_ROUTER, sai_serialize_object_id(vr), m_switchId, 0, nullptr));

            return vr;
        }

        uint32_t tableOf(
                sai_object_id_t vr)
        {
            SWSS_LOG_ENTER();

            auto vrf = m_sw->vpp_get_ip_vrf(vr);

            EXPECT_NE(nullptr, vrf);

            return vrf ? vrf->m_vrf_id : UINT32_MAX;
        }

        sai_status_t createVlanRif(
                sai_object_id_t vr,
                uint16_t vlanId,
                const uint8_t *srcMac = nullptr,
                sai_object_id_t *rifOut = nullptr)
        {
            SWSS_LOG_ENTER();

            auto vlan = m_mgr->allocateNewObjectId(SAI_OBJECT_TYPE_VLAN, m_switchId);

            sai_attribute_t vattr;

            vattr.id = SAI_VLAN_ATTR_VLAN_ID;
            vattr.value.u16 = vlanId;

            EXPECT_EQ(SAI_STATUS_SUCCESS,
                    m_sw->create_internal(SAI_OBJECT_TYPE_VLAN, sai_serialize_object_id(vlan), m_switchId, 1, &vattr));

            sai_attribute_t attrs[4];
            sai_mac_t mac = { 0x02, 0x00, 0x00, 0x00, 0x00, 0x01 };
            if (srcMac)
            {
                memcpy(mac, srcMac, sizeof(sai_mac_t));
            }

            attrs[0].id = SAI_ROUTER_INTERFACE_ATTR_TYPE;
            attrs[0].value.s32 = SAI_ROUTER_INTERFACE_TYPE_VLAN;
            attrs[1].id = SAI_ROUTER_INTERFACE_ATTR_VIRTUAL_ROUTER_ID;
            attrs[1].value.oid = vr;
            attrs[2].id = SAI_ROUTER_INTERFACE_ATTR_VLAN_ID;
            attrs[2].value.oid = vlan;
            attrs[3].id = SAI_ROUTER_INTERFACE_ATTR_SRC_MAC_ADDRESS;
            memcpy(attrs[3].value.mac, mac, sizeof(sai_mac_t));

            auto rif = m_mgr->allocateNewObjectId(SAI_OBJECT_TYPE_ROUTER_INTERFACE, m_switchId);
            if (rifOut)
            {
                *rifOut = rif;
            }

            return m_sw->create(SAI_OBJECT_TYPE_ROUTER_INTERFACE, sai_serialize_object_id(rif), m_switchId, 4, attrs);
        }

        const sai_object_id_t m_switchId = 0x2100000000;

        std::shared_ptr<RealObjectIdManager> m_mgr;

        std::shared_ptr<SwitchVpp> m_sw;

        sai_object_id_t m_defaultVr = SAI_NULL_OBJECT_ID;
};

TEST_F(SwitchVppVrf, DefaultVirtualRouterUsesTableZero)
{
    ASSERT_EQ(SAI_STATUS_SUCCESS, createVlanRif(m_defaultVr, 100));

    EXPECT_TRUE(vppCallsTo("ip_vrf_add").empty());
    EXPECT_TRUE(vppCallsTo("set_interface_vrf").empty());

    EXPECT_EQ(0u, tableOf(m_defaultVr));

    // registering the default table is what sets its flow hash
    auto hashes = vppCallsTo("vpp_ip_flow_hash_set");

    ASSERT_EQ(2u, hashes.size());
    EXPECT_EQ(0u, hashes[0].id);
    EXPECT_EQ(0u, hashes[1].id);
}

TEST_F(SwitchVppVrf, VirtualRouterGetsItsOwnTable)
{
    const uint32_t base = SwitchVpp::vrf_table_id_base;

    auto vr1 = createVr();
    auto vr2 = createVr();

    EXPECT_EQ(base, tableOf(vr1));
    EXPECT_EQ(base + 1, tableOf(vr2));

    // both address families, named after the table id
    auto adds = vppCallsTo("ip_vrf_add");

    ASSERT_EQ(4u, adds.size());
    EXPECT_EQ(base, adds[0].id);
    EXPECT_FALSE(adds[0].flag);
    EXPECT_EQ("vrf_" + std::to_string(base), adds[0].name);
    EXPECT_EQ(base, adds[1].id);
    EXPECT_TRUE(adds[1].flag);
    EXPECT_EQ("vrf_" + std::to_string(base), m_sw->vpp_get_ip_vrf(vr1)->m_vrf_name);
}

TEST_F(SwitchVppVrf, VlanRouterInterfaceBindsBviToItsVirtualRoutersTable)
{
    auto vr = createVr();
    uint32_t table = tableOf(vr);

    vppMock().calls.clear();

    ASSERT_EQ(SAI_STATUS_SUCCESS, createVlanRif(vr, 100));

    ASSERT_EQ(1u, vppCallsTo("create_bvi_interface").size());

    auto binds = vppCallsTo("set_interface_vrf");

    ASSERT_EQ(2u, binds.size());

    for (auto& bind: binds)
    {
        EXPECT_EQ("bvi100", bind.name);
        EXPECT_EQ(0u, bind.sub_id);
        EXPECT_EQ(table, bind.id);
    }

    EXPECT_FALSE(binds[0].flag);
    EXPECT_TRUE(binds[1].flag);

    // the table was created with the virtual router, not with the interface
    EXPECT_TRUE(vppCallsTo("ip_vrf_add").empty());
}

TEST_F(SwitchVppVrf, SubPortBindsToTheAllocatedTable)
{
    auto vr = createVr();
    uint32_t table = tableOf(vr);

    vppMock().calls.clear();

    // the port and sub-port router interface path
    EXPECT_EQ(SAI_STATUS_SUCCESS, m_sw->vpp_router_interface_set_vrf(vr, "GigabitEthernet0/8/0", 100, "Ethernet0.100"));

    auto binds = vppCallsTo("set_interface_vrf");

    ASSERT_EQ(2u, binds.size());
    EXPECT_EQ("GigabitEthernet0/8/0", binds[0].name);
    EXPECT_EQ(100u, binds[0].sub_id);
    EXPECT_EQ(table, binds[0].id);
    EXPECT_EQ(table, binds[1].id);
}

TEST_F(SwitchVppVrf, UnknownVirtualRouterIsNotCachedAsTableZero)
{
    // No VPP table and no kernel VRF to fall back to (the host interface does
    // not exist here): the bind fails, and the virtual router must not be
    // remembered as table 0 for later interfaces.
    auto vr = createVrWithoutTable();

    EXPECT_NE(SAI_STATUS_SUCCESS, m_sw->vpp_router_interface_set_vrf(vr, "bvi200", 0, "Vlan200"));

    EXPECT_TRUE(vppCallsTo("set_interface_vrf").empty());
    EXPECT_EQ(nullptr, m_sw->vpp_get_ip_vrf(vr));
}

TEST_F(SwitchVppVrf, RemovingVirtualRouterReleasesItsTable)
{
    auto vr1 = createVr();
    auto vr2 = createVr();
    uint32_t table1 = tableOf(vr1);

    vppMock().calls.clear();

    ASSERT_EQ(SAI_STATUS_SUCCESS, m_sw->remove(SAI_OBJECT_TYPE_VIRTUAL_ROUTER, sai_serialize_object_id(vr1)));

    auto dels = vppCallsTo("ip_vrf_del");

    ASSERT_EQ(2u, dels.size());
    EXPECT_EQ(table1, dels[0].id);
    EXPECT_FALSE(dels[0].flag);
    EXPECT_EQ(table1, dels[1].id);
    EXPECT_TRUE(dels[1].flag);

    EXPECT_EQ(nullptr, m_sw->vpp_get_ip_vrf(vr1));
    EXPECT_NE(nullptr, m_sw->vpp_get_ip_vrf(vr2));

    // the released id is handed out again
    auto vr3 = createVr();

    EXPECT_EQ(table1, tableOf(vr3));
}

TEST_F(SwitchVppVrf, LinuxNlKeepsKernelTableIds)
{
    // NO_LINUX_NL=n: the linux control plane plugin syncs routes into tables
    // keyed by the kernel table id, so saivpp must not allocate one of its own.
    m_sw->nbr_env_read = true;
    m_sw->nbr_active = false;

    auto vr = createVr();

    EXPECT_TRUE(vppCallsTo("ip_vrf_add").empty());
    EXPECT_EQ(nullptr, m_sw->vpp_get_ip_vrf(vr));
}

/*
 * One P2MP VXLAN tunnel from a local VTEP, with a VR->VNI encap mapper and a
 * VNI->VR decap mapper. Tenant virtual routers A and B have VNIs 1000 and
 * 2000 and no router interfaces yet.
 */
class SwitchVppTunnelNexthop : public SwitchVppVrf
{
    protected:

        void SetUp() override
        {
            SwitchVppVrf::SetUp();

            if (HasFatalFailure())
            {
                return;
            }

            // VXLAN encapsulation reads the switch MAC for the inner source
            sai_attribute_t mac;

            mac.id = SAI_SWITCH_ATTR_SRC_MAC_ADDRESS;
            memcpy(mac.value.mac, SWITCH_MAC, sizeof(sai_mac_t));

            ASSERT_EQ(SAI_STATUS_SUCCESS,
                    m_sw->set_internal(SAI_OBJECT_TYPE_SWITCH, sai_serialize_object_id(m_switchId), &mac));

            m_vrA = createVr();
            m_vrB = createVr();

            m_encapMap = createMap(SAI_TUNNEL_MAP_TYPE_VIRTUAL_ROUTER_ID_TO_VNI);
            m_decapMap = createMap(SAI_TUNNEL_MAP_TYPE_VNI_TO_VIRTUAL_ROUTER_ID);

            addEncapMapEntry(m_vrA, 1000);
            addEncapMapEntry(m_vrB, 2000);

            m_tunnel = m_mgr->allocateNewObjectId(SAI_OBJECT_TYPE_TUNNEL, m_switchId);

            sai_attribute_t tattrs[4];

            tattrs[0].id = SAI_TUNNEL_ATTR_TYPE;
            tattrs[0].value.s32 = SAI_TUNNEL_TYPE_VXLAN;
            tattrs[1].id = SAI_TUNNEL_ATTR_ENCAP_SRC_IP;
            tattrs[1].value.ipaddr = ipv4("10.0.0.1");
            tattrs[2].id = SAI_TUNNEL_ATTR_ENCAP_MAPPERS;
            tattrs[2].value.objlist.count = 1;
            tattrs[2].value.objlist.list = &m_encapMap;
            tattrs[3].id = SAI_TUNNEL_ATTR_DECAP_MAPPERS;
            tattrs[3].value.objlist.count = 1;
            tattrs[3].value.objlist.list = &m_decapMap;

            ASSERT_EQ(SAI_STATUS_SUCCESS,
                    m_sw->create_internal(SAI_OBJECT_TYPE_TUNNEL, sai_serialize_object_id(m_tunnel), m_switchId, 4, tattrs));

            vppMock().calls.clear();
            vppMock().fibRoutePaths.clear();
            g_nextSwIfIndex = 100;
            g_vxlanTunnelDecapAny.clear();
            g_vxlanTunnelAddResults.clear();
        }

        static sai_ip_address_t ipv4(
                const char *addr)
        {
            SWSS_LOG_ENTER();

            sai_ip_address_t ip;

            memset(&ip, 0, sizeof(ip));
            ip.addr_family = SAI_IP_ADDR_FAMILY_IPV4;

            EXPECT_EQ(1, inet_pton(AF_INET, addr, &ip.addr.ip4));

            return ip;
        }

        static sai_ip_address_t ipv6(
                const char *addr)
        {
            SWSS_LOG_ENTER();

            sai_ip_address_t ip;

            memset(&ip, 0, sizeof(ip));
            ip.addr_family = SAI_IP_ADDR_FAMILY_IPV6;

            EXPECT_EQ(1, inet_pton(AF_INET6, addr, ip.addr.ip6));

            return ip;
        }

        static sai_ip_address_t ipOf(
                const char *addr)
        {
            SWSS_LOG_ENTER();

            return strchr(addr, ':') ? ipv6(addr) : ipv4(addr);
        }

        sai_object_id_t createMap(
                sai_tunnel_map_type_t type)
        {
            SWSS_LOG_ENTER();

            auto map = m_mgr->allocateNewObjectId(SAI_OBJECT_TYPE_TUNNEL_MAP, m_switchId);

            sai_attribute_t mattr;

            mattr.id = SAI_TUNNEL_MAP_ATTR_TYPE;
            mattr.value.s32 = type;

            EXPECT_EQ(SAI_STATUS_SUCCESS,
                    m_sw->create_internal(SAI_OBJECT_TYPE_TUNNEL_MAP, sai_serialize_object_id(map), m_switchId, 1, &mattr));

            return map;
        }

        void addEncapMapEntry(
                sai_object_id_t vr,
                uint32_t vni)
        {
            SWSS_LOG_ENTER();

            auto entry = m_mgr->allocateNewObjectId(SAI_OBJECT_TYPE_TUNNEL_MAP_ENTRY, m_switchId);

            sai_attribute_t eattrs[4];

            eattrs[0].id = SAI_TUNNEL_MAP_ENTRY_ATTR_TUNNEL_MAP_TYPE;
            eattrs[0].value.s32 = SAI_TUNNEL_MAP_TYPE_VIRTUAL_ROUTER_ID_TO_VNI;
            eattrs[1].id = SAI_TUNNEL_MAP_ENTRY_ATTR_TUNNEL_MAP;
            eattrs[1].value.oid = m_encapMap;
            eattrs[2].id = SAI_TUNNEL_MAP_ENTRY_ATTR_VIRTUAL_ROUTER_ID_KEY;
            eattrs[2].value.oid = vr;
            eattrs[3].id = SAI_TUNNEL_MAP_ENTRY_ATTR_VNI_ID_VALUE;
            eattrs[3].value.u32 = vni;

            ASSERT_EQ(SAI_STATUS_SUCCESS,
                    m_sw->create_internal(SAI_OBJECT_TYPE_TUNNEL_MAP_ENTRY, sai_serialize_object_id(entry), m_switchId, 4, eattrs));
        }

        // in m_encapMap unless given
        sai_object_id_t createEncapMapEntry(
                sai_object_id_t vr,
                uint32_t vni,
                sai_object_id_t map = SAI_NULL_OBJECT_ID,
                sai_status_t expected = SAI_STATUS_SUCCESS)
        {
            SWSS_LOG_ENTER();

            auto entry = m_mgr->allocateNewObjectId(SAI_OBJECT_TYPE_TUNNEL_MAP_ENTRY, m_switchId);

            sai_attribute_t eattrs[4];

            eattrs[0].id = SAI_TUNNEL_MAP_ENTRY_ATTR_TUNNEL_MAP_TYPE;
            eattrs[0].value.s32 = SAI_TUNNEL_MAP_TYPE_VIRTUAL_ROUTER_ID_TO_VNI;
            eattrs[1].id = SAI_TUNNEL_MAP_ENTRY_ATTR_TUNNEL_MAP;
            eattrs[1].value.oid = map != SAI_NULL_OBJECT_ID ? map : m_encapMap;
            eattrs[2].id = SAI_TUNNEL_MAP_ENTRY_ATTR_VIRTUAL_ROUTER_ID_KEY;
            eattrs[2].value.oid = vr;
            eattrs[3].id = SAI_TUNNEL_MAP_ENTRY_ATTR_VNI_ID_VALUE;
            eattrs[3].value.u32 = vni;

            EXPECT_EQ(expected,
                    m_sw->create(SAI_OBJECT_TYPE_TUNNEL_MAP_ENTRY, sai_serialize_object_id(entry), m_switchId, 4, eattrs));

            return entry;
        }

        // what orchagent creates for the VNI of a VRF, after the tunnel; in
        // m_decapMap unless given
        sai_status_t createDecapMapEntry(
                sai_object_id_t vr,
                uint32_t vni,
                sai_object_id_t *entryOut = nullptr,
                sai_object_id_t map = SAI_NULL_OBJECT_ID)
        {
            SWSS_LOG_ENTER();

            auto entry = m_mgr->allocateNewObjectId(SAI_OBJECT_TYPE_TUNNEL_MAP_ENTRY, m_switchId);

            if (entryOut)
            {
                *entryOut = entry;
            }

            sai_attribute_t eattrs[4];

            eattrs[0].id = SAI_TUNNEL_MAP_ENTRY_ATTR_TUNNEL_MAP_TYPE;
            eattrs[0].value.s32 = SAI_TUNNEL_MAP_TYPE_VNI_TO_VIRTUAL_ROUTER_ID;
            eattrs[1].id = SAI_TUNNEL_MAP_ENTRY_ATTR_TUNNEL_MAP;
            eattrs[1].value.oid = map != SAI_NULL_OBJECT_ID ? map : m_decapMap;
            eattrs[2].id = SAI_TUNNEL_MAP_ENTRY_ATTR_VNI_ID_KEY;
            eattrs[2].value.u32 = vni;
            eattrs[3].id = SAI_TUNNEL_MAP_ENTRY_ATTR_VIRTUAL_ROUTER_ID_VALUE;
            eattrs[3].value.oid = vr;

            return m_sw->create(SAI_OBJECT_TYPE_TUNNEL_MAP_ENTRY, sai_serialize_object_id(entry), m_switchId, 4, eattrs);
        }

        // VNI 0 creates a next hop without SAI_NEXT_HOP_ATTR_TUNNEL_VNI; the
        // tunnel is m_tunnel and the peer 10.0.0.2 unless given
        sai_status_t createNexthop(
                uint32_t vni,
                sai_object_id_t& nh,
                const uint8_t *remoteRouterMac = nullptr,
                sai_object_id_t tunnel = SAI_NULL_OBJECT_ID,
                const char *peer = "10.0.0.2")
        {
            SWSS_LOG_ENTER();

            nh = m_mgr->allocateNewObjectId(SAI_OBJECT_TYPE_NEXT_HOP, m_switchId);

            sai_attribute_t attrs[5];
            uint32_t count = 3;

            attrs[0].id = SAI_NEXT_HOP_ATTR_TYPE;
            attrs[0].value.s32 = SAI_NEXT_HOP_TYPE_TUNNEL_ENCAP;
            attrs[1].id = SAI_NEXT_HOP_ATTR_IP;
            attrs[1].value.ipaddr = ipv4(peer);
            attrs[2].id = SAI_NEXT_HOP_ATTR_TUNNEL_ID;
            attrs[2].value.oid = tunnel != SAI_NULL_OBJECT_ID ? tunnel : m_tunnel;

            if (vni)
            {
                attrs[count].id = SAI_NEXT_HOP_ATTR_TUNNEL_VNI;
                attrs[count].value.u32 = vni;
                count++;
            }

            if (remoteRouterMac)
            {
                attrs[count].id = SAI_NEXT_HOP_ATTR_TUNNEL_MAC;
                memcpy(attrs[count].value.mac, remoteRouterMac, sizeof(sai_mac_t));
                count++;
            }

            return m_sw->create(SAI_OBJECT_TYPE_NEXT_HOP, sai_serialize_object_id(nh), m_switchId, count, attrs);
        }

        // a P2MP tunnel from an IPv6 VTEP with m_encapMap, and m_decapMap if decap
        sai_object_id_t createIpv6Vtep(
                const char *vtep,
                bool decap,
                sai_object_id_t decapMap = SAI_NULL_OBJECT_ID,
                sai_object_id_t encapMap = SAI_NULL_OBJECT_ID)
        {
            SWSS_LOG_ENTER();

            sai_object_id_t tunnel = m_mgr->allocateNewObjectId(SAI_OBJECT_TYPE_TUNNEL, m_switchId);
            sai_attribute_t tattrs[4];

            tattrs[0].id = SAI_TUNNEL_ATTR_TYPE;
            tattrs[0].value.s32 = SAI_TUNNEL_TYPE_VXLAN;
            tattrs[1].id = SAI_TUNNEL_ATTR_ENCAP_SRC_IP;
            tattrs[1].value.ipaddr.addr_family = SAI_IP_ADDR_FAMILY_IPV6;
            EXPECT_EQ(1, inet_pton(AF_INET6, vtep, tattrs[1].value.ipaddr.addr.ip6));
            tattrs[2].id = SAI_TUNNEL_ATTR_ENCAP_MAPPERS;
            tattrs[2].value.objlist.count = 1;
            tattrs[2].value.objlist.list = encapMap != SAI_NULL_OBJECT_ID ? &encapMap : &m_encapMap;
            tattrs[3].id = SAI_TUNNEL_ATTR_DECAP_MAPPERS;
            tattrs[3].value.objlist.count = 1;
            tattrs[3].value.objlist.list = decapMap != SAI_NULL_OBJECT_ID ? &decapMap : &m_decapMap;

            EXPECT_EQ(SAI_STATUS_SUCCESS,
                    m_sw->create_internal(SAI_OBJECT_TYPE_TUNNEL, sai_serialize_object_id(tunnel), m_switchId,
                                          decap ? 4 : 3, tattrs));
            return tunnel;
        }

        // a P2P tunnel from an IPv6 VTEP to a peer, with m_encapMap if mapped and
        // no decap mapper: its tunnel decapsulates only what that peer sends
        sai_object_id_t createIpv6P2pVtep(
                const char *vtep,
                const char *peer,
                bool mapped = true)
        {
            SWSS_LOG_ENTER();

            sai_object_id_t tunnel = m_mgr->allocateNewObjectId(SAI_OBJECT_TYPE_TUNNEL, m_switchId);
            sai_attribute_t tattrs[5];

            tattrs[0].id = SAI_TUNNEL_ATTR_TYPE;
            tattrs[0].value.s32 = SAI_TUNNEL_TYPE_VXLAN;
            tattrs[1].id = SAI_TUNNEL_ATTR_ENCAP_SRC_IP;
            tattrs[1].value.ipaddr = ipv6(vtep);
            tattrs[2].id = SAI_TUNNEL_ATTR_PEER_MODE;
            tattrs[2].value.s32 = SAI_TUNNEL_PEER_MODE_P2P;
            tattrs[3].id = SAI_TUNNEL_ATTR_ENCAP_DST_IP;
            tattrs[3].value.ipaddr = ipv6(peer);
            tattrs[4].id = SAI_TUNNEL_ATTR_ENCAP_MAPPERS;
            tattrs[4].value.objlist.count = 1;
            tattrs[4].value.objlist.list = &m_encapMap;

            EXPECT_EQ(SAI_STATUS_SUCCESS,
                    m_sw->create_internal(SAI_OBJECT_TYPE_TUNNEL, sai_serialize_object_id(tunnel), m_switchId,
                                          mapped ? 5 : 4, tattrs));
            return tunnel;
        }

        sai_status_t createIpv6Nexthop(
                uint32_t vni,
                sai_object_id_t& nh,
                sai_object_id_t tunnel,
                const char *peer,
                const uint8_t *remoteRouterMac)
        {
            SWSS_LOG_ENTER();

            nh = m_mgr->allocateNewObjectId(SAI_OBJECT_TYPE_NEXT_HOP, m_switchId);

            sai_attribute_t attrs[5];

            attrs[0].id = SAI_NEXT_HOP_ATTR_TYPE;
            attrs[0].value.s32 = SAI_NEXT_HOP_TYPE_TUNNEL_ENCAP;
            attrs[1].id = SAI_NEXT_HOP_ATTR_IP;
            attrs[1].value.ipaddr.addr_family = SAI_IP_ADDR_FAMILY_IPV6;
            EXPECT_EQ(1, inet_pton(AF_INET6, peer, attrs[1].value.ipaddr.addr.ip6));
            attrs[2].id = SAI_NEXT_HOP_ATTR_TUNNEL_ID;
            attrs[2].value.oid = tunnel;
            attrs[3].id = SAI_NEXT_HOP_ATTR_TUNNEL_VNI;
            attrs[3].value.u32 = vni;
            attrs[4].id = SAI_NEXT_HOP_ATTR_TUNNEL_MAC;
            memcpy(attrs[4].value.mac, remoteRouterMac, sizeof(sai_mac_t));

            return m_sw->create(SAI_OBJECT_TYPE_NEXT_HOP, sai_serialize_object_id(nh), m_switchId, 5, attrs);
        }

        std::string createIpv4Route(
                sai_object_id_t vr,
                const char *ip,
                const char *mask,
                sai_object_id_t nextHopOrNhg)
        {
            SWSS_LOG_ENTER();

            sai_route_entry_t entry = {};

            entry.switch_id = m_switchId;
            entry.vr_id = vr;
            entry.destination.addr_family = SAI_IP_ADDR_FAMILY_IPV4;
            EXPECT_EQ(1, inet_pton(AF_INET, ip, &entry.destination.addr.ip4));
            EXPECT_EQ(1, inet_pton(AF_INET, mask, &entry.destination.mask.ip4));

            std::string serialized = sai_serialize_route_entry(entry);

            sai_attribute_t attrs[2];

            attrs[0].id = SAI_ROUTE_ENTRY_ATTR_PACKET_ACTION;
            attrs[0].value.s32 = SAI_PACKET_ACTION_FORWARD;
            attrs[1].id = SAI_ROUTE_ENTRY_ATTR_NEXT_HOP_ID;
            attrs[1].value.oid = nextHopOrNhg;

            EXPECT_EQ(SAI_STATUS_SUCCESS,
                    m_sw->create(SAI_OBJECT_TYPE_ROUTE_ENTRY, serialized, m_switchId, 2, attrs));

            return serialized;
        }

        // the set_interface_vrf calls for one interface
        std::vector<VppCall> bindsOf(
                const std::string& hwif)
        {
            SWSS_LOG_ENTER();

            return vppCallsTo("set_interface_vrf", hwif);
        }

        // the sw_if_index of the tunnel to dst, by modelVxlanTunnelKeys; ~0u if none
        static uint32_t vxlanTunnelTo(
                const std::string& dst)
        {
            SWSS_LOG_ENTER();

            for (const auto& kv: vppMock().vxlanTunnels)
            {
                if (kv.second.dst == dst)
                {
                    return kv.first;
                }
            }
            return ~0u;
        }

        // the sw_if_index of a tunnel from src, by modelVxlanTunnelKeys; ~0u if none
        static uint32_t vxlanTunnelFrom(
                const std::string& src)
        {
            SWSS_LOG_ENTER();

            for (const auto& kv: vppMock().vxlanTunnels)
            {
                if (kv.second.src == src)
                {
                    return kv.first;
                }
            }
            return ~0u;
        }

        // the bridge domain ID a decap or decap term would take next
        int firstFreeBdId()
        {
            SWSS_LOG_ENTER();

            const int id = m_sw->dynamic_bd_id_pool.alloc();

            if (id != -1)
            {
                m_sw->dynamic_bd_id_pool.free(id);
            }
            return id;
        }

        // the decap term the entry created, by modelVxlanTunnelKeys; ~0u if VPP refused it
        sai_status_t createDecapTerm(
                sai_object_id_t vr,
                uint32_t vni,
                sai_object_id_t *entry,
                uint32_t& term)
        {
            SWSS_LOG_ENTER();

            std::set<uint32_t> before;

            for (const auto& kv: vppMock().vxlanTunnels)
            {
                before.insert(kv.first);
            }

            sai_status_t status = createDecapMapEntry(vr, vni, entry);

            term = ~0u;

            for (const auto& kv: vppMock().vxlanTunnels)
            {
                if (!before.count(kv.first))
                {
                    term = kv.first;
                }
            }
            return status;
        }

        // orchagent's P2P tunnel to an EVPN remote VTEP, and the entry that
        // maps vni to vlan on it
        sai_status_t mapL2Vni(
                const char *vtep,
                uint32_t vni,
                uint16_t vlan,
                sai_object_id_t& entry)
        {
            SWSS_LOG_ENTER();

            sai_object_id_t vlanMap = createMap(SAI_TUNNEL_MAP_TYPE_VNI_TO_VLAN_ID);
            sai_object_id_t tunnel = m_mgr->allocateNewObjectId(SAI_OBJECT_TYPE_TUNNEL, m_switchId);
            sai_attribute_t tattrs[4];

            tattrs[0].id = SAI_TUNNEL_ATTR_TYPE;
            tattrs[0].value.s32 = SAI_TUNNEL_TYPE_VXLAN;
            tattrs[1].id = SAI_TUNNEL_ATTR_ENCAP_SRC_IP;
            tattrs[1].value.ipaddr = ipv4("10.0.0.1");
            tattrs[2].id = SAI_TUNNEL_ATTR_ENCAP_DST_IP;
            tattrs[2].value.ipaddr = ipv4(vtep);
            tattrs[3].id = SAI_TUNNEL_ATTR_DECAP_MAPPERS;
            tattrs[3].value.objlist.count = 1;
            tattrs[3].value.objlist.list = &vlanMap;

            EXPECT_EQ(SAI_STATUS_SUCCESS,
                    m_sw->create(SAI_OBJECT_TYPE_TUNNEL, sai_serialize_object_id(tunnel), m_switchId, 4, tattrs));

            entry = m_mgr->allocateNewObjectId(SAI_OBJECT_TYPE_TUNNEL_MAP_ENTRY, m_switchId);

            sai_attribute_t eattrs[4];

            eattrs[0].id = SAI_TUNNEL_MAP_ENTRY_ATTR_TUNNEL_MAP_TYPE;
            eattrs[0].value.s32 = SAI_TUNNEL_MAP_TYPE_VNI_TO_VLAN_ID;
            eattrs[1].id = SAI_TUNNEL_MAP_ENTRY_ATTR_TUNNEL_MAP;
            eattrs[1].value.oid = vlanMap;
            eattrs[2].id = SAI_TUNNEL_MAP_ENTRY_ATTR_VNI_ID_KEY;
            eattrs[2].value.u32 = vni;
            eattrs[3].id = SAI_TUNNEL_MAP_ENTRY_ATTR_VLAN_ID_VALUE;
            eattrs[3].value.u16 = vlan;

            return m_sw->create(SAI_OBJECT_TYPE_TUNNEL_MAP_ENTRY, sai_serialize_object_id(entry), m_switchId, 4, eattrs);
        }

        /*
         * What orchagent leaves when it takes the VRF off an L3VNI that
         * routes still use: it removes both map entries of the VNI, and a
         * next hop through the P2MP VTEP keeps a tunnel that no longer
         * decapsulates. Returns that tunnel, by modelVxlanTunnelKeys.
         */
        uint32_t nexthopOfUnmappedL3Vni(
                uint32_t vni,
                const uint8_t *remoteRouterMac,
                sai_object_id_t& nh)
        {
            SWSS_LOG_ENTER();

            sai_object_id_t encapEntry = createEncapMapEntry(m_vrB, vni);
            sai_object_id_t decapEntry = SAI_NULL_OBJECT_ID;

            EXPECT_EQ(SAI_STATUS_SUCCESS, createDecapMapEntry(m_vrB, vni, &decapEntry));
            EXPECT_EQ(SAI_STATUS_SUCCESS, createNexthop(vni, nh, remoteRouterMac));
            EXPECT_EQ(SAI_STATUS_SUCCESS,
                    m_sw->remove(SAI_OBJECT_TYPE_TUNNEL_MAP_ENTRY, sai_serialize_object_id(decapEntry)));
            EXPECT_EQ(SAI_STATUS_SUCCESS,
                    m_sw->remove(SAI_OBJECT_TYPE_TUNNEL_MAP_ENTRY, sai_serialize_object_id(encapEntry)));

            uint32_t tunnel = vxlanTunnelTo("10.0.0.2");

            EXPECT_NE(~0u, tunnel);
            EXPECT_FALSE(vppMock().vxlanTunnels.at(tunnel).decapAny);
            return tunnel;
        }

        // a P2MP tunnel of the same VTEP with no VRF/VNI maps, whose next
        // hops only send
        sai_object_id_t createUnmappedTunnel()
        {
            SWSS_LOG_ENTER();

            auto tunnel = m_mgr->allocateNewObjectId(SAI_OBJECT_TYPE_TUNNEL, m_switchId);
            sai_attribute_t tattrs[2];

            tattrs[0].id = SAI_TUNNEL_ATTR_TYPE;
            tattrs[0].value.s32 = SAI_TUNNEL_TYPE_VXLAN;
            tattrs[1].id = SAI_TUNNEL_ATTR_ENCAP_SRC_IP;
            tattrs[1].value.ipaddr = ipv4("10.0.0.1");

            EXPECT_EQ(SAI_STATUS_SUCCESS,
                    m_sw->create_internal(SAI_OBJECT_TYPE_TUNNEL, sai_serialize_object_id(tunnel), m_switchId, 2, tattrs));

            return tunnel;
        }

        // a P2MP tunnel of the same VTEP whose VRF/VNI maps are in encapMap
        sai_object_id_t createTunnelWithEncapMap(
                sai_object_id_t encapMap)
        {
            SWSS_LOG_ENTER();

            auto tunnel = m_mgr->allocateNewObjectId(SAI_OBJECT_TYPE_TUNNEL, m_switchId);
            sai_attribute_t tattrs[3];

            tattrs[0].id = SAI_TUNNEL_ATTR_TYPE;
            tattrs[0].value.s32 = SAI_TUNNEL_TYPE_VXLAN;
            tattrs[1].id = SAI_TUNNEL_ATTR_ENCAP_SRC_IP;
            tattrs[1].value.ipaddr = ipv4("10.0.0.1");
            tattrs[2].id = SAI_TUNNEL_ATTR_ENCAP_MAPPERS;
            tattrs[2].value.objlist.count = 1;
            tattrs[2].value.objlist.list = &encapMap;

            EXPECT_EQ(SAI_STATUS_SUCCESS,
                    m_sw->create_internal(SAI_OBJECT_TYPE_TUNNEL, sai_serialize_object_id(tunnel), m_switchId, 3, tattrs));

            return tunnel;
        }

        // the decap BVI binds since the calls were cleared, into the table of vr
        void expectDecapInto(
                sai_object_id_t vr)
        {
            SWSS_LOG_ENTER();

            auto binds = vppCallsTo("set_interface_vrf");

            ASSERT_EQ(2u, binds.size());

            for (const auto& bind : binds)
            {
                EXPECT_EQ(m_sw->vpp_get_ip_vrf(vr)->m_vrf_id, bind.id);
            }
        }

        // the bridge attaches and detaches of an interface: id the BD, sub_id the SHG
        std::vector<VppCall> bridgingOf(
                uint32_t sw_if_index)
        {
            SWSS_LOG_ENTER();

            return vppCallsTo("set_sw_interface_l2_bridge_shg_by_index", std::to_string(sw_if_index));
        }

        static constexpr uint8_t SWITCH_MAC[6] = { 0x22, 0xfd, 0xe1, 0x99, 0x49, 0x9e };

        sai_object_id_t m_vrA = SAI_NULL_OBJECT_ID;
        sai_object_id_t m_vrB = SAI_NULL_OBJECT_ID;
        sai_object_id_t m_encapMap = SAI_NULL_OBJECT_ID;
        sai_object_id_t m_decapMap = SAI_NULL_OBJECT_ID;
        sai_object_id_t m_tunnel = SAI_NULL_OBJECT_ID;
};

constexpr uint8_t SwitchVppTunnelNexthop::SWITCH_MAC[6];

/*
 * The decap term of an L3VNI needs the VPP table of the VNI's virtual router.
 * An EVPN tenant VRF usually has no router interface other than its L3VNI
 * SVI, and orchagent may map the VNI before creating that SVI. The table is
 * there anyway because the virtual router got it when it was created.
 */
TEST_F(SwitchVppTunnelNexthop, DecapTermOfAVirtualRouterWithNoRouterInterfaceRoutesInItsTable)
{
    ASSERT_EQ(SAI_STATUS_SUCCESS, createDecapMapEntry(m_vrB, 2000));

    auto bvis = vppCallsTo("create_bvi_interface");

    ASSERT_EQ(1u, bvis.size());

    auto bvi = "bvi" + std::to_string(bvis[0].id);
    auto binds = bindsOf(bvi);
    uint32_t table = tableOf(m_vrB);

    // both address families: the tunnel carries IPv4 and IPv6
    ASSERT_EQ(2u, binds.size());
    EXPECT_EQ(table, binds[0].id);
    EXPECT_FALSE(binds[0].flag);
    EXPECT_EQ(table, binds[1].id);
    EXPECT_TRUE(binds[1].flag);

    auto tunnels = vppCallsTo("vpp_vxlan_tunnel_add_del");

    ASSERT_EQ(1u, tunnels.size());
    EXPECT_EQ(2000u, tunnels[0].id);
    EXPECT_TRUE(g_vxlanTunnelDecapAny.at(tunnels[0].sub_id));
}

TEST_F(SwitchVppTunnelNexthop, NexthopDecapBvisRouteInBothAddressFamilies)
{
    sai_object_id_t nh;

    // without a VNI of its own the next hop gets a tunnel per mapped VNI
    ASSERT_EQ(SAI_STATUS_SUCCESS, createNexthop(0, nh));

    auto bvis = vppCallsTo("create_bvi_interface");

    ASSERT_EQ(2u, bvis.size());

    for (auto& created: bvis)
    {
        auto binds = bindsOf("bvi" + std::to_string(created.id));

        ASSERT_EQ(2u, binds.size());
        EXPECT_EQ(binds[0].id, binds[1].id);
        EXPECT_FALSE(binds[0].flag);
        EXPECT_TRUE(binds[1].flag);
    }
}

namespace
{
    // what an EVPN type-5 next hop carries: the remote VTEP's router MAC
    const uint8_t REMOTE_ROUTER_MAC[6] = { 0x22, 0x36, 0x29, 0xc2, 0x14, 0xf1 };
}

/*
 * An EVPN next hop names its VNI. VPP matches the exact (remote, local, VNI)
 * key of its tunnel before the source-independent decap term of that VNI, so
 * the next hop's own tunnel has to decapsulate, into the VRF of the VNI.
 */
TEST_F(SwitchVppTunnelNexthop, NexthopWithAVniDecapsulatesInTheVrfOfItsVni)
{
    sai_object_id_t nh;

    ASSERT_EQ(SAI_STATUS_SUCCESS, createNexthop(2000, nh, REMOTE_ROUTER_MAC));

    auto tunnels = vppCallsTo("vpp_vxlan_tunnel_add_del");

    ASSERT_EQ(1u, tunnels.size());
    EXPECT_EQ(2000u, tunnels[0].id);
    EXPECT_TRUE(g_vxlanTunnelDecapAny.at(tunnels[0].sub_id));

    auto bvis = vppCallsTo("create_bvi_interface");

    ASSERT_EQ(1u, bvis.size());

    auto binds = bindsOf("bvi" + std::to_string(bvis[0].id));
    uint32_t table = tableOf(m_vrB);

    ASSERT_EQ(2u, binds.size());
    EXPECT_EQ(table, binds[0].id);
    EXPECT_EQ(table, binds[1].id);

    // a route in any VRF still uses the tunnel, a leaked route included
    uint32_t inB = 0;
    uint32_t inA = 0;

    EXPECT_EQ(SAI_STATUS_SUCCESS, m_sw->m_tunnel_mgr.get_tunnel_if(nh, m_vrB, inB));
    EXPECT_EQ(SAI_STATUS_SUCCESS, m_sw->m_tunnel_mgr.get_tunnel_if(nh, m_vrA, inA));
    EXPECT_EQ(inB, inA);
}

TEST_F(SwitchVppTunnelNexthop, NexthopWithAnUnmappedVniHasNoDecap)
{
    sai_object_id_t nh;

    ASSERT_EQ(SAI_STATUS_SUCCESS, createNexthop(4000, nh, REMOTE_ROUTER_MAC));

    auto tunnels = vppCallsTo("vpp_vxlan_tunnel_add_del");

    ASSERT_EQ(1u, tunnels.size());
    EXPECT_FALSE(g_vxlanTunnelDecapAny.at(tunnels[0].sub_id));
    EXPECT_TRUE(vppCallsTo("create_bvi_interface").empty());

    uint32_t sw_if_index = 0;

    EXPECT_EQ(SAI_STATUS_SUCCESS, m_sw->m_tunnel_mgr.get_tunnel_if(nh, m_vrA, sw_if_index));
}

TEST_F(SwitchVppTunnelNexthop, RemovingANexthopWithAVniTearsDownItsDecap)
{
    sai_object_id_t nh;

    ASSERT_EQ(SAI_STATUS_SUCCESS, createNexthop(2000, nh, REMOTE_ROUTER_MAC));

    auto bvis = vppCallsTo("create_bvi_interface");

    ASSERT_EQ(1u, bvis.size());

    vppMock().calls.clear();

    ASSERT_EQ(SAI_STATUS_SUCCESS, m_sw->remove(SAI_OBJECT_TYPE_NEXT_HOP, sai_serialize_object_id(nh)));

    auto tunnels = vppCallsTo("vpp_vxlan_tunnel_add_del");

    ASSERT_EQ(1u, tunnels.size());
    EXPECT_EQ(2000u, tunnels[0].id);
    EXPECT_FALSE(tunnels[0].flag);

    EXPECT_EQ(1u, vppCallsTo("delete_bvi_interface", "bvi" + std::to_string(bvis[0].id)).size());
}

TEST_F(SwitchVppTunnelNexthop, FailedNexthopDecapLeavesNoTunnelOrBvi)
{
    sai_object_id_t nh;

    vppMock().setVrfResult = -1;
    EXPECT_NE(SAI_STATUS_SUCCESS, createNexthop(2000, nh, REMOTE_ROUTER_MAC));
    vppMock().setVrfResult = 0;

    EXPECT_EQ(0u, m_sw->m_tunnel_mgr.m_tunnel_encap_nexthop_map.count(nh));

    auto bvis = vppCallsTo("create_bvi_interface");

    ASSERT_EQ(1u, bvis.size());

    const uint32_t bd = bvis[0].id;
    const std::string bvi = "bvi" + std::to_string(bd);

    EXPECT_EQ(0u, vppMock().interfaces.count(bvi));
    EXPECT_EQ(0u, vppMock().bdMembers.count(bd));

    auto tunnels = vppCallsTo("vpp_vxlan_tunnel_add_del");

    ASSERT_EQ(2u, tunnels.size());
    EXPECT_TRUE(tunnels[0].flag);
    EXPECT_FALSE(tunnels[1].flag);

    // the bridge domain ID went back to the pool
    vppMock().calls.clear();

    ASSERT_EQ(SAI_STATUS_SUCCESS, createNexthop(2000, nh, REMOTE_ROUTER_MAC));

    bvis = vppCallsTo("create_bvi_interface");

    ASSERT_EQ(1u, bvis.size());
    EXPECT_EQ(bd, bvis[0].id);
}

/*
 * A decap term that cannot get the local-receive route of its secondary VTEP
 * is skipped without failing the map entry, and leaves nothing behind.
 */
TEST_F(SwitchVppTunnelNexthop, DecapTermWithoutLocalReceiveLeavesNothingBehind)
{
    // a secondary VTEP: no interface owns its address
    vppMock().findByIpResult = -1;
    vppMock().ipRouteResults = {-1};

    sai_object_id_t entry;

    ASSERT_EQ(SAI_STATUS_SUCCESS, createDecapMapEntry(m_vrB, 2000, &entry));

    EXPECT_EQ(1u, vppCallsTo("ip_route_add_del", "10.0.0.1/32").size());
    EXPECT_TRUE(m_sw->m_tunnel_mgr.m_vxlan_decap_term_map.empty());
    EXPECT_TRUE(m_sw->m_tunnel_mgr.m_vtep_local_receive_refcount.empty());

    auto bvis = vppCallsTo("create_bvi_interface");

    ASSERT_EQ(1u, bvis.size());

    const uint32_t bd = bvis[0].id;

    EXPECT_EQ(0u, vppMock().interfaces.count("bvi" + std::to_string(bd)));
    EXPECT_EQ(0u, vppMock().bdMembers.count(bd));

    auto tunnels = vppCallsTo("vpp_vxlan_tunnel_add_del");

    ASSERT_EQ(2u, tunnels.size());
    EXPECT_TRUE(tunnels[0].flag);
    EXPECT_FALSE(tunnels[1].flag);

    auto bridged = vppCallsTo("set_sw_interface_l2_bridge_shg_by_index", std::to_string(tunnels[0].sub_id));

    ASSERT_EQ(2u, bridged.size());
    EXPECT_TRUE(bridged[0].flag);
    EXPECT_FALSE(bridged[1].flag);
}

/*
 * A late decap that fails after its tunnel was recreated with decap_any fails
 * the map entry, gets the tunnel recreated as it was, and the next hop's
 * routes rebound to it.
 */
TEST_F(SwitchVppTunnelNexthop, FailedLateDecapRestoresTheTunnel)
{
    sai_object_id_t nh;

    ASSERT_EQ(SAI_STATUS_SUCCESS, createNexthop(4000, nh, REMOTE_ROUTER_MAC));
    createIpv4Route(m_vrA, "192.0.2.0", "255.255.255.0", nh);

    const auto routeKey = std::make_pair(tableOf(m_vrA), std::string("192.0.2.0/24"));

    vppMock().calls.clear();
    vppMock().setVrfResult = -1;

    auto mapEntry = createEncapMapEntry(m_vrB, 4000, SAI_NULL_OBJECT_ID, SAI_STATUS_FAILURE);
    vppMock().setVrfResult = 0;

    EXPECT_EQ(nullptr, m_sw->get_sai_object(SAI_OBJECT_TYPE_TUNNEL_MAP_ENTRY, sai_serialize_object_id(mapEntry)));

    auto tunnels = vppCallsTo("vpp_vxlan_tunnel_add_del");

    ASSERT_EQ(4u, tunnels.size());
    EXPECT_FALSE(tunnels[0].flag);
    EXPECT_TRUE(tunnels[1].flag);
    EXPECT_TRUE(g_vxlanTunnelDecapAny.at(tunnels[1].sub_id));
    EXPECT_FALSE(tunnels[2].flag);
    EXPECT_TRUE(tunnels[3].flag);

    const uint32_t restored_sw_if = tunnels[3].sub_id;

    EXPECT_FALSE(g_vxlanTunnelDecapAny.at(restored_sw_if));

    auto bvis = vppCallsTo("create_bvi_interface");

    ASSERT_EQ(1u, bvis.size());
    EXPECT_EQ(0u, vppMock().interfaces.count("bvi" + std::to_string(bvis[0].id)));

    const auto& entries = m_sw->m_tunnel_mgr.m_tunnel_encap_nexthop_map.at(nh);

    ASSERT_EQ(1u, entries.size());
    EXPECT_FALSE(entries[0].has_decap);
    EXPECT_FALSE(entries[0].req.decap_any);
    EXPECT_EQ(nullptr, entries[0].tunnel_data.ip_vrf);
    EXPECT_EQ(restored_sw_if, entries[0].tunnel_data.sw_if_index);

    uint32_t after = 0;

    EXPECT_EQ(SAI_STATUS_SUCCESS, m_sw->m_tunnel_mgr.get_tunnel_if(nh, m_vrA, after));
    EXPECT_EQ(restored_sw_if, after);
    EXPECT_EQ((std::vector<uint32_t>{restored_sw_if}), vppMock().fibRoutePaths.at(routeKey));
}

TEST_F(SwitchVppTunnelNexthop, TunnelMapEntryArrivingAfterNexthopInstallsDecap)
{
    sai_object_id_t nh;

    ASSERT_EQ(SAI_STATUS_SUCCESS, createNexthop(4000, nh, REMOTE_ROUTER_MAC));
    EXPECT_TRUE(vppCallsTo("create_bvi_interface").empty());

    uint32_t initial_sw_if = 0;

    ASSERT_EQ(SAI_STATUS_SUCCESS, m_sw->m_tunnel_mgr.get_tunnel_if(nh, m_vrA, initial_sw_if));
    EXPECT_FALSE(g_vxlanTunnelDecapAny.at(initial_sw_if));

    vppMock().calls.clear();

    sai_object_id_t mapEntry = createEncapMapEntry(m_vrB, 4000);

    auto tunnels = vppCallsTo("vpp_vxlan_tunnel_add_del");

    ASSERT_EQ(2u, tunnels.size());
    EXPECT_EQ(4000u, tunnels[0].id);
    EXPECT_FALSE(tunnels[0].flag);
    EXPECT_EQ(4000u, tunnels[1].id);
    EXPECT_TRUE(tunnels[1].flag);

    uint32_t recreated_sw_if = tunnels[1].sub_id;

    EXPECT_NE(initial_sw_if, recreated_sw_if);
    EXPECT_TRUE(g_vxlanTunnelDecapAny.at(recreated_sw_if));

    auto bvis = vppCallsTo("create_bvi_interface");

    ASSERT_EQ(1u, bvis.size());

    std::string bvi = "bvi" + std::to_string(bvis[0].id);
    auto binds = bindsOf(bvi);
    uint32_t table = tableOf(m_vrB);

    ASSERT_EQ(2u, binds.size());
    EXPECT_EQ(table, binds[0].id);
    EXPECT_FALSE(binds[0].flag);
    EXPECT_EQ(table, binds[1].id);
    EXPECT_TRUE(binds[1].flag);

    auto bridged = vppCallsTo("set_sw_interface_l2_bridge_shg_by_index", std::to_string(recreated_sw_if));

    ASSERT_EQ(1u, bridged.size());
    EXPECT_EQ(bvis[0].id, bridged[0].id);
    EXPECT_TRUE(bridged[0].flag);

    uint32_t afterInB = 0;
    uint32_t afterInA = 0;

    EXPECT_EQ(SAI_STATUS_SUCCESS, m_sw->m_tunnel_mgr.get_tunnel_if(nh, m_vrB, afterInB));
    EXPECT_EQ(SAI_STATUS_SUCCESS, m_sw->m_tunnel_mgr.get_tunnel_if(nh, m_vrA, afterInA));
    EXPECT_EQ(recreated_sw_if, afterInB);
    EXPECT_EQ(recreated_sw_if, afterInA);

    vppMock().calls.clear();

    ASSERT_EQ(SAI_STATUS_SUCCESS, m_sw->remove(SAI_OBJECT_TYPE_TUNNEL_MAP_ENTRY, sai_serialize_object_id(mapEntry)));
    EXPECT_EQ(1u, vppCallsTo("delete_bvi_interface", bvi).size());

    tunnels = vppCallsTo("vpp_vxlan_tunnel_add_del");

    ASSERT_EQ(2u, tunnels.size());
    EXPECT_EQ(4000u, tunnels[0].id);
    EXPECT_FALSE(tunnels[0].flag);
    EXPECT_EQ(4000u, tunnels[1].id);
    EXPECT_TRUE(tunnels[1].flag);

    uint32_t reverted_sw_if = tunnels[1].sub_id;

    EXPECT_NE(recreated_sw_if, reverted_sw_if);
    EXPECT_FALSE(g_vxlanTunnelDecapAny.at(reverted_sw_if));

    vppMock().calls.clear();

    ASSERT_EQ(SAI_STATUS_SUCCESS, m_sw->remove(SAI_OBJECT_TYPE_NEXT_HOP, sai_serialize_object_id(nh)));

    tunnels = vppCallsTo("vpp_vxlan_tunnel_add_del");

    ASSERT_EQ(1u, tunnels.size());
    EXPECT_EQ(4000u, tunnels[0].id);
    EXPECT_FALSE(tunnels[0].flag);
    EXPECT_TRUE(vppCallsTo("delete_bvi_interface").empty());
}

TEST_F(SwitchVppTunnelNexthop, DecapMapEntryArrivingAfterNexthopInstallsDecap)
{
    sai_object_id_t nh;

    ASSERT_EQ(SAI_STATUS_SUCCESS, createNexthop(4000, nh, REMOTE_ROUTER_MAC));
    EXPECT_TRUE(vppCallsTo("create_bvi_interface").empty());

    uint32_t initial_sw_if = 0;

    ASSERT_EQ(SAI_STATUS_SUCCESS, m_sw->m_tunnel_mgr.get_tunnel_if(nh, m_vrA, initial_sw_if));
    EXPECT_FALSE(g_vxlanTunnelDecapAny.at(initial_sw_if));

    vppMock().calls.clear();

    sai_object_id_t decapEntry = SAI_NULL_OBJECT_ID;

    ASSERT_EQ(SAI_STATUS_SUCCESS, createDecapMapEntry(m_vrB, 4000, &decapEntry));

    uint32_t recreated_sw_if = 0;

    ASSERT_EQ(SAI_STATUS_SUCCESS, m_sw->m_tunnel_mgr.get_tunnel_if(nh, m_vrA, recreated_sw_if));
    EXPECT_NE(initial_sw_if, recreated_sw_if);
    EXPECT_TRUE(g_vxlanTunnelDecapAny.at(recreated_sw_if));

    auto bvis = vppCallsTo("create_bvi_interface");

    ASSERT_EQ(2u, bvis.size());

    std::string nhBvi = "bvi" + std::to_string(bvis[0].id);
    std::string termBvi = "bvi" + std::to_string(bvis[1].id);
    uint32_t table = tableOf(m_vrB);

    for (const auto& created : bvis)
    {
        auto binds = bindsOf("bvi" + std::to_string(created.id));

        ASSERT_EQ(2u, binds.size());
        EXPECT_EQ(table, binds[0].id);
        EXPECT_FALSE(binds[0].flag);
        EXPECT_EQ(table, binds[1].id);
        EXPECT_TRUE(binds[1].flag);
    }

    auto bridged = vppCallsTo("set_sw_interface_l2_bridge_shg_by_index", std::to_string(recreated_sw_if));

    ASSERT_EQ(1u, bridged.size());
    EXPECT_EQ(bvis[0].id, bridged[0].id);
    EXPECT_TRUE(bridged[0].flag);

    vppMock().calls.clear();

    sai_object_id_t encapEntry = createEncapMapEntry(m_vrB, 4000);

    EXPECT_TRUE(vppCallsTo("create_bvi_interface").empty());
    EXPECT_TRUE(vppCallsTo("vpp_vxlan_tunnel_add_del").empty());

    vppMock().calls.clear();

    ASSERT_EQ(SAI_STATUS_SUCCESS, m_sw->remove(SAI_OBJECT_TYPE_TUNNEL_MAP_ENTRY, sai_serialize_object_id(decapEntry)));
    EXPECT_TRUE(vppCallsTo("delete_bvi_interface", nhBvi).empty());
    EXPECT_EQ(1u, vppCallsTo("delete_bvi_interface", termBvi).size());
    EXPECT_TRUE(g_vxlanTunnelDecapAny.at(recreated_sw_if));

    vppMock().calls.clear();

    ASSERT_EQ(SAI_STATUS_SUCCESS, m_sw->remove(SAI_OBJECT_TYPE_TUNNEL_MAP_ENTRY, sai_serialize_object_id(encapEntry)));
    EXPECT_EQ(1u, vppCallsTo("delete_bvi_interface", nhBvi).size());

    uint32_t reverted_sw_if = 0;

    ASSERT_EQ(SAI_STATUS_SUCCESS, m_sw->m_tunnel_mgr.get_tunnel_if(nh, m_vrA, reverted_sw_if));
    EXPECT_NE(recreated_sw_if, reverted_sw_if);
    EXPECT_FALSE(g_vxlanTunnelDecapAny.at(reverted_sw_if));
}

/*
 * The decap term of an L3VNI and the decap_any tunnel of an EVPN next hop
 * with that VNI come from the same VTEP. Patch 0017 keys the
 * source-independent decap entry of a decap_any tunnel on (VTEP, 0.0.0.0,
 * VNI), so a term to 0.0.0.0 has that key as its own, and VPP would refuse
 * the term once the next hop's tunnel is there.
 */
TEST_F(SwitchVppTunnelNexthop, DecapTermInstallsAfterADecapAnyNexthopTunnelOfItsVni)
{
    vppMock().modelVxlanTunnelKeys = true;

    sai_object_id_t nh;

    ASSERT_EQ(SAI_STATUS_SUCCESS, createNexthop(2000, nh, REMOTE_ROUTER_MAC));

    uint32_t nhTunnel = vxlanTunnelTo("10.0.0.2");

    ASSERT_NE(~0u, nhTunnel);
    ASSERT_TRUE(vppMock().vxlanTunnels.at(nhTunnel).decapAny);

    sai_object_id_t decapEntry = SAI_NULL_OBJECT_ID;
    uint32_t term;

    ASSERT_EQ(SAI_STATUS_SUCCESS, createDecapTerm(m_vrB, 2000, &decapEntry, term));
    ASSERT_NE(~0u, term);
    EXPECT_TRUE(vppMock().vxlanTunnels.at(term).decapAny);

    // the peer's packets keep their tunnel; any other VTEP's reach the VRF
    EXPECT_EQ(nhTunnel, vppMock().vxlanDecapLookup("10.0.0.1", "10.0.0.2", 2000));
    EXPECT_EQ(term, vppMock().vxlanDecapLookup("10.0.0.1", "10.0.0.9", 2000));

    // the term only decapsulates
    ASSERT_EQ(1u, vppMock().l2OutputTables.count(term));
    uint32_t guard = vppMock().l2OutputTables.at(term)[0];
    EXPECT_EQ(1u, g_tables.count(guard));
    EXPECT_EQ(0u, vppMock().l2OutputTables.count(nhTunnel));

    vppMock().deletedVxlanTunnels.clear();

    ASSERT_EQ(SAI_STATUS_SUCCESS, m_sw->remove(SAI_OBJECT_TYPE_NEXT_HOP, sai_serialize_object_id(nh)));
    EXPECT_EQ(std::vector<uint32_t>{nhTunnel}, vppMock().deletedVxlanTunnels);
    EXPECT_EQ(term, vppMock().vxlanDecapLookup("10.0.0.1", "10.0.0.2", 2000));
    EXPECT_EQ(term, vppMock().vxlanDecapLookup("10.0.0.1", "10.0.0.9", 2000));

    vppMock().deletedVxlanTunnels.clear();

    ASSERT_EQ(SAI_STATUS_SUCCESS, m_sw->remove(SAI_OBJECT_TYPE_TUNNEL_MAP_ENTRY, sai_serialize_object_id(decapEntry)));
    EXPECT_EQ(std::vector<uint32_t>{term}, vppMock().deletedVxlanTunnels);
    EXPECT_EQ(0u, vppMock().l2OutputTables.count(term));
    EXPECT_EQ(0u, g_tables.count(guard));
    EXPECT_EQ(~0u, vppMock().vxlanDecapLookup("10.0.0.1", "10.0.0.9", 2000));
}

/*
 * The other order: a decap_any next-hop tunnel added after the term takes
 * over the source-independent key. With the term to 0.0.0.0, removing the
 * term looked that key up and deleted the next hop's tunnel instead.
 */
TEST_F(SwitchVppTunnelNexthop, RemovingDecapTermKeepsADecapAnyNexthopTunnelOfItsVni)
{
    vppMock().modelVxlanTunnelKeys = true;

    sai_object_id_t decapEntry = SAI_NULL_OBJECT_ID;
    uint32_t term;

    ASSERT_EQ(SAI_STATUS_SUCCESS, createDecapTerm(m_vrB, 2000, &decapEntry, term));
    ASSERT_NE(~0u, term);

    sai_object_id_t nh;

    ASSERT_EQ(SAI_STATUS_SUCCESS, createNexthop(2000, nh, REMOTE_ROUTER_MAC));

    uint32_t nhTunnel = vxlanTunnelTo("10.0.0.2");

    ASSERT_NE(~0u, nhTunnel);
    ASSERT_TRUE(vppMock().vxlanTunnels.at(nhTunnel).decapAny);

    vppMock().deletedVxlanTunnels.clear();

    ASSERT_EQ(SAI_STATUS_SUCCESS, m_sw->remove(SAI_OBJECT_TYPE_TUNNEL_MAP_ENTRY, sai_serialize_object_id(decapEntry)));
    EXPECT_EQ(std::vector<uint32_t>{term}, vppMock().deletedVxlanTunnels);
    EXPECT_EQ(1u, vppMock().vxlanTunnels.count(nhTunnel));
    EXPECT_EQ(nhTunnel, vppMock().vxlanDecapLookup("10.0.0.1", "10.0.0.2", 2000));
    EXPECT_EQ(nhTunnel, vppMock().vxlanDecapLookup("10.0.0.1", "10.0.0.9", 2000));
}

/*
 * VPP keys an IPv6 VXLAN tunnel on its remote address and VNI only, so the
 * placeholder remote of an IPv6 decap term must be one no peer can have:
 * 2001:db8:1:2:100::1, which the term of 2001:db8:1:2::1 had, made VPP
 * refuse the EVPN tunnel to that peer. The terms of VTEPs for one VNI need
 * different placeholders too, whatever the VTEPs' addresses have in common:
 * a /64, an interface ID, or the same bits differing in both halves.
 */
TEST_F(SwitchVppTunnelNexthop, Ipv6DecapTermsLeaveEveryPeerAddressFree)
{
    vppMock().modelVxlanTunnelKeys = true;

    const char *vteps[] = { "2001:db8:1:2::1", "2001:db8:1:2::2", "2001:db8:1:3::1", "2001:db8:1:1::2" };
    const int n = 4;
    sai_object_id_t v6Tunnels[n];

    for (int i = 0; i < n; i++)
    {
        sai_attribute_t tattrs[4];

        v6Tunnels[i] = m_mgr->allocateNewObjectId(SAI_OBJECT_TYPE_TUNNEL, m_switchId);
        tattrs[0].id = SAI_TUNNEL_ATTR_TYPE;
        tattrs[0].value.s32 = SAI_TUNNEL_TYPE_VXLAN;
        tattrs[1].id = SAI_TUNNEL_ATTR_ENCAP_SRC_IP;
        tattrs[1].value.ipaddr.addr_family = SAI_IP_ADDR_FAMILY_IPV6;
        ASSERT_EQ(1, inet_pton(AF_INET6, vteps[i], tattrs[1].value.ipaddr.addr.ip6));
        tattrs[2].id = SAI_TUNNEL_ATTR_ENCAP_MAPPERS;
        tattrs[2].value.objlist.count = 1;
        tattrs[2].value.objlist.list = &m_encapMap;
        tattrs[3].id = SAI_TUNNEL_ATTR_DECAP_MAPPERS;
        tattrs[3].value.objlist.count = 1;
        tattrs[3].value.objlist.list = &m_decapMap;
        ASSERT_EQ(SAI_STATUS_SUCCESS,
                m_sw->create_internal(SAI_OBJECT_TYPE_TUNNEL, sai_serialize_object_id(v6Tunnels[i]), m_switchId, 4, tattrs));
    }

    sai_object_id_t decapEntry = SAI_NULL_OBJECT_ID;

    ASSERT_EQ(SAI_STATUS_SUCCESS, createDecapMapEntry(m_vrB, 2000, &decapEntry));

    uint32_t terms[n] = { ~0u, ~0u, ~0u, ~0u };

    for (const auto& kv: vppMock().vxlanTunnels)
    {
        for (int i = 0; i < n; i++)
        {
            if (kv.second.src == vteps[i])
            {
                terms[i] = kv.first;
            }
        }
    }
    for (int i = 0; i < n; i++)
    {
        ASSERT_NE(~0u, terms[i]) << vteps[i];
    }
    EXPECT_EQ(0u, vppMock().refusedVxlanTunnelAdds);

    for (int i = 0; i < n; i++)
    {
        // the discard-only prefix 100::/64
        in6_addr dst;
        const uint8_t prefix[8] = { 0x01 };

        ASSERT_EQ(1, inet_pton(AF_INET6, vppMock().vxlanTunnels.at(terms[i]).dst.c_str(), &dst));
        EXPECT_EQ(0, memcmp(dst.s6_addr, prefix, sizeof(prefix))) << vppMock().vxlanTunnels.at(terms[i]).dst;
        EXPECT_EQ(terms[i], vppMock().vxlanDecapLookup(vteps[i], "2001:db8:9::9", 2000));
    }
    for (int i = 0; i < n; i++)
    {
        for (int j = i + 1; j < n; j++)
        {
            EXPECT_NE(vppMock().vxlanTunnels.at(terms[i]).dst, vppMock().vxlanTunnels.at(terms[j]).dst)
                << vteps[i] << " " << vteps[j];
        }
    }

    sai_object_id_t nh = m_mgr->allocateNewObjectId(SAI_OBJECT_TYPE_NEXT_HOP, m_switchId);
    sai_attribute_t attrs[5];

    attrs[0].id = SAI_NEXT_HOP_ATTR_TYPE;
    attrs[0].value.s32 = SAI_NEXT_HOP_TYPE_TUNNEL_ENCAP;
    attrs[1].id = SAI_NEXT_HOP_ATTR_IP;
    attrs[1].value.ipaddr.addr_family = SAI_IP_ADDR_FAMILY_IPV6;
    ASSERT_EQ(1, inet_pton(AF_INET6, "2001:db8:1:2:100::1", attrs[1].value.ipaddr.addr.ip6));
    attrs[2].id = SAI_NEXT_HOP_ATTR_TUNNEL_ID;
    attrs[2].value.oid = v6Tunnels[0];
    attrs[3].id = SAI_NEXT_HOP_ATTR_TUNNEL_VNI;
    attrs[3].value.u32 = 2000;
    attrs[4].id = SAI_NEXT_HOP_ATTR_TUNNEL_MAC;
    memcpy(attrs[4].value.mac, REMOTE_ROUTER_MAC, sizeof(sai_mac_t));

    ASSERT_EQ(SAI_STATUS_SUCCESS,
            m_sw->create(SAI_OBJECT_TYPE_NEXT_HOP, sai_serialize_object_id(nh), m_switchId, 5, attrs));

    uint32_t nhTunnel = vxlanTunnelTo("2001:db8:1:2:100::1");

    ASSERT_NE(~0u, nhTunnel);
    EXPECT_EQ(0u, vppMock().refusedVxlanTunnelAdds);
    EXPECT_EQ(nhTunnel, vppMock().vxlanDecapLookup(vteps[0], "2001:db8:1:2:100::1", 2000));
    // the key has no local address: until the next hop goes, its tunnel hides
    // the other VTEPs' terms from that peer
    EXPECT_EQ(~0u, vppMock().vxlanDecapLookup(vteps[1], "2001:db8:1:2:100::1", 2000));

    vppMock().deletedVxlanTunnels.clear();

    ASSERT_EQ(SAI_STATUS_SUCCESS, m_sw->remove(SAI_OBJECT_TYPE_NEXT_HOP, sai_serialize_object_id(nh)));
    EXPECT_EQ(std::vector<uint32_t>{nhTunnel}, vppMock().deletedVxlanTunnels);
    EXPECT_EQ(terms[1], vppMock().vxlanDecapLookup(vteps[1], "2001:db8:1:2:100::1", 2000));

    vppMock().deletedVxlanTunnels.clear();

    ASSERT_EQ(SAI_STATUS_SUCCESS, m_sw->remove(SAI_OBJECT_TYPE_TUNNEL_MAP_ENTRY, sai_serialize_object_id(decapEntry)));
    for (int i = 0; i < n; i++)
    {
        EXPECT_EQ(0u, vppMock().vxlanTunnels.count(terms[i]));
        EXPECT_EQ(~0u, vppMock().vxlanDecapLookup(vteps[i], "2001:db8:9::9", 2000));
    }
}

/*
 * An IPv6 decap term's placeholder remote is named by its bridge domain ID,
 * so the ID of a term whose tunnel VPP refused to delete, when the term goes
 * or in the rollback of a term that fails, is not used again: the next term
 * for the VNI gets another placeholder, and VPP takes it.
 */
TEST_F(SwitchVppTunnelNexthop, RefusedIpv6TermTunnelDeleteKeepsItsIdOutOfUse)
{
    vppMock().modelVxlanTunnelKeys = true;

    const std::string vtep = "2001:db8:1:2::1";
    sai_object_id_t v6Tunnel = m_mgr->allocateNewObjectId(SAI_OBJECT_TYPE_TUNNEL, m_switchId);
    sai_attribute_t tattrs[4];

    tattrs[0].id = SAI_TUNNEL_ATTR_TYPE;
    tattrs[0].value.s32 = SAI_TUNNEL_TYPE_VXLAN;
    tattrs[1].id = SAI_TUNNEL_ATTR_ENCAP_SRC_IP;
    tattrs[1].value.ipaddr.addr_family = SAI_IP_ADDR_FAMILY_IPV6;
    ASSERT_EQ(1, inet_pton(AF_INET6, vtep.c_str(), tattrs[1].value.ipaddr.addr.ip6));
    tattrs[2].id = SAI_TUNNEL_ATTR_ENCAP_MAPPERS;
    tattrs[2].value.objlist.count = 1;
    tattrs[2].value.objlist.list = &m_encapMap;
    tattrs[3].id = SAI_TUNNEL_ATTR_DECAP_MAPPERS;
    tattrs[3].value.objlist.count = 1;
    tattrs[3].value.objlist.list = &m_decapMap;
    ASSERT_EQ(SAI_STATUS_SUCCESS,
            m_sw->create_internal(SAI_OBJECT_TYPE_TUNNEL, sai_serialize_object_id(v6Tunnel), m_switchId, 4, tattrs));

    auto termOtherThan = [&](uint32_t other) {
        for (const auto& kv: vppMock().vxlanTunnels)
        {
            if (kv.first != other && kv.second.src == vtep)
            {
                return kv.first;
            }
        }
        return ~0u;
    };
    sai_object_id_t entry = SAI_NULL_OBJECT_ID;

    ASSERT_EQ(SAI_STATUS_SUCCESS, createDecapMapEntry(m_vrB, 2000, &entry));

    const uint32_t stale = termOtherThan(~0u);

    ASSERT_NE(~0u, stale);

    const std::string placeholder = vppMock().vxlanTunnels.at(stale).dst;

    vppMock().vxlanTunnelDelFailKeys.insert(vtep + "|" + placeholder + "|2000");
    ASSERT_EQ(SAI_STATUS_SUCCESS, m_sw->remove(SAI_OBJECT_TYPE_TUNNEL_MAP_ENTRY, sai_serialize_object_id(entry)));
    vppMock().vxlanTunnelDelFailKeys.clear();
    ASSERT_EQ(1u, vppMock().vxlanTunnels.count(stale));

    ASSERT_EQ(SAI_STATUS_SUCCESS, createDecapMapEntry(m_vrB, 2000, &entry));

    uint32_t term = termOtherThan(stale);

    EXPECT_EQ(0u, vppMock().refusedVxlanTunnelAdds);
    ASSERT_NE(~0u, term);
    EXPECT_NE(placeholder, vppMock().vxlanTunnels.at(term).dst);
    EXPECT_EQ(term, vppMock().vxlanDecapLookup(vtep, "2001:db8:9::9", 2000));

    const std::string freed = vppMock().vxlanTunnels.at(term).dst;

    ASSERT_EQ(SAI_STATUS_SUCCESS, m_sw->remove(SAI_OBJECT_TYPE_TUNNEL_MAP_ENTRY, sai_serialize_object_id(entry)));
    ASSERT_EQ(0u, vppMock().vxlanTunnels.count(term));

    // the next term takes the ID that went back; its tunnel's bridge join
    // fails, and VPP refuses the rollback's delete
    vppMock().joinByIndexReplyLost = true;
    vppMock().vxlanTunnelDelFailKeys.insert(vtep + "|" + freed + "|2000");
    ASSERT_EQ(SAI_STATUS_SUCCESS, createDecapMapEntry(m_vrB, 2000, &entry));
    vppMock().joinByIndexReplyLost = false;
    vppMock().vxlanTunnelDelFailKeys.clear();

    uint32_t kept = ~0u;

    for (const auto& kv: vppMock().vxlanTunnels)
    {
        if (kv.first != stale && kv.second.src == vtep)
        {
            kept = kv.first;
        }
    }
    ASSERT_NE(~0u, kept);

    const std::string keptPlaceholder = vppMock().vxlanTunnels.at(kept).dst;

    ASSERT_EQ(SAI_STATUS_SUCCESS, m_sw->remove(SAI_OBJECT_TYPE_TUNNEL_MAP_ENTRY, sai_serialize_object_id(entry)));
    ASSERT_EQ(SAI_STATUS_SUCCESS, createDecapMapEntry(m_vrB, 2000, &entry));

    term = ~0u;
    for (const auto& kv: vppMock().vxlanTunnels)
    {
        if (kv.first != stale && kv.first != kept && kv.second.src == vtep)
        {
            term = kv.first;
        }
    }
    EXPECT_EQ(0u, vppMock().refusedVxlanTunnelAdds);
    ASSERT_NE(~0u, term);
    EXPECT_NE(keptPlaceholder, vppMock().vxlanTunnels.at(term).dst);
    EXPECT_EQ(term, vppMock().vxlanDecapLookup(vtep, "2001:db8:9::9", 2000));
}

/*
 * VPP creates an IPv6 decap term's tunnel but its reply is lost. The term
 * fails and deletes the tunnel, so it can't take over the VTEP's decap when
 * another tunnel on it goes. With delete refused as well, the term's ID, which
 * names the tunnel's placeholder remote, is not used again: another VTEP's
 * term for the VNI, and the failed VTEP's next one, get other placeholders,
 * and VPP takes them.
 */
TEST_F(SwitchVppTunnelNexthop, LostIpv6TermTunnelAddReplyDeletesTheTunnel)
{
    vppMock().modelVxlanTunnelKeys = true;

    const char *vteps[] = { "2001:db8:1:2::1", "2001:db8:1:3::1" };

    for (const char *vtep: vteps)
    {
        sai_object_id_t v6Tunnel = m_mgr->allocateNewObjectId(SAI_OBJECT_TYPE_TUNNEL, m_switchId);
        sai_attribute_t tattrs[4];

        tattrs[0].id = SAI_TUNNEL_ATTR_TYPE;
        tattrs[0].value.s32 = SAI_TUNNEL_TYPE_VXLAN;
        tattrs[1].id = SAI_TUNNEL_ATTR_ENCAP_SRC_IP;
        tattrs[1].value.ipaddr.addr_family = SAI_IP_ADDR_FAMILY_IPV6;
        ASSERT_EQ(1, inet_pton(AF_INET6, vtep, tattrs[1].value.ipaddr.addr.ip6));
        tattrs[2].id = SAI_TUNNEL_ATTR_ENCAP_MAPPERS;
        tattrs[2].value.objlist.count = 1;
        tattrs[2].value.objlist.list = &m_encapMap;
        tattrs[3].id = SAI_TUNNEL_ATTR_DECAP_MAPPERS;
        tattrs[3].value.objlist.count = 1;
        tattrs[3].value.objlist.list = &m_decapMap;
        ASSERT_EQ(SAI_STATUS_SUCCESS,
                m_sw->create_internal(SAI_OBJECT_TYPE_TUNNEL, sai_serialize_object_id(v6Tunnel), m_switchId, 4, tattrs));
    }

    auto termOf = [&](const char *vtep, uint32_t other) {
        for (const auto& kv: vppMock().vxlanTunnels)
        {
            if (kv.first != other && kv.second.src == vtep)
            {
                return kv.first;
            }
        }
        return ~0u;
    };
    sai_object_id_t entry = SAI_NULL_OBJECT_ID;

    vppMock().vxlanTunnelAddReplyLostSrcs.insert(vteps[0]);
    ASSERT_EQ(SAI_STATUS_SUCCESS, createDecapMapEntry(m_vrB, 2000, &entry));
    ASSERT_TRUE(vppMock().vxlanTunnelAddReplyLostSrcs.empty());
    EXPECT_EQ(~0u, termOf(vteps[0], ~0u));
    EXPECT_EQ(~0u, vppMock().vxlanDecapLookup(vteps[0], "2001:db8:9::9", 2000));
    EXPECT_NE(~0u, vppMock().vxlanDecapLookup(vteps[1], "2001:db8:9::9", 2000));

    ASSERT_EQ(SAI_STATUS_SUCCESS, m_sw->remove(SAI_OBJECT_TYPE_TUNNEL_MAP_ENTRY, sai_serialize_object_id(entry)));
    EXPECT_TRUE(vppMock().vxlanTunnels.empty());
    ASSERT_EQ(SAI_STATUS_SUCCESS, createDecapMapEntry(m_vrB, 2000, &entry));
    EXPECT_EQ(0u, vppMock().refusedVxlanTunnelAdds);
    EXPECT_NE(~0u, vppMock().vxlanDecapLookup(vteps[0], "2001:db8:9::9", 2000));
    ASSERT_EQ(SAI_STATUS_SUCCESS, m_sw->remove(SAI_OBJECT_TYPE_TUNNEL_MAP_ENTRY, sai_serialize_object_id(entry)));

    vppMock().vxlanTunnelAddReplyLostSrcs.insert(vteps[0]);
    vppMock().vxlanTunnelDelResult = -1;
    ASSERT_EQ(SAI_STATUS_SUCCESS, createDecapMapEntry(m_vrB, 2000, &entry));
    vppMock().vxlanTunnelDelResult = 0;

    // VPP still has the failed term's tunnel
    const uint32_t lost = termOf(vteps[0], ~0u);

    ASSERT_NE(~0u, lost);

    const std::string placeholder = vppMock().vxlanTunnels.at(lost).dst;
    const uint32_t other = termOf(vteps[1], ~0u);

    EXPECT_EQ(0u, vppMock().refusedVxlanTunnelAdds);
    ASSERT_NE(~0u, other);
    EXPECT_NE(placeholder, vppMock().vxlanTunnels.at(other).dst);
    EXPECT_EQ(other, vppMock().vxlanDecapLookup(vteps[1], "2001:db8:9::9", 2000));

    ASSERT_EQ(SAI_STATUS_SUCCESS, m_sw->remove(SAI_OBJECT_TYPE_TUNNEL_MAP_ENTRY, sai_serialize_object_id(entry)));
    ASSERT_EQ(SAI_STATUS_SUCCESS, createDecapMapEntry(m_vrB, 2000, &entry));

    const uint32_t term = termOf(vteps[0], lost);

    EXPECT_EQ(0u, vppMock().refusedVxlanTunnelAdds);
    ASSERT_NE(~0u, term);
    EXPECT_NE(placeholder, vppMock().vxlanTunnels.at(term).dst);
    EXPECT_EQ(term, vppMock().vxlanDecapLookup(vteps[0], "2001:db8:9::9", 2000));
}

/*
 * VPP creates an IPv4 decap term's tunnel but its reply is lost. The term
 * fails and deletes the tunnel, so VPP takes the VTEP's next term for the VNI,
 * which uses the ID again. With the delete refused as well, the tunnel stays,
 * and its placeholder remote, named by the term's ID, keeps no later term out.
 */
TEST_F(SwitchVppTunnelNexthop, LostIpv4TermTunnelAddReplyDeletesTheTunnel)
{
    vppMock().modelVxlanTunnelKeys = true;

    sai_object_id_t entry = SAI_NULL_OBJECT_ID;

    // the placeholder of the ID the failed term gets
    ASSERT_EQ(SAI_STATUS_SUCCESS, createDecapMapEntry(m_vrB, 2000, &entry));
    ASSERT_EQ(1u, vppMock().vxlanTunnels.size());

    const std::string placeholder = vppMock().vxlanTunnels.begin()->second.dst;

    ASSERT_EQ(SAI_STATUS_SUCCESS, m_sw->remove(SAI_OBJECT_TYPE_TUNNEL_MAP_ENTRY, sai_serialize_object_id(entry)));
    ASSERT_TRUE(vppMock().vxlanTunnels.empty());

    vppMock().vxlanTunnelAddReplyLostSrcs.insert("10.0.0.1");
    ASSERT_EQ(SAI_STATUS_SUCCESS, createDecapMapEntry(m_vrB, 2000, &entry));
    ASSERT_TRUE(vppMock().vxlanTunnelAddReplyLostSrcs.empty());
    EXPECT_TRUE(vppMock().vxlanTunnels.empty());

    ASSERT_EQ(SAI_STATUS_SUCCESS, m_sw->remove(SAI_OBJECT_TYPE_TUNNEL_MAP_ENTRY, sai_serialize_object_id(entry)));
    ASSERT_EQ(SAI_STATUS_SUCCESS, createDecapMapEntry(m_vrB, 2000, &entry));

    EXPECT_EQ(0u, vppMock().refusedVxlanTunnelAdds);
    ASSERT_EQ(1u, vppMock().vxlanTunnels.size());

    const uint32_t retried = vppMock().vxlanTunnels.begin()->first;

    EXPECT_EQ(placeholder, vppMock().vxlanTunnels.at(retried).dst);
    EXPECT_EQ(retried, vppMock().vxlanDecapLookup("10.0.0.1", "10.9.9.9", 2000));

    // a peer's tunnel for the VNI comes and goes; any other peer's packets
    // still reach the retried term
    sai_object_id_t nh;

    ASSERT_EQ(SAI_STATUS_SUCCESS, createNexthop(2000, nh, REMOTE_ROUTER_MAC));
    ASSERT_TRUE(vppMock().vxlanTunnels.at(vxlanTunnelTo("10.0.0.2")).decapAny);
    ASSERT_EQ(SAI_STATUS_SUCCESS, m_sw->remove(SAI_OBJECT_TYPE_NEXT_HOP, sai_serialize_object_id(nh)));
    EXPECT_EQ(retried, vppMock().vxlanDecapLookup("10.0.0.1", "10.0.0.2", 2000));
    EXPECT_EQ(retried, vppMock().vxlanDecapLookup("10.0.0.1", "10.9.9.9", 2000));

    ASSERT_EQ(SAI_STATUS_SUCCESS, m_sw->remove(SAI_OBJECT_TYPE_TUNNEL_MAP_ENTRY, sai_serialize_object_id(entry)));
    vppMock().vxlanTunnelAddReplyLostSrcs.insert("10.0.0.1");
    vppMock().vxlanTunnelDelResult = -1;
    ASSERT_EQ(SAI_STATUS_SUCCESS, createDecapMapEntry(m_vrB, 2000, &entry));
    vppMock().vxlanTunnelDelResult = 0;
    ASSERT_EQ(1u, vppMock().vxlanTunnels.size());

    const uint32_t lost = vppMock().vxlanTunnels.begin()->first;

    ASSERT_EQ(SAI_STATUS_SUCCESS, m_sw->remove(SAI_OBJECT_TYPE_TUNNEL_MAP_ENTRY, sai_serialize_object_id(entry)));
    ASSERT_EQ(SAI_STATUS_SUCCESS, createDecapMapEntry(m_vrB, 2000, &entry));

    EXPECT_EQ(0u, vppMock().refusedVxlanTunnelAdds);
    ASSERT_EQ(2u, vppMock().vxlanTunnels.size());

    const uint32_t term = vppMock().vxlanDecapLookup("10.0.0.1", "10.9.9.9", 2000);

    EXPECT_NE(lost, term);
    EXPECT_EQ(1u, vppMock().vxlanTunnels.count(term));
}

/*
 * VPP refuses to delete an IPv4 decap term's tunnel when the term goes. The
 * VTEP's next term for the VNI has another placeholder remote, and VPP takes it.
 */
TEST_F(SwitchVppTunnelNexthop, RefusedIpv4TermTunnelDeleteKeepsNoTermOut)
{
    vppMock().modelVxlanTunnelKeys = true;

    sai_object_id_t entry = SAI_NULL_OBJECT_ID;

    ASSERT_EQ(SAI_STATUS_SUCCESS, createDecapMapEntry(m_vrB, 2000, &entry));
    ASSERT_EQ(1u, vppMock().vxlanTunnels.size());

    const uint32_t stale = vppMock().vxlanTunnels.begin()->first;
    const std::string placeholder = vppMock().vxlanTunnels.at(stale).dst;

    vppMock().vxlanTunnelDelFailKeys.insert("10.0.0.1|" + placeholder + "|2000");
    ASSERT_EQ(SAI_STATUS_SUCCESS, m_sw->remove(SAI_OBJECT_TYPE_TUNNEL_MAP_ENTRY, sai_serialize_object_id(entry)));
    vppMock().vxlanTunnelDelFailKeys.clear();
    ASSERT_EQ(1u, vppMock().vxlanTunnels.count(stale));

    ASSERT_EQ(SAI_STATUS_SUCCESS, createDecapMapEntry(m_vrB, 2000, &entry));

    const uint32_t term = vppMock().vxlanDecapLookup("10.0.0.1", "10.9.9.9", 2000);

    EXPECT_EQ(0u, vppMock().refusedVxlanTunnelAdds);
    EXPECT_NE(stale, term);
    ASSERT_EQ(1u, vppMock().vxlanTunnels.count(term));
    EXPECT_NE(placeholder, vppMock().vxlanTunnels.at(term).dst);
}

/*
 * Two map entries for one VNI give the VTEP two IPv4 terms, each with its own
 * key. The second term's add fails, and its rollback leaves the first term's
 * tunnel.
 */
TEST_F(SwitchVppTunnelNexthop, FailedIpv4TermLeavesTheTunnelOfAnotherForTheVni)
{
    vppMock().modelVxlanTunnelKeys = true;

    sai_object_id_t first = SAI_NULL_OBJECT_ID;
    sai_object_id_t second = SAI_NULL_OBJECT_ID;

    ASSERT_EQ(SAI_STATUS_SUCCESS, createDecapMapEntry(m_vrB, 2000, &first));
    ASSERT_EQ(1u, vppMock().vxlanTunnels.size());

    const uint32_t term = vppMock().vxlanTunnels.begin()->first;

    vppMock().vxlanTunnelAddFailures = 1;
    ASSERT_EQ(SAI_STATUS_SUCCESS, createDecapMapEntry(m_vrA, 2000, &second));
    EXPECT_EQ(0u, vppMock().vxlanTunnelAddFailures);

    EXPECT_EQ(1u, vppMock().vxlanTunnels.count(term));
    EXPECT_EQ(term, vppMock().vxlanDecapLookup("10.0.0.1", "10.9.9.9", 2000));

    // the failed term's ID, next to the first term's, is free again
    in_addr addr;
    char next[INET_ADDRSTRLEN];

    ASSERT_EQ(1, inet_pton(AF_INET, vppMock().vxlanTunnels.at(term).dst.c_str(), &addr));
    addr.s_addr = htonl(ntohl(addr.s_addr) + 1);
    ASSERT_NE(nullptr, inet_ntop(AF_INET, &addr, next, sizeof(next)));

    ASSERT_EQ(SAI_STATUS_SUCCESS, m_sw->remove(SAI_OBJECT_TYPE_TUNNEL_MAP_ENTRY, sai_serialize_object_id(second)));
    ASSERT_EQ(SAI_STATUS_SUCCESS, createDecapMapEntry(m_vrA, 2000, &second));
    ASSERT_EQ(2u, vppMock().vxlanTunnels.size());

    for (const auto& tunnel: vppMock().vxlanTunnels)
    {
        if (tunnel.first != term)
        {
            EXPECT_EQ(next, tunnel.second.dst);
        }
    }
}

/*
 * A next hop to a class E peer has the VXLAN key of the placeholder remote the
 * VTEP's next IPv4 term for its VNI gets. VPP would refuse the term's tunnel
 * as a duplicate, and were that reply lost, the term's rollback would delete
 * the next hop's tunnel by its key. The term doesn't ask VPP: it leaves the
 * next hop's tunnel and its route alone, keeps that ID out of use, and takes
 * the next one.
 */
TEST_F(SwitchVppTunnelNexthop, Ipv4DecapTermLeavesATunnelWithTheKeyOfItsPlaceholder)
{
    vppMock().modelVxlanTunnelKeys = true;

    sai_object_id_t entry = SAI_NULL_OBJECT_ID;

    // the first ID's placeholder; the term's removal frees the ID
    ASSERT_EQ(SAI_STATUS_SUCCESS, createDecapMapEntry(m_vrB, 2000, &entry));
    ASSERT_EQ(1u, vppMock().vxlanTunnels.size());

    const std::string first = vppMock().vxlanTunnels.begin()->second.dst;

    ASSERT_EQ(SAI_STATUS_SUCCESS, m_sw->remove(SAI_OBJECT_TYPE_TUNNEL_MAP_ENTRY, sai_serialize_object_id(entry)));
    ASSERT_TRUE(vppMock().vxlanTunnels.empty());

    // the next hop's decapsulation takes the first ID, so the term would get
    // the second, whose placeholder is the peer
    in_addr addr;
    char peer[INET_ADDRSTRLEN];

    ASSERT_EQ(1, inet_pton(AF_INET, first.c_str(), &addr));
    addr.s_addr = htonl(ntohl(addr.s_addr) + 1);
    ASSERT_NE(nullptr, inet_ntop(AF_INET, &addr, peer, sizeof(peer)));

    sai_object_id_t nh;

    ASSERT_EQ(SAI_STATUS_SUCCESS, createNexthop(2000, nh, REMOTE_ROUTER_MAC, SAI_NULL_OBJECT_ID, peer));

    const uint32_t nhTunnel = vxlanTunnelTo(peer);

    ASSERT_NE(~0u, nhTunnel);
    ASSERT_TRUE(vppMock().vxlanTunnels.at(nhTunnel).decapAny);

    const std::string route = createIpv4Route(m_vrA, "192.0.2.0", "255.255.255.0", nh);
    const auto routeKey = std::make_pair(tableOf(m_vrA), std::string("192.0.2.0/24"));

    ASSERT_EQ((std::vector<uint32_t>{nhTunnel}), vppMock().fibRoutePaths.at(routeKey));

    vppMock().deletedVxlanTunnels.clear();
    vppMock().vxlanTunnelRefusalRepliesLost = 1;

    ASSERT_EQ(SAI_STATUS_SUCCESS, createDecapMapEntry(m_vrB, 2000, &entry));

    EXPECT_EQ(0u, vppMock().refusedVxlanTunnelAdds);
    vppMock().vxlanTunnelRefusalRepliesLost = 0;
    EXPECT_TRUE(vppMock().deletedVxlanTunnels.empty());
    EXPECT_EQ(nhTunnel, vppMock().vxlanDecapLookup("10.0.0.1", peer, 2000));
    EXPECT_EQ((std::vector<uint32_t>{nhTunnel}), vppMock().fibRoutePaths.at(routeKey));

    const uint32_t term = vppMock().vxlanDecapLookup("10.0.0.1", "10.9.9.9", 2000);

    ASSERT_NE(nhTunnel, term);
    ASSERT_EQ(1u, vppMock().vxlanTunnels.count(term));
    EXPECT_NE(peer, vppMock().vxlanTunnels.at(term).dst);
    EXPECT_NE(first, vppMock().vxlanTunnels.at(term).dst);

    // the term outlives the next hop, and goes with its map entry
    ASSERT_EQ(SAI_STATUS_SUCCESS, m_sw->remove(SAI_OBJECT_TYPE_ROUTE_ENTRY, route));
    ASSERT_EQ(SAI_STATUS_SUCCESS, m_sw->remove(SAI_OBJECT_TYPE_NEXT_HOP, sai_serialize_object_id(nh)));
    EXPECT_EQ(std::vector<uint32_t>{nhTunnel}, vppMock().deletedVxlanTunnels);
    EXPECT_EQ(term, vppMock().vxlanDecapLookup("10.0.0.1", "10.9.9.9", 2000));

    ASSERT_EQ(SAI_STATUS_SUCCESS, m_sw->remove(SAI_OBJECT_TYPE_TUNNEL_MAP_ENTRY, sai_serialize_object_id(entry)));
    EXPECT_EQ((std::vector<uint32_t>{nhTunnel, term}), vppMock().deletedVxlanTunnels);
    EXPECT_TRUE(vppMock().vxlanTunnels.empty());
}

/*
 * VPP has a tunnel with the key of the placeholder the VTEP's next IPv4 term
 * for its VNI gets that no next hop or L2VNI holds, as when the reply to its
 * add was lost. VPP refuses the term's tunnel as a duplicate; the term leaves
 * that tunnel alone, and its ID stays out of use while it may be there.
 */
TEST_F(SwitchVppTunnelNexthop, Ipv4DecapTermLeavesAnUnknownTunnelWithTheKeyOfItsPlaceholder)
{
    vppMock().modelVxlanTunnelKeys = true;

    sai_object_id_t entry = SAI_NULL_OBJECT_ID;

    // the first ID's placeholder; the term's removal frees the ID
    ASSERT_EQ(SAI_STATUS_SUCCESS, createDecapMapEntry(m_vrB, 2000, &entry));
    ASSERT_EQ(1u, vppMock().vxlanTunnels.size());

    const std::string first = vppMock().vxlanTunnels.begin()->second.dst;

    ASSERT_EQ(SAI_STATUS_SUCCESS, m_sw->remove(SAI_OBJECT_TYPE_TUNNEL_MAP_ENTRY, sai_serialize_object_id(entry)));
    ASSERT_TRUE(vppMock().vxlanTunnels.empty());

    vpp_vxlan_tunnel_t unknown;
    uint32_t unknownIf = ~0u;

    memset(&unknown, 0, sizeof(unknown));
    unknown.src_address.sa_family = AF_INET;
    unknown.dst_address.sa_family = AF_INET;
    ASSERT_EQ(1, inet_pton(AF_INET, "10.0.0.1", &unknown.src_address.addr.ip4.sin_addr));
    ASSERT_EQ(1, inet_pton(AF_INET, first.c_str(), &unknown.dst_address.addr.ip4.sin_addr));
    unknown.src_port = 4789;
    unknown.dst_port = 4789;
    unknown.vni = 2000;
    ASSERT_EQ(0, __wrap_vpp_vxlan_tunnel_add_del(&unknown, true, &unknownIf));

    vppMock().deletedVxlanTunnels.clear();

    ASSERT_EQ(SAI_STATUS_SUCCESS, createDecapMapEntry(m_vrB, 2000, &entry));

    EXPECT_EQ(1u, vppMock().refusedVxlanTunnelAdds);
    EXPECT_TRUE(vppMock().deletedVxlanTunnels.empty());
    ASSERT_EQ(2u, vppMock().vxlanTunnels.size());
    EXPECT_EQ(first, vppMock().vxlanTunnels.at(unknownIf).dst);

    const uint32_t term = vppMock().vxlanDecapLookup("10.0.0.1", "10.9.9.9", 2000);

    ASSERT_NE(unknownIf, term);
    ASSERT_EQ(1u, vppMock().vxlanTunnels.count(term));
    EXPECT_NE(first, vppMock().vxlanTunnels.at(term).dst);

    // the next term for the VNI doesn't ask VPP for the first ID again
    ASSERT_EQ(SAI_STATUS_SUCCESS, m_sw->remove(SAI_OBJECT_TYPE_TUNNEL_MAP_ENTRY, sai_serialize_object_id(entry)));
    EXPECT_EQ(std::vector<uint32_t>{term}, vppMock().deletedVxlanTunnels);
    ASSERT_EQ(SAI_STATUS_SUCCESS, createDecapMapEntry(m_vrB, 2000, &entry));
    EXPECT_EQ(1u, vppMock().refusedVxlanTunnelAdds);
    ASSERT_EQ(2u, vppMock().vxlanTunnels.size());

    const uint32_t again = vppMock().vxlanDecapLookup("10.0.0.1", "10.9.9.9", 2000);

    ASSERT_NE(unknownIf, again);
    ASSERT_EQ(1u, vppMock().vxlanTunnels.count(again));
    EXPECT_NE(first, vppMock().vxlanTunnels.at(again).dst);
}

/*
 * The placeholders of all three IDs a term tries collide: a next hop has a
 * tunnel to the first, and VPP has tunnels with the keys of the other two.
 * The term gives up, leaving every tunnel alone, and its map entry has none;
 * the three IDs stay out of use, so the term the entry gets next has the
 * fourth.
 */
TEST_F(SwitchVppTunnelNexthop, Ipv4DecapTermGivesUpAfterThreePlaceholdersCollide)
{
    vppMock().modelVxlanTunnelKeys = true;

    sai_object_id_t entry = SAI_NULL_OBJECT_ID;

    // the first ID's placeholder; the term's removal frees the ID
    ASSERT_EQ(SAI_STATUS_SUCCESS, createDecapMapEntry(m_vrB, 2000, &entry));
    ASSERT_EQ(1u, vppMock().vxlanTunnels.size());

    const std::string first = vppMock().vxlanTunnels.begin()->second.dst;

    ASSERT_EQ(SAI_STATUS_SUCCESS, m_sw->remove(SAI_OBJECT_TYPE_TUNNEL_MAP_ENTRY, sai_serialize_object_id(entry)));
    ASSERT_TRUE(vppMock().vxlanTunnels.empty());

    auto placeholder = [&](uint32_t n) {
        in_addr addr;
        char dst[INET_ADDRSTRLEN];

        EXPECT_EQ(1, inet_pton(AF_INET, first.c_str(), &addr));
        addr.s_addr = htonl(ntohl(addr.s_addr) + n);
        EXPECT_NE(nullptr, inet_ntop(AF_INET, &addr, dst, sizeof(dst)));
        return std::string(dst);
    };

    // the next hop's decapsulation takes the first ID, so the term tries the
    // next three
    sai_object_id_t nh;

    ASSERT_EQ(SAI_STATUS_SUCCESS,
              createNexthop(2000, nh, REMOTE_ROUTER_MAC, SAI_NULL_OBJECT_ID, placeholder(1).c_str()));

    std::set<uint32_t> kept{vxlanTunnelTo(placeholder(1))};

    for (uint32_t n : {2u, 3u})
    {
        vpp_vxlan_tunnel_t unknown;
        uint32_t unknownIf = ~0u;

        memset(&unknown, 0, sizeof(unknown));
        unknown.src_address.sa_family = AF_INET;
        unknown.dst_address.sa_family = AF_INET;
        ASSERT_EQ(1, inet_pton(AF_INET, "10.0.0.1", &unknown.src_address.addr.ip4.sin_addr));
        ASSERT_EQ(1, inet_pton(AF_INET, placeholder(n).c_str(), &unknown.dst_address.addr.ip4.sin_addr));
        unknown.src_port = 4789;
        unknown.dst_port = 4789;
        unknown.vni = 2000;
        ASSERT_EQ(0, __wrap_vpp_vxlan_tunnel_add_del(&unknown, true, &unknownIf));
        kept.insert(unknownIf);
    }
    ASSERT_EQ(3u, kept.size());
    ASSERT_EQ(0u, kept.count(~0u));

    vppMock().deletedVxlanTunnels.clear();

    ASSERT_EQ(SAI_STATUS_SUCCESS, createDecapMapEntry(m_vrB, 2000, &entry));

    EXPECT_EQ(2u, vppMock().refusedVxlanTunnelAdds);
    EXPECT_TRUE(vppMock().deletedVxlanTunnels.empty());
    ASSERT_EQ(3u, vppMock().vxlanTunnels.size());
    for (uint32_t tunnel : kept)
    {
        EXPECT_EQ(1u, vppMock().vxlanTunnels.count(tunnel));
    }

    ASSERT_EQ(SAI_STATUS_SUCCESS, m_sw->remove(SAI_OBJECT_TYPE_TUNNEL_MAP_ENTRY, sai_serialize_object_id(entry)));
    EXPECT_TRUE(vppMock().deletedVxlanTunnels.empty());

    ASSERT_EQ(SAI_STATUS_SUCCESS, createDecapMapEntry(m_vrB, 2000, &entry));
    EXPECT_EQ(2u, vppMock().refusedVxlanTunnelAdds);
    ASSERT_EQ(4u, vppMock().vxlanTunnels.size());

    const uint32_t term = vppMock().vxlanDecapLookup("10.0.0.1", "10.9.9.9", 2000);

    ASSERT_EQ(0u, kept.count(term));
    ASSERT_EQ(1u, vppMock().vxlanTunnels.count(term));
    EXPECT_EQ(placeholder(4), vppMock().vxlanTunnels.at(term).dst);
}

/*
 * A next hop to a class E peer whose placeholder an IPv4 decap term of its
 * VNI has: VPP refuses the next hop's tunnel as a duplicate, and the term's
 * tunnel stays, even if that reply is lost. Once the term has gone, the next
 * hop can be made.
 */
TEST_F(SwitchVppTunnelNexthop, NexthopToThePlaceholderOfAnIpv4DecapTermFails)
{
    vppMock().modelVxlanTunnelKeys = true;

    sai_object_id_t entry = SAI_NULL_OBJECT_ID;
    uint32_t term = ~0u;

    ASSERT_EQ(SAI_STATUS_SUCCESS, createDecapTerm(m_vrB, 2000, &entry, term));
    ASSERT_NE(~0u, term);

    const std::string placeholder = vppMock().vxlanTunnels.at(term).dst;

    for (bool lost : {false, true})
    {
        SCOPED_TRACE(lost ? "the refusal is lost" : "VPP refuses");

        vppMock().refusedVxlanTunnelAdds = 0;
        vppMock().deletedVxlanTunnels.clear();
        vppMock().vxlanTunnelRefusalRepliesLost = lost ? 1 : 0;

        sai_object_id_t nh;

        EXPECT_NE(SAI_STATUS_SUCCESS,
                  createNexthop(2000, nh, REMOTE_ROUTER_MAC, SAI_NULL_OBJECT_ID, placeholder.c_str()));
        EXPECT_EQ(1u, vppMock().refusedVxlanTunnelAdds);
        EXPECT_EQ(0u, vppMock().vxlanTunnelRefusalRepliesLost);
        EXPECT_TRUE(vppMock().deletedVxlanTunnels.empty());
        ASSERT_EQ(1u, vppMock().vxlanTunnels.size());
        EXPECT_EQ(term, vppMock().vxlanDecapLookup("10.0.0.1", "10.9.9.9", 2000));
        EXPECT_EQ(term, vppMock().vxlanDecapLookup("10.0.0.1", placeholder, 2000));
    }

    ASSERT_EQ(SAI_STATUS_SUCCESS, m_sw->remove(SAI_OBJECT_TYPE_TUNNEL_MAP_ENTRY, sai_serialize_object_id(entry)));
    ASSERT_TRUE(vppMock().vxlanTunnels.empty());

    sai_object_id_t nh;

    ASSERT_EQ(SAI_STATUS_SUCCESS,
              createNexthop(2000, nh, REMOTE_ROUTER_MAC, SAI_NULL_OBJECT_ID, placeholder.c_str()));

    const uint32_t nhTunnel = vxlanTunnelTo(placeholder);

    ASSERT_NE(~0u, nhTunnel);
    ASSERT_EQ(SAI_STATUS_SUCCESS, m_sw->remove(SAI_OBJECT_TYPE_NEXT_HOP, sai_serialize_object_id(nh)));
    EXPECT_TRUE(vppMock().vxlanTunnels.empty());
}

/*
 * VPP keys the source-independent decap entry of an IPv6 decap_any tunnel like
 * a tunnel to its local address, and refuses a tunnel to that address for the
 * VNI from another local VTEP. If the refusal is lost, the next hop leaves the
 * decap_any tunnel alone, whether a route next hop's or a decap term's.
 */
TEST_F(SwitchVppTunnelNexthop, Ipv6NexthopToTheVtepOfADecapAnyTunnelFails)
{
    vppMock().modelVxlanTunnelKeys = true;

    const sai_object_id_t tunnelA = createIpv6Vtep("2001:db8:1:2::1", false);

    for (bool term : {false, true})
    {
        SCOPED_TRACE(term ? "a decap term" : "a route next hop");

        const std::string vtepB = term ? "2001:db8:1:2::3" : "2001:db8:1:2::2";
        const sai_object_id_t tunnelB = createIpv6Vtep(vtepB.c_str(), term);
        sai_object_id_t held = SAI_NULL_OBJECT_ID;
        uint32_t holder = ~0u;

        if (term)
        {
            ASSERT_EQ(SAI_STATUS_SUCCESS, createDecapMapEntry(m_vrB, 2000, &held));
            for (const auto& kv: vppMock().vxlanTunnels)
            {
                if (kv.second.src == vtepB)
                {
                    holder = kv.first;
                }
            }
        }
        else
        {
            ASSERT_EQ(SAI_STATUS_SUCCESS,
                      createIpv6Nexthop(2000, held, tunnelB, "2001:db8:9::2", REMOTE_ROUTER_MAC));
            holder = vxlanTunnelTo("2001:db8:9::2");
        }
        ASSERT_NE(~0u, holder);
        ASSERT_TRUE(vppMock().vxlanTunnels.at(holder).decapAny);
        ASSERT_EQ(holder, vppMock().vxlanDecapLookup(vtepB, "2001:db8:9::9", 2000));

        for (bool lost : {false, true})
        {
            SCOPED_TRACE(lost ? "the refusal is lost" : "VPP refuses");

            vppMock().refusedVxlanTunnelAdds = 0;
            vppMock().deletedVxlanTunnels.clear();
            vppMock().vxlanTunnelRefusalRepliesLost = lost ? 1 : 0;

            sai_object_id_t nh;

            EXPECT_NE(SAI_STATUS_SUCCESS, createIpv6Nexthop(2000, nh, tunnelA, vtepB.c_str(), REMOTE_ROUTER_MAC));
            EXPECT_EQ(1u, vppMock().refusedVxlanTunnelAdds);
            EXPECT_EQ(0u, vppMock().vxlanTunnelRefusalRepliesLost);
            EXPECT_TRUE(vppMock().deletedVxlanTunnels.empty());
            EXPECT_EQ(1u, vppMock().vxlanTunnels.count(holder));
            EXPECT_EQ(holder, vppMock().vxlanDecapLookup(vtepB, "2001:db8:9::9", 2000));
        }

        vppMock().refusedVxlanTunnelAdds = 0;
        ASSERT_EQ(SAI_STATUS_SUCCESS,
                  m_sw->remove(term ? SAI_OBJECT_TYPE_TUNNEL_MAP_ENTRY : SAI_OBJECT_TYPE_NEXT_HOP,
                               sai_serialize_object_id(held)));
        EXPECT_EQ(0u, vppMock().vxlanTunnels.count(holder));
    }
    EXPECT_TRUE(vppMock().vxlanTunnels.empty());
}

/*
 * VPP's IPv6 tunnel key has no local address, so VPP refuses a next hop's
 * tunnel to a peer that a tunnel from another local VTEP goes to already. If
 * the refusal is lost, the next hop leaves that tunnel alone, also after
 * SAI_SWITCH_ATTR_VXLAN_DEFAULT_PORT is set to 0: VPP makes a tunnel with port
 * 0 on the default port, 4789.
 */
TEST_F(SwitchVppTunnelNexthop, LostRefusalOfAnIpv6TunnelFromAnotherVtepLeavesItsTunnel)
{
    vppMock().modelVxlanTunnelKeys = true;

    const sai_object_id_t tunnelA = createIpv6Vtep("2001:db8:1:2::1", false);
    const sai_object_id_t tunnelB = createIpv6Vtep("2001:db8:1:2::2", false);

    for (bool zeroPort : {false, true})
    {
        SCOPED_TRACE(zeroPort ? "the VXLAN port is set to 0" : "the default VXLAN port");

        sai_object_id_t nhA;

        ASSERT_EQ(SAI_STATUS_SUCCESS, createIpv6Nexthop(2000, nhA, tunnelA, "2001:db8:9::2", REMOTE_ROUTER_MAC));

        const uint32_t tunnel = vxlanTunnelTo("2001:db8:9::2");

        ASSERT_NE(~0u, tunnel);
        ASSERT_EQ(4789, vppMock().vxlanTunnels.at(tunnel).port);

        sai_attribute_t port;

        port.id = SAI_SWITCH_ATTR_VXLAN_DEFAULT_PORT;
        port.value.u16 = zeroPort ? 0 : 4789;
        ASSERT_EQ(SAI_STATUS_SUCCESS, m_sw->set(SAI_OBJECT_TYPE_SWITCH, sai_serialize_object_id(m_switchId), &port));

        vppMock().refusedVxlanTunnelAdds = 0;
        vppMock().deletedVxlanTunnels.clear();
        vppMock().vxlanTunnelRefusalRepliesLost = 1;

        sai_object_id_t nhB;

        EXPECT_NE(SAI_STATUS_SUCCESS, createIpv6Nexthop(2000, nhB, tunnelB, "2001:db8:9::2", REMOTE_ROUTER_MAC));
        EXPECT_EQ(1u, vppMock().refusedVxlanTunnelAdds);
        EXPECT_EQ(0u, vppMock().vxlanTunnelRefusalRepliesLost);
        EXPECT_TRUE(vppMock().deletedVxlanTunnels.empty());
        EXPECT_EQ(1u, vppMock().vxlanTunnels.count(tunnel));

        ASSERT_EQ(SAI_STATUS_SUCCESS, m_sw->remove(SAI_OBJECT_TYPE_NEXT_HOP, sai_serialize_object_id(nhA)));
        EXPECT_EQ(std::vector<uint32_t>{tunnel}, vppMock().deletedVxlanTunnels);
        EXPECT_TRUE(vppMock().vxlanTunnels.empty());

        port.value.u16 = 4789;
        ASSERT_EQ(SAI_STATUS_SUCCESS, m_sw->set(SAI_OBJECT_TYPE_SWITCH, sai_serialize_object_id(m_switchId), &port));
    }
}

/*
 * Only a tunnel with source-independent decap has the key of a tunnel to its
 * local address. A next hop's IPv6 tunnel to a VTEP whose only tunnel for the
 * VNI just sends, from a P2P tunnel, is deleted when VPP makes it and loses
 * the reply.
 */
TEST_F(SwitchVppTunnelNexthop, LostIpv6TunnelAddReplyToTheVtepOfASendingTunnelIsDeleted)
{
    vppMock().modelVxlanTunnelKeys = true;

    const sai_object_id_t tunnelA = createIpv6Vtep("2001:db8:1:2::1", false);
    const sai_object_id_t p2p = createIpv6P2pVtep("2001:db8:1:2::2", "2001:db8:9::2");

    sai_object_id_t nhB;

    ASSERT_EQ(SAI_STATUS_SUCCESS, createIpv6Nexthop(2000, nhB, p2p, "2001:db8:9::2", REMOTE_ROUTER_MAC));

    const uint32_t sending = vxlanTunnelTo("2001:db8:9::2");

    ASSERT_NE(~0u, sending);
    ASSERT_FALSE(vppMock().vxlanTunnels.at(sending).decapAny);

    sai_object_id_t nhA;

    vppMock().deletedVxlanTunnels.clear();
    vppMock().vxlanTunnelAddReplyLostSrcs.insert("2001:db8:1:2::1");
    EXPECT_NE(SAI_STATUS_SUCCESS, createIpv6Nexthop(2000, nhA, tunnelA, "2001:db8:1:2::2", REMOTE_ROUTER_MAC));
    ASSERT_TRUE(vppMock().vxlanTunnelAddReplyLostSrcs.empty());

    ASSERT_EQ(1u, vppMock().deletedVxlanTunnels.size());
    EXPECT_NE(sending, vppMock().deletedVxlanTunnels[0]);
    EXPECT_EQ(~0u, vxlanTunnelTo("2001:db8:1:2::2"));
    EXPECT_EQ(1u, vppMock().vxlanTunnels.size());
    EXPECT_EQ(1u, vppMock().vxlanTunnels.count(sending));

    ASSERT_EQ(SAI_STATUS_SUCCESS, m_sw->remove(SAI_OBJECT_TYPE_NEXT_HOP, sai_serialize_object_id(nhB)));
    EXPECT_TRUE(vppMock().vxlanTunnels.empty());
}

/*
 * The source-independent entry of an IPv6 decap term has the key of a tunnel
 * to its VTEP, so VPP would let it replace that tunnel's key, held by a next
 * hop from another local VTEP; deleting either tunnel would then delete the
 * other. The term waits, without asking VPP, and comes once that tunnel goes.
 */
TEST_F(SwitchVppTunnelNexthop, Ipv6DecapTermAtTheVtepOfAnExactTunnelWaitsForIt)
{
    vppMock().modelVxlanTunnelKeys = true;

    const sai_object_id_t tunnelA = createIpv6Vtep("2001:db8:1:2::1", false);

    sai_object_id_t nhA;

    ASSERT_EQ(SAI_STATUS_SUCCESS, createIpv6Nexthop(2000, nhA, tunnelA, "2001:db8:1:2::3", REMOTE_ROUTER_MAC));

    const uint32_t toVtep = vxlanTunnelTo("2001:db8:1:2::3");

    ASSERT_NE(~0u, toVtep);

    createIpv6Vtep("2001:db8:1:2::3", true);

    sai_object_id_t entry = SAI_NULL_OBJECT_ID;
    const int firstFreeBdId = this->firstFreeBdId();

    vppMock().calls.clear();
    vppMock().deletedVxlanTunnels.clear();
    ASSERT_EQ(SAI_STATUS_SUCCESS, createDecapMapEntry(m_vrB, 2000, &entry));
    EXPECT_EQ(0u, vppMock().refusedVxlanTunnelAdds);
    EXPECT_TRUE(vppMock().deletedVxlanTunnels.empty());
    // only the term of the fixture's IPv4 VTEP takes an ID
    const uint32_t ipv4Term = vxlanTunnelFrom("10.0.0.1");

    ASSERT_NE(~0u, ipv4Term);
    const auto bvis = vppCallsTo("create_bvi_interface");

    ASSERT_EQ(1u, bvis.size());
    EXPECT_EQ(firstFreeBdId, static_cast<int>(bvis[0].id));
    const auto bridged = vppCallsTo("set_sw_interface_l2_bridge_shg_by_index", std::to_string(ipv4Term));
    ASSERT_EQ(1u, bridged.size());
    EXPECT_EQ(bvis[0].id, bridged[0].id);
    EXPECT_EQ(firstFreeBdId + 1, this->firstFreeBdId());
    EXPECT_EQ(~0u, vxlanTunnelFrom("2001:db8:1:2::3"));
    EXPECT_EQ(toVtep, vppMock().vxlanTunnelKeys.at("*|2001:db8:1:2::3|2000"));

    ASSERT_EQ(SAI_STATUS_SUCCESS, m_sw->remove(SAI_OBJECT_TYPE_NEXT_HOP, sai_serialize_object_id(nhA)));
    EXPECT_EQ(std::vector<uint32_t>{toVtep}, vppMock().deletedVxlanTunnels);

    const uint32_t term = vxlanTunnelFrom("2001:db8:1:2::3");

    ASSERT_NE(~0u, term);
    EXPECT_EQ(term, vppMock().vxlanDecapLookup("2001:db8:1:2::3", "2001:db8:9::9", 2000));

    ASSERT_EQ(SAI_STATUS_SUCCESS, m_sw->remove(SAI_OBJECT_TYPE_TUNNEL_MAP_ENTRY, sai_serialize_object_id(entry)));
    EXPECT_TRUE(vppMock().vxlanTunnels.empty());
}

/*
 * A request made inside another does not try the waiting term again: the
 * outer request could still roll it back. The next request does.
 */
TEST_F(SwitchVppTunnelNexthop, Ipv6DecapTermWaitsForTheOutermostRequest)
{
    vppMock().modelVxlanTunnelKeys = true;

    const sai_object_id_t tunnelA = createIpv6Vtep("2001:db8:1:2::1", false);

    sai_object_id_t nhA;

    ASSERT_EQ(SAI_STATUS_SUCCESS, createIpv6Nexthop(2000, nhA, tunnelA, "2001:db8:1:2::3", REMOTE_ROUTER_MAC));
    ASSERT_NE(~0u, vxlanTunnelTo("2001:db8:1:2::3"));

    createIpv6Vtep("2001:db8:1:2::3", true);

    sai_object_id_t entry = SAI_NULL_OBJECT_ID;

    ASSERT_EQ(SAI_STATUS_SUCCESS, createDecapMapEntry(m_vrB, 2000, &entry));
    ASSERT_EQ(~0u, vxlanTunnelFrom("2001:db8:1:2::3"));

    {
        TxnScope outer;

        ASSERT_EQ(SAI_STATUS_SUCCESS, m_sw->remove(SAI_OBJECT_TYPE_NEXT_HOP, sai_serialize_object_id(nhA)));
        EXPECT_EQ(~0u, vxlanTunnelFrom("2001:db8:1:2::3"));
        outer.commit();
    }

    sai_attribute_t port;

    port.id = SAI_SWITCH_ATTR_VXLAN_DEFAULT_PORT;
    port.value.u16 = 4789;
    ASSERT_EQ(SAI_STATUS_SUCCESS, m_sw->set(SAI_OBJECT_TYPE_SWITCH, sai_serialize_object_id(m_switchId), &port));

    const uint32_t term = vxlanTunnelFrom("2001:db8:1:2::3");

    ASSERT_NE(~0u, term);
    EXPECT_EQ(term, vppMock().vxlanDecapLookup("2001:db8:1:2::3", "2001:db8:9::9", 2000));

    ASSERT_EQ(SAI_STATUS_SUCCESS, m_sw->remove(SAI_OBJECT_TYPE_TUNNEL_MAP_ENTRY, sai_serialize_object_id(entry)));
    EXPECT_TRUE(vppMock().vxlanTunnels.empty());
}

/*
 * The same for a next hop's decap_any tunnel from that VTEP: the next hop
 * fails without asking VPP and can be made once the tunnel to the VTEP goes.
 */
TEST_F(SwitchVppTunnelNexthop, Ipv6DecapAnyNexthopFromTheVtepOfAnExactTunnelFails)
{
    vppMock().modelVxlanTunnelKeys = true;

    const sai_object_id_t tunnelA = createIpv6Vtep("2001:db8:1:2::1", false);
    const sai_object_id_t tunnelB = createIpv6Vtep("2001:db8:1:2::2", false);

    sai_object_id_t nhA;

    ASSERT_EQ(SAI_STATUS_SUCCESS, createIpv6Nexthop(2000, nhA, tunnelA, "2001:db8:1:2::2", REMOTE_ROUTER_MAC));

    const uint32_t toVtep = vxlanTunnelTo("2001:db8:1:2::2");

    ASSERT_NE(~0u, toVtep);

    sai_object_id_t nhB;

    vppMock().deletedVxlanTunnels.clear();
    EXPECT_NE(SAI_STATUS_SUCCESS, createIpv6Nexthop(2000, nhB, tunnelB, "2001:db8:9::2", REMOTE_ROUTER_MAC));
    EXPECT_EQ(0u, vppMock().refusedVxlanTunnelAdds);
    EXPECT_TRUE(vppMock().deletedVxlanTunnels.empty());
    EXPECT_EQ(~0u, vxlanTunnelFrom("2001:db8:1:2::2"));
    EXPECT_EQ(toVtep, vppMock().vxlanTunnelKeys.at("*|2001:db8:1:2::2|2000"));

    ASSERT_EQ(SAI_STATUS_SUCCESS, m_sw->remove(SAI_OBJECT_TYPE_NEXT_HOP, sai_serialize_object_id(nhA)));
    EXPECT_EQ(std::vector<uint32_t>{toVtep}, vppMock().deletedVxlanTunnels);

    ASSERT_EQ(SAI_STATUS_SUCCESS, createIpv6Nexthop(2000, nhB, tunnelB, "2001:db8:9::2", REMOTE_ROUTER_MAC));

    const uint32_t tunnel = vxlanTunnelTo("2001:db8:9::2");

    ASSERT_NE(~0u, tunnel);
    EXPECT_TRUE(vppMock().vxlanTunnels.at(tunnel).decapAny);
    EXPECT_EQ(tunnel, vppMock().vxlanDecapLookup("2001:db8:1:2::2", "2001:db8:9::9", 2000));

    ASSERT_EQ(SAI_STATUS_SUCCESS, m_sw->remove(SAI_OBJECT_TYPE_NEXT_HOP, sai_serialize_object_id(nhB)));
    EXPECT_TRUE(vppMock().vxlanTunnels.empty());
}

/*
 * And for a next hop that would make a tunnel from that VTEP decap_any, which
 * a next hop with no VRF shares and VPP made without it: the tunnel stays as
 * it is until the tunnel to the VTEP goes.
 */
TEST_F(SwitchVppTunnelNexthop, Ipv6SendingTunnelFromTheVtepOfAnExactTunnelStaysSending)
{
    vppMock().modelVxlanTunnelKeys = true;

    const sai_object_id_t tunnelA = createIpv6Vtep("2001:db8:1:2::1", false);
    const sai_object_id_t p2p = createIpv6P2pVtep("2001:db8:1:2::2", "2001:db8:9::2", false);
    const sai_object_id_t tunnelB = createIpv6Vtep("2001:db8:1:2::2", false);

    sai_object_id_t sendingNh;

    ASSERT_EQ(SAI_STATUS_SUCCESS, createIpv6Nexthop(2000, sendingNh, p2p, "2001:db8:9::2", REMOTE_ROUTER_MAC));

    const uint32_t sending = vxlanTunnelTo("2001:db8:9::2");

    ASSERT_NE(~0u, sending);
    ASSERT_FALSE(vppMock().vxlanTunnels.at(sending).decapAny);

    sai_object_id_t nhA;

    ASSERT_EQ(SAI_STATUS_SUCCESS, createIpv6Nexthop(2000, nhA, tunnelA, "2001:db8:1:2::2", REMOTE_ROUTER_MAC));

    const uint32_t toVtep = vxlanTunnelTo("2001:db8:1:2::2");

    ASSERT_NE(~0u, toVtep);

    sai_object_id_t nhB;

    vppMock().deletedVxlanTunnels.clear();
    EXPECT_EQ(SAI_STATUS_FAILURE, createIpv6Nexthop(2000, nhB, tunnelB, "2001:db8:9::2", REMOTE_ROUTER_MAC));
    EXPECT_EQ(0u, vppMock().refusedVxlanTunnelAdds);
    EXPECT_TRUE(vppMock().deletedVxlanTunnels.empty());
    ASSERT_EQ(1u, vppMock().vxlanTunnels.count(sending));
    EXPECT_FALSE(vppMock().vxlanTunnels.at(sending).decapAny);
    EXPECT_EQ(toVtep, vppMock().vxlanTunnelKeys.at("*|2001:db8:1:2::2|2000"));

    ASSERT_EQ(SAI_STATUS_SUCCESS, m_sw->remove(SAI_OBJECT_TYPE_NEXT_HOP, sai_serialize_object_id(nhA)));
    EXPECT_EQ(std::vector<uint32_t>{toVtep}, vppMock().deletedVxlanTunnels);

    ASSERT_EQ(SAI_STATUS_SUCCESS, createIpv6Nexthop(2000, nhB, tunnelB, "2001:db8:9::2", REMOTE_ROUTER_MAC));

    const uint32_t shared = vxlanTunnelTo("2001:db8:9::2");

    ASSERT_NE(~0u, shared);
    EXPECT_TRUE(vppMock().vxlanTunnels.at(shared).decapAny);
    EXPECT_EQ(shared, vppMock().vxlanDecapLookup("2001:db8:1:2::2", "2001:db8:9::9", 2000));

    ASSERT_EQ(SAI_STATUS_SUCCESS, m_sw->remove(SAI_OBJECT_TYPE_NEXT_HOP, sai_serialize_object_id(nhB)));
    ASSERT_EQ(SAI_STATUS_SUCCESS, m_sw->remove(SAI_OBJECT_TYPE_NEXT_HOP, sai_serialize_object_id(sendingNh)));
    EXPECT_TRUE(vppMock().vxlanTunnels.empty());
}

/*
 * A late VRF for the VNI of a sending next hop from that VTEP would make its
 * tunnel decap_any. The tunnel stays sending until the tunnel to the VTEP
 * goes, and then gets the decap, its route following it, with no other change.
 */
TEST_F(SwitchVppTunnelNexthop, Ipv6SendingTunnelFromTheVtepOfAnExactTunnelGetsItsDecapWhenItGoes)
{
    vppMock().modelVxlanTunnelKeys = true;

    const char *vtep = "2001:db8:1:2::2";
    const char *peer = "2001:db8:9::2";

    sai_object_id_t toVtepNh;

    ASSERT_EQ(SAI_STATUS_SUCCESS,
              createIpv6Nexthop(4000, toVtepNh, createIpv6P2pVtep("2001:db8:1:2::1", vtep, false), vtep,
                                REMOTE_ROUTER_MAC));

    const uint32_t toVtep = vxlanTunnelTo(vtep);

    ASSERT_NE(~0u, toVtep);

    sai_object_id_t nh;

    ASSERT_EQ(SAI_STATUS_SUCCESS, createIpv6Nexthop(4000, nh, createIpv6Vtep(vtep, false), peer, REMOTE_ROUTER_MAC));

    const uint32_t sending = vxlanTunnelTo(peer);

    ASSERT_NE(~0u, sending);
    ASSERT_FALSE(vppMock().vxlanTunnels.at(sending).decapAny);

    std::string route = createIpv4Route(m_vrA, "192.0.2.0", "255.255.255.0", nh);
    const auto routeKey = std::make_pair(tableOf(m_vrA), std::string("192.0.2.0/24"));

    ASSERT_EQ((std::vector<uint32_t>{sending}), vppMock().fibRoutePaths.at(routeKey));

    vppMock().deletedVxlanTunnels.clear();
    createEncapMapEntry(createVr(), 4000);
    EXPECT_EQ(0u, vppMock().refusedVxlanTunnelAdds);
    EXPECT_TRUE(vppMock().deletedVxlanTunnels.empty());
    ASSERT_EQ(1u, vppMock().vxlanTunnels.count(sending));
    EXPECT_FALSE(vppMock().vxlanTunnels.at(sending).decapAny);
    EXPECT_EQ(toVtep, vppMock().vxlanTunnelKeys.at(std::string("*|") + vtep + "|4000"));

    ASSERT_EQ(SAI_STATUS_SUCCESS, m_sw->remove(SAI_OBJECT_TYPE_NEXT_HOP, sai_serialize_object_id(toVtepNh)));
    EXPECT_EQ((std::vector<uint32_t>{toVtep, sending}), vppMock().deletedVxlanTunnels);

    const uint32_t decap = vxlanTunnelTo(peer);

    ASSERT_NE(~0u, decap);
    EXPECT_TRUE(vppMock().vxlanTunnels.at(decap).decapAny);
    EXPECT_EQ(decap, vppMock().vxlanDecapLookup(vtep, "2001:db8:9::9", 4000));
    EXPECT_EQ((std::vector<uint32_t>{decap}), vppMock().fibRoutePaths.at(routeKey));

    ASSERT_EQ(SAI_STATUS_SUCCESS, m_sw->remove(SAI_OBJECT_TYPE_ROUTE_ENTRY, route));
    ASSERT_EQ(SAI_STATUS_SUCCESS, m_sw->remove(SAI_OBJECT_TYPE_NEXT_HOP, sai_serialize_object_id(nh)));
    EXPECT_TRUE(vppMock().vxlanTunnels.empty());
}

/*
 * The key is the VTEP's for one VNI: a tunnel to the VTEP for another VNI
 * does not hold back a decap term there.
 */
TEST_F(SwitchVppTunnelNexthop, Ipv6DecapTermAtTheVtepOfATunnelForAnotherVniComes)
{
    vppMock().modelVxlanTunnelKeys = true;

    const char *vtep = "2001:db8:1:2::3";

    sai_object_id_t nhA;

    ASSERT_EQ(SAI_STATUS_SUCCESS,
              createIpv6Nexthop(1000, nhA, createIpv6Vtep("2001:db8:1:2::1", false), vtep, REMOTE_ROUTER_MAC));

    const uint32_t toVtep = vxlanTunnelTo(vtep);

    ASSERT_NE(~0u, toVtep);

    createIpv6Vtep(vtep, true);

    sai_object_id_t entry = SAI_NULL_OBJECT_ID;

    vppMock().deletedVxlanTunnels.clear();
    ASSERT_EQ(SAI_STATUS_SUCCESS, createDecapMapEntry(m_vrB, 2000, &entry));
    EXPECT_EQ(0u, vppMock().refusedVxlanTunnelAdds);
    EXPECT_TRUE(vppMock().deletedVxlanTunnels.empty());

    const uint32_t term = vxlanTunnelFrom(vtep);

    ASSERT_NE(~0u, term);
    EXPECT_EQ(term, vppMock().vxlanDecapLookup(vtep, "2001:db8:9::9", 2000));
    EXPECT_EQ(toVtep, vppMock().vxlanTunnelKeys.at(std::string("*|") + vtep + "|1000"));

    ASSERT_EQ(SAI_STATUS_SUCCESS, m_sw->remove(SAI_OBJECT_TYPE_TUNNEL_MAP_ENTRY, sai_serialize_object_id(entry)));
    ASSERT_EQ(SAI_STATUS_SUCCESS, m_sw->remove(SAI_OBJECT_TYPE_NEXT_HOP, sai_serialize_object_id(nhA)));
    EXPECT_TRUE(vppMock().vxlanTunnels.empty());
}

/*
 * VPP keys an IPv4 tunnel to 0.0.0.0 like the source-independent entry of a
 * decap term, and a multicast tunnel by its group alone. Neither is a remote
 * VTEP: a next hop to one fails without asking VPP, so a lost refusal cannot
 * make it delete the term's tunnel.
 */
TEST_F(SwitchVppTunnelNexthop, NexthopToAnUnspecifiedOrMulticastVtepFails)
{
    vppMock().modelVxlanTunnelKeys = true;

    sai_object_id_t entry = SAI_NULL_OBJECT_ID;
    uint32_t term = ~0u;

    ASSERT_EQ(SAI_STATUS_SUCCESS, createDecapTerm(m_vrB, 2000, &entry, term));
    ASSERT_NE(~0u, term);

    const sai_object_id_t tunnel6 = createIpv6Vtep("2001:db8:1:2::1", false);

    vppMock().calls.clear();
    vppMock().deletedVxlanTunnels.clear();
    vppMock().vxlanTunnelRefusalRepliesLost = 1;

    for (const char *peer : {"0.0.0.0", "239.1.1.1", "::", "ff0e::1"})
    {
        SCOPED_TRACE(peer);

        sai_object_id_t nh;

        EXPECT_EQ(SAI_STATUS_INVALID_PARAMETER,
                  strchr(peer, ':')
                  ? createIpv6Nexthop(2000, nh, tunnel6, peer, REMOTE_ROUTER_MAC)
                  : createNexthop(2000, nh, REMOTE_ROUTER_MAC, SAI_NULL_OBJECT_ID, peer));
    }
    EXPECT_EQ(0u, vppMock().refusedVxlanTunnelAdds);
    EXPECT_EQ(1u, vppMock().vxlanTunnelRefusalRepliesLost);
    EXPECT_TRUE(vppMock().deletedVxlanTunnels.empty());
    EXPECT_TRUE(vppCallsTo("vpp_vxlan_tunnel_add_del").empty());
    ASSERT_EQ(1u, vppMock().vxlanTunnels.size());
    EXPECT_EQ(term, vppMock().vxlanDecapLookup("10.0.0.1", "10.9.9.9", 2000));

    vppMock().vxlanTunnelRefusalRepliesLost = 0;
    ASSERT_EQ(SAI_STATUS_SUCCESS, m_sw->remove(SAI_OBJECT_TYPE_TUNNEL_MAP_ENTRY, sai_serialize_object_id(entry)));
    EXPECT_TRUE(vppMock().vxlanTunnels.empty());
}

/*
 * VPP keys a tunnel on its UDP port too, so the source-independent entry of a
 * decap_any tunnel on 4789 is not the key of a tunnel to its VTEP on 4790.
 * When VPP makes the latter and loses the reply, the next hop deletes it and
 * leaves the decap_any tunnel.
 */
TEST_F(SwitchVppTunnelNexthop, LostIpv6TunnelAddReplyOnAnotherPortLeavesTheDecapAnyTunnel)
{
    vppMock().modelVxlanTunnelKeys = true;

    const sai_object_id_t tunnelA = createIpv6Vtep("2001:db8:1:2::1", false);
    const sai_object_id_t tunnelB = createIpv6Vtep("2001:db8:1:2::2", false);

    sai_object_id_t nhB;

    ASSERT_EQ(SAI_STATUS_SUCCESS, createIpv6Nexthop(2000, nhB, tunnelB, "2001:db8:9::2", REMOTE_ROUTER_MAC));

    const uint32_t decapAny = vxlanTunnelTo("2001:db8:9::2");

    ASSERT_NE(~0u, decapAny);
    ASSERT_TRUE(vppMock().vxlanTunnels.at(decapAny).decapAny);
    ASSERT_EQ(decapAny, vppMock().vxlanDecapLookup("2001:db8:1:2::2", "2001:db8:9::9", 2000));

    sai_attribute_t port;

    port.id = SAI_SWITCH_ATTR_VXLAN_DEFAULT_PORT;
    port.value.u16 = 4790;
    ASSERT_EQ(SAI_STATUS_SUCCESS, m_sw->set(SAI_OBJECT_TYPE_SWITCH, sai_serialize_object_id(m_switchId), &port));

    sai_object_id_t nhA;

    vppMock().deletedVxlanTunnels.clear();
    vppMock().vxlanTunnelAddReplyLostSrcs.insert("2001:db8:1:2::1");
    EXPECT_NE(SAI_STATUS_SUCCESS, createIpv6Nexthop(2000, nhA, tunnelA, "2001:db8:1:2::2", REMOTE_ROUTER_MAC));
    ASSERT_TRUE(vppMock().vxlanTunnelAddReplyLostSrcs.empty());

    ASSERT_EQ(1u, vppMock().deletedVxlanTunnels.size());
    EXPECT_NE(decapAny, vppMock().deletedVxlanTunnels[0]);
    EXPECT_EQ(~0u, vxlanTunnelTo("2001:db8:1:2::2"));
    EXPECT_EQ(1u, vppMock().vxlanTunnels.size());
    EXPECT_EQ(decapAny, vppMock().vxlanDecapLookup("2001:db8:1:2::2", "2001:db8:9::9", 2000));

    port.value.u16 = 4789;
    ASSERT_EQ(SAI_STATUS_SUCCESS, m_sw->set(SAI_OBJECT_TYPE_SWITCH, sai_serialize_object_id(m_switchId), &port));
    ASSERT_EQ(SAI_STATUS_SUCCESS, m_sw->remove(SAI_OBJECT_TYPE_NEXT_HOP, sai_serialize_object_id(nhB)));
    EXPECT_TRUE(vppMock().vxlanTunnels.empty());
}

/*
 * VPP keys a VXLAN tunnel on its UDP port too. An IPv4 decap term made before
 * SAI_SWITCH_ATTR_VXLAN_DEFAULT_PORT changes is deleted with the port it was
 * made with, so the tunnel goes and its ID is used again; the next term has
 * the new port.
 */
TEST_F(SwitchVppTunnelNexthop, Ipv4DecapTermGoesAfterTheVxlanPortChanges)
{
    vppMock().modelVxlanTunnelKeys = true;

    sai_object_id_t entry = SAI_NULL_OBJECT_ID;

    ASSERT_EQ(SAI_STATUS_SUCCESS, createDecapMapEntry(m_vrB, 2000, &entry));
    ASSERT_EQ(1u, vppMock().vxlanTunnels.size());

    const uint32_t term = vppMock().vxlanTunnels.begin()->first;
    const std::string placeholder = vppMock().vxlanTunnels.at(term).dst;

    EXPECT_EQ(4789, vppMock().vxlanTunnels.at(term).port);

    sai_attribute_t port;

    port.id = SAI_SWITCH_ATTR_VXLAN_DEFAULT_PORT;
    port.value.u16 = 4790;
    ASSERT_EQ(SAI_STATUS_SUCCESS, m_sw->set(SAI_OBJECT_TYPE_SWITCH, sai_serialize_object_id(m_switchId), &port));

    vppMock().deletedVxlanTunnels.clear();

    ASSERT_EQ(SAI_STATUS_SUCCESS, m_sw->remove(SAI_OBJECT_TYPE_TUNNEL_MAP_ENTRY, sai_serialize_object_id(entry)));
    EXPECT_EQ(std::vector<uint32_t>{term}, vppMock().deletedVxlanTunnels);
    EXPECT_TRUE(vppMock().vxlanTunnels.empty());
    EXPECT_EQ(~0u, vppMock().vxlanDecapLookup("10.0.0.1", "10.9.9.9", 2000));

    ASSERT_EQ(SAI_STATUS_SUCCESS, createDecapMapEntry(m_vrB, 2000, &entry));
    ASSERT_EQ(1u, vppMock().vxlanTunnels.size());

    const uint32_t again = vppMock().vxlanTunnels.begin()->first;

    EXPECT_EQ(placeholder, vppMock().vxlanTunnels.at(again).dst);
    EXPECT_EQ(4790, vppMock().vxlanTunnels.at(again).port);
    EXPECT_EQ(again, vppMock().vxlanDecapLookup("10.0.0.1", "10.9.9.9", 2000, 4790));
    EXPECT_EQ(~0u, vppMock().vxlanDecapLookup("10.0.0.1", "10.9.9.9", 2000));

    ASSERT_EQ(SAI_STATUS_SUCCESS, m_sw->remove(SAI_OBJECT_TYPE_TUNNEL_MAP_ENTRY, sai_serialize_object_id(entry)));
    EXPECT_TRUE(vppMock().vxlanTunnels.empty());
}

/*
 * A decap_any next-hop tunnel of the VNI holds the source-independent entry
 * when VPP creates an IPv4 term's tunnel and loses the reply. The term deletes
 * its tunnel by key, and the entry goes back to the next hop's tunnel.
 */
TEST_F(SwitchVppTunnelNexthop, LostIpv4TermTunnelAddReplyGivesTheWildcardBack)
{
    vppMock().modelVxlanTunnelKeys = true;

    sai_object_id_t nh;

    ASSERT_EQ(SAI_STATUS_SUCCESS, createNexthop(2000, nh, REMOTE_ROUTER_MAC));

    const uint32_t nhTunnel = vxlanTunnelTo("10.0.0.2");

    ASSERT_NE(~0u, nhTunnel);
    ASSERT_TRUE(vppMock().vxlanTunnels.at(nhTunnel).decapAny);
    ASSERT_EQ(nhTunnel, vppMock().vxlanDecapLookup("10.0.0.1", "10.9.9.9", 2000));

    sai_object_id_t entry = SAI_NULL_OBJECT_ID;

    vppMock().deletedVxlanTunnels.clear();
    vppMock().vxlanTunnelAddReplyLostSrcs.insert("10.0.0.1");
    ASSERT_EQ(SAI_STATUS_SUCCESS, createDecapMapEntry(m_vrB, 2000, &entry));
    ASSERT_TRUE(vppMock().vxlanTunnelAddReplyLostSrcs.empty());

    ASSERT_EQ(1u, vppMock().deletedVxlanTunnels.size());
    EXPECT_NE(nhTunnel, vppMock().deletedVxlanTunnels[0]);
    EXPECT_EQ(1u, vppMock().vxlanTunnels.size());
    EXPECT_EQ(nhTunnel, vppMock().vxlanDecapLookup("10.0.0.1", "10.0.0.2", 2000));
    EXPECT_EQ(nhTunnel, vppMock().vxlanDecapLookup("10.0.0.1", "10.9.9.9", 2000));
}

/*
 * VPP creates the decap_any tunnel of a route next hop and loses the reply.
 * The tunnel would take the source-independent decap entry of the VNI from
 * its IPv4 decap term: the next hop deletes it by its key, the entry goes
 * back to the term, and the next hop can be made again.
 */
TEST_F(SwitchVppTunnelNexthop, LostNexthopTunnelAddReplyGivesTheWildcardBack)
{
    vppMock().modelVxlanTunnelKeys = true;

    sai_object_id_t entry = SAI_NULL_OBJECT_ID;
    uint32_t term = ~0u;

    ASSERT_EQ(SAI_STATUS_SUCCESS, createDecapTerm(m_vrB, 2000, &entry, term));
    ASSERT_NE(~0u, term);

    sai_object_id_t nh;

    vppMock().deletedVxlanTunnels.clear();
    vppMock().vxlanTunnelAddReplyLostSrcs.insert("10.0.0.1");
    EXPECT_NE(SAI_STATUS_SUCCESS, createNexthop(2000, nh, REMOTE_ROUTER_MAC));
    ASSERT_TRUE(vppMock().vxlanTunnelAddReplyLostSrcs.empty());

    ASSERT_EQ(1u, vppMock().deletedVxlanTunnels.size());
    EXPECT_NE(term, vppMock().deletedVxlanTunnels[0]);
    EXPECT_EQ(~0u, vxlanTunnelTo("10.0.0.2"));
    EXPECT_EQ(term, vppMock().vxlanDecapLookup("10.0.0.1", "10.0.0.2", 2000));
    EXPECT_EQ(term, vppMock().vxlanDecapLookup("10.0.0.1", "10.9.9.9", 2000));

    ASSERT_EQ(SAI_STATUS_SUCCESS, createNexthop(2000, nh, REMOTE_ROUTER_MAC));
    EXPECT_EQ(0u, vppMock().refusedVxlanTunnelAdds);

    const uint32_t nhTunnel = vxlanTunnelTo("10.0.0.2");

    ASSERT_NE(~0u, nhTunnel);
    EXPECT_TRUE(vppMock().vxlanTunnels.at(nhTunnel).decapAny);

    ASSERT_EQ(SAI_STATUS_SUCCESS, m_sw->remove(SAI_OBJECT_TYPE_NEXT_HOP, sai_serialize_object_id(nh)));
    EXPECT_EQ(term, vppMock().vxlanDecapLookup("10.0.0.1", "10.9.9.9", 2000));
}

/*
 * An L2VNI's tunnel to the placeholder of the ID the VTEP's next IPv4 term
 * for the VNI gets has the term's key. The term takes another ID, and leaves
 * the L2 tunnel alone even if VPP's refusal were lost.
 */
TEST_F(SwitchVppTunnelNexthop, Ipv4DecapTermLeavesAnL2TunnelWithTheKeyOfItsPlaceholder)
{
    vppMock().modelVxlanTunnelKeys = true;

    sai_object_id_t entry = SAI_NULL_OBJECT_ID;

    // the first ID's placeholder; the term's removal frees the ID
    ASSERT_EQ(SAI_STATUS_SUCCESS, createDecapMapEntry(m_vrB, 2000, &entry));
    ASSERT_EQ(1u, vppMock().vxlanTunnels.size());

    const std::string first = vppMock().vxlanTunnels.begin()->second.dst;

    ASSERT_EQ(SAI_STATUS_SUCCESS, m_sw->remove(SAI_OBJECT_TYPE_TUNNEL_MAP_ENTRY, sai_serialize_object_id(entry)));
    ASSERT_TRUE(vppMock().vxlanTunnels.empty());

    sai_object_id_t l2Entry;

    ASSERT_EQ(SAI_STATUS_SUCCESS, mapL2Vni(first.c_str(), 2000, 300, l2Entry));

    const uint32_t l2Tunnel = vxlanTunnelTo(first);

    ASSERT_NE(~0u, l2Tunnel);

    vppMock().deletedVxlanTunnels.clear();
    vppMock().vxlanTunnelRefusalRepliesLost = 1;

    ASSERT_EQ(SAI_STATUS_SUCCESS, createDecapMapEntry(m_vrB, 2000, &entry));

    EXPECT_EQ(0u, vppMock().refusedVxlanTunnelAdds);
    vppMock().vxlanTunnelRefusalRepliesLost = 0;
    EXPECT_TRUE(vppMock().deletedVxlanTunnels.empty());
    EXPECT_EQ(l2Tunnel, vppMock().vxlanDecapLookup("10.0.0.1", first, 2000));

    const uint32_t term = vppMock().vxlanDecapLookup("10.0.0.1", "10.9.9.9", 2000);

    ASSERT_NE(l2Tunnel, term);
    ASSERT_EQ(1u, vppMock().vxlanTunnels.count(term));
    EXPECT_NE(first, vppMock().vxlanTunnels.at(term).dst);

    ASSERT_EQ(SAI_STATUS_SUCCESS, m_sw->remove(SAI_OBJECT_TYPE_TUNNEL_MAP_ENTRY, sai_serialize_object_id(entry)));
    ASSERT_EQ(SAI_STATUS_SUCCESS, m_sw->remove(SAI_OBJECT_TYPE_TUNNEL_MAP_ENTRY, sai_serialize_object_id(l2Entry)));
    EXPECT_EQ((std::vector<uint32_t>{term, l2Tunnel}), vppMock().deletedVxlanTunnels);
}

/*
 * A next hop's tunnel to the placeholder of the ID the VTEP's next IPv4 term
 * for the VNI gets doesn't have the term's key when it is from another local
 * address, or on the UDP port the VXLAN port has changed from: VPP's IPv4 key
 * has both. The term takes that ID.
 */
TEST_F(SwitchVppTunnelNexthop, Ipv4DecapTermTakesThePlaceholderOfATunnelWithAnotherKey)
{
    vppMock().modelVxlanTunnelKeys = true;

    for (bool otherPort : {false, true})
    {
        SCOPED_TRACE(otherPort ? "the VXLAN port changes" : "another local address");

        sai_object_id_t entry = SAI_NULL_OBJECT_ID;

        // the first ID's placeholder; the term's removal frees the ID
        ASSERT_EQ(SAI_STATUS_SUCCESS, createDecapMapEntry(m_vrB, 2000, &entry));
        ASSERT_EQ(1u, vppMock().vxlanTunnels.size());

        const std::string first = vppMock().vxlanTunnels.begin()->second.dst;

        ASSERT_EQ(SAI_STATUS_SUCCESS, m_sw->remove(SAI_OBJECT_TYPE_TUNNEL_MAP_ENTRY, sai_serialize_object_id(entry)));
        ASSERT_TRUE(vppMock().vxlanTunnels.empty());

        // the next hop's decapsulation takes the first ID, so the term gets
        // the second, whose placeholder is the peer
        in_addr addr;
        char peer[INET_ADDRSTRLEN];

        ASSERT_EQ(1, inet_pton(AF_INET, first.c_str(), &addr));
        addr.s_addr = htonl(ntohl(addr.s_addr) + 1);
        ASSERT_NE(nullptr, inet_ntop(AF_INET, &addr, peer, sizeof(peer)));

        sai_object_id_t tunnel = m_tunnel;

        if (!otherPort)
        {
            tunnel = m_mgr->allocateNewObjectId(SAI_OBJECT_TYPE_TUNNEL, m_switchId);

            sai_attribute_t tattrs[3];

            tattrs[0].id = SAI_TUNNEL_ATTR_TYPE;
            tattrs[0].value.s32 = SAI_TUNNEL_TYPE_VXLAN;
            tattrs[1].id = SAI_TUNNEL_ATTR_ENCAP_SRC_IP;
            tattrs[1].value.ipaddr = ipv4("10.0.0.9");
            tattrs[2].id = SAI_TUNNEL_ATTR_ENCAP_MAPPERS;
            tattrs[2].value.objlist.count = 1;
            tattrs[2].value.objlist.list = &m_encapMap;

            ASSERT_EQ(SAI_STATUS_SUCCESS,
                    m_sw->create_internal(SAI_OBJECT_TYPE_TUNNEL, sai_serialize_object_id(tunnel), m_switchId, 3, tattrs));
        }

        sai_object_id_t nh;

        ASSERT_EQ(SAI_STATUS_SUCCESS, createNexthop(2000, nh, REMOTE_ROUTER_MAC, tunnel, peer));

        const uint32_t nhTunnel = vxlanTunnelTo(peer);

        ASSERT_NE(~0u, nhTunnel);
        EXPECT_EQ(otherPort ? "10.0.0.1" : "10.0.0.9", vppMock().vxlanTunnels.at(nhTunnel).src);

        sai_attribute_t port;

        port.id = SAI_SWITCH_ATTR_VXLAN_DEFAULT_PORT;
        port.value.u16 = otherPort ? 4790 : 4789;
        ASSERT_EQ(SAI_STATUS_SUCCESS, m_sw->set(SAI_OBJECT_TYPE_SWITCH, sai_serialize_object_id(m_switchId), &port));

        vppMock().deletedVxlanTunnels.clear();

        ASSERT_EQ(SAI_STATUS_SUCCESS, createDecapMapEntry(m_vrB, 2000, &entry));

        EXPECT_EQ(0u, vppMock().refusedVxlanTunnelAdds);
        EXPECT_TRUE(vppMock().deletedVxlanTunnels.empty());

        const uint32_t term = vppMock().vxlanDecapLookup("10.0.0.1", "10.9.9.9", 2000, port.value.u16);

        ASSERT_NE(nhTunnel, term);
        ASSERT_EQ(1u, vppMock().vxlanTunnels.count(term));
        EXPECT_EQ(peer, vppMock().vxlanTunnels.at(term).dst);
        EXPECT_EQ(1u, vppMock().vxlanTunnels.count(nhTunnel));

        ASSERT_EQ(SAI_STATUS_SUCCESS, m_sw->remove(SAI_OBJECT_TYPE_TUNNEL_MAP_ENTRY, sai_serialize_object_id(entry)));
        ASSERT_EQ(SAI_STATUS_SUCCESS, m_sw->remove(SAI_OBJECT_TYPE_NEXT_HOP, sai_serialize_object_id(nh)));
        EXPECT_TRUE(vppMock().vxlanTunnels.empty());

        port.value.u16 = 4789;
        ASSERT_EQ(SAI_STATUS_SUCCESS, m_sw->set(SAI_OBJECT_TYPE_SWITCH, sai_serialize_object_id(m_switchId), &port));
    }
}

/*
 * An IPv6 decap term's output guard fails to bind, and VPP refuses the
 * rollback's delete of the term's tunnel. The term's ID, which names the
 * tunnel's placeholder remote, is not used again.
 */
TEST_F(SwitchVppTunnelNexthop, RefusedIpv6TermTunnelDeleteAfterGuardFailureKeepsItsIdOutOfUse)
{
    vppMock().modelVxlanTunnelKeys = true;

    const std::string vtep = "2001:db8:1:2::1";
    sai_object_id_t v6Tunnel = m_mgr->allocateNewObjectId(SAI_OBJECT_TYPE_TUNNEL, m_switchId);
    sai_attribute_t tattrs[4];

    tattrs[0].id = SAI_TUNNEL_ATTR_TYPE;
    tattrs[0].value.s32 = SAI_TUNNEL_TYPE_VXLAN;
    tattrs[1].id = SAI_TUNNEL_ATTR_ENCAP_SRC_IP;
    tattrs[1].value.ipaddr.addr_family = SAI_IP_ADDR_FAMILY_IPV6;
    ASSERT_EQ(1, inet_pton(AF_INET6, vtep.c_str(), tattrs[1].value.ipaddr.addr.ip6));
    tattrs[2].id = SAI_TUNNEL_ATTR_ENCAP_MAPPERS;
    tattrs[2].value.objlist.count = 1;
    tattrs[2].value.objlist.list = &m_encapMap;
    tattrs[3].id = SAI_TUNNEL_ATTR_DECAP_MAPPERS;
    tattrs[3].value.objlist.count = 1;
    tattrs[3].value.objlist.list = &m_decapMap;
    ASSERT_EQ(SAI_STATUS_SUCCESS,
            m_sw->create_internal(SAI_OBJECT_TYPE_TUNNEL, sai_serialize_object_id(v6Tunnel), m_switchId, 4, tattrs));

    auto termOtherThan = [&](uint32_t other) {
        for (const auto& kv: vppMock().vxlanTunnels)
        {
            if (kv.first != other && kv.second.src == vtep)
            {
                return kv.first;
            }
        }
        return ~0u;
    };
    sai_object_id_t entry = SAI_NULL_OBJECT_ID;

    ASSERT_EQ(SAI_STATUS_SUCCESS, createDecapMapEntry(m_vrB, 2000, &entry));

    const uint32_t first = termOtherThan(~0u);

    ASSERT_NE(~0u, first);

    const std::string placeholder = vppMock().vxlanTunnels.at(first).dst;

    ASSERT_EQ(SAI_STATUS_SUCCESS, m_sw->remove(SAI_OBJECT_TYPE_TUNNEL_MAP_ENTRY, sai_serialize_object_id(entry)));
    ASSERT_EQ(0u, vppMock().vxlanTunnels.count(first));

    // the next term takes the ID that went back
    vppMock().outputGuardBindFailSrcs.insert(vtep);
    vppMock().vxlanTunnelDelFailKeys.insert(vtep + "|" + placeholder + "|2000");
    ASSERT_EQ(SAI_STATUS_SUCCESS, createDecapMapEntry(m_vrB, 2000, &entry));
    ASSERT_TRUE(vppMock().outputGuardBindFailSrcs.empty());
    vppMock().vxlanTunnelDelFailKeys.clear();

    const uint32_t kept = termOtherThan(~0u);

    ASSERT_NE(~0u, kept);
    ASSERT_EQ(placeholder, vppMock().vxlanTunnels.at(kept).dst);

    ASSERT_EQ(SAI_STATUS_SUCCESS, m_sw->remove(SAI_OBJECT_TYPE_TUNNEL_MAP_ENTRY, sai_serialize_object_id(entry)));
    ASSERT_EQ(SAI_STATUS_SUCCESS, createDecapMapEntry(m_vrB, 2000, &entry));

    const uint32_t term = termOtherThan(kept);

    EXPECT_EQ(0u, vppMock().refusedVxlanTunnelAdds);
    ASSERT_NE(~0u, term);
    EXPECT_NE(placeholder, vppMock().vxlanTunnels.at(term).dst);
    EXPECT_EQ(term, vppMock().vxlanDecapLookup(vtep, "2001:db8:9::9", 2000));
}

/*
 * VPP applies a decap term's output guard bind, but its reply is lost. VPP
 * keeps the L2 output classify of an interface it deletes outside a bridge
 * domain, so the rollback unbinds the guard before the table and the tunnel
 * go; the mock fails a table delete that comes first.
 */
TEST_F(SwitchVppTunnelNexthop, LostGuardBindReplyUnbindsBeforeTheTableGoes)
{
    vppMock().modelVxlanTunnelKeys = true;

    // a reply that timed out, or a wait that ended without it
    for (int lost : {-99, -EAGAIN})
    {
        SCOPED_TRACE(lost);
        vppMock().outputGuardBindReplyLostSrcs.insert("10.0.0.1");
        vppMock().outputGuardBindReplyLostRv = lost;

        const size_t tables = g_tables.size();
        sai_object_id_t entry = SAI_NULL_OBJECT_ID;
        uint32_t term;

        ASSERT_EQ(SAI_STATUS_SUCCESS, createDecapTerm(m_vrB, 2000, &entry, term));
        ASSERT_TRUE(vppMock().outputGuardBindReplyLostSrcs.empty());
        EXPECT_EQ(~0u, term);
        EXPECT_TRUE(vppMock().l2OutputTables.empty());
        EXPECT_EQ(tables, g_tables.size());

        // the ID went back with the tunnel
        ASSERT_EQ(SAI_STATUS_SUCCESS, m_sw->remove(SAI_OBJECT_TYPE_TUNNEL_MAP_ENTRY, sai_serialize_object_id(entry)));
        ASSERT_EQ(SAI_STATUS_SUCCESS, createDecapTerm(m_vrB, 2000, &entry, term));
        ASSERT_NE(~0u, term);
        EXPECT_EQ(1u, vppMock().l2OutputTables.count(term));
        EXPECT_EQ(term, vppMock().vxlanDecapLookup("10.0.0.1", "10.0.0.9", 2000));
        ASSERT_EQ(SAI_STATUS_SUCCESS, m_sw->remove(SAI_OBJECT_TYPE_TUNNEL_MAP_ENTRY, sai_serialize_object_id(entry)));
        EXPECT_TRUE(vppMock().l2OutputTables.empty());
    }
}

/*
 * A guard bind VPP refuses changes nothing, so the rollback deletes the table
 * and the tunnel without an unbind, which VPP could fail, keeping the tunnel.
 * The VNI's source-independent entry goes back to the next hop's tunnel that
 * held it.
 */
TEST_F(SwitchVppTunnelNexthop, RefusedGuardBindTakesTheTermTunnelWithoutAnUnbind)
{
    vppMock().modelVxlanTunnelKeys = true;

    sai_object_id_t nh;

    ASSERT_EQ(SAI_STATUS_SUCCESS, createNexthop(2000, nh, REMOTE_ROUTER_MAC));

    const uint32_t nhTunnel = vxlanTunnelTo("10.0.0.2");

    ASSERT_NE(~0u, nhTunnel);
    ASSERT_EQ(nhTunnel, vppMock().vxlanDecapLookup("10.0.0.1", "10.0.0.9", 2000));

    const size_t tables = g_tables.size();
    sai_object_id_t entry = SAI_NULL_OBJECT_ID;
    uint32_t term;

    vppMock().outputGuardBindFailSrcs.insert("10.0.0.1");
    vppMock().outputGuardUnbindFailSrcs.insert("10.0.0.1");
    vppMock().deletedVxlanTunnels.clear();
    ASSERT_EQ(SAI_STATUS_SUCCESS, createDecapTerm(m_vrB, 2000, &entry, term));
    ASSERT_TRUE(vppMock().outputGuardBindFailSrcs.empty());
    // no unbind was asked for
    EXPECT_EQ(1u, vppMock().outputGuardUnbindFailSrcs.size());
    vppMock().outputGuardUnbindFailSrcs.clear();
    EXPECT_EQ(~0u, term);
    EXPECT_EQ(1u, vppMock().deletedVxlanTunnels.size());
    EXPECT_EQ(tables, g_tables.size());
    EXPECT_EQ(nhTunnel, vppMock().vxlanDecapLookup("10.0.0.1", "10.0.0.9", 2000));

    // the ID went back with the tunnel
    ASSERT_EQ(SAI_STATUS_SUCCESS, m_sw->remove(SAI_OBJECT_TYPE_TUNNEL_MAP_ENTRY, sai_serialize_object_id(entry)));
    ASSERT_EQ(SAI_STATUS_SUCCESS, createDecapTerm(m_vrB, 2000, &entry, term));
    ASSERT_NE(~0u, term);
    EXPECT_EQ(1u, vppMock().l2OutputTables.count(term));
    EXPECT_EQ(term, vppMock().vxlanDecapLookup("10.0.0.1", "10.0.0.9", 2000));
}

/*
 * A decap term's tunnel whose output guard may still be bound stays, with
 * its table: a later interface with its sw_if_index would keep the binding.
 * Its ID names the tunnel's placeholder, so it is not used again.
 */
TEST_F(SwitchVppTunnelNexthop, TermTunnelWhoseGuardMayStayBoundIsKept)
{
    vppMock().modelVxlanTunnelKeys = true;

    auto keptAfter = [&](std::function<void()> fail, std::function<void()> clear) {
        sai_object_id_t entry = SAI_NULL_OBJECT_ID;
        uint32_t term;

        fail();
        vppMock().outputGuardUnbindFailSrcs.insert("10.0.0.1");
        vppMock().deletedVxlanTunnels.clear();
        EXPECT_EQ(SAI_STATUS_SUCCESS, createDecapTerm(m_vrB, 2000, &entry, term));
        clear();
        EXPECT_TRUE(vppMock().outputGuardUnbindFailSrcs.empty());
        EXPECT_TRUE(vppMock().deletedVxlanTunnels.empty());
        EXPECT_NE(~0u, term);
        if (term != ~0u)
        {
            EXPECT_EQ(1u, vppMock().l2OutputTables.count(term));
            if (vppMock().l2OutputTables.count(term))
            {
                EXPECT_EQ(1u, g_tables.count(vppMock().l2OutputTables.at(term)[0]));
            }
        }
        EXPECT_EQ(SAI_STATUS_SUCCESS, m_sw->remove(SAI_OBJECT_TYPE_TUNNEL_MAP_ENTRY, sai_serialize_object_id(entry)));
        return term;
    };
    std::set<std::string> placeholders;

    // the bind's reply is lost
    uint32_t kept = keptAfter(
            [] { vppMock().outputGuardBindReplyLostSrcs.insert("10.0.0.1"); },
            [] { EXPECT_TRUE(vppMock().outputGuardBindReplyLostSrcs.empty()); });

    ASSERT_NE(~0u, kept);
    placeholders.insert(vppMock().vxlanTunnels.at(kept).dst);

    // the tunnel's bridge join fails
    kept = keptAfter(
            [] { vppMock().joinByIndexReplyLost = true; },
            [] { vppMock().joinByIndexReplyLost = false; });

    ASSERT_NE(~0u, kept);
    EXPECT_TRUE(placeholders.insert(vppMock().vxlanTunnels.at(kept).dst).second);

    sai_object_id_t entry = SAI_NULL_OBJECT_ID;
    uint32_t term;

    ASSERT_EQ(SAI_STATUS_SUCCESS, createDecapTerm(m_vrB, 2000, &entry, term));
    ASSERT_NE(~0u, term);
    EXPECT_TRUE(placeholders.insert(vppMock().vxlanTunnels.at(term).dst).second);

    // the term is removed
    const uint32_t guard = vppMock().l2OutputTables.at(term)[0];

    vppMock().outputGuardUnbindFailSrcs.insert("10.0.0.1");
    vppMock().deletedVxlanTunnels.clear();
    ASSERT_EQ(SAI_STATUS_SUCCESS, m_sw->remove(SAI_OBJECT_TYPE_TUNNEL_MAP_ENTRY, sai_serialize_object_id(entry)));
    EXPECT_TRUE(vppMock().outputGuardUnbindFailSrcs.empty());
    EXPECT_TRUE(vppMock().deletedVxlanTunnels.empty());
    EXPECT_EQ(1u, vppMock().vxlanTunnels.count(term));
    EXPECT_EQ(1u, g_tables.count(guard));

    uint32_t next;

    ASSERT_EQ(SAI_STATUS_SUCCESS, createDecapTerm(m_vrB, 2000, &entry, next));
    ASSERT_NE(~0u, next);
    EXPECT_TRUE(placeholders.insert(vppMock().vxlanTunnels.at(next).dst).second);
    EXPECT_EQ(0u, vppMock().refusedVxlanTunnelAdds);
}

/*
 * VPP has one tunnel per (local VTEP, remote VTEP, VNI). When orchagent
 * takes the VRF off an L3VNI that routes still use, and maps the VNI back to
 * its VLAN, the VLAN's tunnel to the remote VTEP is the one the route next
 * hop has already. It joins the VLAN, and stays until both have gone.
 */
TEST_F(SwitchVppTunnelNexthop, L2VniSharesTheTunnelOfAnL3NexthopUntilBothHaveGone)
{
    vppMock().modelVxlanTunnelKeys = true;

    sai_object_id_t nh;
    uint32_t tunnel = nexthopOfUnmappedL3Vni(4000, REMOTE_ROUTER_MAC, nh);

    vppMock().calls.clear();
    vppMock().deletedVxlanTunnels.clear();

    sai_object_id_t l2Entry;

    ASSERT_EQ(SAI_STATUS_SUCCESS, mapL2Vni("10.0.0.2", 4000, 300, l2Entry));
    EXPECT_TRUE(vppCallsTo("vpp_vxlan_tunnel_add_del").empty());

    auto bridging = bridgingOf(tunnel);

    ASSERT_EQ(1u, bridging.size());
    EXPECT_EQ(300u, bridging[0].id);
    EXPECT_EQ(1u, bridging[0].sub_id);
    EXPECT_TRUE(bridging[0].flag);

    vppMock().calls.clear();

    // the next hop takes only its inner destination MAC away
    ASSERT_EQ(SAI_STATUS_SUCCESS, m_sw->remove(SAI_OBJECT_TYPE_NEXT_HOP, sai_serialize_object_id(nh)));
    EXPECT_TRUE(vppMock().deletedVxlanTunnels.empty());
    EXPECT_TRUE(bridgingOf(tunnel).empty());

    auto nbrs = vppCallsTo("ip4_nbr_add_del");

    ASSERT_EQ(1u, nbrs.size());
    EXPECT_EQ(tunnel, nbrs[0].sub_id);
    EXPECT_FALSE(nbrs[0].flag);

    ASSERT_EQ(SAI_STATUS_SUCCESS, m_sw->remove(SAI_OBJECT_TYPE_TUNNEL_MAP_ENTRY, sai_serialize_object_id(l2Entry)));
    EXPECT_EQ(std::vector<uint32_t>{tunnel}, vppMock().deletedVxlanTunnels);
    EXPECT_EQ(0u, vppMock().vxlanTunnels.count(tunnel));
}

/*
 * VPP puts the tunnel an L2VNI would share with an L3 next hop in the VLAN's
 * bridge domain and loses the reply. The L2VNI fails and takes the tunnel out
 * again, so VPP doesn't flood the VLAN to the peer; the next hop keeps
 * sending through it, and the L2VNI can be mapped again.
 */
TEST_F(SwitchVppTunnelNexthop, LostL2VniJoinReplyTakesTheSharedTunnelOutAgain)
{
    vppMock().modelVxlanTunnelKeys = true;

    sai_object_id_t nh;
    uint32_t tunnel = nexthopOfUnmappedL3Vni(4000, REMOTE_ROUTER_MAC, nh);

    vppMock().calls.clear();
    vppMock().deletedVxlanTunnels.clear();
    vppMock().shgJoinRepliesLost.insert(tunnel);

    sai_object_id_t l2Entry;

    EXPECT_NE(SAI_STATUS_SUCCESS, mapL2Vni("10.0.0.2", 4000, 300, l2Entry));
    vppMock().shgJoinRepliesLost.clear();

    auto bridging = bridgingOf(tunnel);

    ASSERT_EQ(2u, bridging.size());
    EXPECT_EQ(300u, bridging[0].id);
    EXPECT_TRUE(bridging[0].flag);
    EXPECT_EQ(300u, bridging[1].id);
    EXPECT_FALSE(bridging[1].flag);
    EXPECT_TRUE(vppMock().deletedVxlanTunnels.empty());
    EXPECT_EQ(1u, vppMock().vxlanTunnels.count(tunnel));

    uint32_t sw_if_index = ~0u;

    ASSERT_EQ(SAI_STATUS_SUCCESS, m_sw->m_tunnel_mgr.get_tunnel_if(nh, m_vrA, sw_if_index));
    EXPECT_EQ(tunnel, sw_if_index);

    vppMock().calls.clear();

    ASSERT_EQ(SAI_STATUS_SUCCESS, mapL2Vni("10.0.0.2", 4000, 300, l2Entry));
    EXPECT_TRUE(vppCallsTo("vpp_vxlan_tunnel_add_del").empty());

    bridging = bridgingOf(tunnel);

    ASSERT_EQ(1u, bridging.size());
    EXPECT_EQ(300u, bridging[0].id);
    EXPECT_TRUE(bridging[0].flag);

    ASSERT_EQ(SAI_STATUS_SUCCESS, m_sw->remove(SAI_OBJECT_TYPE_NEXT_HOP, sai_serialize_object_id(nh)));
    ASSERT_EQ(SAI_STATUS_SUCCESS, m_sw->remove(SAI_OBJECT_TYPE_TUNNEL_MAP_ENTRY, sai_serialize_object_id(l2Entry)));
    EXPECT_EQ(std::vector<uint32_t>{tunnel}, vppMock().deletedVxlanTunnels);
}

/*
 * VPP creates an L2VNI's own tunnel but its reply is lost. The L2VNI fails
 * and deletes the tunnel, whose key would otherwise refuse the next try.
 */
TEST_F(SwitchVppTunnelNexthop, LostL2VniTunnelAddReplyDeletesTheTunnel)
{
    vppMock().modelVxlanTunnelKeys = true;
    vppMock().vxlanTunnelAddReplyLostSrcs.insert("10.0.0.1");

    sai_object_id_t l2Entry;

    EXPECT_NE(SAI_STATUS_SUCCESS, mapL2Vni("10.0.0.2", 4000, 300, l2Entry));
    ASSERT_TRUE(vppMock().vxlanTunnelAddReplyLostSrcs.empty());
    EXPECT_TRUE(vppMock().vxlanTunnels.empty());

    ASSERT_EQ(SAI_STATUS_SUCCESS, mapL2Vni("10.0.0.2", 4000, 300, l2Entry));
    EXPECT_EQ(0u, vppMock().refusedVxlanTunnelAdds);

    const uint32_t tunnel = vxlanTunnelTo("10.0.0.2");

    ASSERT_EQ(1u, vppMock().vxlanTunnels.count(tunnel));

    auto bridging = bridgingOf(tunnel);

    ASSERT_EQ(1u, bridging.size());
    EXPECT_EQ(300u, bridging[0].id);
    EXPECT_TRUE(bridging[0].flag);
}

/*
 * An L2VNI's tunnel to the placeholder of an IPv4 decap term has the term's
 * key. If VPP's refusal is lost, the L2VNI leaves the term's tunnel alone.
 */
TEST_F(SwitchVppTunnelNexthop, LostL2VniTunnelRefusalLeavesTheTermWithItsKey)
{
    vppMock().modelVxlanTunnelKeys = true;

    sai_object_id_t entry = SAI_NULL_OBJECT_ID;

    ASSERT_EQ(SAI_STATUS_SUCCESS, createDecapMapEntry(m_vrB, 2000, &entry));
    ASSERT_EQ(1u, vppMock().vxlanTunnels.size());

    const uint32_t term = vppMock().vxlanTunnels.begin()->first;
    const std::string placeholder = vppMock().vxlanTunnels.begin()->second.dst;

    vppMock().deletedVxlanTunnels.clear();
    vppMock().refusedVxlanTunnelAdds = 0;
    vppMock().vxlanTunnelRefusalRepliesLost = 1;

    sai_object_id_t l2Entry;

    EXPECT_NE(SAI_STATUS_SUCCESS, mapL2Vni(placeholder.c_str(), 2000, 300, l2Entry));
    EXPECT_EQ(1u, vppMock().refusedVxlanTunnelAdds);
    EXPECT_EQ(0u, vppMock().vxlanTunnelRefusalRepliesLost);
    EXPECT_TRUE(vppMock().deletedVxlanTunnels.empty());
    EXPECT_EQ(1u, vppMock().vxlanTunnels.count(term));
    EXPECT_EQ(term, vppMock().vxlanDecapLookup("10.0.0.1", "10.9.9.9", 2000));
}

// A next hop that comes back while the L2VNI holds the tunnel sends through it.
TEST_F(SwitchVppTunnelNexthop, L3NexthopReturnsToTheTunnelItSharedWithAnL2Vni)
{
    vppMock().modelVxlanTunnelKeys = true;

    sai_object_id_t nh;
    uint32_t tunnel = nexthopOfUnmappedL3Vni(4000, REMOTE_ROUTER_MAC, nh);
    sai_object_id_t l2Entry;

    ASSERT_EQ(SAI_STATUS_SUCCESS, mapL2Vni("10.0.0.2", 4000, 300, l2Entry));
    ASSERT_EQ(SAI_STATUS_SUCCESS, m_sw->remove(SAI_OBJECT_TYPE_NEXT_HOP, sai_serialize_object_id(nh)));

    for (bool l2First : {true, false})
    {
        SCOPED_TRACE(l2First ? "L2VNI goes first" : "next hop goes first");

        vppMock().calls.clear();
        vppMock().deletedVxlanTunnels.clear();

        sai_object_id_t nh2;

        ASSERT_EQ(SAI_STATUS_SUCCESS, createNexthop(4000, nh2, REMOTE_ROUTER_MAC));
        EXPECT_TRUE(vppCallsTo("vpp_vxlan_tunnel_add_del").empty());

        auto nbrs = vppCallsTo("ip4_nbr_add_del");

        ASSERT_EQ(1u, nbrs.size());
        EXPECT_EQ(tunnel, nbrs[0].sub_id);
        EXPECT_TRUE(nbrs[0].flag);

        uint32_t sw_if_index = ~0u;

        ASSERT_EQ(SAI_STATUS_SUCCESS, m_sw->m_tunnel_mgr.get_tunnel_if(nh2, m_vrA, sw_if_index));
        EXPECT_EQ(tunnel, sw_if_index);

        if (l2First)
        {
            ASSERT_EQ(SAI_STATUS_SUCCESS, m_sw->remove(SAI_OBJECT_TYPE_TUNNEL_MAP_ENTRY, sai_serialize_object_id(l2Entry)));
            EXPECT_TRUE(vppMock().deletedVxlanTunnels.empty());
            EXPECT_EQ(1u, vppMock().vxlanTunnels.count(tunnel));

            ASSERT_EQ(SAI_STATUS_SUCCESS, m_sw->remove(SAI_OBJECT_TYPE_NEXT_HOP, sai_serialize_object_id(nh2)));
            EXPECT_EQ(std::vector<uint32_t>{tunnel}, vppMock().deletedVxlanTunnels);
            EXPECT_EQ(0u, vppMock().vxlanTunnels.count(tunnel));

            // the second round starts as the first did, with only the L2VNI
            ASSERT_EQ(SAI_STATUS_SUCCESS, mapL2Vni("10.0.0.2", 4000, 300, l2Entry));
            tunnel = vxlanTunnelTo("10.0.0.2");
            ASSERT_NE(~0u, tunnel);
        }
        else
        {
            ASSERT_EQ(SAI_STATUS_SUCCESS, m_sw->remove(SAI_OBJECT_TYPE_NEXT_HOP, sai_serialize_object_id(nh2)));
            EXPECT_TRUE(vppMock().deletedVxlanTunnels.empty());
            EXPECT_EQ(1u, vppMock().vxlanTunnels.count(tunnel));

            ASSERT_EQ(SAI_STATUS_SUCCESS, m_sw->remove(SAI_OBJECT_TYPE_TUNNEL_MAP_ENTRY, sai_serialize_object_id(l2Entry)));
            EXPECT_EQ(std::vector<uint32_t>{tunnel}, vppMock().deletedVxlanTunnels);
            EXPECT_EQ(0u, vppMock().vxlanTunnels.count(tunnel));
        }
    }
}

/*
 * VPP keys a VXLAN tunnel on its UDP port too. An L2VNI or a next hop made
 * after SAI_SWITCH_ATTR_VXLAN_DEFAULT_PORT changed does not share the tunnel
 * made before with the old port: it gets its own with the new one. Each
 * tunnel keeps the port it was made with, so each goes with its user.
 */
TEST_F(SwitchVppTunnelNexthop, L2AndL3TunnelsMadeAcrossAVxlanPortChangeGoWithTheirUsers)
{
    vppMock().modelVxlanTunnelKeys = true;

    sai_attribute_t port;

    port.id = SAI_SWITCH_ATTR_VXLAN_DEFAULT_PORT;

    for (bool l2Made : {true, false})
    {
        for (bool l2Goes : {true, false})
        {
            SCOPED_TRACE(std::string(l2Made ? "the L2VNI comes first" : "the next hop comes first") +
                         (l2Goes ? ", the L2VNI goes first" : ", the next hop goes first"));

            port.value.u16 = 4789;
            ASSERT_EQ(SAI_STATUS_SUCCESS, m_sw->set(SAI_OBJECT_TYPE_SWITCH, sai_serialize_object_id(m_switchId), &port));

            sai_object_id_t nh;
            sai_object_id_t l2Entry;

            if (l2Made)
            {
                ASSERT_EQ(SAI_STATUS_SUCCESS, mapL2Vni("10.0.0.2", 4000, 300, l2Entry));
            }
            else
            {
                ASSERT_EQ(SAI_STATUS_SUCCESS, createNexthop(4000, nh, REMOTE_ROUTER_MAC));
            }

            const uint32_t first = vxlanTunnelTo("10.0.0.2");

            ASSERT_NE(~0u, first);
            ASSERT_EQ(1u, vppMock().vxlanTunnels.size());
            EXPECT_EQ(4789, vppMock().vxlanTunnels.at(first).port);

            port.value.u16 = 4790;
            ASSERT_EQ(SAI_STATUS_SUCCESS, m_sw->set(SAI_OBJECT_TYPE_SWITCH, sai_serialize_object_id(m_switchId), &port));

            vppMock().calls.clear();
            vppMock().deletedVxlanTunnels.clear();

            if (l2Made)
            {
                ASSERT_EQ(SAI_STATUS_SUCCESS, createNexthop(4000, nh, REMOTE_ROUTER_MAC));
            }
            else
            {
                ASSERT_EQ(SAI_STATUS_SUCCESS, mapL2Vni("10.0.0.2", 4000, 300, l2Entry));
            }
            EXPECT_EQ(1u, vppCallsTo("vpp_vxlan_tunnel_add_del").size());
            ASSERT_EQ(2u, vppMock().vxlanTunnels.size());

            uint32_t second = ~0u;

            for (const auto& t : vppMock().vxlanTunnels)
            {
                if (t.first != first)
                {
                    second = t.first;
                }
            }
            ASSERT_NE(~0u, second);
            EXPECT_EQ(4790, vppMock().vxlanTunnels.at(second).port);

            const uint32_t l2Tunnel = l2Made ? first : second;
            const uint32_t l3Tunnel = l2Made ? second : first;

            if (l2Goes)
            {
                ASSERT_EQ(SAI_STATUS_SUCCESS, m_sw->remove(SAI_OBJECT_TYPE_TUNNEL_MAP_ENTRY, sai_serialize_object_id(l2Entry)));
                EXPECT_EQ(std::vector<uint32_t>{l2Tunnel}, vppMock().deletedVxlanTunnels);
                ASSERT_EQ(SAI_STATUS_SUCCESS, m_sw->remove(SAI_OBJECT_TYPE_NEXT_HOP, sai_serialize_object_id(nh)));
                EXPECT_EQ((std::vector<uint32_t>{l2Tunnel, l3Tunnel}), vppMock().deletedVxlanTunnels);
            }
            else
            {
                ASSERT_EQ(SAI_STATUS_SUCCESS, m_sw->remove(SAI_OBJECT_TYPE_NEXT_HOP, sai_serialize_object_id(nh)));
                EXPECT_EQ(std::vector<uint32_t>{l3Tunnel}, vppMock().deletedVxlanTunnels);
                ASSERT_EQ(SAI_STATUS_SUCCESS, m_sw->remove(SAI_OBJECT_TYPE_TUNNEL_MAP_ENTRY, sai_serialize_object_id(l2Entry)));
                EXPECT_EQ((std::vector<uint32_t>{l3Tunnel, l2Tunnel}), vppMock().deletedVxlanTunnels);
            }
            EXPECT_TRUE(vppMock().vxlanTunnels.empty());
            EXPECT_TRUE(vppMock().vxlanTunnelKeys.empty());
        }
    }
}

TEST_F(SwitchVppTunnelNexthop, L3NexthopKeepsTheTunnelItSharedWithAnUnmappedL2Vni)
{
    vppMock().modelVxlanTunnelKeys = true;

    sai_object_id_t nh;
    uint32_t tunnel = nexthopOfUnmappedL3Vni(4000, REMOTE_ROUTER_MAC, nh);
    sai_object_id_t l2Entry;

    ASSERT_EQ(SAI_STATUS_SUCCESS, mapL2Vni("10.0.0.2", 4000, 300, l2Entry));

    vppMock().calls.clear();
    vppMock().deletedVxlanTunnels.clear();

    ASSERT_EQ(SAI_STATUS_SUCCESS, m_sw->remove(SAI_OBJECT_TYPE_TUNNEL_MAP_ENTRY, sai_serialize_object_id(l2Entry)));
    EXPECT_TRUE(vppMock().deletedVxlanTunnels.empty());

    auto bridging = bridgingOf(tunnel);

    ASSERT_EQ(1u, bridging.size());
    EXPECT_EQ(300u, bridging[0].id);
    EXPECT_FALSE(bridging[0].flag);

    ASSERT_EQ(SAI_STATUS_SUCCESS, m_sw->remove(SAI_OBJECT_TYPE_NEXT_HOP, sai_serialize_object_id(nh)));
    EXPECT_EQ(std::vector<uint32_t>{tunnel}, vppMock().deletedVxlanTunnels);
}

/*
 * A tunnel is in one bridge domain at most, and decapsulating into a VRF
 * takes one: an L3VNI tunnel that does that cannot carry a VLAN as well.
 */
TEST_F(SwitchVppTunnelNexthop, L2VniCannotShareTheTunnelOfAnL3NexthopThatDecapsulates)
{
    vppMock().modelVxlanTunnelKeys = true;

    sai_object_id_t nh;

    ASSERT_EQ(SAI_STATUS_SUCCESS, createNexthop(2000, nh, REMOTE_ROUTER_MAC));
    ASSERT_EQ(SAI_STATUS_SUCCESS, createDecapMapEntry(m_vrB, 2000));

    uint32_t tunnel = vxlanTunnelTo("10.0.0.2");

    ASSERT_NE(~0u, tunnel);

    vppMock().calls.clear();
    vppMock().deletedVxlanTunnels.clear();

    sai_object_id_t l2Entry;

    EXPECT_EQ(SAI_STATUS_NOT_SUPPORTED, mapL2Vni("10.0.0.2", 2000, 300, l2Entry));
    EXPECT_TRUE(bridgingOf(tunnel).empty());
    EXPECT_TRUE(vppMock().deletedVxlanTunnels.empty());
    EXPECT_TRUE(vppMock().vxlanTunnels.at(tunnel).decapAny);
}

/*
 * Nor can a VRF map arriving later take a tunnel out of its VLAN. Once the
 * VLAN lets go of the tunnel, the next hop takes up the decap into the VRF.
 */
TEST_F(SwitchVppTunnelNexthop, VrfMapLeavesATunnelSharedWithAnL2VniInItsVlan)
{
    vppMock().modelVxlanTunnelKeys = true;

    sai_object_id_t nh;
    uint32_t tunnel = nexthopOfUnmappedL3Vni(4000, REMOTE_ROUTER_MAC, nh);
    sai_object_id_t l2Entry;

    ASSERT_EQ(SAI_STATUS_SUCCESS, mapL2Vni("10.0.0.2", 4000, 300, l2Entry));

    vppMock().calls.clear();
    vppMock().deletedVxlanTunnels.clear();

    EXPECT_EQ(SAI_STATUS_SUCCESS, createDecapMapEntry(m_vrB, 4000));
    EXPECT_EQ(0, std::count(vppMock().deletedVxlanTunnels.begin(),
                            vppMock().deletedVxlanTunnels.end(), tunnel));
    EXPECT_FALSE(vppMock().vxlanTunnels.at(tunnel).decapAny);
    EXPECT_TRUE(bridgingOf(tunnel).empty());

    vppMock().calls.clear();
    vppMock().deletedVxlanTunnels.clear();

    ASSERT_EQ(SAI_STATUS_SUCCESS, m_sw->remove(SAI_OBJECT_TYPE_TUNNEL_MAP_ENTRY, sai_serialize_object_id(l2Entry)));

    // the P2MP next hop's tunnel is recreated to decapsulate from any source
    EXPECT_EQ(std::vector<uint32_t>{tunnel}, vppMock().deletedVxlanTunnels);

    uint32_t vrfTunnel = vxlanTunnelTo("10.0.0.2");

    ASSERT_NE(~0u, vrfTunnel);
    EXPECT_TRUE(vppMock().vxlanTunnels.at(vrfTunnel).decapAny);
    EXPECT_EQ(vrfTunnel, vppMock().vxlanDecapLookup("10.0.0.1", "10.0.0.2", 4000));
    EXPECT_EQ(vrfTunnel, vppMock().vxlanDecapLookup("10.0.0.1", "10.0.0.9", 4000));

    uint32_t sw_if_index = ~0u;

    ASSERT_EQ(SAI_STATUS_SUCCESS, m_sw->m_tunnel_mgr.get_tunnel_if(nh, m_vrB, sw_if_index));
    EXPECT_EQ(vrfTunnel, sw_if_index);

    // and joins the bridge domain of a BVI in the VRF
    auto bvis = vppCallsTo("create_bvi_interface");

    ASSERT_EQ(1u, bvis.size());

    auto bridging = bridgingOf(vrfTunnel);

    ASSERT_EQ(1u, bridging.size());
    EXPECT_EQ(bvis[0].id, bridging[0].id);
    EXPECT_TRUE(bridging[0].flag);

    vppMock().calls.clear();
    vppMock().deletedVxlanTunnels.clear();

    ASSERT_EQ(SAI_STATUS_SUCCESS, m_sw->remove(SAI_OBJECT_TYPE_NEXT_HOP, sai_serialize_object_id(nh)));
    EXPECT_EQ(std::vector<uint32_t>{vrfTunnel}, vppMock().deletedVxlanTunnels);
    EXPECT_EQ(1u, vppCallsTo("delete_bvi_interface").size());
}

// Nor can a next hop that decapsulates into the VRF of the VNI.
TEST_F(SwitchVppTunnelNexthop, VrfNexthopCannotTakeATunnelSharedWithAnL2Vni)
{
    vppMock().modelVxlanTunnelKeys = true;

    sai_object_id_t nh;
    uint32_t tunnel = nexthopOfUnmappedL3Vni(4000, REMOTE_ROUTER_MAC, nh);
    sai_object_id_t l2Entry;

    ASSERT_EQ(SAI_STATUS_SUCCESS, mapL2Vni("10.0.0.2", 4000, 300, l2Entry));
    ASSERT_EQ(SAI_STATUS_SUCCESS, createDecapMapEntry(m_vrB, 4000));

    vppMock().calls.clear();
    vppMock().deletedVxlanTunnels.clear();

    // through the P2MP VTEP it would decapsulate from any source, which the
    // tunnel was not created to do
    sai_object_id_t nh2;

    EXPECT_EQ(SAI_STATUS_NOT_SUPPORTED, createNexthop(4000, nh2, REMOTE_ROUTER_MAC));

    // through a P2P tunnel to the VTEP it would take the tunnel out of its VLAN
    auto p2p = m_mgr->allocateNewObjectId(SAI_OBJECT_TYPE_TUNNEL, m_switchId);
    sai_attribute_t tattrs[6];

    tattrs[0].id = SAI_TUNNEL_ATTR_TYPE;
    tattrs[0].value.s32 = SAI_TUNNEL_TYPE_VXLAN;
    tattrs[1].id = SAI_TUNNEL_ATTR_ENCAP_SRC_IP;
    tattrs[1].value.ipaddr = ipv4("10.0.0.1");
    tattrs[2].id = SAI_TUNNEL_ATTR_PEER_MODE;
    tattrs[2].value.s32 = SAI_TUNNEL_PEER_MODE_P2P;
    tattrs[3].id = SAI_TUNNEL_ATTR_ENCAP_DST_IP;
    tattrs[3].value.ipaddr = ipv4("10.0.0.2");
    tattrs[4].id = SAI_TUNNEL_ATTR_ENCAP_MAPPERS;
    tattrs[4].value.objlist.count = 1;
    tattrs[4].value.objlist.list = &m_encapMap;
    tattrs[5].id = SAI_TUNNEL_ATTR_DECAP_MAPPERS;
    tattrs[5].value.objlist.count = 1;
    tattrs[5].value.objlist.list = &m_decapMap;

    ASSERT_EQ(SAI_STATUS_SUCCESS,
            m_sw->create_internal(SAI_OBJECT_TYPE_TUNNEL, sai_serialize_object_id(p2p), m_switchId, 6, tattrs));

    auto nh3 = m_mgr->allocateNewObjectId(SAI_OBJECT_TYPE_NEXT_HOP, m_switchId);
    sai_attribute_t attrs[4];

    attrs[0].id = SAI_NEXT_HOP_ATTR_TYPE;
    attrs[0].value.s32 = SAI_NEXT_HOP_TYPE_TUNNEL_ENCAP;
    attrs[1].id = SAI_NEXT_HOP_ATTR_IP;
    attrs[1].value.ipaddr = ipv4("10.0.0.2");
    attrs[2].id = SAI_NEXT_HOP_ATTR_TUNNEL_ID;
    attrs[2].value.oid = p2p;
    attrs[3].id = SAI_NEXT_HOP_ATTR_TUNNEL_VNI;
    attrs[3].value.u32 = 4000;

    EXPECT_EQ(SAI_STATUS_FAILURE,
            m_sw->create(SAI_OBJECT_TYPE_NEXT_HOP, sai_serialize_object_id(nh3), m_switchId, 4, attrs));

    EXPECT_FALSE(vppMock().vxlanTunnels.at(tunnel).decapAny);
    EXPECT_TRUE(bridgingOf(tunnel).empty());
    EXPECT_TRUE(vppMock().deletedVxlanTunnels.empty());
}

/*
 * Next hops that only send keep the tunnel when the last one that
 * decapsulates goes. The tunnel loses its decap_any with the decap, so an
 * L2VNI can take it, and gets it back with the next decap.
 */
TEST_F(SwitchVppTunnelNexthop, TunnelLosesDecapAnyWithItsLastDecap)
{
    vppMock().modelVxlanTunnelKeys = true;

    ASSERT_EQ(SAI_STATUS_SUCCESS, createDecapMapEntry(m_vrB, 2000));

    sai_object_id_t decapNh;

    ASSERT_EQ(SAI_STATUS_SUCCESS, createNexthop(2000, decapNh, REMOTE_ROUTER_MAC));

    uint32_t tunnel = vxlanTunnelTo("10.0.0.2");

    ASSERT_NE(~0u, tunnel);
    ASSERT_TRUE(vppMock().vxlanTunnels.at(tunnel).decapAny);

    sai_object_id_t sendNh;

    ASSERT_EQ(SAI_STATUS_SUCCESS, createNexthop(2000, sendNh, REMOTE_ROUTER_MAC, createUnmappedTunnel()));

    for (int round = 0; round < 2; round++)
    {
        SCOPED_TRACE(round);

        vppMock().calls.clear();
        vppMock().deletedVxlanTunnels.clear();

        ASSERT_EQ(SAI_STATUS_SUCCESS, m_sw->remove(SAI_OBJECT_TYPE_NEXT_HOP, sai_serialize_object_id(decapNh)));
        EXPECT_EQ(1u, vppCallsTo("delete_bvi_interface").size());
        EXPECT_EQ(std::vector<uint32_t>{tunnel}, vppMock().deletedVxlanTunnels);

        tunnel = vxlanTunnelTo("10.0.0.2");

        ASSERT_NE(~0u, tunnel);
        EXPECT_FALSE(vppMock().vxlanTunnels.at(tunnel).decapAny);

        uint32_t sw_if_index = ~0u;

        ASSERT_EQ(SAI_STATUS_SUCCESS, m_sw->m_tunnel_mgr.get_tunnel_if(sendNh, m_vrA, sw_if_index));
        EXPECT_EQ(tunnel, sw_if_index);

        if (round == 1)
        {
            break;
        }

        vppMock().calls.clear();
        vppMock().deletedVxlanTunnels.clear();

        ASSERT_EQ(SAI_STATUS_SUCCESS, createNexthop(2000, decapNh, REMOTE_ROUTER_MAC));
        EXPECT_EQ(std::vector<uint32_t>{tunnel}, vppMock().deletedVxlanTunnels);
        EXPECT_EQ(1u, vppCallsTo("create_bvi_interface").size());

        tunnel = vxlanTunnelTo("10.0.0.2");

        ASSERT_NE(~0u, tunnel);
        EXPECT_TRUE(vppMock().vxlanTunnels.at(tunnel).decapAny);
        EXPECT_EQ(tunnel, vppMock().vxlanDecapLookup("10.0.0.1", "10.0.0.2", 2000));

        ASSERT_EQ(SAI_STATUS_SUCCESS, m_sw->m_tunnel_mgr.get_tunnel_if(sendNh, m_vrA, sw_if_index));
        EXPECT_EQ(tunnel, sw_if_index);
    }

    vppMock().calls.clear();
    vppMock().deletedVxlanTunnels.clear();

    sai_object_id_t l2Entry;

    ASSERT_EQ(SAI_STATUS_SUCCESS, mapL2Vni("10.0.0.2", 2000, 300, l2Entry));
    EXPECT_TRUE(vppCallsTo("vpp_vxlan_tunnel_add_del").empty());

    auto bridging = bridgingOf(tunnel);

    ASSERT_EQ(1u, bridging.size());
    EXPECT_EQ(300u, bridging[0].id);
    EXPECT_TRUE(bridging[0].flag);
}

TEST_F(SwitchVppTunnelNexthop, LateTunnelMapEntryRebindsDirectAndEcmpRoutesToRecreatedTunnel)
{
    sai_object_id_t nh;

    ASSERT_EQ(SAI_STATUS_SUCCESS, createNexthop(4000, nh, REMOTE_ROUTER_MAC));

    uint32_t initial_sw_if = 0;

    ASSERT_EQ(SAI_STATUS_SUCCESS, m_sw->m_tunnel_mgr.get_tunnel_if(nh, m_vrA, initial_sw_if));
    ASSERT_FALSE(g_vxlanTunnelDecapAny.at(initial_sw_if));

    std::string directRoute = createIpv4Route(m_vrA, "192.0.2.0", "255.255.255.0", nh);

    sai_object_id_t nhg = m_mgr->allocateNewObjectId(SAI_OBJECT_TYPE_NEXT_HOP_GROUP, m_switchId);
    sai_attribute_t nhgAttr;

    nhgAttr.id = SAI_NEXT_HOP_GROUP_ATTR_TYPE;
    nhgAttr.value.s32 = SAI_NEXT_HOP_GROUP_TYPE_DYNAMIC_UNORDERED_ECMP;
    ASSERT_EQ(SAI_STATUS_SUCCESS,
            m_sw->create(SAI_OBJECT_TYPE_NEXT_HOP_GROUP, sai_serialize_object_id(nhg), m_switchId, 1, &nhgAttr));

    sai_object_id_t nhgMbr = m_mgr->allocateNewObjectId(SAI_OBJECT_TYPE_NEXT_HOP_GROUP_MEMBER, m_switchId);
    sai_attribute_t mbrAttrs[2];

    mbrAttrs[0].id = SAI_NEXT_HOP_GROUP_MEMBER_ATTR_NEXT_HOP_GROUP_ID;
    mbrAttrs[0].value.oid = nhg;
    mbrAttrs[1].id = SAI_NEXT_HOP_GROUP_MEMBER_ATTR_NEXT_HOP_ID;
    mbrAttrs[1].value.oid = nh;
    ASSERT_EQ(SAI_STATUS_SUCCESS,
            m_sw->create(SAI_OBJECT_TYPE_NEXT_HOP_GROUP_MEMBER, sai_serialize_object_id(nhgMbr), m_switchId, 2, mbrAttrs));

    std::string ecmpRoute = createIpv4Route(m_vrA, "198.51.100.0", "255.255.255.0", nhg);

    uint32_t tableA = tableOf(m_vrA);
    const auto directKey = std::make_pair(tableA, std::string("192.0.2.0/24"));
    const auto ecmpKey = std::make_pair(tableA, std::string("198.51.100.0/24"));

    EXPECT_EQ((std::vector<uint32_t>{initial_sw_if}), vppMock().fibRoutePaths.at(directKey));
    EXPECT_EQ((std::vector<uint32_t>{initial_sw_if}), vppMock().fibRoutePaths.at(ecmpKey));

    sai_object_id_t mapEntry = createEncapMapEntry(m_vrB, 4000);

    uint32_t recreated_sw_if = 0;

    ASSERT_EQ(SAI_STATUS_SUCCESS, m_sw->m_tunnel_mgr.get_tunnel_if(nh, m_vrA, recreated_sw_if));
    EXPECT_NE(initial_sw_if, recreated_sw_if);
    EXPECT_TRUE(g_vxlanTunnelDecapAny.at(recreated_sw_if));
    EXPECT_EQ((std::vector<uint32_t>{recreated_sw_if}), vppMock().fibRoutePaths.at(directKey));
    EXPECT_EQ((std::vector<uint32_t>{recreated_sw_if}), vppMock().fibRoutePaths.at(ecmpKey));

    ASSERT_EQ(SAI_STATUS_SUCCESS, m_sw->remove(SAI_OBJECT_TYPE_TUNNEL_MAP_ENTRY, sai_serialize_object_id(mapEntry)));

    uint32_t reverted_sw_if = 0;

    ASSERT_EQ(SAI_STATUS_SUCCESS, m_sw->m_tunnel_mgr.get_tunnel_if(nh, m_vrA, reverted_sw_if));
    EXPECT_NE(recreated_sw_if, reverted_sw_if);
    EXPECT_FALSE(g_vxlanTunnelDecapAny.at(reverted_sw_if));
    EXPECT_EQ((std::vector<uint32_t>{reverted_sw_if}), vppMock().fibRoutePaths.at(directKey));
    EXPECT_EQ((std::vector<uint32_t>{reverted_sw_if}), vppMock().fibRoutePaths.at(ecmpKey));

    ASSERT_EQ(SAI_STATUS_SUCCESS, m_sw->remove(SAI_OBJECT_TYPE_ROUTE_ENTRY, directRoute));
    ASSERT_EQ(SAI_STATUS_SUCCESS, m_sw->remove(SAI_OBJECT_TYPE_ROUTE_ENTRY, ecmpRoute));
    EXPECT_EQ(0u, vppMock().fibRoutePaths.count(directKey));
    EXPECT_EQ(0u, vppMock().fibRoutePaths.count(ecmpKey));
}

/*
 * Recreating a shared tunnel for a late VNI mapping, and again for its
 * removal, gives each next hop sharing it its own inner destination MAC
 * back, whichever next hop the recreate goes through.
 */
TEST_F(SwitchVppTunnelNexthop, RecreatedSharedTunnelKeepsEachNexthopInnerMac)
{
    const uint8_t OTHER_ROUTER_MAC[6] = { 0x22, 0x36, 0x29, 0xc2, 0x14, 0xf2 };

    sai_object_id_t first;
    sai_object_id_t last;

    ASSERT_EQ(SAI_STATUS_SUCCESS, createNexthop(4000, first, OTHER_ROUTER_MAC));
    ASSERT_EQ(SAI_STATUS_SUCCESS, createNexthop(4000, last, REMOTE_ROUTER_MAC));

    auto expectActiveMac = [&]()
    {
        std::multiset<std::string> added;

        for (const auto& call : vppCallsTo("ip4_nbr_add_del"))
        {
            if (call.flag)
            {
                added.insert(call.name);
            }
        }

        EXPECT_EQ((std::multiset<std::string>{"22:36:29:c2:14:f1", "22:36:29:c2:14:f2"}), added);
    };

    uint32_t tunnel = 0;

    ASSERT_EQ(SAI_STATUS_SUCCESS, m_sw->m_tunnel_mgr.get_tunnel_if(last, m_vrA, tunnel));
    ASSERT_FALSE(g_vxlanTunnelDecapAny.at(tunnel));

    vppMock().calls.clear();

    sai_object_id_t mapEntry = createEncapMapEntry(m_vrB, 4000);

    ASSERT_EQ(SAI_STATUS_SUCCESS, m_sw->m_tunnel_mgr.get_tunnel_if(last, m_vrA, tunnel));
    ASSERT_TRUE(g_vxlanTunnelDecapAny.at(tunnel));
    expectActiveMac();

    vppMock().calls.clear();

    ASSERT_EQ(SAI_STATUS_SUCCESS, m_sw->remove(SAI_OBJECT_TYPE_TUNNEL_MAP_ENTRY, sai_serialize_object_id(mapEntry)));
    ASSERT_EQ(SAI_STATUS_SUCCESS, m_sw->m_tunnel_mgr.get_tunnel_if(last, m_vrA, tunnel));
    ASSERT_FALSE(g_vxlanTunnelDecapAny.at(tunnel));
    expectActiveMac();
}

/*
 * A mapping that would make a next hop through another tunnel decapsulate the
 * VNI of a tunnel it shares into another VRF fails, and leaves the tunnel
 * decapsulating into the first VRF.
 */
TEST_F(SwitchVppTunnelNexthop, LateDecapIntoAnotherVrfOfASharedTunnelFails)
{
    auto otherMap = createMap(SAI_TUNNEL_MAP_TYPE_VIRTUAL_ROUTER_ID_TO_VNI);

    sai_object_id_t nhA;
    sai_object_id_t nhB;

    ASSERT_EQ(SAI_STATUS_SUCCESS, createNexthop(4000, nhA, REMOTE_ROUTER_MAC));
    ASSERT_EQ(SAI_STATUS_SUCCESS, createNexthop(4000, nhB, REMOTE_ROUTER_MAC, createTunnelWithEncapMap(otherMap)));

    createEncapMapEntry(m_vrA, 4000);
    uint32_t tunnel = 0;

    ASSERT_EQ(SAI_STATUS_SUCCESS, m_sw->m_tunnel_mgr.get_tunnel_if(nhA, m_vrA, tunnel));
    ASSERT_TRUE(g_vxlanTunnelDecapAny.at(tunnel));

    vppMock().calls.clear();

    createEncapMapEntry(m_vrB, 4000, otherMap, SAI_STATUS_FAILURE);

    EXPECT_TRUE(vppCallsTo("create_bvi_interface").empty());
    EXPECT_TRUE(vppCallsTo("vpp_vxlan_tunnel_add_del").empty());

    uint32_t after = 0;

    ASSERT_EQ(SAI_STATUS_SUCCESS, m_sw->m_tunnel_mgr.get_tunnel_if(nhA, m_vrA, after));
    EXPECT_EQ(tunnel, after);
    EXPECT_TRUE(g_vxlanTunnelDecapAny.at(after));
}

TEST_F(SwitchVppTunnelNexthop, P2pTunnelKeepsSourceCheckWhenMapEntryArrivesLate)
{
    sai_object_id_t p2pTunnel = m_mgr->allocateNewObjectId(SAI_OBJECT_TYPE_TUNNEL, m_switchId);
    sai_attribute_t tattrs[6];

    tattrs[0].id = SAI_TUNNEL_ATTR_TYPE;
    tattrs[0].value.s32 = SAI_TUNNEL_TYPE_VXLAN;
    tattrs[1].id = SAI_TUNNEL_ATTR_PEER_MODE;
    tattrs[1].value.s32 = SAI_TUNNEL_PEER_MODE_P2P;
    tattrs[2].id = SAI_TUNNEL_ATTR_ENCAP_SRC_IP;
    tattrs[2].value.ipaddr = ipv4("10.0.0.1");
    tattrs[3].id = SAI_TUNNEL_ATTR_ENCAP_DST_IP;
    tattrs[3].value.ipaddr = ipv4("10.0.0.3");
    tattrs[4].id = SAI_TUNNEL_ATTR_ENCAP_MAPPERS;
    tattrs[4].value.objlist.count = 1;
    tattrs[4].value.objlist.list = &m_encapMap;
    tattrs[5].id = SAI_TUNNEL_ATTR_DECAP_MAPPERS;
    tattrs[5].value.objlist.count = 1;
    tattrs[5].value.objlist.list = &m_decapMap;

    ASSERT_EQ(SAI_STATUS_SUCCESS,
            m_sw->create_internal(SAI_OBJECT_TYPE_TUNNEL, sai_serialize_object_id(p2pTunnel), m_switchId, 6, tattrs));

    sai_object_id_t nh = m_mgr->allocateNewObjectId(SAI_OBJECT_TYPE_NEXT_HOP, m_switchId);
    sai_attribute_t nhAttrs[5];

    nhAttrs[0].id = SAI_NEXT_HOP_ATTR_TYPE;
    nhAttrs[0].value.s32 = SAI_NEXT_HOP_TYPE_TUNNEL_ENCAP;
    nhAttrs[1].id = SAI_NEXT_HOP_ATTR_IP;
    nhAttrs[1].value.ipaddr = ipv4("10.0.0.3");
    nhAttrs[2].id = SAI_NEXT_HOP_ATTR_TUNNEL_ID;
    nhAttrs[2].value.oid = p2pTunnel;
    nhAttrs[3].id = SAI_NEXT_HOP_ATTR_TUNNEL_VNI;
    nhAttrs[3].value.u32 = 4000;
    nhAttrs[4].id = SAI_NEXT_HOP_ATTR_TUNNEL_MAC;
    memcpy(nhAttrs[4].value.mac, REMOTE_ROUTER_MAC, sizeof(sai_mac_t));

    ASSERT_EQ(SAI_STATUS_SUCCESS,
            m_sw->create(SAI_OBJECT_TYPE_NEXT_HOP, sai_serialize_object_id(nh), m_switchId, 5, nhAttrs));

    uint32_t sw_if_index = 0;

    ASSERT_EQ(SAI_STATUS_SUCCESS, m_sw->m_tunnel_mgr.get_tunnel_if(nh, m_vrA, sw_if_index));
    EXPECT_FALSE(g_vxlanTunnelDecapAny.at(sw_if_index));

    vppMock().calls.clear();

    createEncapMapEntry(m_vrB, 4000);

    EXPECT_EQ(1u, vppCallsTo("create_bvi_interface").size());
    EXPECT_TRUE(vppCallsTo("vpp_vxlan_tunnel_add_del").empty());
    EXPECT_FALSE(g_vxlanTunnelDecapAny.at(sw_if_index));
}

TEST_F(SwitchVppTunnelNexthop, DecapBviAndTunnelUseL3VniSviMacIgnoringL2VniAndNumberedSvis)
{
    const uint8_t sagMac[6] = { 0x00, 0x00, 0x5e, 0x00, 0x01, 0x01 };
    const uint8_t numberedMac[6] = { 0x02, 0x00, 0x11, 0x22, 0x33, 0x44 };
    const uint8_t l3vniMac[6] = { 0x02, 0x00, 0xc0, 0xa8, 0x65, 0x0d };

    // An L2VNI VLAN RIF mapped in VNI_TO_VLAN_ID must be ignored.
    sai_object_id_t l2Map = createMap(SAI_TUNNEL_MAP_TYPE_VNI_TO_VLAN_ID);
    sai_object_id_t l2Entry = m_mgr->allocateNewObjectId(SAI_OBJECT_TYPE_TUNNEL_MAP_ENTRY, m_switchId);
    sai_attribute_t l2Attrs[4]{};
    l2Attrs[0].id = SAI_TUNNEL_MAP_ENTRY_ATTR_TUNNEL_MAP_TYPE;
    l2Attrs[0].value.s32 = SAI_TUNNEL_MAP_TYPE_VNI_TO_VLAN_ID;
    l2Attrs[1].id = SAI_TUNNEL_MAP_ENTRY_ATTR_TUNNEL_MAP;
    l2Attrs[1].value.oid = l2Map;
    l2Attrs[2].id = SAI_TUNNEL_MAP_ENTRY_ATTR_VNI_ID_KEY;
    l2Attrs[2].value.u32 = 100100;
    l2Attrs[3].id = SAI_TUNNEL_MAP_ENTRY_ATTR_VLAN_ID_VALUE;
    l2Attrs[3].value.u16 = 100;
    ASSERT_EQ(SAI_STATUS_SUCCESS,
            m_sw->create_internal(SAI_OBJECT_TYPE_TUNNEL_MAP_ENTRY, sai_serialize_object_id(l2Entry), m_switchId, 4, l2Attrs));
    ASSERT_EQ(SAI_STATUS_SUCCESS, createVlanRif(m_vrB, 100, sagMac));

    // A numbered customer VLAN RIF (carrying a connected route) must also be ignored.
    sai_object_id_t numberedRif = SAI_NULL_OBJECT_ID;
    ASSERT_EQ(SAI_STATUS_SUCCESS, createVlanRif(m_vrB, 200, numberedMac, &numberedRif));
    sai_route_entry_t connRoute{};
    connRoute.switch_id = m_switchId;
    connRoute.vr_id = m_vrB;
    connRoute.destination.addr_family = SAI_IP_ADDR_FAMILY_IPV4;
    ASSERT_EQ(1, inet_pton(AF_INET, "10.200.0.0", &connRoute.destination.addr.ip4));
    ASSERT_EQ(1, inet_pton(AF_INET, "255.255.255.0", &connRoute.destination.mask.ip4));
    sai_attribute_t routeAttr{};
    routeAttr.id = SAI_ROUTE_ENTRY_ATTR_NEXT_HOP_ID;
    routeAttr.value.oid = numberedRif;
    ASSERT_EQ(SAI_STATUS_SUCCESS,
            m_sw->create_internal(SAI_OBJECT_TYPE_ROUTE_ENTRY, sai_serialize_route_entry(connRoute), m_switchId, 1, &routeAttr));

    // The unnumbered L3VNI VLAN RIF owns the VRF's EVPN router MAC.
    ASSERT_EQ(SAI_STATUS_SUCCESS, createVlanRif(m_vrB, 3000, l3vniMac));

    vppMock().calls.clear();

    sai_object_id_t nh = SAI_NULL_OBJECT_ID;
    ASSERT_EQ(SAI_STATUS_SUCCESS, createNexthop(2000, nh, REMOTE_ROUTER_MAC));

    auto setMacs = vppCallsTo("sw_interface_set_mac_by_index");
    ASSERT_EQ(1u, setMacs.size());
    EXPECT_EQ("02:00:c0:a8:65:0d", setMacs[0].name);

    auto bvis = vppCallsTo("create_bvi_interface");
    ASSERT_EQ(1u, bvis.size());
    EXPECT_EQ("02:00:c0:a8:65:0d", bvis[0].name);

    vppMock().calls.clear();

    ASSERT_EQ(SAI_STATUS_SUCCESS, createDecapMapEntry(m_vrB, 2000));
    auto termBvis = vppCallsTo("create_bvi_interface");
    ASSERT_EQ(1u, termBvis.size());
    EXPECT_EQ("02:00:c0:a8:65:0d", termBvis[0].name);
}

/*
 * The default VRF has no SAI_VIRTUAL_ROUTER_ATTR_SRC_MAC_ADDRESS, so the
 * lowest unnumbered SVI decides the decap BVI's own MAC, even one with no IP
 * at all. The BVI accepts every other router MAC of the VRF as a secondary
 * MAC with a BVI L2FIB entry, like an ASIC my-MAC table, so the L3VNI SVI's
 * MAC still reaches L3, and follows that SVI's MAC changes and removal.
 */
TEST_F(SwitchVppTunnelNexthop, DecapBviAcceptsEveryRouterMacOfTheDefaultVrf)
{
    const uint8_t noIpSviMac[6] = { 0x02, 0x00, 0x0a, 0x0a, 0x0a, 0x01 };
    const uint8_t l3vniSviMac[6] = { 0x02, 0x00, 0x0b, 0x0b, 0x0b, 0x02 };
    const uint8_t newL3vniSviMac[6] = { 0x02, 0x00, 0x0b, 0x0b, 0x0b, 0x03 };

    addEncapMapEntry(m_defaultVr, 5000);
    ASSERT_EQ(SAI_STATUS_SUCCESS, createVlanRif(m_defaultVr, 100, noIpSviMac));
    sai_object_id_t l3vniRif = SAI_NULL_OBJECT_ID;
    ASSERT_EQ(SAI_STATUS_SUCCESS, createVlanRif(m_defaultVr, 3000, l3vniSviMac, &l3vniRif));

    vppMock().calls.clear();

    sai_object_id_t nh = SAI_NULL_OBJECT_ID;
    ASSERT_EQ(SAI_STATUS_SUCCESS, createNexthop(5000, nh, REMOTE_ROUTER_MAC));

    auto bvis = vppCallsTo("create_bvi_interface");
    ASSERT_EQ(1u, bvis.size());
    EXPECT_EQ("02:00:0a:0a:0a:01", bvis[0].name);
    const std::string bvi = "bvi" + std::to_string(bvis[0].id);
    const std::string bd = " bd " + std::to_string(bvis[0].id);

    auto& secondaries = vppMock().secondaryMacs[bvi];
    auto& fib = vppMock().bviFibEntries[bvi];
    for (const char* mac : { "02:00:0b:0b:0b:02", "22:fd:e1:99:49:9e", "00:00:00:00:00:01" })
    {
        EXPECT_EQ(1u, secondaries.count(mac)) << mac;
        EXPECT_EQ(1u, fib.count(std::string(mac) + bd)) << mac;
    }
    EXPECT_EQ(0u, secondaries.count("02:00:0a:0a:0a:01"));
    EXPECT_EQ(0u, fib.count("02:00:0a:0a:0a:01" + bd));

    // The L3VNI SVI's MAC changes: the BVI accepts the new one instead
    sai_attribute_t macAttr{};
    macAttr.id = SAI_ROUTER_INTERFACE_ATTR_SRC_MAC_ADDRESS;
    memcpy(macAttr.value.mac, newL3vniSviMac, sizeof(sai_mac_t));
    ASSERT_EQ(SAI_STATUS_SUCCESS,
            m_sw->set(SAI_OBJECT_TYPE_ROUTER_INTERFACE, sai_serialize_object_id(l3vniRif), &macAttr));

    EXPECT_EQ(0u, secondaries.count("02:00:0b:0b:0b:02"));
    EXPECT_EQ(0u, fib.count("02:00:0b:0b:0b:02" + bd));
    EXPECT_EQ(1u, secondaries.count("02:00:0b:0b:0b:03"));
    EXPECT_EQ(1u, fib.count("02:00:0b:0b:0b:03" + bd));

    // The L3VNI SVI goes: so does its MAC
    ASSERT_EQ(SAI_STATUS_SUCCESS, m_sw->remove(SAI_OBJECT_TYPE_ROUTER_INTERFACE, sai_serialize_object_id(l3vniRif)));

    EXPECT_EQ(0u, secondaries.count("02:00:0b:0b:0b:03"));
    EXPECT_EQ(0u, fib.count("02:00:0b:0b:0b:03" + bd));
    EXPECT_EQ(1u, secondaries.count("22:fd:e1:99:49:9e"));

    // Tearing the decap down deletes the secondaries before the BVI: VPP
    // only removes the primary MAC's L2FIB entry when a BVI leaves its
    // bridge domain
    vppMock().calls.clear();
    ASSERT_EQ(SAI_STATUS_SUCCESS, m_sw->remove(SAI_OBJECT_TYPE_NEXT_HOP, sai_serialize_object_id(nh)));

    const auto& calls = vppMock().calls;
    size_t bviDelete = calls.size();
    size_t lastSecondaryDelete = 0;
    size_t secondaryDeletes = 0;
    for (size_t i = 0; i < calls.size(); i++)
    {
        if (calls[i].api == "delete_bvi_interface" && calls[i].name == bvi && bviDelete == calls.size())
        {
            bviDelete = i;
        }
        if ((calls[i].api == "l2fib_add_del_bvi" || calls[i].api == "sw_interface_add_del_mac_address") &&
            calls[i].name.compare(0, bvi.size() + 1, bvi + " ") == 0)
        {
            EXPECT_FALSE(calls[i].flag);
            lastSecondaryDelete = i;
            secondaryDeletes++;
        }
    }
    ASSERT_NE(calls.size(), bviDelete);
    EXPECT_GT(secondaryDeletes, 0u);
    EXPECT_LT(lastSecondaryDelete, bviDelete);
    EXPECT_TRUE(secondaries.empty());
    EXPECT_TRUE(fib.empty());
}

/*
 * A secondary MAC that becomes the BVI's own MAC leaves the secondaries
 * before the primary changes, since its BVI L2FIB entry has the same key as
 * the primary's. The old primary becomes a secondary after.
 */
TEST_F(SwitchVppTunnelNexthop, DecapBviSwapsPrimaryAndSecondaryRouterMacsWithoutCollision)
{
    const uint8_t sviMac[6] = { 0x02, 0x00, 0xc0, 0xa8, 0x67, 0x01 };
    const uint8_t otherSviMac[6] = { 0x02, 0x00, 0xc0, 0xa8, 0x67, 0x02 };

    ASSERT_EQ(SAI_STATUS_SUCCESS, createVlanRif(m_vrB, 3000, sviMac));
    ASSERT_EQ(SAI_STATUS_SUCCESS, createVlanRif(m_vrB, 3001, otherSviMac));

    sai_object_id_t nh = SAI_NULL_OBJECT_ID;
    ASSERT_EQ(SAI_STATUS_SUCCESS, createNexthop(2000, nh, REMOTE_ROUTER_MAC));

    auto bvis = vppCallsTo("create_bvi_interface");
    ASSERT_EQ(3u, bvis.size()); // Vlan3000, Vlan3001, decap BVI
    EXPECT_EQ("02:00:c0:a8:67:01", bvis[2].name);
    const std::string bvi = "bvi" + std::to_string(bvis[2].id);
    auto& secondaries = vppMock().secondaryMacs[bvi];
    ASSERT_EQ(1u, secondaries.count("02:00:c0:a8:67:02"));

    // The VRF gets its own MAC, the second SVI's
    vppMock().calls.clear();
    sai_attribute_t vrMac{};
    vrMac.id = SAI_VIRTUAL_ROUTER_ATTR_SRC_MAC_ADDRESS;
    memcpy(vrMac.value.mac, otherSviMac, sizeof(sai_mac_t));
    ASSERT_EQ(SAI_STATUS_SUCCESS,
            m_sw->set(SAI_OBJECT_TYPE_VIRTUAL_ROUTER, sai_serialize_object_id(m_vrB), &vrMac));

    const auto& calls = vppMock().calls;
    auto indexOf = [&](const std::string& api, const std::string& name, bool flag) {
        for (size_t i = 0; i < calls.size(); i++)
        {
            if (calls[i].api == api && calls[i].name == name && calls[i].flag == flag)
            {
                return i;
            }
        }
        return calls.size();
    };
    size_t demoteFib = indexOf("l2fib_add_del_bvi", bvi + " 02:00:c0:a8:67:02", false);
    size_t demoteMac = indexOf("sw_interface_add_del_mac_address", bvi + " 02:00:c0:a8:67:02", false);
    size_t setPrimary = indexOf("sw_interface_set_mac", bvi, true);
    size_t addOldMac = indexOf("sw_interface_add_del_mac_address", bvi + " 02:00:c0:a8:67:01", true);
    size_t addOldFib = indexOf("l2fib_add_del_bvi", bvi + " 02:00:c0:a8:67:01", true);

    ASSERT_NE(calls.size(), demoteFib);
    ASSERT_NE(calls.size(), demoteMac);
    ASSERT_NE(calls.size(), setPrimary);
    ASSERT_NE(calls.size(), addOldMac);
    ASSERT_NE(calls.size(), addOldFib);
    EXPECT_LT(demoteFib, setPrimary);
    EXPECT_LT(demoteMac, setPrimary);
    EXPECT_LT(setPrimary, addOldMac);
    EXPECT_LT(addOldMac, addOldFib);

    EXPECT_EQ("02:00:c0:a8:67:02", vppMock().macs.at(bvi));
    EXPECT_EQ(0u, secondaries.count("02:00:c0:a8:67:02"));
    EXPECT_EQ(1u, secondaries.count("02:00:c0:a8:67:01"));
}

/*
 * VPP refusing a secondary MAC's BVI L2FIB entry: the secondary MAC is taken
 * back, the refresh reports the failure, and the next refresh installs it.
 */
TEST_F(SwitchVppTunnelNexthop, DecapBviSecondaryRouterMacL2fibFailureIsUndoneAndRetried)
{
    const uint8_t sviMac[6] = { 0x02, 0x00, 0xc0, 0xa8, 0x68, 0x01 };
    const uint8_t lateSviMac[6] = { 0x02, 0x00, 0xc0, 0xa8, 0x68, 0x02 };

    ASSERT_EQ(SAI_STATUS_SUCCESS, createVlanRif(m_vrB, 3000, sviMac));

    sai_object_id_t nh = SAI_NULL_OBJECT_ID;
    ASSERT_EQ(SAI_STATUS_SUCCESS, createNexthop(2000, nh, REMOTE_ROUTER_MAC));

    auto bvis = vppCallsTo("create_bvi_interface");
    ASSERT_EQ(2u, bvis.size()); // Vlan3000, decap BVI
    const std::string bvi = "bvi" + std::to_string(bvis[1].id);
    const std::string late = bvi + " 02:00:c0:a8:68:02";

    vppMock().calls.clear();
    vppMock().l2fibBviResult = -1;

    // The SVI's own refresh is best effort
    ASSERT_EQ(SAI_STATUS_SUCCESS, createVlanRif(m_vrB, 3001, lateSviMac));

    auto macCalls = vppCallsTo("sw_interface_add_del_mac_address", late);
    ASSERT_EQ(2u, macCalls.size());
    EXPECT_TRUE(macCalls[0].flag);
    EXPECT_FALSE(macCalls[1].flag);
    EXPECT_EQ(0u, vppMock().secondaryMacs[bvi].count("02:00:c0:a8:68:02"));
    EXPECT_EQ(SAI_STATUS_FAILURE, m_sw->m_tunnel_mgr.refresh_l3_vni_router_mac(m_vrB));

    vppMock().calls.clear();
    vppMock().l2fibBviResult = 0;
    EXPECT_EQ(SAI_STATUS_SUCCESS, m_sw->m_tunnel_mgr.refresh_l3_vni_router_mac(m_vrB));

    auto fibCalls = vppCallsTo("l2fib_add_del_bvi", late);
    ASSERT_EQ(1u, fibCalls.size());
    EXPECT_TRUE(fibCalls[0].flag);
    EXPECT_EQ(1u, vppMock().secondaryMacs[bvi].count("02:00:c0:a8:68:02"));
    EXPECT_EQ(1u, vppMock().bviFibEntries[bvi].count("02:00:c0:a8:68:02 bd " + std::to_string(bvis[1].id)));
}

TEST_F(SwitchVppTunnelNexthop, UpdatingL3VniSviMacRefreshesExistingDecapBviAndTunnel)
{
    const uint8_t initialMac[6] = { 0x02, 0x00, 0xaa, 0xbb, 0xcc, 0x01 };
    const uint8_t sharedMac[6] = { 0x02, 0x00, 0xc0, 0xa8, 0x66, 0x0d };

    sai_object_id_t l3vniRif = SAI_NULL_OBJECT_ID;
    ASSERT_EQ(SAI_STATUS_SUCCESS, createVlanRif(m_vrB, 3000, initialMac, &l3vniRif));

    sai_object_id_t nh = SAI_NULL_OBJECT_ID;
    ASSERT_EQ(SAI_STATUS_SUCCESS, createNexthop(2000, nh, REMOTE_ROUTER_MAC));
    ASSERT_EQ(SAI_STATUS_SUCCESS, createDecapMapEntry(m_vrB, 2000));

    auto bvis = vppCallsTo("create_bvi_interface");
    ASSERT_EQ(3u, bvis.size()); // Vlan3000 + encap decap BVI + decap term BVI
    std::string encapBvi = "bvi" + std::to_string(bvis[1].id);
    std::string termBvi = "bvi" + std::to_string(bvis[2].id);

    vppMock().calls.clear();
    vppMock().macs.clear();

    sai_attribute_t macAttr{};
    macAttr.id = SAI_ROUTER_INTERFACE_ATTR_SRC_MAC_ADDRESS;
    memcpy(macAttr.value.mac, sharedMac, sizeof(sai_mac_t));
    ASSERT_EQ(SAI_STATUS_SUCCESS,
            m_sw->set(SAI_OBJECT_TYPE_ROUTER_INTERFACE, sai_serialize_object_id(l3vniRif), &macAttr));

    auto tunMacs = vppCallsTo("sw_interface_set_mac_by_index");
    ASSERT_EQ(1u, tunMacs.size());
    EXPECT_EQ("02:00:c0:a8:66:0d", tunMacs[0].name);
    EXPECT_EQ("02:00:c0:a8:66:0d", vppMock().macs.at(encapBvi));
    EXPECT_EQ("02:00:c0:a8:66:0d", vppMock().macs.at(termBvi));
}

/*
 * Decap BVIs of a VRF with no router MAC of its own carry the switch's VXLAN
 * default router MAC, the inner destination MAC peers send to, and follow
 * its changes.
 */
TEST_F(SwitchVppTunnelNexthop, DecapBvisFollowTheVxlanDefaultRouterMac)
{
    const uint8_t routerMac[6] = { 0x02, 0x00, 0xc0, 0xa8, 0x69, 0x0d };

    sai_object_id_t nh = SAI_NULL_OBJECT_ID;
    ASSERT_EQ(SAI_STATUS_SUCCESS, createNexthop(2000, nh, REMOTE_ROUTER_MAC));
    ASSERT_EQ(SAI_STATUS_SUCCESS, createDecapMapEntry(m_vrB, 2000));

    auto bvis = vppCallsTo("create_bvi_interface");
    ASSERT_EQ(2u, bvis.size()); // encap decap BVI + decap term BVI
    const std::string encapBvi = "bvi" + std::to_string(bvis[0].id);
    const std::string termBvi = "bvi" + std::to_string(bvis[1].id);

    vppMock().macs.clear();

    sai_attribute_t attr{};
    attr.id = SAI_SWITCH_ATTR_VXLAN_DEFAULT_ROUTER_MAC;
    memcpy(attr.value.mac, routerMac, sizeof(sai_mac_t));
    ASSERT_EQ(SAI_STATUS_SUCCESS, m_sw->set(SAI_OBJECT_TYPE_SWITCH, sai_serialize_object_id(m_switchId), &attr));

    EXPECT_EQ("02:00:c0:a8:69:0d", vppMock().macs.at(encapBvi));
    EXPECT_EQ("02:00:c0:a8:69:0d", vppMock().macs.at(termBvi));
}

TEST_F(SwitchVppTunnelNexthop, CreatingAndRemovingL3VniSviRefreshesExistingTunnels)
{
    const uint8_t sharedMac[6] = { 0x02, 0x00, 0xc0, 0xa8, 0x67, 0x0d };

    sai_object_id_t nh = SAI_NULL_OBJECT_ID;
    ASSERT_EQ(SAI_STATUS_SUCCESS, createNexthop(2000, nh, REMOTE_ROUTER_MAC));
    ASSERT_EQ(SAI_STATUS_SUCCESS, createDecapMapEntry(m_vrB, 2000));

    auto bvis = vppCallsTo("create_bvi_interface");
    ASSERT_EQ(2u, bvis.size());
    std::string encapBvi = "bvi" + std::to_string(bvis[0].id);
    std::string termBvi = "bvi" + std::to_string(bvis[1].id);

    vppMock().calls.clear();
    vppMock().macs.clear();

    sai_object_id_t l3vniRif = SAI_NULL_OBJECT_ID;
    ASSERT_EQ(SAI_STATUS_SUCCESS, createVlanRif(m_vrB, 3000, sharedMac, &l3vniRif));

    auto tunMacs = vppCallsTo("sw_interface_set_mac_by_index");
    ASSERT_EQ(1u, tunMacs.size());
    EXPECT_EQ("02:00:c0:a8:67:0d", tunMacs[0].name);
    EXPECT_EQ("02:00:c0:a8:67:0d", vppMock().macs.at(encapBvi));
    EXPECT_EQ("02:00:c0:a8:67:0d", vppMock().macs.at(termBvi));

    vppMock().calls.clear();
    vppMock().macs.clear();

    ASSERT_EQ(SAI_STATUS_SUCCESS, m_sw->remove(SAI_OBJECT_TYPE_ROUTER_INTERFACE, sai_serialize_object_id(l3vniRif)));

    auto revertTun = vppCallsTo("sw_interface_set_mac_by_index");
    ASSERT_EQ(1u, revertTun.size());
    EXPECT_EQ("22:fd:e1:99:49:9e", revertTun[0].name);
    EXPECT_EQ("00:00:00:00:00:01", vppMock().macs.at(encapBvi));
    EXPECT_EQ("00:00:00:00:00:01", vppMock().macs.at(termBvi));
}

TEST_F(SwitchVppTunnelNexthop, VirtualRouterSrcMacOverridesSviAndUpdatesTunnels)
{
    const uint8_t sviMac[6] = { 0x02, 0x00, 0xc0, 0xa8, 0x65, 0x0d };
    const uint8_t vrMac[6] = { 0x02, 0x00, 0xde, 0xad, 0xbe, 0xef };

    ASSERT_EQ(SAI_STATUS_SUCCESS, createVlanRif(m_vrB, 3000, sviMac));

    sai_object_id_t nh = SAI_NULL_OBJECT_ID;
    ASSERT_EQ(SAI_STATUS_SUCCESS, createNexthop(2000, nh, REMOTE_ROUTER_MAC));

    auto bvis = vppCallsTo("create_bvi_interface");
    ASSERT_EQ(2u, bvis.size());
    std::string encapBvi = "bvi" + std::to_string(bvis[1].id);

    vppMock().calls.clear();
    vppMock().macs.clear();

    sai_attribute_t vrMacAttr{};
    vrMacAttr.id = SAI_VIRTUAL_ROUTER_ATTR_SRC_MAC_ADDRESS;
    memcpy(vrMacAttr.value.mac, vrMac, sizeof(sai_mac_t));
    ASSERT_EQ(SAI_STATUS_SUCCESS,
            m_sw->set(SAI_OBJECT_TYPE_VIRTUAL_ROUTER, sai_serialize_object_id(m_vrB), &vrMacAttr));

    auto tunMacs = vppCallsTo("sw_interface_set_mac_by_index");
    ASSERT_EQ(1u, tunMacs.size());
    EXPECT_EQ("02:00:de:ad:be:ef", tunMacs[0].name);
    EXPECT_EQ("02:00:de:ad:be:ef", vppMock().macs.at(encapBvi));
}

TEST_F(SwitchVppTunnelNexthop, VirtualRouterSrcMacUpdateFailureRollsBackAndReportsError)
{
    const uint8_t sviMac[6] = { 0x02, 0x00, 0xc0, 0xa8, 0x65, 0x0d };
    const uint8_t vrMac[6] = { 0x02, 0x00, 0xde, 0xad, 0xbe, 0xef };

    ASSERT_EQ(SAI_STATUS_SUCCESS, createVlanRif(m_vrB, 3000, sviMac));

    sai_object_id_t nh = SAI_NULL_OBJECT_ID;
    ASSERT_EQ(SAI_STATUS_SUCCESS, createNexthop(2000, nh, REMOTE_ROUTER_MAC));

    auto bvis = vppCallsTo("create_bvi_interface");
    ASSERT_EQ(2u, bvis.size());
    std::string encapBvi = "bvi" + std::to_string(bvis[1].id);

    vppMock().calls.clear();
    vppMock().macs.clear();
    vppMock().macResult = -1;

    sai_attribute_t vrMacAttr{};
    vrMacAttr.id = SAI_VIRTUAL_ROUTER_ATTR_SRC_MAC_ADDRESS;
    memcpy(vrMacAttr.value.mac, vrMac, sizeof(sai_mac_t));
    EXPECT_EQ(SAI_STATUS_FAILURE,
            m_sw->set(SAI_OBJECT_TYPE_VIRTUAL_ROUTER, sai_serialize_object_id(m_vrB), &vrMacAttr));

    // Encap tunnel was updated to vrMac, then rolled back to sviMac when decap BVI update failed.
    auto tunMacs = vppCallsTo("sw_interface_set_mac_by_index");
    ASSERT_EQ(2u, tunMacs.size());
    EXPECT_EQ("02:00:de:ad:be:ef", tunMacs[0].name);
    EXPECT_EQ("02:00:c0:a8:65:0d", tunMacs[1].name);
    EXPECT_EQ(nullptr, m_sw->stored_attr(SAI_OBJECT_TYPE_VIRTUAL_ROUTER,
                                         sai_serialize_object_id(m_vrB),
                                         SAI_VIRTUAL_ROUTER_ATTR_SRC_MAC_ADDRESS));

    // Once VPP accepts BVI MAC updates again, retrying the set succeeds.
    vppMock().calls.clear();
    vppMock().macs.clear();
    vppMock().macResult = 0;

    ASSERT_EQ(SAI_STATUS_SUCCESS,
            m_sw->set(SAI_OBJECT_TYPE_VIRTUAL_ROUTER, sai_serialize_object_id(m_vrB), &vrMacAttr));

    auto retryMacs = vppCallsTo("sw_interface_set_mac_by_index");
    ASSERT_EQ(1u, retryMacs.size());
    EXPECT_EQ("02:00:de:ad:be:ef", retryMacs[0].name);
    EXPECT_EQ("02:00:de:ad:be:ef", vppMock().macs.at(encapBvi));
}

TEST_F(SwitchVppTunnelNexthop, RouterMacRefreshReportsSwitchMacReadFailure)
{
    sai_object_id_t nh = SAI_NULL_OBJECT_ID;
    ASSERT_EQ(SAI_STATUS_SUCCESS, createNexthop(2000, nh, REMOTE_ROUTER_MAC));

    // With no SVI or VRF MAC, the encap tunnel falls back to the switch MAC.
    auto& switchAttrs = m_sw->m_objectHash.at(SAI_OBJECT_TYPE_SWITCH).at(sai_serialize_object_id(m_switchId));
    auto macIt = switchAttrs.find("SAI_SWITCH_ATTR_SRC_MAC_ADDRESS");
    ASSERT_NE(switchAttrs.end(), macIt);
    auto savedMac = macIt->second;
    switchAttrs.erase(macIt);

    vppMock().calls.clear();
    EXPECT_NE(SAI_STATUS_SUCCESS, m_sw->m_tunnel_mgr.refresh_l3_vni_router_mac(m_vrB));
    EXPECT_TRUE(vppCallsTo("sw_interface_set_mac_by_index").empty());

    switchAttrs["SAI_SWITCH_ATTR_SRC_MAC_ADDRESS"] = savedMac;
    EXPECT_EQ(SAI_STATUS_SUCCESS, m_sw->m_tunnel_mgr.refresh_l3_vni_router_mac(m_vrB));
}

TEST_F(SwitchVppTunnelNexthop, InPlaceRouteUpdateToAndFromVlanRifRefreshesTunnelMac)
{
    const uint8_t macA[6] = { 0x02, 0x00, 0xc0, 0xa8, 0x65, 0x0a };
    const uint8_t macB[6] = { 0x02, 0x00, 0xc0, 0xa8, 0x65, 0x0b };

    sai_object_id_t rifA = SAI_NULL_OBJECT_ID;
    sai_object_id_t rifB = SAI_NULL_OBJECT_ID;
    ASSERT_EQ(SAI_STATUS_SUCCESS, createVlanRif(m_vrB, 3000, macA, &rifA));
    ASSERT_EQ(SAI_STATUS_SUCCESS, createVlanRif(m_vrB, 3001, macB, &rifB));

    sai_object_id_t nh = SAI_NULL_OBJECT_ID;
    ASSERT_EQ(SAI_STATUS_SUCCESS, createNexthop(2000, nh, REMOTE_ROUTER_MAC));

    auto bvis = vppCallsTo("create_bvi_interface");
    ASSERT_EQ(3u, bvis.size());
    std::string encapBvi = "bvi" + std::to_string(bvis[2].id);

    sai_route_entry_t route{};
    route.switch_id = m_switchId;
    route.vr_id = m_vrB;
    route.destination.addr_family = SAI_IP_ADDR_FAMILY_IPV4;
    ASSERT_EQ(1, inet_pton(AF_INET, "10.210.0.0", &route.destination.addr.ip4));
    ASSERT_EQ(1, inet_pton(AF_INET, "255.255.255.0", &route.destination.mask.ip4));
    std::string routeSid = sai_serialize_route_entry(route);

    sai_attribute_t routeAttrs[2]{};
    routeAttrs[0].id = SAI_ROUTE_ENTRY_ATTR_PACKET_ACTION;
    routeAttrs[0].value.s32 = SAI_PACKET_ACTION_FORWARD;
    routeAttrs[1].id = SAI_ROUTE_ENTRY_ATTR_NEXT_HOP_ID;
    routeAttrs[1].value.oid = nh;
    ASSERT_EQ(SAI_STATUS_SUCCESS,
            m_sw->create(SAI_OBJECT_TYPE_ROUTE_ENTRY, routeSid, m_switchId, 2, routeAttrs));

    // Pointing the route in-place to VLAN 3000 disqualifies it and switches to VLAN 3001.
    vppMock().calls.clear();
    vppMock().macs.clear();

    sai_attribute_t setToRif{};
    setToRif.id = SAI_ROUTE_ENTRY_ATTR_NEXT_HOP_ID;
    setToRif.value.oid = rifA;
    ASSERT_EQ(SAI_STATUS_SUCCESS,
            m_sw->set(SAI_OBJECT_TYPE_ROUTE_ENTRY, routeSid, &setToRif));

    auto toB = vppCallsTo("sw_interface_set_mac_by_index");
    ASSERT_EQ(1u, toB.size());
    EXPECT_EQ("02:00:c0:a8:65:0b", toB[0].name);
    EXPECT_EQ("02:00:c0:a8:65:0b", vppMock().macs.at(encapBvi));

    // Moving the route back off VLAN 3000 restores it as the unnumbered L3VNI SVI.
    vppMock().calls.clear();
    vppMock().macs.clear();

    sai_attribute_t setToNh{};
    setToNh.id = SAI_ROUTE_ENTRY_ATTR_NEXT_HOP_ID;
    setToNh.value.oid = nh;
    ASSERT_EQ(SAI_STATUS_SUCCESS,
            m_sw->set(SAI_OBJECT_TYPE_ROUTE_ENTRY, routeSid, &setToNh));

    auto backToA = vppCallsTo("sw_interface_set_mac_by_index");
    ASSERT_EQ(1u, backToA.size());
    EXPECT_EQ("02:00:c0:a8:65:0a", backToA[0].name);
    EXPECT_EQ("02:00:c0:a8:65:0a", vppMock().macs.at(encapBvi));
}

TEST_F(SwitchVppTunnelNexthop, RouteMovingToAndFromARifRefreshesTheL3VniMac)
{
    const uint8_t lowMac[6] = { 0x02, 0x00, 0xc0, 0xa8, 0x68, 0x01 };
    const uint8_t highMac[6] = { 0x02, 0x00, 0xc0, 0xa8, 0x68, 0x02 };

    sai_object_id_t lowRif = SAI_NULL_OBJECT_ID;
    ASSERT_EQ(SAI_STATUS_SUCCESS, createVlanRif(m_vrB, 100, lowMac, &lowRif));
    ASSERT_EQ(SAI_STATUS_SUCCESS, createVlanRif(m_vrB, 3000, highMac));

    vppMock().calls.clear();

    // Both VLAN RIFs are unnumbered, so the lowest VLAN supplies the MAC.
    sai_object_id_t nh = SAI_NULL_OBJECT_ID;
    ASSERT_EQ(SAI_STATUS_SUCCESS, createNexthop(2000, nh, REMOTE_ROUTER_MAC));
    auto setMacs = vppCallsTo("sw_interface_set_mac_by_index");
    ASSERT_EQ(1u, setMacs.size());
    EXPECT_EQ("02:00:c0:a8:68:01", setMacs[0].name);

    auto route = createIpv4Route(m_vrB, "10.100.0.0", "255.255.255.0", nh);

    vppMock().calls.clear();

    // Routing through the VLAN 100 RIF numbers it, as a route created on it would.
    sai_attribute_t nhAttr{};
    nhAttr.id = SAI_ROUTE_ENTRY_ATTR_NEXT_HOP_ID;
    nhAttr.value.oid = lowRif;
    ASSERT_EQ(SAI_STATUS_SUCCESS, m_sw->set(SAI_OBJECT_TYPE_ROUTE_ENTRY, route, &nhAttr));

    setMacs = vppCallsTo("sw_interface_set_mac_by_index");
    ASSERT_EQ(1u, setMacs.size());
    EXPECT_EQ("02:00:c0:a8:68:02", setMacs[0].name);

    vppMock().calls.clear();

    nhAttr.value.oid = nh;
    ASSERT_EQ(SAI_STATUS_SUCCESS, m_sw->set(SAI_OBJECT_TYPE_ROUTE_ENTRY, route, &nhAttr));

    setMacs = vppCallsTo("sw_interface_set_mac_by_index");
    ASSERT_EQ(1u, setMacs.size());
    EXPECT_EQ("02:00:c0:a8:68:01", setMacs[0].name);
}

/*
 * The kernel side of the decap host path, replaced: which VRF device each
 * kernel netdev is enslaved to, IPv6 disables, and the redirects asked for.
 */
class SwitchVppDecapHostPath : public SwitchVppTunnelNexthop
{
    protected:

        std::shared_ptr<SwitchVpp> makeSwitch(
                const std::shared_ptr<SwitchConfig>& sc) override
        {
            SWSS_LOG_ENTER();

            return std::make_shared<TestableSwitchVpp>(m_switchId, m_mgr, sc);
        }

        void SetUp() override
        {
            SwitchVppTunnelNexthop::SetUp();

            if (HasFatalFailure())
            {
                return;
            }

            m_sw->m_tunnel_mgr.m_netdev_master = [this](const std::string& netdev)
            {
                SWSS_LOG_ENTER();

                auto it = m_kernelMasters.find(netdev);

                return it == m_kernelMasters.end() ? std::string() : it->second;
            };

            m_sw->m_tunnel_mgr.m_disable_ipv6 = [this](const std::string& tap)
            {
                SWSS_LOG_ENTER();

                m_ipv6Disabled.push_back(tap);

                return SAI_STATUS_SUCCESS;
            };

            m_sw->m_tunnel_mgr.m_add_tc_redirect = [this](const std::string& tap, const std::string& dev)
            {
                SWSS_LOG_ENTER();

                m_redirects.push_back(tap + " " + dev);

                return m_redirectStatus;
            };

            m_sw->m_tunnel_mgr.m_del_tc_redirect = [this](const std::string& tap)
            {
                SWSS_LOG_ENTER();

                m_deletedRedirects.push_back(tap);
            };
        }

        sai_object_id_t registerPhysicalPort(
                const std::string& hwif,
                const std::string& osif)
        {
            SWSS_LOG_ENTER();

            auto port = m_mgr->allocateNewObjectId(SAI_OBJECT_TYPE_PORT, m_switchId);
            EXPECT_NE(nullptr, m_sw->m_ifaceRegistry.addPhysicalPort(hwif, osif, port));
            EXPECT_TRUE(m_sw->m_ifaceRegistry.setTapName(hwif, osif));
            return port;
        }

        sai_object_id_t registerLag(
                uint32_t bondId)
        {
            SWSS_LOG_ENTER();

            auto lag = m_mgr->allocateNewObjectId(SAI_OBJECT_TYPE_LAG, m_switchId);
            EXPECT_NE(nullptr, m_sw->m_ifaceRegistry.addLag(bondId, bondId, lag));
            EXPECT_TRUE(m_sw->m_ifaceRegistry.setTapName(
                        "BondEthernet" + std::to_string(bondId),
                        "be" + std::to_string(bondId)));
            return lag;
        }

        sai_status_t createPortRif(
                sai_object_id_t vr,
                sai_object_id_t portOrLag)
        {
            SWSS_LOG_ENTER();

            auto rif = m_mgr->allocateNewObjectId(SAI_OBJECT_TYPE_ROUTER_INTERFACE, m_switchId);
            sai_attribute_t attrs[4] = {};

            attrs[0].id = SAI_ROUTER_INTERFACE_ATTR_TYPE;
            attrs[0].value.s32 = SAI_ROUTER_INTERFACE_TYPE_PORT;
            attrs[1].id = SAI_ROUTER_INTERFACE_ATTR_VIRTUAL_ROUTER_ID;
            attrs[1].value.oid = vr;
            attrs[2].id = SAI_ROUTER_INTERFACE_ATTR_PORT_ID;
            attrs[2].value.oid = portOrLag;
            attrs[3].id = SAI_ROUTER_INTERFACE_ATTR_SRC_MAC_ADDRESS;
            memcpy(attrs[3].value.mac, SWITCH_MAC, sizeof(sai_mac_t));

            return m_sw->create(SAI_OBJECT_TYPE_ROUTER_INTERFACE, sai_serialize_object_id(rif), m_switchId, 4, attrs);
        }

        sai_status_t createSubPortRif(
                sai_object_id_t vr,
                sai_object_id_t portOrLag,
                uint16_t vlanId)
        {
            SWSS_LOG_ENTER();

            auto rif = m_mgr->allocateNewObjectId(SAI_OBJECT_TYPE_ROUTER_INTERFACE, m_switchId);
            sai_attribute_t attrs[5] = {};

            attrs[0].id = SAI_ROUTER_INTERFACE_ATTR_TYPE;
            attrs[0].value.s32 = SAI_ROUTER_INTERFACE_TYPE_SUB_PORT;
            attrs[1].id = SAI_ROUTER_INTERFACE_ATTR_VIRTUAL_ROUTER_ID;
            attrs[1].value.oid = vr;
            attrs[2].id = SAI_ROUTER_INTERFACE_ATTR_PORT_ID;
            attrs[2].value.oid = portOrLag;
            attrs[3].id = SAI_ROUTER_INTERFACE_ATTR_OUTER_VLAN_ID;
            attrs[3].value.u16 = vlanId;
            attrs[4].id = SAI_ROUTER_INTERFACE_ATTR_SRC_MAC_ADDRESS;
            memcpy(attrs[4].value.mac, SWITCH_MAC, sizeof(sai_mac_t));

            return m_sw->create(SAI_OBJECT_TYPE_ROUTER_INTERFACE, sai_serialize_object_id(rif), m_switchId, 5, attrs);
        }

        // name of the one decap BVI created since the last clear
        std::string decapBvi()
        {
            SWSS_LOG_ENTER();

            auto bvis = vppCallsTo("create_bvi_interface");

            EXPECT_EQ(1u, bvis.size());

            return bvis.empty() ? std::string() : "bvi" + std::to_string(bvis[0].id);
        }

        std::map<std::string, std::string> m_kernelMasters;

        std::vector<std::string> m_ipv6Disabled;

        std::vector<std::string> m_redirects;

        std::vector<std::string> m_deletedRedirects;

        sai_status_t m_redirectStatus = SAI_STATUS_SUCCESS;
};

TEST_F(SwitchVppDecapHostPath, DecapBviGetsAHostPathIntoItsKernelVrf)
{
    ASSERT_EQ(SAI_STATUS_SUCCESS, createVlanRif(m_vrB, 3000));

    m_kernelMasters["Vlan3000"] = "Vrft";

    vppMock().calls.clear();

    sai_object_id_t nh;

    ASSERT_EQ(SAI_STATUS_SUCCESS, createNexthop(2000, nh, REMOTE_ROUTER_MAC));

    auto bvi = decapBvi();

    int pair = vppCallIndex("configure_lcp_interface", bvi + " tap_" + bvi);
    int bridge = vppCallIndex("set_sw_interface_l2_bridge", bvi);

    ASSERT_NE(-1, pair);
    ASSERT_NE(-1, bridge);
    EXPECT_TRUE(vppMock().calls[pair].flag);

    // paired before it becomes its bridge domain's BVI, or sonic_ext steers
    // the punts to the underlay port's tap
    EXPECT_LT(pair, bridge);

    ASSERT_EQ(1u, m_ipv6Disabled.size());
    EXPECT_EQ("tap_" + bvi, m_ipv6Disabled[0]);

    ASSERT_EQ(1u, m_redirects.size());
    EXPECT_EQ("tap_" + bvi + " Vrft", m_redirects[0]);
}

TEST_F(SwitchVppDecapHostPath, LateTunnelMapEntryGivesDecapBviAHostPath)
{
    ASSERT_EQ(SAI_STATUS_SUCCESS, createVlanRif(m_vrB, 3000));

    m_kernelMasters["Vlan3000"] = "Vrft";

    sai_object_id_t nh;

    ASSERT_EQ(SAI_STATUS_SUCCESS, createNexthop(4000, nh, REMOTE_ROUTER_MAC));

    vppMock().calls.clear();
    m_ipv6Disabled.clear();
    m_redirects.clear();

    sai_object_id_t mapEntry = createEncapMapEntry(m_vrB, 4000);

    auto bvi = decapBvi();

    int pair = vppCallIndex("configure_lcp_interface", bvi + " tap_" + bvi);
    int bridge = vppCallIndex("set_sw_interface_l2_bridge", bvi);

    ASSERT_NE(-1, pair);
    ASSERT_NE(-1, bridge);
    EXPECT_TRUE(vppMock().calls[pair].flag);
    EXPECT_LT(pair, bridge);

    ASSERT_EQ(1u, m_ipv6Disabled.size());
    EXPECT_EQ("tap_" + bvi, m_ipv6Disabled[0]);

    ASSERT_EQ(1u, m_redirects.size());
    EXPECT_EQ("tap_" + bvi + " Vrft", m_redirects[0]);

    vppMock().calls.clear();

    ASSERT_EQ(SAI_STATUS_SUCCESS, m_sw->remove(SAI_OBJECT_TYPE_TUNNEL_MAP_ENTRY, sai_serialize_object_id(mapEntry)));

    int unpair = vppCallIndex("configure_lcp_interface", bvi + " tap_" + bvi);
    int del = vppCallIndex("delete_bvi_interface", bvi);

    ASSERT_NE(-1, unpair);
    ASSERT_NE(-1, del);
    EXPECT_FALSE(vppMock().calls[unpair].flag);
    EXPECT_LT(unpair, del);
}

/*
 * A late router interface gives a shared decap its host path; removing the
 * VNI's map entry tears it down, and a new map entry gets a host path of its
 * own.
 */
TEST_F(SwitchVppDecapHostPath, MapEntryRemovalTearsDownTheLateHostPathOfASharedDecap)
{
    sai_object_id_t nh1;
    sai_object_id_t nh2;

    ASSERT_EQ(SAI_STATUS_SUCCESS, createNexthop(4000, nh1, REMOTE_ROUTER_MAC));
    ASSERT_EQ(SAI_STATUS_SUCCESS, createNexthop(4000, nh2, REMOTE_ROUTER_MAC));

    vppMock().calls.clear();

    sai_object_id_t mapEntry = createEncapMapEntry(m_vrB, 4000);

    auto bvi = decapBvi();

    EXPECT_TRUE(vppCallsTo("configure_lcp_interface").empty());

    m_kernelMasters["Vlan3000"] = "Vrft";
    vppMock().calls.clear();

    ASSERT_EQ(SAI_STATUS_SUCCESS, createVlanRif(m_vrB, 3000));

    int pair = vppCallIndex("configure_lcp_interface", bvi + " tap_" + bvi);

    ASSERT_NE(-1, pair);
    EXPECT_TRUE(vppMock().calls[pair].flag);

    vppMock().calls.clear();
    m_deletedRedirects.clear();

    ASSERT_EQ(SAI_STATUS_SUCCESS, m_sw->remove(SAI_OBJECT_TYPE_TUNNEL_MAP_ENTRY, sai_serialize_object_id(mapEntry)));

    int unpair = vppCallIndex("configure_lcp_interface", bvi + " tap_" + bvi);
    int del = vppCallIndex("delete_bvi_interface", bvi);

    ASSERT_NE(-1, unpair);
    ASSERT_NE(-1, del);
    EXPECT_FALSE(vppMock().calls[unpair].flag);
    EXPECT_LT(unpair, del);
    EXPECT_EQ((std::vector<std::string>{"tap_" + bvi}), m_deletedRedirects);

    vppMock().calls.clear();
    m_redirects.clear();

    createEncapMapEntry(m_vrB, 4000);

    auto newBvi = decapBvi();
    int newPair = vppCallIndex("configure_lcp_interface", newBvi + " tap_" + newBvi);

    ASSERT_NE(-1, newPair);
    EXPECT_TRUE(vppMock().calls[newPair].flag);
    EXPECT_EQ((std::vector<std::string>{"tap_" + newBvi + " Vrft"}), m_redirects);
}

TEST_F(SwitchVppDecapHostPath, NoKernelVrfMeansNoHostPath)
{
    // the VR has a VLAN router interface, but its SVI is in no kernel VRF
    ASSERT_EQ(SAI_STATUS_SUCCESS, createVlanRif(m_vrB, 3000));

    vppMock().calls.clear();

    sai_object_id_t nh;

    ASSERT_EQ(SAI_STATUS_SUCCESS, createNexthop(2000, nh, REMOTE_ROUTER_MAC));

    EXPECT_TRUE(vppCallsTo("configure_lcp_interface").empty());
    EXPECT_TRUE(m_redirects.empty());
}

TEST_F(SwitchVppDecapHostPath, DoesNotBorrowTheKernelVrfOfAnotherVirtualRouter)
{
    ASSERT_EQ(SAI_STATUS_SUCCESS, createVlanRif(m_vrA, 100));

    m_kernelMasters["Vlan100"] = "VrfA";

    vppMock().calls.clear();

    sai_object_id_t nh;

    // VNI 2000 belongs to VR B
    ASSERT_EQ(SAI_STATUS_SUCCESS, createNexthop(2000, nh, REMOTE_ROUTER_MAC));

    EXPECT_TRUE(vppCallsTo("configure_lcp_interface").empty());
    EXPECT_TRUE(m_redirects.empty());
}

TEST_F(SwitchVppDecapHostPath, AFailedRedirectLeavesNoHalfBuiltHostPath)
{
    ASSERT_EQ(SAI_STATUS_SUCCESS, createVlanRif(m_vrB, 3000));

    m_kernelMasters["Vlan3000"] = "Vrft";
    m_redirectStatus = SAI_STATUS_FAILURE;

    vppMock().calls.clear();

    sai_object_id_t nh;

    // the host path is best effort: the tunnel still comes up without one
    ASSERT_EQ(SAI_STATUS_SUCCESS, createNexthop(2000, nh, REMOTE_ROUTER_MAC));

    auto bvi = decapBvi();
    auto pairs = vppCallsTo("configure_lcp_interface");

    // paired, then unpaired again, so no tap is left punting outside the VRF
    ASSERT_EQ(2u, pairs.size());
    EXPECT_EQ(bvi + " tap_" + bvi, pairs[0].name);
    EXPECT_TRUE(pairs[0].flag);
    EXPECT_EQ(bvi + " tap_" + bvi, pairs[1].name);
    EXPECT_FALSE(pairs[1].flag);

    // and removing the next hop has no host path left to tear down
    vppMock().calls.clear();

    ASSERT_EQ(SAI_STATUS_SUCCESS, m_sw->remove(SAI_OBJECT_TYPE_NEXT_HOP, sai_serialize_object_id(nh)));

    EXPECT_TRUE(vppCallsTo("configure_lcp_interface").empty());
}

TEST_F(SwitchVppDecapHostPath, RemoveTearsDownTheHostPath)
{
    ASSERT_EQ(SAI_STATUS_SUCCESS, createVlanRif(m_vrB, 3000));

    m_kernelMasters["Vlan3000"] = "Vrft";

    vppMock().calls.clear();

    sai_object_id_t nh;

    ASSERT_EQ(SAI_STATUS_SUCCESS, createNexthop(2000, nh, REMOTE_ROUTER_MAC));

    auto bvi = decapBvi();

    vppMock().calls.clear();

    ASSERT_EQ(SAI_STATUS_SUCCESS, m_sw->remove(SAI_OBJECT_TYPE_NEXT_HOP, sai_serialize_object_id(nh)));

    int unpair = vppCallIndex("configure_lcp_interface", bvi + " tap_" + bvi);
    int del = vppCallIndex("delete_bvi_interface", bvi);

    ASSERT_NE(-1, unpair);
    ASSERT_NE(-1, del);
    EXPECT_FALSE(vppMock().calls[unpair].flag);
    EXPECT_LT(unpair, del);
    EXPECT_EQ((std::vector<std::string>{"tap_" + bvi}), m_deletedRedirects);
}

TEST_F(SwitchVppDecapHostPath, PortAndSubPortRouterInterfacesResolveKernelVrf)
{
    sai_object_id_t port0 = registerPhysicalPort("TenGigabitEthernet0/0/0", "Ethernet0");
    sai_object_id_t port4 = registerPhysicalPort("TenGigabitEthernet0/0/4", "Ethernet4");
    sai_object_id_t lag2 = registerLag(2);

    // Physical PORT router interface without any VLAN objects in SAI
    auto vrPort = createVr();
    addEncapMapEntry(vrPort, 5001);
    ASSERT_EQ(SAI_STATUS_SUCCESS, createPortRif(vrPort, port0));
    m_kernelMasters["Ethernet0"] = "VrfPort";

    vppMock().calls.clear();
    m_redirects.clear();

    sai_object_id_t nhPort;
    ASSERT_EQ(SAI_STATUS_SUCCESS, createNexthop(5001, nhPort, REMOTE_ROUTER_MAC));
    auto bviPort = decapBvi();
    EXPECT_EQ((std::vector<std::string>{"tap_" + bviPort + " VrfPort"}), m_redirects);

    // Physical SUB_PORT router interface with short Eth<N>.<vlan> kernel netdev
    auto vrEthSub = createVr();
    addEncapMapEntry(vrEthSub, 5002);
    ASSERT_EQ(SAI_STATUS_SUCCESS, createSubPortRif(vrEthSub, port4, 10));
    m_kernelMasters["Eth4.10"] = "VrfEthSub";

    vppMock().calls.clear();
    m_redirects.clear();

    sai_object_id_t nhEthSub;
    ASSERT_EQ(SAI_STATUS_SUCCESS, createNexthop(5002, nhEthSub, REMOTE_ROUTER_MAC));
    auto bviEthSub = decapBvi();
    EXPECT_EQ((std::vector<std::string>{"tap_" + bviEthSub + " VrfEthSub"}), m_redirects);

    // LAG SUB_PORT router interface with short Po<N>.<vlan> kernel netdev
    auto vrLagSub = createVr();
    addEncapMapEntry(vrLagSub, 5003);
    ASSERT_EQ(SAI_STATUS_SUCCESS, createSubPortRif(vrLagSub, lag2, 20));
    m_kernelMasters["Po2.20"] = "VrfLagSub";

    vppMock().calls.clear();
    m_redirects.clear();

    sai_object_id_t nhLagSub;
    ASSERT_EQ(SAI_STATUS_SUCCESS, createNexthop(5003, nhLagSub, REMOTE_ROUTER_MAC));
    auto bviLagSub = decapBvi();
    EXPECT_EQ((std::vector<std::string>{"tap_" + bviLagSub + " VrfLagSub"}), m_redirects);
}

TEST_F(SwitchVppDecapHostPath, LateRouterInterfaceInstallsPendingHostPathsWithoutAggregateRedirect)
{
    sai_object_id_t port0 = registerPhysicalPort("TenGigabitEthernet0/0/0", "Ethernet0");

    vppMock().calls.clear();

    // Both a next hop and a decap term come up before m_vrB has any RIF
    sai_object_id_t nh;
    ASSERT_EQ(SAI_STATUS_SUCCESS, createNexthop(2000, nh, REMOTE_ROUTER_MAC));

    sai_object_id_t decapEntry;
    ASSERT_EQ(SAI_STATUS_SUCCESS, createDecapMapEntry(m_vrB, 4000, &decapEntry));

    auto bvis = vppCallsTo("create_bvi_interface");
    ASSERT_EQ(2u, bvis.size());
    std::string nhBvi = "bvi" + std::to_string(bvis[0].id);
    std::string termBvi = "bvi" + std::to_string(bvis[1].id);

    EXPECT_TRUE(vppCallsTo("configure_lcp_interface").empty());
    EXPECT_TRUE(m_redirects.empty());

    // Now the sub-port RIF arrives in m_vrB enslaved to its kernel VRF device
    m_kernelMasters["Ethernet0.100"] = "Vrft";
    vppMock().calls.clear();

    ASSERT_EQ(SAI_STATUS_SUCCESS, createSubPortRif(m_vrB, port0, 100));

    for (const auto& bvi : {nhBvi, termBvi})
    {
        SCOPED_TRACE(bvi);

        int detach = -1;
        int pair = -1;
        int reattach = -1;
        for (size_t i = 0; i < vppMock().calls.size(); i++)
        {
            const auto& c = vppMock().calls[i];
            if (c.api == "set_sw_interface_l2_bridge" && c.name == bvi)
            {
                if (!c.flag && detach == -1)
                {
                    detach = static_cast<int>(i);
                }
                else if (c.flag && detach != -1)
                {
                    reattach = static_cast<int>(i);
                }
            }
            else if (c.api == "configure_lcp_interface" && c.name == bvi + " tap_" + bvi && c.flag)
            {
                pair = static_cast<int>(i);
            }
        }

        ASSERT_NE(-1, detach);
        ASSERT_NE(-1, pair);
        ASSERT_NE(-1, reattach);
        EXPECT_LT(detach, pair);
        EXPECT_LT(pair, reattach);
    }

    ASSERT_EQ(2u, m_redirects.size());
    EXPECT_EQ("tap_" + nhBvi + " Vrft", m_redirects[0]);
    EXPECT_EQ("tap_" + termBvi + " Vrft", m_redirects[1]);
}

TEST_F(SwitchVppDecapHostPath, TwoSharedNextHopsWithLateRouterInterfaceInstallOneHostPath)
{
    sai_object_id_t port0 = registerPhysicalPort("TenGigabitEthernet0/0/0", "Ethernet0");
    const uint8_t peerMac[6] = { 0x02, 0x00, 0xaa, 0xbb, 0xcc, 0x22 };

    vppMock().calls.clear();
    m_redirects.clear();
    m_deletedRedirects.clear();

    sai_object_id_t firstNh = SAI_NULL_OBJECT_ID;
    sai_object_id_t secondNh = SAI_NULL_OBJECT_ID;
    ASSERT_EQ(SAI_STATUS_SUCCESS, createNexthop(2000, firstNh, REMOTE_ROUTER_MAC));
    ASSERT_EQ(SAI_STATUS_SUCCESS, createNexthop(2000, secondNh, peerMac));

    auto bvis = vppCallsTo("create_bvi_interface");
    ASSERT_EQ(1u, bvis.size());
    std::string sharedBvi = "bvi" + std::to_string(bvis[0].id);

    EXPECT_TRUE(vppCallsTo("configure_lcp_interface").empty());
    EXPECT_TRUE(m_redirects.empty());

    // A late router interface in the VRF must pair the shared decap BVI once.
    m_kernelMasters["Ethernet0.100"] = "Vrft";
    vppMock().calls.clear();

    ASSERT_EQ(SAI_STATUS_SUCCESS, createSubPortRif(m_vrB, port0, 100));

    size_t bviPairs = 0;
    for (const auto& c : vppCallsTo("configure_lcp_interface"))
    {
        if (c.name == sharedBvi + " tap_" + sharedBvi && c.flag)
        {
            bviPairs++;
        }
    }
    EXPECT_EQ(1u, bviPairs);
    EXPECT_EQ((std::vector<std::string>{"tap_" + sharedBvi + " Vrft"}), m_redirects);

    // Removing the first sharer leaves the shared decap BVI and host path live.
    vppMock().calls.clear();
    ASSERT_EQ(SAI_STATUS_SUCCESS, m_sw->remove(SAI_OBJECT_TYPE_NEXT_HOP, sai_serialize_object_id(firstNh)));
    EXPECT_TRUE(vppCallsTo("configure_lcp_interface").empty());
    EXPECT_TRUE(m_deletedRedirects.empty());

    // Removing the last sharer tears down the host path and decap BVI cleanly.
    vppMock().calls.clear();
    ASSERT_EQ(SAI_STATUS_SUCCESS, m_sw->remove(SAI_OBJECT_TYPE_NEXT_HOP, sai_serialize_object_id(secondNh)));
    auto unpairs = vppCallsTo("configure_lcp_interface");
    ASSERT_EQ(1u, unpairs.size());
    EXPECT_FALSE(unpairs[0].flag);
    EXPECT_EQ(sharedBvi + " tap_" + sharedBvi, unpairs[0].name);
    EXPECT_EQ((std::vector<std::string>{"tap_" + sharedBvi}), m_deletedRedirects);
}

TEST_F(SwitchVppDecapHostPath, DecapTermBviGetsAndTearsDownHostPath)
{
    ASSERT_EQ(SAI_STATUS_SUCCESS, createVlanRif(m_vrB, 3000));
    m_kernelMasters["Vlan3000"] = "Vrft";

    vppMock().calls.clear();
    m_ipv6Disabled.clear();
    m_redirects.clear();
    m_deletedRedirects.clear();

    sai_object_id_t decapEntry;
    ASSERT_EQ(SAI_STATUS_SUCCESS, createDecapMapEntry(m_vrB, 4000, &decapEntry));

    auto bvi = decapBvi();
    int pair = vppCallIndex("configure_lcp_interface", bvi + " tap_" + bvi);
    int bridge = vppCallIndex("set_sw_interface_l2_bridge", bvi);

    ASSERT_NE(-1, pair);
    ASSERT_NE(-1, bridge);
    EXPECT_TRUE(vppMock().calls[pair].flag);
    EXPECT_LT(pair, bridge);
    EXPECT_EQ((std::vector<std::string>{"tap_" + bvi}), m_ipv6Disabled);
    EXPECT_EQ((std::vector<std::string>{"tap_" + bvi + " Vrft"}), m_redirects);

    vppMock().calls.clear();

    ASSERT_EQ(SAI_STATUS_SUCCESS, m_sw->remove(SAI_OBJECT_TYPE_TUNNEL_MAP_ENTRY, sai_serialize_object_id(decapEntry)));

    int unpair = vppCallIndex("configure_lcp_interface", bvi + " tap_" + bvi);
    int del = vppCallIndex("delete_bvi_interface", bvi);

    ASSERT_NE(-1, unpair);
    ASSERT_NE(-1, del);
    EXPECT_FALSE(vppMock().calls[unpair].flag);
    EXPECT_LT(unpair, del);
    EXPECT_EQ((std::vector<std::string>{"tap_" + bvi}), m_deletedRedirects);
}

/*
 * A decap term removed while VPP keeps its BVI out of its bridge domain
 * after the pairing takes the BVI with it, so it is not joined again.
 */
TEST_F(SwitchVppDecapHostPath, DecapTermBviOutOfItsBridgeDomainGoesWithIt)
{
    sai_object_id_t port0 = registerPhysicalPort("TenGigabitEthernet0/0/0", "Ethernet0");

    vppMock().calls.clear();

    sai_object_id_t decapEntry;
    ASSERT_EQ(SAI_STATUS_SUCCESS, createDecapMapEntry(m_vrB, 4000, &decapEntry));

    auto bvi = decapBvi();

    m_kernelMasters["Ethernet0.100"] = "Vrft";
    vppMock().bridgeJoinsRefused.insert(bvi);

    ASSERT_EQ(SAI_STATUS_SUCCESS, createSubPortRif(m_vrB, port0, 100));
    ASSERT_NE(-1, vppCallIndex("configure_lcp_interface", bvi + " tap_" + bvi));

    vppMock().calls.clear();

    ASSERT_EQ(SAI_STATUS_SUCCESS, m_sw->remove(SAI_OBJECT_TYPE_TUNNEL_MAP_ENTRY, sai_serialize_object_id(decapEntry)));
    ASSERT_NE(-1, vppCallIndex("delete_bvi_interface", bvi));

    vppMock().bridgeJoinsRefused.clear();
    vppMock().calls.clear();

    ASSERT_EQ(SAI_STATUS_SUCCESS, createSubPortRif(m_vrB, port0, 101));
    EXPECT_EQ(-1, vppCallIndex("set_sw_interface_l2_bridge", bvi));
}

TEST_F(SwitchVppDecapHostPath, TcRedirectToVrfRewritesPacketTypeToHost)
{
    vppMock().kernelCommands.clear();

    ASSERT_EQ(SAI_STATUS_SUCCESS, m_sw->add_tc_filter_redirect_to_vrf("tap_bvi32768", "Vrft"));
    m_sw->del_tc_filter_redirect("tap_bvi32768");

    ASSERT_EQ(3u, vppMock().kernelCommands.size());
    EXPECT_EQ("tc qdisc add dev tap_bvi32768 clsact", vppMock().kernelCommands[0]);
    EXPECT_EQ("tc filter add dev tap_bvi32768 ingress protocol all prio 10 matchall"
              " action skbedit ptype host pipe action mirred ingress redirect dev Vrft",
              vppMock().kernelCommands[1]);
    EXPECT_EQ("tc qdisc del dev tap_bvi32768 clsact", vppMock().kernelCommands[2]);
}

TEST_F(SwitchVppDecapHostPath, TcRedirectToVrfFallsBackWhenPacketTypeActionIsUnavailable)
{
    vppMock().kernelCommands.clear();
    vppMock().execHook = [](const std::string& cmd, std::string&) {
        SWSS_LOG_ENTER();
        return cmd.find("skbedit") != std::string::npos ? 1 : 0;
    };

    ASSERT_EQ(SAI_STATUS_SUCCESS, m_sw->add_tc_filter_redirect_to_vrf("tap_bvi32768", "Vrft"));

    ASSERT_EQ(3u, vppMock().kernelCommands.size());
    EXPECT_EQ("tc qdisc add dev tap_bvi32768 clsact", vppMock().kernelCommands[0]);
    EXPECT_NE(std::string::npos, vppMock().kernelCommands[1].find("skbedit ptype host"));
    EXPECT_EQ("tc filter add dev tap_bvi32768 ingress protocol all prio 10 u32 match u32 0 0"
              " action mirred ingress redirect dev Vrft",
              vppMock().kernelCommands[2]);

    // When both filter commands fail, the ingress state is cleaned back up
    vppMock().kernelCommands.clear();
    vppMock().execHook = [](const std::string& cmd, std::string&) {
        SWSS_LOG_ENTER();
        return cmd.find("tc filter add") != std::string::npos ? 1 : 0;
    };

    EXPECT_EQ(SAI_STATUS_FAILURE, m_sw->add_tc_filter_redirect_to_vrf("tap_bvi32768", "Vrft"));
    ASSERT_EQ(4u, vppMock().kernelCommands.size());
    EXPECT_EQ("tc qdisc del dev tap_bvi32768 clsact", vppMock().kernelCommands[3]);
}

/*
 * SwitchVpp creates, sets and gets objects through its own dispatch, so the
 * bridge port protection checks, defaults and committed path must be hooked
 * there as well: rejected configuration programs nothing, unset configuration
 * reads back as its SAI defaults, and AUTO keeps the path the administrative
 * mode last selected.
 */
class SwitchVppBridgePortProtection : public saivs_test::SwitchVppTest
{
};

TEST_F(SwitchVppBridgePortProtection, ChecksAndStateGoThroughDispatch)
{
    auto createInternal = [this](sai_object_type_t type, std::vector<sai_attribute_t> attrs) {
        SWSS_LOG_ENTER();
        auto oid = m_mgr->allocateNewObjectId(type, m_switchId);
        EXPECT_EQ(SAI_STATUS_SUCCESS, m_sw->create_internal(type, sai_serialize_object_id(oid), m_switchId,
                    static_cast<uint32_t>(attrs.size()), attrs.data()));
        return oid;
    };

    auto setAttr = [this](sai_object_id_t bp, sai_attr_id_t id, sai_attribute_value_t value) {
        SWSS_LOG_ENTER();
        sai_attribute_t attr;
        attr.id = id;
        attr.value = value;
        return m_sw->set(SAI_OBJECT_TYPE_BRIDGE_PORT, sai_serialize_object_id(bp), &attr);
    };

    sai_attribute_t attr = {};
    attr.id = SAI_PORT_ATTR_ADMIN_STATE;
    auto port = createInternal(SAI_OBJECT_TYPE_PORT, {attr});

    // the attached group is pushed to the port's VPP interface, with the
    // switch MAC as the inner source MAC of the default virtual router
    ASSERT_NE(nullptr, m_sw->m_ifaceRegistry.addPhysicalPort("bobm1", "Ethernet4", port));
    vppMock().swIfIndexByName["bobm1"] = 7;
    vppMock().enabledFeatures.insert("l2-protection");

    attr.id = SAI_SWITCH_ATTR_SRC_MAC_ADDRESS;
    memset(attr.value.mac, 0x22, sizeof(sai_mac_t));
    ASSERT_EQ(SAI_STATUS_SUCCESS, setSwitch(attr));
    vppMock().calls.clear();

    std::vector<sai_attribute_t> bpAttrs(2);
    bpAttrs[0].id = SAI_BRIDGE_PORT_ATTR_TYPE;
    bpAttrs[0].value.s32 = SAI_BRIDGE_PORT_TYPE_PORT;
    bpAttrs[1].id = SAI_BRIDGE_PORT_ATTR_PORT_ID;
    bpAttrs[1].value.oid = port;
    auto bp = createInternal(SAI_OBJECT_TYPE_BRIDGE_PORT, bpAttrs);

    attr.id = SAI_NEXT_HOP_GROUP_ATTR_TYPE;
    attr.value.s32 = SAI_NEXT_HOP_GROUP_TYPE_BRIDGE_PORT;
    auto group = createInternal(SAI_OBJECT_TYPE_NEXT_HOP_GROUP, {attr});
    attr.value.s32 = SAI_NEXT_HOP_GROUP_TYPE_DYNAMIC_UNORDERED_ECMP;
    auto ecmp = createInternal(SAI_OBJECT_TYPE_NEXT_HOP_GROUP, {attr});

    sai_attribute_value_t value = {};

    attr.id = SAI_BRIDGE_PORT_ATTR_BRIDGE_PORT_PROTECTION_ADMIN_MODE;
    attr.value.s32 = SAI_BRIDGE_PORT_PROTECTION_ADMIN_MODE_PROTECTION;
    ASSERT_EQ(SAI_STATUS_SUCCESS, m_sw->get(SAI_OBJECT_TYPE_BRIDGE_PORT, sai_serialize_object_id(bp), 1, &attr));
    EXPECT_EQ(SAI_BRIDGE_PORT_PROTECTION_ADMIN_MODE_AUTO, attr.value.s32);

    value.oid = ecmp;
    EXPECT_EQ(SAI_STATUS_INVALID_PARAMETER, setAttr(bp, SAI_BRIDGE_PORT_ATTR_BRIDGE_PORT_PROTECTION_NEXT_HOP_GROUP_ID, value));

    value.oid = group;
    ASSERT_EQ(SAI_STATUS_SUCCESS, setAttr(bp, SAI_BRIDGE_PORT_ATTR_BRIDGE_PORT_PROTECTION_NEXT_HOP_GROUP_ID, value));
    ASSERT_EQ(1u, vppMock().l2Prot.count(7));
    EXPECT_FALSE(vppMock().l2Prot.at(7).active);
    value.s32 = SAI_BRIDGE_PORT_PROTECTION_ADMIN_MODE_PROTECTION;
    ASSERT_EQ(SAI_STATUS_SUCCESS, setAttr(bp, SAI_BRIDGE_PORT_ATTR_BRIDGE_PORT_PROTECTION_ADMIN_MODE, value));
    value.s32 = SAI_BRIDGE_PORT_PROTECTION_ADMIN_MODE_AUTO;
    ASSERT_EQ(SAI_STATUS_SUCCESS, setAttr(bp, SAI_BRIDGE_PORT_ATTR_BRIDGE_PORT_PROTECTION_ADMIN_MODE, value));
    EXPECT_TRUE(vppMock().l2Prot.at(7).active);

    attr.id = SAI_BRIDGE_PORT_ATTR_BRIDGE_PORT_PROTECTION_STATE;
    attr.value.s32 = -1;
    ASSERT_EQ(SAI_STATUS_SUCCESS, m_sw->get(SAI_OBJECT_TYPE_BRIDGE_PORT, sai_serialize_object_id(bp), 1, &attr));
    EXPECT_EQ(SAI_BRIDGE_PORT_PROTECTION_STATE_PROTECTION, attr.value.s32);

    attr.id = SAI_BRIDGE_PORT_ATTR_BRIDGE_PORT_PROTECTION_MODE;
    attr.value.s32 = SAI_BRIDGE_PORT_PROTECTION_MODE_HARDWARE;
    bpAttrs.push_back(attr);
    auto rejected = m_mgr->allocateNewObjectId(SAI_OBJECT_TYPE_BRIDGE_PORT, m_switchId);

    EXPECT_EQ(SAI_STATUS_NOT_SUPPORTED, m_sw->create(SAI_OBJECT_TYPE_BRIDGE_PORT, sai_serialize_object_id(rejected),
                m_switchId, static_cast<uint32_t>(bpAttrs.size()), bpAttrs.data()));
    EXPECT_EQ(0u, m_sw->m_objectHash.at(SAI_OBJECT_TYPE_BRIDGE_PORT).count(sai_serialize_object_id(rejected)));
    EXPECT_TRUE(vppMock().calls.empty());
}

/*
 * Bridge port protection in VPP: a bridge port of a physical port, tagged in
 * VLAN 100, which is routed in virtual router A, whose L3VNI 1000 the tunnel
 * maps both ways. The group members are bridge-port next hops to remote VTEPs
 * over that tunnel. The mock keeps the entries VPP was given.
 */
class SwitchVppBridgePortProtectionVpp : public SwitchVppTunnelNexthop
{
    protected:

        void SetUp() override
        {
            SwitchVppTunnelNexthop::SetUp();

            if (HasFatalFailure())
            {
                return;
            }

            sai_attribute_t attr;

            attr.id = SAI_VIRTUAL_ROUTER_ATTR_SRC_MAC_ADDRESS;
            memcpy(attr.value.mac, VR_MAC, sizeof(sai_mac_t));

            ASSERT_EQ(SAI_STATUS_SUCCESS,
                    m_sw->set(SAI_OBJECT_TYPE_VIRTUAL_ROUTER, sid(m_vrA), &attr));

            m_port = registerPort("bobm1", "Ethernet4", PORT_SW_IF_INDEX);
            m_bp = m_mgr->allocateNewObjectId(SAI_OBJECT_TYPE_BRIDGE_PORT, m_switchId);

            auto battrs = bridgePortAttrs(m_port);

            ASSERT_EQ(SAI_STATUS_SUCCESS,
                    m_sw->create_internal(SAI_OBJECT_TYPE_BRIDGE_PORT, sid(m_bp), m_switchId,
                        static_cast<uint32_t>(battrs.size()), battrs.data()));

            sai_object_id_t rif;

            ASSERT_EQ(SAI_STATUS_SUCCESS, createVlanRif(m_vrA, 100, nullptr, &rif));

            attr.id = SAI_ROUTER_INTERFACE_ATTR_VLAN_ID;

            ASSERT_EQ(SAI_STATUS_SUCCESS,
                    m_sw->get(SAI_OBJECT_TYPE_ROUTER_INTERFACE, sid(rif), 1, &attr));

            m_vlan = attr.value.oid;
            m_member = addVlanMember(m_vlan, m_bp);

            ASSERT_EQ(SAI_STATUS_SUCCESS, createDecapMapEntry(m_vrA, 1000, &m_decapEntry));

            vppMock().calls.clear();
            vppMock().l2Prot.clear();
            vppMock().l2ProtSetCalls = 0;
            vppMock().l2ProtDelCalls = 0;
            vppMock().enabledFeatures.insert("l2-protection");
            g_vxlanTunnelDst.clear();
        }

        static std::string sid(
                sai_object_id_t oid)
        {
            SWSS_LOG_ENTER();

            return sai_serialize_object_id(oid);
        }

        static std::array<uint8_t, 6> macOf(
                const uint8_t *mac)
        {
            SWSS_LOG_ENTER();

            std::array<uint8_t, 6> out;

            memcpy(out.data(), mac, out.size());

            return out;
        }

        // a port whose VPP interface has the given sw_if_index
        sai_object_id_t registerPort(
                const std::string& hwif,
                const std::string& osif,
                uint32_t swIfIndex)
        {
            SWSS_LOG_ENTER();

            auto port = m_mgr->allocateNewObjectId(SAI_OBJECT_TYPE_PORT, m_switchId);

            sai_attribute_t pattr;

            pattr.id = SAI_PORT_ATTR_ADMIN_STATE;
            pattr.value.booldata = false;

            EXPECT_EQ(SAI_STATUS_SUCCESS,
                    m_sw->create_internal(SAI_OBJECT_TYPE_PORT, sid(port), m_switchId, 1, &pattr));
            EXPECT_NE(nullptr, m_sw->m_ifaceRegistry.addPhysicalPort(hwif, osif, port));

            vppMock().swIfIndexByName[hwif] = swIfIndex;

            return port;
        }

        static std::vector<sai_attribute_t> bridgePortAttrs(
                sai_object_id_t port)
        {
            SWSS_LOG_ENTER();

            std::vector<sai_attribute_t> attrs(2);

            attrs[0].id = SAI_BRIDGE_PORT_ATTR_TYPE;
            attrs[0].value.s32 = SAI_BRIDGE_PORT_TYPE_PORT;
            attrs[1].id = SAI_BRIDGE_PORT_ATTR_PORT_ID;
            attrs[1].value.oid = port;

            return attrs;
        }

        sai_object_id_t addVlanMember(
                sai_object_id_t vlan,
                sai_object_id_t bridgePort)
        {
            SWSS_LOG_ENTER();

            sai_object_id_t member;

            EXPECT_EQ(SAI_STATUS_SUCCESS, createTaggedVlanMember(vlan, bridgePort, member));

            return member;
        }

        sai_status_t createTaggedVlanMember(
                sai_object_id_t vlan,
                sai_object_id_t bridgePort,
                sai_object_id_t& member)
        {
            SWSS_LOG_ENTER();

            return createMemberOfVlan(vlan, bridgePort, member, SAI_VLAN_TAGGING_MODE_TAGGED);
        }

        sai_status_t createMemberOfVlan(
                sai_object_id_t vlan,
                sai_object_id_t bridgePort,
                sai_object_id_t& member,
                sai_vlan_tagging_mode_t mode)
        {
            SWSS_LOG_ENTER();

            member = m_mgr->allocateNewObjectId(SAI_OBJECT_TYPE_VLAN_MEMBER, m_switchId);

            sai_attribute_t attrs[3];

            attrs[0].id = SAI_VLAN_MEMBER_ATTR_VLAN_ID;
            attrs[0].value.oid = vlan;
            attrs[1].id = SAI_VLAN_MEMBER_ATTR_BRIDGE_PORT_ID;
            attrs[1].value.oid = bridgePort;
            attrs[2].id = SAI_VLAN_MEMBER_ATTR_VLAN_TAGGING_MODE;
            attrs[2].value.s32 = mode;

            return m_sw->create(SAI_OBJECT_TYPE_VLAN_MEMBER, sid(member), m_switchId, 3, attrs);
        }

        sai_object_id_t createVlan(
                uint16_t vlanId)
        {
            SWSS_LOG_ENTER();

            auto vlan = m_mgr->allocateNewObjectId(SAI_OBJECT_TYPE_VLAN, m_switchId);

            sai_attribute_t attr;

            attr.id = SAI_VLAN_ATTR_VLAN_ID;
            attr.value.u16 = vlanId;

            EXPECT_EQ(SAI_STATUS_SUCCESS,
                    m_sw->create_internal(SAI_OBJECT_TYPE_VLAN, sid(vlan), m_switchId, 1, &attr));

            return vlan;
        }

        // a router interface for the VLAN, in vr
        sai_object_id_t createSvi(
                sai_object_id_t vr,
                sai_object_id_t vlan)
        {
            SWSS_LOG_ENTER();

            sai_attribute_t attrs[3];

            attrs[0].id = SAI_ROUTER_INTERFACE_ATTR_TYPE;
            attrs[0].value.s32 = SAI_ROUTER_INTERFACE_TYPE_VLAN;
            attrs[1].id = SAI_ROUTER_INTERFACE_ATTR_VIRTUAL_ROUTER_ID;
            attrs[1].value.oid = vr;
            attrs[2].id = SAI_ROUTER_INTERFACE_ATTR_VLAN_ID;
            attrs[2].value.oid = vlan;

            auto rif = m_mgr->allocateNewObjectId(SAI_OBJECT_TYPE_ROUTER_INTERFACE, m_switchId);

            EXPECT_EQ(SAI_STATUS_SUCCESS,
                    m_sw->create(SAI_OBJECT_TYPE_ROUTER_INTERFACE, sid(rif), m_switchId, 3, attrs));

            return rif;
        }

        sai_object_id_t createRoutedVlan(
                sai_object_id_t vr,
                uint16_t vlanId)
        {
            SWSS_LOG_ENTER();

            auto vlan = createVlan(vlanId);

            createSvi(vr, vlan);

            return vlan;
        }

        // a request protection has no part in: a VLAN no port is in
        sai_status_t createUnrelatedVlan(
                uint16_t vlanId)
        {
            SWSS_LOG_ENTER();

            auto vlan = m_mgr->allocateNewObjectId(SAI_OBJECT_TYPE_VLAN, m_switchId);

            sai_attribute_t attr;

            attr.id = SAI_VLAN_ATTR_VLAN_ID;
            attr.value.u16 = vlanId;

            return m_sw->create(SAI_OBJECT_TYPE_VLAN, sid(vlan), m_switchId, 1, &attr);
        }

        // the P2P tunnel orchagent creates to a remote VTEP for its protection
        // next hop; it decapsulates with m_decapMap unless given
        sai_object_id_t createPeerTunnel(
                const char *peer,
                const char *vtep = "10.0.0.1",
                sai_object_id_t decapMap = SAI_NULL_OBJECT_ID)
        {
            SWSS_LOG_ENTER();

            auto tunnel = m_mgr->allocateNewObjectId(SAI_OBJECT_TYPE_TUNNEL, m_switchId);

            sai_attribute_t tattrs[6];

            tattrs[0].id = SAI_TUNNEL_ATTR_TYPE;
            tattrs[0].value.s32 = SAI_TUNNEL_TYPE_VXLAN;
            tattrs[1].id = SAI_TUNNEL_ATTR_ENCAP_SRC_IP;
            tattrs[1].value.ipaddr = ipOf(vtep);
            tattrs[2].id = SAI_TUNNEL_ATTR_ENCAP_MAPPERS;
            tattrs[2].value.objlist.count = 1;
            tattrs[2].value.objlist.list = &m_encapMap;
            tattrs[3].id = SAI_TUNNEL_ATTR_DECAP_MAPPERS;
            tattrs[3].value.objlist.count = 1;
            tattrs[3].value.objlist.list = decapMap != SAI_NULL_OBJECT_ID ? &decapMap : &m_decapMap;
            tattrs[4].id = SAI_TUNNEL_ATTR_PEER_MODE;
            tattrs[4].value.s32 = SAI_TUNNEL_PEER_MODE_P2P;
            tattrs[5].id = SAI_TUNNEL_ATTR_ENCAP_DST_IP;
            tattrs[5].value.ipaddr = ipOf(peer);

            EXPECT_EQ(SAI_STATUS_SUCCESS,
                    m_sw->create_internal(SAI_OBJECT_TYPE_TUNNEL, sid(tunnel), m_switchId, 6, tattrs));

            return tunnel;
        }

        // what orchagent creates for a remote VTEP sharing the protected ES
        sai_object_id_t createProtectionNexthop(
                const char *peer,
                sai_object_id_t tunnel = SAI_NULL_OBJECT_ID)
        {
            SWSS_LOG_ENTER();

            auto nh = m_mgr->allocateNewObjectId(SAI_OBJECT_TYPE_NEXT_HOP, m_switchId);

            sai_attribute_t attrs[3];

            attrs[0].id = SAI_NEXT_HOP_ATTR_TYPE;
            attrs[0].value.s32 = SAI_NEXT_HOP_TYPE_BRIDGE_PORT;
            attrs[1].id = SAI_NEXT_HOP_ATTR_IP;
            attrs[1].value.ipaddr = ipOf(peer);
            attrs[2].id = SAI_NEXT_HOP_ATTR_TUNNEL_ID;
            attrs[2].value.oid = tunnel != SAI_NULL_OBJECT_ID ? tunnel : m_tunnel;

            EXPECT_EQ(SAI_STATUS_SUCCESS,
                    m_sw->create(SAI_OBJECT_TYPE_NEXT_HOP, sid(nh), m_switchId, 3, attrs));

            return nh;
        }

        // A protection path to 10.0.0.2 whose decap BVI a router interface
        // of m_vrA, with its kernel netdev in a VRF, pairs with a host tap;
        // its name and bridge domain ID
        std::pair<std::string, uint32_t> protectWithAHostPathToCome()
        {
            SWSS_LOG_ENTER();

            // the kernel VRF comes after the decap, with the router interface
            auto kernelVrf = std::make_shared<bool>(false);

            m_sw->m_tunnel_mgr.m_netdev_master = [kernelVrf](const std::string& netdev)
            {
                SWSS_LOG_ENTER();

                return *kernelVrf && netdev.rfind("Vlan", 0) == 0 ? std::string("Vrft") : std::string();
            };

            m_sw->m_tunnel_mgr.m_disable_ipv6 = [](const std::string&)
            {
                SWSS_LOG_ENTER();

                return SAI_STATUS_SUCCESS;
            };

            m_sw->m_tunnel_mgr.m_add_tc_redirect = [](const std::string&, const std::string&)
            {
                SWSS_LOG_ENTER();

                return SAI_STATUS_SUCCESS;
            };

            auto group = createGroup();

            addGroupMember(group, createProtectionNexthop("10.0.0.2"));

            EXPECT_EQ(SAI_STATUS_SUCCESS, setGroup(group));

            auto bvis = vppCallsTo("create_bvi_interface");

            EXPECT_EQ(1u, bvis.size());

            uint32_t bd = bvis.empty() ? 0 : bvis[0].id;

            EXPECT_EQ(0u, vppMock().lcpPairs.count("bvi" + std::to_string(bd)));

            *kernelVrf = true;

            return {"bvi" + std::to_string(bd), bd};
        }

        // the joins of name to its bridge domain since the calls were cleared
        size_t bridgeJoinsOf(
                const std::string& name)
        {
            SWSS_LOG_ENTER();

            size_t joins = 0;

            for (const auto& c: vppCallsTo("set_sw_interface_l2_bridge"))
            {
                joins += c.name == name && c.flag;
            }

            return joins;
        }

        sai_object_id_t createGroup()
        {
            SWSS_LOG_ENTER();

            auto group = m_mgr->allocateNewObjectId(SAI_OBJECT_TYPE_NEXT_HOP_GROUP, m_switchId);

            sai_attribute_t attr;

            attr.id = SAI_NEXT_HOP_GROUP_ATTR_TYPE;
            attr.value.s32 = SAI_NEXT_HOP_GROUP_TYPE_BRIDGE_PORT;

            EXPECT_EQ(SAI_STATUS_SUCCESS,
                    m_sw->create(SAI_OBJECT_TYPE_NEXT_HOP_GROUP, sid(group), m_switchId, 1, &attr));

            return group;
        }

        sai_status_t createGroupMember(
                sai_object_id_t group,
                sai_object_id_t nh,
                sai_object_id_t& member)
        {
            SWSS_LOG_ENTER();

            member = m_mgr->allocateNewObjectId(SAI_OBJECT_TYPE_NEXT_HOP_GROUP_MEMBER, m_switchId);

            sai_attribute_t attrs[2];

            attrs[0].id = SAI_NEXT_HOP_GROUP_MEMBER_ATTR_NEXT_HOP_GROUP_ID;
            attrs[0].value.oid = group;
            attrs[1].id = SAI_NEXT_HOP_GROUP_MEMBER_ATTR_NEXT_HOP_ID;
            attrs[1].value.oid = nh;

            return m_sw->create(SAI_OBJECT_TYPE_NEXT_HOP_GROUP_MEMBER, sid(member), m_switchId, 2, attrs);
        }

        // a bridge port with an empty group on the protected one's port,
        // whose create fails while VPP fails every set and delete, leaving
        // its entry
        sai_object_id_t createFailedBesideTheBridgePort()
        {
            SWSS_LOG_ENTER();

            auto failed = m_mgr->allocateNewObjectId(SAI_OBJECT_TYPE_BRIDGE_PORT, m_switchId);
            auto battrs = bridgePortAttrs(m_port);

            battrs.emplace_back();
            battrs.back().id = SAI_BRIDGE_PORT_ATTR_BRIDGE_PORT_PROTECTION_NEXT_HOP_GROUP_ID;
            battrs.back().value.oid = createGroup();

            vppMock().l2ProtSetResult = -EIO;
            vppMock().l2ProtDelResult = -EIO;
            EXPECT_NE(SAI_STATUS_SUCCESS, m_sw->create(SAI_OBJECT_TYPE_BRIDGE_PORT, sid(failed), m_switchId,
                        static_cast<uint32_t>(battrs.size()), battrs.data()));
            vppMock().l2ProtSetResult = 0;
            vppMock().l2ProtDelResult = 0;

            EXPECT_EQ(1u, m_sw->m_bp_protection.count(failed));
            EXPECT_FALSE(m_sw->m_bp_protection.at(m_bp).synced);

            return failed;
        }

        sai_object_id_t addGroupMember(
                sai_object_id_t group,
                sai_object_id_t nh)
        {
            SWSS_LOG_ENTER();

            sai_object_id_t member;

            EXPECT_EQ(SAI_STATUS_SUCCESS, createGroupMember(group, nh, member));

            return member;
        }

        sai_status_t setMemberNexthop(
                sai_object_id_t member,
                sai_object_id_t nh)
        {
            SWSS_LOG_ENTER();

            sai_attribute_t attr;

            attr.id = SAI_NEXT_HOP_GROUP_MEMBER_ATTR_NEXT_HOP_ID;
            attr.value.oid = nh;

            return m_sw->set(SAI_OBJECT_TYPE_NEXT_HOP_GROUP_MEMBER, sid(member), &attr);
        }

        sai_object_id_t memberNexthop(
                sai_object_id_t member)
        {
            SWSS_LOG_ENTER();

            sai_attribute_t attr = {};

            attr.id = SAI_NEXT_HOP_GROUP_MEMBER_ATTR_NEXT_HOP_ID;

            EXPECT_EQ(SAI_STATUS_SUCCESS,
                    m_sw->get(SAI_OBJECT_TYPE_NEXT_HOP_GROUP_MEMBER, sid(member), 1, &attr));

            return attr.value.oid;
        }

        sai_status_t setSwitchover()
        {
            SWSS_LOG_ENTER();

            sai_attribute_t attr;

            attr.id = SAI_BRIDGE_PORT_ATTR_BRIDGE_PORT_SET_SWITCHOVER;
            attr.value.booldata = true;

            return m_sw->set(SAI_OBJECT_TYPE_BRIDGE_PORT, sid(m_bp), &attr);
        }

        // VPP refuses a new tunnel to the VTEP, as if one were left over
        static void rejectTunnelTo(
                const char *peer)
        {
            SWSS_LOG_ENTER();

            vppMock().rejectDuplicateVxlanTunnels = true;
            vppMock().activeVxlanTunnels.insert(std::string("10.0.0.1|") + peer + "|4789|4789|1000");
        }

        sai_status_t setGroup(
                sai_object_id_t group,
                sai_object_id_t bridgePort = SAI_NULL_OBJECT_ID)
        {
            SWSS_LOG_ENTER();

            sai_attribute_t attr;

            attr.id = SAI_BRIDGE_PORT_ATTR_BRIDGE_PORT_PROTECTION_NEXT_HOP_GROUP_ID;
            attr.value.oid = group;

            return m_sw->set(SAI_OBJECT_TYPE_BRIDGE_PORT,
                    sid(bridgePort != SAI_NULL_OBJECT_ID ? bridgePort : m_bp), &attr);
        }

        // a bridge port in m_vlan on a port whose VPP interface has the
        // given sw_if_index; resyncs visit the bridge ports in creation order
        sai_object_id_t createBridgePort(
                uint32_t swIfIndex)
        {
            SWSS_LOG_ENTER();

            auto port = registerPort("bobm" + std::to_string(swIfIndex),
                    "Ethernet" + std::to_string(4 * swIfIndex), swIfIndex);
            auto bp = m_mgr->allocateNewObjectId(SAI_OBJECT_TYPE_BRIDGE_PORT, m_switchId);
            auto battrs = bridgePortAttrs(port);

            EXPECT_EQ(SAI_STATUS_SUCCESS, m_sw->create(SAI_OBJECT_TYPE_BRIDGE_PORT, sid(bp), m_switchId,
                        static_cast<uint32_t>(battrs.size()), battrs.data()));

            addVlanMember(m_vlan, bp);

            return bp;
        }

        /*
         * A group on the bridge port with a path from holdVtep to holdPeer,
         * unless that is null, and one from waitVtep to waitPeer, which has
         * no VRF to decapsulate into until waitMap maps: the group goes on
         * without it until then. holdMember and waitMember are their members.
         */
        sai_object_id_t createWaitingGroup(
                sai_object_id_t bridgePort,
                const char *holdVtep,
                const char *holdPeer,
                const std::string& waitVtep,
                const char *waitPeer,
                sai_object_id_t waitMap,
                sai_object_id_t *holdMember = nullptr,
                sai_object_id_t *waitMember = nullptr)
        {
            SWSS_LOG_ENTER();

            auto group = createGroup();

            if (holdPeer != nullptr)
            {
                auto member = addGroupMember(group,
                        createProtectionNexthop(holdPeer, createPeerTunnel(holdPeer, holdVtep)));

                if (holdMember != nullptr)
                {
                    *holdMember = member;
                }
            }

            auto member = addGroupMember(group,
                    createProtectionNexthop(waitPeer, createPeerTunnel(waitPeer, waitVtep.c_str(), waitMap)));

            if (waitMember != nullptr)
            {
                *waitMember = member;
            }

            EXPECT_EQ(SAI_STATUS_SUCCESS, setGroup(group, bridgePort));

            return group;
        }

        // the sw_if_index of the tunnel from src to dst, by modelVxlanTunnelKeys; ~0u if none
        static uint32_t vxlanTunnelBetween(
                const std::string& src,
                const std::string& dst)
        {
            SWSS_LOG_ENTER();

            for (const auto& kv: vppMock().vxlanTunnels)
            {
                if (kv.second.src == src && kv.second.dst == dst)
                {
                    return kv.first;
                }
            }
            return ~0u;
        }

        // whether VPP holds exactly the tunnel for the interface's protection
        static bool protectsWith(
                uint32_t swIfIndex,
                uint32_t tunnel)
        {
            SWSS_LOG_ENTER();

            auto entry = vppEntry(swIfIndex);

            return tunnel != ~0u && entry != nullptr && entry->members.size() == 1 &&
                entry->members[0].tunnel == tunnel;
        }

        static bool unprotected(
                uint32_t swIfIndex)
        {
            SWSS_LOG_ENTER();

            auto entry = vppEntry(swIfIndex);

            return entry == nullptr || entry->members.empty();
        }

        sai_status_t setAdminMode(
                int32_t mode)
        {
            SWSS_LOG_ENTER();

            sai_attribute_t attr;

            attr.id = SAI_BRIDGE_PORT_ATTR_BRIDGE_PORT_PROTECTION_ADMIN_MODE;
            attr.value.s32 = mode;

            return m_sw->set(SAI_OBJECT_TYPE_BRIDGE_PORT, sid(m_bp), &attr);
        }

        sai_attribute_value_t bridgePortAttr(
                sai_attr_id_t id)
        {
            SWSS_LOG_ENTER();

            sai_attribute_t attr = {};

            attr.id = id;

            EXPECT_EQ(SAI_STATUS_SUCCESS, m_sw->get(SAI_OBJECT_TYPE_BRIDGE_PORT, sid(m_bp), 1, &attr));

            return attr.value;
        }

        int32_t state()
        {
            SWSS_LOG_ENTER();

            return bridgePortAttr(SAI_BRIDGE_PORT_ATTR_BRIDGE_PORT_PROTECTION_STATE).s32;
        }

        // what VPP holds for an interface, or null
        static const VppMock::L2Protection* vppEntry(
                uint32_t swIfIndex = PORT_SW_IF_INDEX)
        {
            SWSS_LOG_ENTER();

            auto it = vppMock().l2Prot.find(swIfIndex);

            return it == vppMock().l2Prot.end() ? nullptr : &it->second;
        }

        // what VPP held for the port as ifname joined a bridge domain, or null
        static const VppMock::L2Protection* vppEntryAtJoin(
                const std::string& ifname)
        {
            SWSS_LOG_ENTER();

            auto at = vppMock().l2ProtAtBridgeJoin.find(ifname);

            if (at == vppMock().l2ProtAtBridgeJoin.end())
            {
                return nullptr;
            }

            auto it = at->second.find(PORT_SW_IF_INDEX);

            return it == at->second.end() ? nullptr : &it->second;
        }

        static bool tunnelUp(
                const char *peer,
                uint32_t vni = 1000)
        {
            SWSS_LOG_ENTER();

            return vppMock().activeVxlanTunnels.count(
                    std::string("10.0.0.1|") + peer + "|4789|4789|" + std::to_string(vni)) != 0;
        }

        // VPP applies group B, through 10.0.0.3, on the port's new interface
        // moved without replying, and neither the push of group A, through
        // 10.0.0.2, put back, nor its retry, nor the deletes reach VPP
        void losePushOnAnotherInterface(
                uint32_t moved)
        {
            SWSS_LOG_ENTER();

            auto groupA = createGroup();

            addGroupMember(groupA, createProtectionNexthop("10.0.0.2"));

            auto groupB = createGroup();

            addGroupMember(groupB, createProtectionNexthop("10.0.0.3"));

            EXPECT_EQ(SAI_STATUS_SUCCESS, setGroup(groupA));
            EXPECT_EQ(SAI_STATUS_SUCCESS, setSwitchover());

            vppMock().swIfIndexByName["bobm1"] = moved;
            vppMock().l2ProtSetScript = { { -99, true } };
            vppMock().l2ProtSetResult = -99;
            vppMock().l2ProtDelResult = -99;

            EXPECT_EQ(SAI_STATUS_FAILURE, setGroup(groupB));
            EXPECT_TRUE(vppMock().l2ProtSetScript.empty());
            EXPECT_FALSE(m_sw->m_bp_protection.at(m_bp).synced);
            EXPECT_TRUE(tunnelUp("10.0.0.3"));

            // the retry queued is dropped, for the caller to see VPP as the
            // failures left it
            m_sw->m_bp_protection_resync_pending.clear();
            vppMock().l2ProtSetResult = 0;
        }

        static size_t tunnelAdds()
        {
            SWSS_LOG_ENTER();

            auto calls = vppCallsTo("vpp_vxlan_tunnel_add_del");

            return static_cast<size_t>(std::count_if(calls.begin(), calls.end(),
                        [](const VppCall& c) { return c.flag; }));
        }

        // the sw_if_index of the last tunnel added to a VTEP for a VNI, or ~0
        static uint32_t tunnelIndex(
                const char *peer,
                uint32_t vni = 1000)
        {
            SWSS_LOG_ENTER();

            uint32_t found = ~0u;

            for (const auto& c: vppCallsTo("vpp_vxlan_tunnel_add_del"))
            {
                auto dst = g_vxlanTunnelDst.find(c.sub_id);

                if (c.flag && c.id == vni && dst != g_vxlanTunnelDst.end() && dst->second == peer)
                {
                    found = c.sub_id;
                }
            }

            return found;
        }

        // the member through the tunnel to a VTEP on the L3VNI of vr (VRF A
        // when null), as the VRF's router MAC and table carry it
        VppMock::L2ProtectionMember memberTo(
                const char *peer,
                uint32_t vni = 1000,
                sai_object_id_t vr = SAI_NULL_OBJECT_ID)
        {
            SWSS_LOG_ENTER();

            vr = vr == SAI_NULL_OBJECT_ID ? m_vrA : vr;

            VppMock::L2ProtectionMember member;

            member.tunnel = tunnelIndex(peer, vni);
            member.dstMac = m_sw->m_tunnel_mgr.get_router_mac();
            member.table = tableOf(vr);

            EXPECT_EQ(SAI_STATUS_SUCCESS, m_sw->m_tunnel_mgr.get_vxlan_inner_src_mac(vr, member.srcMac));

            return member;
        }

        sai_object_id_t createVniToVlanEntry(
                sai_object_id_t vlanMap,
                uint32_t vni,
                uint16_t vlan,
                sai_status_t expected = SAI_STATUS_SUCCESS)
        {
            SWSS_LOG_ENTER();

            auto entry = m_mgr->allocateNewObjectId(SAI_OBJECT_TYPE_TUNNEL_MAP_ENTRY, m_switchId);

            sai_attribute_t attrs[4];

            attrs[0].id = SAI_TUNNEL_MAP_ENTRY_ATTR_TUNNEL_MAP_TYPE;
            attrs[0].value.s32 = SAI_TUNNEL_MAP_TYPE_VNI_TO_VLAN_ID;
            attrs[1].id = SAI_TUNNEL_MAP_ENTRY_ATTR_TUNNEL_MAP;
            attrs[1].value.oid = vlanMap;
            attrs[2].id = SAI_TUNNEL_MAP_ENTRY_ATTR_VNI_ID_KEY;
            attrs[2].value.u32 = vni;
            attrs[3].id = SAI_TUNNEL_MAP_ENTRY_ATTR_VLAN_ID_VALUE;
            attrs[3].value.u16 = vlan;

            EXPECT_EQ(expected,
                    m_sw->create(SAI_OBJECT_TYPE_TUNNEL_MAP_ENTRY, sid(entry), m_switchId, 4, attrs));

            return entry;
        }

        // a VXLAN tunnel from 10.0.0.1 decapsulating with vlanMap; without
        // a vtep, a static tunnel that only a termination entry ties to one
        sai_object_id_t createL2VniTunnel(
                sai_object_id_t vlanMap,
                const char *vtep)
        {
            SWSS_LOG_ENTER();

            auto tunnel = m_mgr->allocateNewObjectId(SAI_OBJECT_TYPE_TUNNEL, m_switchId);

            sai_attribute_t attrs[4];
            uint32_t count = 0;

            attrs[count].id = SAI_TUNNEL_ATTR_TYPE;
            attrs[count++].value.s32 = SAI_TUNNEL_TYPE_VXLAN;
            attrs[count].id = SAI_TUNNEL_ATTR_ENCAP_SRC_IP;
            attrs[count++].value.ipaddr = ipv4("10.0.0.1");
            attrs[count].id = SAI_TUNNEL_ATTR_DECAP_MAPPERS;
            attrs[count].value.objlist.count = 1;
            attrs[count++].value.objlist.list = &vlanMap;
            if (vtep)
            {
                attrs[count].id = SAI_TUNNEL_ATTR_ENCAP_DST_IP;
                attrs[count++].value.ipaddr = ipv4(vtep);
            }

            EXPECT_EQ(SAI_STATUS_SUCCESS,
                    m_sw->create(SAI_OBJECT_TYPE_TUNNEL, sid(tunnel), m_switchId, count, attrs));

            return tunnel;
        }

        // a P2P termination entry from peer to 10.0.0.1 for tunnel
        sai_status_t createStaticTerm(
                sai_object_id_t tunnel,
                const char *peer,
                sai_object_id_t& term)
        {
            SWSS_LOG_ENTER();

            term = m_mgr->allocateNewObjectId(SAI_OBJECT_TYPE_TUNNEL_TERM_TABLE_ENTRY, m_switchId);

            sai_attribute_t attrs[6];

            attrs[0].id = SAI_TUNNEL_TERM_TABLE_ENTRY_ATTR_VR_ID;
            attrs[0].value.oid = m_defaultVr;
            attrs[1].id = SAI_TUNNEL_TERM_TABLE_ENTRY_ATTR_TYPE;
            attrs[1].value.s32 = SAI_TUNNEL_TERM_TABLE_ENTRY_TYPE_P2P;
            attrs[2].id = SAI_TUNNEL_TERM_TABLE_ENTRY_ATTR_TUNNEL_TYPE;
            attrs[2].value.s32 = SAI_TUNNEL_TYPE_VXLAN;
            attrs[3].id = SAI_TUNNEL_TERM_TABLE_ENTRY_ATTR_ACTION_TUNNEL_ID;
            attrs[3].value.oid = tunnel;
            attrs[4].id = SAI_TUNNEL_TERM_TABLE_ENTRY_ATTR_DST_IP;
            attrs[4].value.ipaddr = ipv4("10.0.0.1");
            attrs[5].id = SAI_TUNNEL_TERM_TABLE_ENTRY_ATTR_SRC_IP;
            attrs[5].value.ipaddr = ipv4(peer);

            return m_sw->create(SAI_OBJECT_TYPE_TUNNEL_TERM_TABLE_ENTRY, sid(term), m_switchId, 6, attrs);
        }

        static constexpr uint32_t PORT_SW_IF_INDEX = 7;

        static constexpr uint8_t VR_MAC[6] = { 0x02, 0x11, 0x22, 0x33, 0x44, 0x55 };

        sai_object_id_t m_port = SAI_NULL_OBJECT_ID;
        sai_object_id_t m_bp = SAI_NULL_OBJECT_ID;
        sai_object_id_t m_vlan = SAI_NULL_OBJECT_ID;
        sai_object_id_t m_member = SAI_NULL_OBJECT_ID;
        sai_object_id_t m_decapEntry = SAI_NULL_OBJECT_ID;
};

constexpr uint32_t SwitchVppBridgePortProtectionVpp::PORT_SW_IF_INDEX;
constexpr uint8_t SwitchVppBridgePortProtectionVpp::VR_MAC[6];

/*
 * Attaching a group programs the port standby, with a VXLAN tunnel per
 * member on the L3VNI of the port's VRF, in member creation order. Members
 * of a group no bridge port uses program nothing.
 */
TEST_F(SwitchVppBridgePortProtectionVpp, AttachPushesStandbyMembersOverTheL3VniTunnels)
{
    auto nh2 = createProtectionNexthop("10.0.0.2");
    auto nh3 = createProtectionNexthop("10.0.0.3");
    auto group = createGroup();

    addGroupMember(group, nh2);
    addGroupMember(group, nh3);

    EXPECT_EQ(0u, tunnelAdds());
    EXPECT_EQ(0u, vppMock().l2ProtSetCalls);

    ASSERT_EQ(SAI_STATUS_SUCCESS, setGroup(group));

    auto tunnels = vppCallsTo("vpp_vxlan_tunnel_add_del");

    ASSERT_EQ(2u, tunnels.size());
    EXPECT_EQ(1000u, tunnels[0].id);
    EXPECT_EQ(1000u, tunnels[1].id);
    EXPECT_TRUE(tunnelUp("10.0.0.2"));
    EXPECT_TRUE(tunnelUp("10.0.0.3"));
    EXPECT_TRUE(g_vxlanTunnelDecapAny.at(tunnelIndex("10.0.0.2")));

    auto entry = vppEntry();

    ASSERT_NE(nullptr, entry);
    EXPECT_FALSE(entry->active);
    EXPECT_EQ(macOf(VR_MAC), entry->members[0].srcMac);
    ASSERT_EQ(2u, entry->members.size());
    EXPECT_EQ(memberTo("10.0.0.2"), entry->members[0]);
    EXPECT_EQ(memberTo("10.0.0.3"), entry->members[1]);

    EXPECT_EQ(SAI_BRIDGE_PORT_PROTECTION_STATE_PRIMARY, state());
    EXPECT_EQ(group, bridgePortAttr(SAI_BRIDGE_PORT_ATTR_BRIDGE_PORT_PROTECTION_NEXT_HOP_GROUP_ID).oid);
}

/*
 * The administrative mode and the switchover trigger move the path VPP
 * forwards on, AUTO keeps it, and a push VPP already has is not repeated.
 */
TEST_F(SwitchVppBridgePortProtectionVpp, AdminModeAndSwitchoverSelectTheActivePath)
{
    auto group = createGroup();

    addGroupMember(group, createProtectionNexthop("10.0.0.2"));

    ASSERT_EQ(SAI_STATUS_SUCCESS, setGroup(group));
    ASSERT_NE(nullptr, vppEntry());
    EXPECT_FALSE(vppEntry()->active);

    ASSERT_EQ(SAI_STATUS_SUCCESS, setAdminMode(SAI_BRIDGE_PORT_PROTECTION_ADMIN_MODE_PROTECTION));
    EXPECT_TRUE(vppEntry()->active);
    EXPECT_EQ(SAI_BRIDGE_PORT_PROTECTION_STATE_PROTECTION, state());

    ASSERT_EQ(SAI_STATUS_SUCCESS, setAdminMode(SAI_BRIDGE_PORT_PROTECTION_ADMIN_MODE_PRIMARY));
    EXPECT_FALSE(vppEntry()->active);
    EXPECT_EQ(SAI_BRIDGE_PORT_PROTECTION_STATE_PRIMARY, state());

    auto sets = vppMock().l2ProtSetCalls;

    ASSERT_EQ(SAI_STATUS_SUCCESS, setAdminMode(SAI_BRIDGE_PORT_PROTECTION_ADMIN_MODE_AUTO));
    EXPECT_FALSE(vppEntry()->active);
    EXPECT_EQ(sets, vppMock().l2ProtSetCalls);

    sai_attribute_t attr;

    attr.id = SAI_BRIDGE_PORT_ATTR_BRIDGE_PORT_SET_SWITCHOVER;
    attr.value.booldata = true;

    ASSERT_EQ(SAI_STATUS_SUCCESS, m_sw->set(SAI_OBJECT_TYPE_BRIDGE_PORT, sid(m_bp), &attr));
    EXPECT_TRUE(vppEntry()->active);
    EXPECT_EQ(SAI_BRIDGE_PORT_PROTECTION_STATE_PROTECTION, state());
}

/*
 * Group members follow while the group is attached, and the tunnel of a
 * removed member goes with it. Removing a member must not need a next hop a
 * route could use.
 */
TEST_F(SwitchVppBridgePortProtectionVpp, MembersFollowTheAttachedGroup)
{
    auto group = createGroup();

    ASSERT_EQ(SAI_STATUS_SUCCESS, setGroup(group));
    ASSERT_NE(nullptr, vppEntry());
    EXPECT_TRUE(vppEntry()->members.empty());

    auto nh = createProtectionNexthop("10.0.0.2");
    auto member = addGroupMember(group, nh);

    ASSERT_EQ(1u, vppEntry()->members.size());
    EXPECT_EQ(memberTo("10.0.0.2"), vppEntry()->members[0]);

    ASSERT_EQ(SAI_STATUS_SUCCESS, m_sw->remove(SAI_OBJECT_TYPE_NEXT_HOP_GROUP_MEMBER, sid(member)));
    EXPECT_TRUE(vppEntry()->members.empty());
    EXPECT_FALSE(tunnelUp("10.0.0.2"));

    EXPECT_EQ(SAI_STATUS_SUCCESS, m_sw->remove(SAI_OBJECT_TYPE_NEXT_HOP, sid(nh)));
}

/*
 * A member is usable once its VRF's VNI decapsulates back into that VRF, and
 * stops being usable when that mapping goes. One added to the attached group
 * meanwhile waits too; it is not refused.
 */
TEST_F(SwitchVppBridgePortProtectionVpp, MembersWaitForTheL3VniDecapMapping)
{
    ASSERT_EQ(SAI_STATUS_SUCCESS, m_sw->remove(SAI_OBJECT_TYPE_TUNNEL_MAP_ENTRY, sid(m_decapEntry)));

    auto group = createGroup();

    addGroupMember(group, createProtectionNexthop("10.0.0.2"));

    ASSERT_EQ(SAI_STATUS_SUCCESS, setGroup(group));
    ASSERT_NE(nullptr, vppEntry());
    EXPECT_TRUE(vppEntry()->members.empty());
    EXPECT_FALSE(tunnelUp("10.0.0.2"));

    addGroupMember(group, createProtectionNexthop("10.0.0.3"));
    EXPECT_TRUE(vppEntry()->members.empty());

    ASSERT_EQ(SAI_STATUS_SUCCESS, createDecapMapEntry(m_vrA, 1000, &m_decapEntry));
    ASSERT_EQ(2u, vppEntry()->members.size());
    EXPECT_EQ(memberTo("10.0.0.2"), vppEntry()->members[0]);
    EXPECT_EQ(memberTo("10.0.0.3"), vppEntry()->members[1]);

    ASSERT_EQ(SAI_STATUS_SUCCESS, m_sw->remove(SAI_OBJECT_TYPE_TUNNEL_MAP_ENTRY, sid(m_decapEntry)));
    EXPECT_TRUE(vppEntry()->members.empty());
    EXPECT_FALSE(tunnelUp("10.0.0.2"));
    EXPECT_FALSE(tunnelUp("10.0.0.3"));
}

/*
 * The inner destination MAC is the tunnel's peer router MAC, else the
 * switch's VXLAN default router MAC; the inner source MAC is the VRF's
 * router MAC. VPP follows changes to any of them.
 */
TEST_F(SwitchVppBridgePortProtectionVpp, InnerMacsFollowTheirAttributes)
{
    const uint8_t routerMac[6] = { 0x02, 0xaa, 0xbb, 0xcc, 0xdd, 0x01 };
    const uint8_t tunnelMac[6] = { 0x02, 0xaa, 0xbb, 0xcc, 0xdd, 0x02 };
    const uint8_t vrMac[6] = { 0x02, 0xaa, 0xbb, 0xcc, 0xdd, 0x03 };

    auto group = createGroup();

    addGroupMember(group, createProtectionNexthop("10.0.0.2"));

    ASSERT_EQ(SAI_STATUS_SUCCESS, setGroup(group));
    ASSERT_NE(nullptr, vppEntry());
    ASSERT_EQ(1u, vppEntry()->members.size());

    sai_attribute_t attr;

    attr.id = SAI_SWITCH_ATTR_VXLAN_DEFAULT_ROUTER_MAC;
    memcpy(attr.value.mac, routerMac, sizeof(sai_mac_t));

    ASSERT_EQ(SAI_STATUS_SUCCESS, m_sw->set(SAI_OBJECT_TYPE_SWITCH, sid(m_switchId), &attr));
    EXPECT_EQ(macOf(routerMac), vppEntry()->members[0].dstMac);

    attr.id = SAI_TUNNEL_ATTR_VXLAN_TUNNEL_MAC;
    memcpy(attr.value.mac, tunnelMac, sizeof(sai_mac_t));

    ASSERT_EQ(SAI_STATUS_SUCCESS, m_sw->set(SAI_OBJECT_TYPE_TUNNEL, sid(m_tunnel), &attr));
    EXPECT_EQ(macOf(tunnelMac), vppEntry()->members[0].dstMac);

    attr.id = SAI_VIRTUAL_ROUTER_ATTR_SRC_MAC_ADDRESS;
    memcpy(attr.value.mac, vrMac, sizeof(sai_mac_t));

    ASSERT_EQ(SAI_STATUS_SUCCESS, m_sw->set(SAI_OBJECT_TYPE_VIRTUAL_ROUTER, sid(m_vrA), &attr));
    EXPECT_EQ(macOf(vrMac), vppEntry()->members[0].srcMac);

    // still the one tunnel
    EXPECT_EQ(1u, tunnelAdds());
}

/*
 * A tunnel MAC the protection members through the tunnel cannot take is
 * refused, and VPP ends on the MAC they had, also after it applied the new
 * one but reported a failure.
 */
TEST_F(SwitchVppBridgePortProtectionVpp, FailedTunnelMacSetKeepsTheOldMac)
{
    const uint8_t mac1[6] = { 0x02, 0xaa, 0xbb, 0xcc, 0xdd, 0x05 };
    const uint8_t mac2[6] = { 0x02, 0xaa, 0xbb, 0xcc, 0xdd, 0x06 };

    auto group = createGroup();

    addGroupMember(group, createProtectionNexthop("10.0.0.2"));

    ASSERT_EQ(SAI_STATUS_SUCCESS, setGroup(group));
    ASSERT_NE(nullptr, vppEntry());
    ASSERT_EQ(1u, vppEntry()->members.size());

    const auto routerMac = m_sw->m_tunnel_mgr.get_router_mac();

    sai_attribute_t attr;

    attr.id = SAI_TUNNEL_ATTR_VXLAN_TUNNEL_MAC;
    memcpy(attr.value.mac, mac1, sizeof(sai_mac_t));

    vppMock().l2ProtSetResult = -EIO;

    EXPECT_EQ(SAI_STATUS_FAILURE, m_sw->set(SAI_OBJECT_TYPE_TUNNEL, sid(m_tunnel), &attr));
    EXPECT_EQ(nullptr, m_sw->stored_attr(SAI_OBJECT_TYPE_TUNNEL, sid(m_tunnel), SAI_TUNNEL_ATTR_VXLAN_TUNNEL_MAC));
    ASSERT_NE(nullptr, vppEntry());
    EXPECT_EQ(routerMac, vppEntry()->members[0].dstMac);

    vppMock().l2ProtSetResult = 0;

    ASSERT_EQ(SAI_STATUS_SUCCESS, m_sw->set(SAI_OBJECT_TYPE_TUNNEL, sid(m_tunnel), &attr));
    EXPECT_EQ(macOf(mac1), vppEntry()->members[0].dstMac);

    vppMock().l2ProtSetScript = { { -99, true } };
    memcpy(attr.value.mac, mac2, sizeof(sai_mac_t));

    EXPECT_EQ(SAI_STATUS_FAILURE, m_sw->set(SAI_OBJECT_TYPE_TUNNEL, sid(m_tunnel), &attr));

    auto stored = m_sw->stored_attr(SAI_OBJECT_TYPE_TUNNEL, sid(m_tunnel), SAI_TUNNEL_ATTR_VXLAN_TUNNEL_MAC);

    ASSERT_NE(nullptr, stored);
    EXPECT_EQ(macOf(mac1), macOf(stored->value.mac));
    ASSERT_NE(nullptr, vppEntry());
    EXPECT_EQ(macOf(mac1), vppEntry()->members[0].dstMac);
    EXPECT_TRUE(m_sw->m_bp_protection.at(m_bp).synced);
}

/*
 * Only the bridge ports with a member through the tunnel follow its MAC: a
 * push failing for another one does not refuse the MAC.
 */
TEST_F(SwitchVppBridgePortProtectionVpp, TunnelMacSetSyncsOnlyTheGroupsThroughIt)
{
    const uint8_t mac[6] = { 0x02, 0xaa, 0xbb, 0xcc, 0xdd, 0x07 };

    auto group = createGroup();

    addGroupMember(group, createProtectionNexthop("10.0.0.2"));

    ASSERT_EQ(SAI_STATUS_SUCCESS, setGroup(group));

    // VPP out of step with the bridge port, and refusing pushes
    vppMock().l2ProtSetResult = -EIO;

    EXPECT_EQ(SAI_STATUS_FAILURE, setSwitchover());
    ASSERT_FALSE(m_sw->m_bp_protection.at(m_bp).synced);
    ASSERT_EQ(1u, m_sw->m_bp_protection_resync_pending.count(group));

    // drop the retry queued, to count only what the MAC sets sync
    m_sw->m_bp_protection_resync_pending.clear();

    auto other = createPeerTunnel("10.0.0.3");
    auto sets = vppMock().l2ProtSetCalls;

    sai_attribute_t attr;

    attr.id = SAI_TUNNEL_ATTR_VXLAN_TUNNEL_MAC;
    memcpy(attr.value.mac, mac, sizeof(sai_mac_t));

    EXPECT_EQ(SAI_STATUS_SUCCESS, m_sw->set(SAI_OBJECT_TYPE_TUNNEL, sid(other), &attr));
    EXPECT_EQ(sets, vppMock().l2ProtSetCalls);

    EXPECT_EQ(SAI_STATUS_FAILURE, m_sw->set(SAI_OBJECT_TYPE_TUNNEL, sid(m_tunnel), &attr));
    EXPECT_LT(sets, vppMock().l2ProtSetCalls);

    vppMock().l2ProtSetResult = 0;
}

/*
 * Nor does the MAC set push a bridge port whose group has no member through
 * the tunnel, while another's group has one.
 */
TEST_F(SwitchVppBridgePortProtectionVpp, TunnelMacSetLeavesTheGroupsNotThroughIt)
{
    const uint8_t mac[6] = { 0x02, 0xaa, 0xbb, 0xcc, 0xdd, 0x08 };

    auto group = createGroup();

    addGroupMember(group, createProtectionNexthop("10.0.0.2"));

    ASSERT_EQ(SAI_STATUS_SUCCESS, setGroup(group));
    ASSERT_TRUE(m_sw->m_bp_protection.at(m_bp).synced);

    auto port = registerPort("bobm2", "Ethernet8", 8);
    auto bp = m_mgr->allocateNewObjectId(SAI_OBJECT_TYPE_BRIDGE_PORT, m_switchId);
    auto battrs = bridgePortAttrs(port);

    ASSERT_EQ(SAI_STATUS_SUCCESS, m_sw->create(SAI_OBJECT_TYPE_BRIDGE_PORT, sid(bp), m_switchId,
                static_cast<uint32_t>(battrs.size()), battrs.data()));

    addVlanMember(m_vlan, bp);

    auto otherGroup = createGroup();

    addGroupMember(otherGroup, createProtectionNexthop("10.0.0.3", createPeerTunnel("10.0.0.3")));

    sai_attribute_t attr;

    attr.id = SAI_BRIDGE_PORT_ATTR_BRIDGE_PORT_PROTECTION_NEXT_HOP_GROUP_ID;
    attr.value.oid = otherGroup;

    ASSERT_EQ(SAI_STATUS_SUCCESS, m_sw->set(SAI_OBJECT_TYPE_BRIDGE_PORT, sid(bp), &attr));

    // the other bridge port out of step with VPP, which refuses its pushes
    vppMock().l2ProtSetResult = -EIO;

    attr.id = SAI_BRIDGE_PORT_ATTR_BRIDGE_PORT_SET_SWITCHOVER;
    attr.value.booldata = true;

    EXPECT_EQ(SAI_STATUS_FAILURE, m_sw->set(SAI_OBJECT_TYPE_BRIDGE_PORT, sid(bp), &attr));
    ASSERT_FALSE(m_sw->m_bp_protection.at(bp).synced);

    // drop the retry queued, to count only what the MAC set syncs
    m_sw->m_bp_protection_resync_pending.clear();

    // VPP takes one more push
    vppMock().l2ProtSetScript.push_back({0, true});

    auto sets = vppMock().l2ProtSetCalls;

    attr.id = SAI_TUNNEL_ATTR_VXLAN_TUNNEL_MAC;
    memcpy(attr.value.mac, mac, sizeof(sai_mac_t));

    EXPECT_EQ(SAI_STATUS_SUCCESS, m_sw->set(SAI_OBJECT_TYPE_TUNNEL, sid(m_tunnel), &attr));
    EXPECT_EQ(sets + 1, vppMock().l2ProtSetCalls);
    ASSERT_NE(nullptr, vppEntry());
    ASSERT_EQ(1u, vppEntry()->members.size());
    EXPECT_EQ(macOf(mac), vppEntry()->members[0].dstMac);
    EXPECT_FALSE(m_sw->m_bp_protection.at(bp).synced);

    vppMock().l2ProtSetResult = 0;
}

/*
 * A MAC set VPP refuses for one bridge port's group goes back on every group
 * through the tunnel, one VPP already took it for included.
 */
TEST_F(SwitchVppBridgePortProtectionVpp, FailedTunnelMacSetRestoresEveryGroupThroughIt)
{
    const uint8_t mac[6] = { 0x02, 0xaa, 0xbb, 0xcc, 0xdd, 0x09 };

    auto group = createGroup();

    addGroupMember(group, createProtectionNexthop("10.0.0.2"));

    ASSERT_EQ(SAI_STATUS_SUCCESS, setGroup(group));

    auto port = registerPort("bobm2", "Ethernet8", 8);
    auto bp = m_mgr->allocateNewObjectId(SAI_OBJECT_TYPE_BRIDGE_PORT, m_switchId);
    auto battrs = bridgePortAttrs(port);

    ASSERT_EQ(SAI_STATUS_SUCCESS, m_sw->create(SAI_OBJECT_TYPE_BRIDGE_PORT, sid(bp), m_switchId,
                static_cast<uint32_t>(battrs.size()), battrs.data()));

    addVlanMember(m_vlan, bp);

    auto otherGroup = createGroup();

    addGroupMember(otherGroup, createProtectionNexthop("10.0.0.3"));

    sai_attribute_t attr;

    attr.id = SAI_BRIDGE_PORT_ATTR_BRIDGE_PORT_PROTECTION_NEXT_HOP_GROUP_ID;
    attr.value.oid = otherGroup;

    ASSERT_EQ(SAI_STATUS_SUCCESS, m_sw->set(SAI_OBJECT_TYPE_BRIDGE_PORT, sid(bp), &attr));
    ASSERT_NE(nullptr, vppEntry());
    ASSERT_NE(nullptr, vppEntry(8));

    const auto routerMac = m_sw->m_tunnel_mgr.get_router_mac();

    ASSERT_EQ(routerMac, vppEntry()->members.at(0).dstMac);
    ASSERT_EQ(routerMac, vppEntry(8)->members.at(0).dstMac);

    // VPP takes the first group's push and refuses the second's
    vppMock().l2ProtSetScript = { { 0, true }, { -EIO, false } };

    auto sets = vppMock().l2ProtSetCalls;

    attr.id = SAI_TUNNEL_ATTR_VXLAN_TUNNEL_MAC;
    memcpy(attr.value.mac, mac, sizeof(sai_mac_t));

    EXPECT_EQ(SAI_STATUS_FAILURE, m_sw->set(SAI_OBJECT_TYPE_TUNNEL, sid(m_tunnel), &attr));
    EXPECT_EQ(sets + 4, vppMock().l2ProtSetCalls);
    EXPECT_EQ(nullptr, m_sw->stored_attr(SAI_OBJECT_TYPE_TUNNEL, sid(m_tunnel), SAI_TUNNEL_ATTR_VXLAN_TUNNEL_MAC));
    EXPECT_EQ(routerMac, vppEntry()->members.at(0).dstMac);
    EXPECT_EQ(routerMac, vppEntry(8)->members.at(0).dstMac);
    EXPECT_TRUE(m_sw->m_bp_protection.at(m_bp).synced);
    EXPECT_TRUE(m_sw->m_bp_protection.at(bp).synced);
}

/*
 * A protection member and an EVPN route next hop to the same VTEP and L3VNI
 * share one VPP tunnel, which stays until the last of them goes, in either
 * order.
 */
TEST_F(SwitchVppBridgePortProtectionVpp, TunnelIsSharedWithRouteNexthops)
{
    auto group = createGroup();

    addGroupMember(group, createProtectionNexthop("10.0.0.2"));

    // protection first, the route next hop last
    ASSERT_EQ(SAI_STATUS_SUCCESS, setGroup(group));

    sai_object_id_t routeNh;

    ASSERT_EQ(SAI_STATUS_SUCCESS, createNexthop(1000, routeNh));
    EXPECT_EQ(1u, tunnelAdds());

    ASSERT_EQ(SAI_STATUS_SUCCESS, setGroup(SAI_NULL_OBJECT_ID));
    EXPECT_EQ(nullptr, vppEntry());
    EXPECT_EQ(1u, vppMock().l2ProtDelCalls);
    EXPECT_TRUE(tunnelUp("10.0.0.2"));

    ASSERT_EQ(SAI_STATUS_SUCCESS, m_sw->remove(SAI_OBJECT_TYPE_NEXT_HOP, sid(routeNh)));
    EXPECT_FALSE(tunnelUp("10.0.0.2"));

    // the route next hop first, protection last
    vppMock().calls.clear();

    ASSERT_EQ(SAI_STATUS_SUCCESS, createNexthop(1000, routeNh));
    ASSERT_EQ(SAI_STATUS_SUCCESS, setGroup(group));
    EXPECT_EQ(1u, tunnelAdds());
    ASSERT_NE(nullptr, vppEntry());
    ASSERT_EQ(1u, vppEntry()->members.size());
    EXPECT_EQ(memberTo("10.0.0.2"), vppEntry()->members[0]);

    ASSERT_EQ(SAI_STATUS_SUCCESS, m_sw->remove(SAI_OBJECT_TYPE_NEXT_HOP, sid(routeNh)));
    EXPECT_TRUE(tunnelUp("10.0.0.2"));

    ASSERT_EQ(SAI_STATUS_SUCCESS, setGroup(SAI_NULL_OBJECT_ID));
    EXPECT_FALSE(tunnelUp("10.0.0.2"));
}

/*
 * A protection path decapsulates into its VRF, so it cannot take a tunnel
 * that an L2VNI shares in its VLAN.
 */
TEST_F(SwitchVppBridgePortProtectionVpp, ProtectionCannotTakeATunnelSharedWithAnL2Vni)
{
    vppMock().modelVxlanTunnelKeys = true;

    sai_object_id_t nh;
    uint32_t tunnel = nexthopOfUnmappedL3Vni(4000, REMOTE_ROUTER_MAC, nh);
    sai_object_id_t l2Entry;

    ASSERT_EQ(SAI_STATUS_SUCCESS, mapL2Vni("10.0.0.2", 4000, 300, l2Entry));

    auto vr = createVr();

    createEncapMapEntry(vr, 4000);
    ASSERT_EQ(SAI_STATUS_SUCCESS, createDecapMapEntry(vr, 4000));

    vppMock().calls.clear();
    vppMock().deletedVxlanTunnels.clear();

    TunnelManager::ProtectionTunnel out;

    EXPECT_EQ(SAI_STATUS_OBJECT_IN_USE, m_sw->m_tunnel_mgr.acquire_protection_vxlan_tunnel(
                createProtectionNexthop("10.0.0.2"), vr, out));
    EXPECT_FALSE(vppMock().vxlanTunnels.at(tunnel).decapAny);
    EXPECT_TRUE(bridgingOf(tunnel).empty());
    EXPECT_TRUE(vppMock().deletedVxlanTunnels.empty());
}

/*
 * Nor can it take a tunnel an L2VNI holds alone, and it does not ask VPP for
 * a second tunnel with the same key.
 */
TEST_F(SwitchVppBridgePortProtectionVpp, ProtectionCannotTakeATunnelAnL2VniHoldsAlone)
{
    vppMock().modelVxlanTunnelKeys = true;

    sai_object_id_t l2Entry;

    ASSERT_EQ(SAI_STATUS_SUCCESS, mapL2Vni("10.0.0.2", 4000, 300, l2Entry));

    uint32_t tunnel = vxlanTunnelTo("10.0.0.2");

    ASSERT_NE(~0u, tunnel);

    auto vr = createVr();

    createEncapMapEntry(vr, 4000);
    ASSERT_EQ(SAI_STATUS_SUCCESS, createDecapMapEntry(vr, 4000));

    vppMock().calls.clear();
    vppMock().deletedVxlanTunnels.clear();

    TunnelManager::ProtectionTunnel out;

    EXPECT_EQ(SAI_STATUS_OBJECT_IN_USE, m_sw->m_tunnel_mgr.acquire_protection_vxlan_tunnel(
                createProtectionNexthop("10.0.0.2"), vr, out));
    EXPECT_EQ(0u, tunnelAdds());
    EXPECT_EQ(0u, vppMock().refusedVxlanTunnelAdds);
    EXPECT_FALSE(vppMock().vxlanTunnels.at(tunnel).decapAny);
    EXPECT_TRUE(vppMock().deletedVxlanTunnels.empty());
}

/*
 * A protection path refused for the static L2 tunnel to its peer on its VNI
 * gets the key when the termination entry that made the tunnel goes.
 */
TEST_F(SwitchVppBridgePortProtectionVpp, RemovedStaticTermLetsTheProtectionPathIn)
{
    vppMock().modelVxlanTunnelKeys = true;

    ASSERT_EQ(SAI_STATUS_SUCCESS, m_sw->remove(SAI_OBJECT_TYPE_TUNNEL_MAP_ENTRY, sid(m_decapEntry)));

    auto group = createGroup();

    addGroupMember(group, createProtectionNexthop("10.0.0.2"));

    ASSERT_EQ(SAI_STATUS_SUCCESS, setGroup(group));
    ASSERT_NE(nullptr, vppEntry());
    EXPECT_TRUE(vppEntry()->members.empty());

    // a static tunnel: only its termination entry names the remote VTEP
    auto vlanMap = createMap(SAI_TUNNEL_MAP_TYPE_VNI_TO_VLAN_ID);
    auto staticTunnel = m_mgr->allocateNewObjectId(SAI_OBJECT_TYPE_TUNNEL, m_switchId);

    sai_attribute_t tattrs[3];

    tattrs[0].id = SAI_TUNNEL_ATTR_TYPE;
    tattrs[0].value.s32 = SAI_TUNNEL_TYPE_VXLAN;
    tattrs[1].id = SAI_TUNNEL_ATTR_ENCAP_SRC_IP;
    tattrs[1].value.ipaddr = ipv4("10.0.0.1");
    tattrs[2].id = SAI_TUNNEL_ATTR_DECAP_MAPPERS;
    tattrs[2].value.objlist.count = 1;
    tattrs[2].value.objlist.list = &vlanMap;

    ASSERT_EQ(SAI_STATUS_SUCCESS,
            m_sw->create(SAI_OBJECT_TYPE_TUNNEL, sid(staticTunnel), m_switchId, 3, tattrs));

    auto vlanEntry = m_mgr->allocateNewObjectId(SAI_OBJECT_TYPE_TUNNEL_MAP_ENTRY, m_switchId);

    sai_attribute_t eattrs[4];

    eattrs[0].id = SAI_TUNNEL_MAP_ENTRY_ATTR_TUNNEL_MAP_TYPE;
    eattrs[0].value.s32 = SAI_TUNNEL_MAP_TYPE_VNI_TO_VLAN_ID;
    eattrs[1].id = SAI_TUNNEL_MAP_ENTRY_ATTR_TUNNEL_MAP;
    eattrs[1].value.oid = vlanMap;
    eattrs[2].id = SAI_TUNNEL_MAP_ENTRY_ATTR_VNI_ID_KEY;
    eattrs[2].value.u32 = 1000;
    eattrs[3].id = SAI_TUNNEL_MAP_ENTRY_ATTR_VLAN_ID_VALUE;
    eattrs[3].value.u16 = 300;

    ASSERT_EQ(SAI_STATUS_SUCCESS,
            m_sw->create(SAI_OBJECT_TYPE_TUNNEL_MAP_ENTRY, sid(vlanEntry), m_switchId, 4, eattrs));

    auto term = m_mgr->allocateNewObjectId(SAI_OBJECT_TYPE_TUNNEL_TERM_TABLE_ENTRY, m_switchId);

    sai_attribute_t mattrs[6];

    mattrs[0].id = SAI_TUNNEL_TERM_TABLE_ENTRY_ATTR_VR_ID;
    mattrs[0].value.oid = m_defaultVr;
    mattrs[1].id = SAI_TUNNEL_TERM_TABLE_ENTRY_ATTR_TYPE;
    mattrs[1].value.s32 = SAI_TUNNEL_TERM_TABLE_ENTRY_TYPE_P2P;
    mattrs[2].id = SAI_TUNNEL_TERM_TABLE_ENTRY_ATTR_TUNNEL_TYPE;
    mattrs[2].value.s32 = SAI_TUNNEL_TYPE_VXLAN;
    mattrs[3].id = SAI_TUNNEL_TERM_TABLE_ENTRY_ATTR_ACTION_TUNNEL_ID;
    mattrs[3].value.oid = staticTunnel;
    mattrs[4].id = SAI_TUNNEL_TERM_TABLE_ENTRY_ATTR_DST_IP;
    mattrs[4].value.ipaddr = ipv4("10.0.0.1");
    mattrs[5].id = SAI_TUNNEL_TERM_TABLE_ENTRY_ATTR_SRC_IP;
    mattrs[5].value.ipaddr = ipv4("10.0.0.2");

    ASSERT_EQ(SAI_STATUS_SUCCESS,
            m_sw->create(SAI_OBJECT_TYPE_TUNNEL_TERM_TABLE_ENTRY, sid(term), m_switchId, 6, mattrs));

    uint32_t l2Tunnel = vxlanTunnelTo("10.0.0.2");

    ASSERT_NE(~0u, l2Tunnel);

    // the VRF's L3VNI is complete, but the key is the L2 tunnel's
    ASSERT_EQ(SAI_STATUS_SUCCESS, createDecapMapEntry(m_vrA, 1000, &m_decapEntry));
    EXPECT_TRUE(vppEntry()->members.empty());

    ASSERT_EQ(SAI_STATUS_SUCCESS, m_sw->remove(SAI_OBJECT_TYPE_TUNNEL_TERM_TABLE_ENTRY, sid(term)));
    EXPECT_EQ(0u, vppMock().vxlanTunnels.count(l2Tunnel));
    ASSERT_NE(nullptr, vppEntry());
    ASSERT_EQ(1u, vppEntry()->members.size());
    EXPECT_EQ(memberTo("10.0.0.2"), vppEntry()->members[0]);
}

/*
 * It gets the key too when VPP keeps the termination entry's tunnel of
 * another VNI, and the entry's removal fails.
 */
TEST_F(SwitchVppBridgePortProtectionVpp, PartlyFailedStaticTermRemovalStillLetsTheProtectionPathIn)
{
    vppMock().modelVxlanTunnelKeys = true;

    ASSERT_EQ(SAI_STATUS_SUCCESS, m_sw->remove(SAI_OBJECT_TYPE_TUNNEL_MAP_ENTRY, sid(m_decapEntry)));

    auto group = createGroup();

    addGroupMember(group, createProtectionNexthop("10.0.0.2"));

    ASSERT_EQ(SAI_STATUS_SUCCESS, setGroup(group));

    auto vlanMap = createMap(SAI_TUNNEL_MAP_TYPE_VNI_TO_VLAN_ID);
    auto staticTunnel = createL2VniTunnel(vlanMap, nullptr);

    createVniToVlanEntry(vlanMap, 1000, 300);
    createVniToVlanEntry(vlanMap, 2000, 301);

    sai_object_id_t term;

    ASSERT_EQ(SAI_STATUS_SUCCESS, createStaticTerm(staticTunnel, "10.0.0.2", term));

    const std::string vni1000 = "10.0.0.1|10.0.0.2|1000";
    const std::string vni2000 = "10.0.0.1|10.0.0.2|2000";

    ASSERT_EQ(1u, vppMock().vxlanTunnelKeys.count(vni1000));
    ASSERT_EQ(1u, vppMock().vxlanTunnelKeys.count(vni2000));

    const uint32_t vni1000Tunnel = vppMock().vxlanTunnelKeys.at(vni1000);
    const uint32_t vni2000Tunnel = vppMock().vxlanTunnelKeys.at(vni2000);

    ASSERT_EQ(SAI_STATUS_SUCCESS, createDecapMapEntry(m_vrA, 1000, &m_decapEntry));
    ASSERT_NE(nullptr, vppEntry());
    EXPECT_TRUE(vppEntry()->members.empty());

    vppMock().vxlanTunnelDelFailKeys.insert(vni2000);

    EXPECT_NE(SAI_STATUS_SUCCESS, m_sw->remove(SAI_OBJECT_TYPE_TUNNEL_TERM_TABLE_ENTRY, sid(term)));
    EXPECT_EQ(0u, vppMock().vxlanTunnels.count(vni1000Tunnel));
    EXPECT_EQ(1u, vppMock().vxlanTunnels.count(vni2000Tunnel));
    ASSERT_NE(nullptr, vppEntry());
    ASSERT_EQ(1u, vppEntry()->members.size());
    EXPECT_EQ(memberTo("10.0.0.2"), vppEntry()->members[0]);

    vppMock().vxlanTunnelDelFailKeys.clear();

    EXPECT_EQ(SAI_STATUS_SUCCESS, m_sw->remove(SAI_OBJECT_TYPE_TUNNEL_TERM_TABLE_ENTRY, sid(term)));
    EXPECT_EQ(0u, vppMock().vxlanTunnels.count(vni2000Tunnel));
    ASSERT_EQ(1u, vppEntry()->members.size());
    EXPECT_EQ(memberTo("10.0.0.2"), vppEntry()->members[0]);
}

/*
 * As when VPP keeps another of the L2 tunnels of a removed EVPN tunnel.
 */
TEST_F(SwitchVppBridgePortProtectionVpp, PartlyFailedTunnelRemovalStillLetsTheProtectionPathIn)
{
    vppMock().modelVxlanTunnelKeys = true;

    ASSERT_EQ(SAI_STATUS_SUCCESS, m_sw->remove(SAI_OBJECT_TYPE_TUNNEL_MAP_ENTRY, sid(m_decapEntry)));

    auto group = createGroup();

    addGroupMember(group, createProtectionNexthop("10.0.0.2"));

    ASSERT_EQ(SAI_STATUS_SUCCESS, setGroup(group));

    auto vlanMap = createMap(SAI_TUNNEL_MAP_TYPE_VNI_TO_VLAN_ID);
    auto evpnTunnel = createL2VniTunnel(vlanMap, "10.0.0.2");

    createVniToVlanEntry(vlanMap, 1000, 300);
    createVniToVlanEntry(vlanMap, 2000, 301);

    const std::string vni1000 = "10.0.0.1|10.0.0.2|1000";
    const std::string vni2000 = "10.0.0.1|10.0.0.2|2000";

    ASSERT_EQ(1u, vppMock().vxlanTunnelKeys.count(vni1000));
    ASSERT_EQ(1u, vppMock().vxlanTunnelKeys.count(vni2000));

    const uint32_t vni1000Tunnel = vppMock().vxlanTunnelKeys.at(vni1000);
    const uint32_t vni2000Tunnel = vppMock().vxlanTunnelKeys.at(vni2000);

    ASSERT_EQ(SAI_STATUS_SUCCESS, createDecapMapEntry(m_vrA, 1000, &m_decapEntry));
    ASSERT_NE(nullptr, vppEntry());
    EXPECT_TRUE(vppEntry()->members.empty());

    vppMock().vxlanTunnelDelFailKeys.insert(vni2000);

    EXPECT_NE(SAI_STATUS_SUCCESS, m_sw->remove(SAI_OBJECT_TYPE_TUNNEL, sid(evpnTunnel)));
    EXPECT_EQ(0u, vppMock().vxlanTunnels.count(vni1000Tunnel));
    EXPECT_EQ(1u, vppMock().vxlanTunnels.count(vni2000Tunnel));
    ASSERT_NE(nullptr, vppEntry());
    ASSERT_EQ(1u, vppEntry()->members.size());
    EXPECT_EQ(memberTo("10.0.0.2"), vppEntry()->members[0]);

    vppMock().vxlanTunnelDelFailKeys.clear();

    EXPECT_EQ(SAI_STATUS_SUCCESS, m_sw->remove(SAI_OBJECT_TYPE_TUNNEL, sid(evpnTunnel)));
    EXPECT_EQ(0u, vppMock().vxlanTunnels.count(vni2000Tunnel));
    ASSERT_EQ(1u, vppEntry()->members.size());
    EXPECT_EQ(memberTo("10.0.0.2"), vppEntry()->members[0]);
}

/*
 * And as when VPP keeps another VTEP's L2 tunnel of a removed VNI_TO_VLAN
 * map entry.
 */
TEST_F(SwitchVppBridgePortProtectionVpp, PartlyFailedMapEntryRemovalStillLetsTheProtectionPathIn)
{
    vppMock().modelVxlanTunnelKeys = true;

    ASSERT_EQ(SAI_STATUS_SUCCESS, m_sw->remove(SAI_OBJECT_TYPE_TUNNEL_MAP_ENTRY, sid(m_decapEntry)));

    auto group = createGroup();

    addGroupMember(group, createProtectionNexthop("10.0.0.2"));

    ASSERT_EQ(SAI_STATUS_SUCCESS, setGroup(group));

    auto vlanMap = createMap(SAI_TUNNEL_MAP_TYPE_VNI_TO_VLAN_ID);

    createL2VniTunnel(vlanMap, "10.0.0.2");
    createL2VniTunnel(vlanMap, "10.0.0.3");

    auto vlanEntry = createVniToVlanEntry(vlanMap, 1000, 300);

    const std::string to2 = "10.0.0.1|10.0.0.2|1000";
    const std::string to3 = "10.0.0.1|10.0.0.3|1000";

    ASSERT_EQ(1u, vppMock().vxlanTunnelKeys.count(to2));
    ASSERT_EQ(1u, vppMock().vxlanTunnelKeys.count(to3));

    const uint32_t to2Tunnel = vppMock().vxlanTunnelKeys.at(to2);
    const uint32_t to3Tunnel = vppMock().vxlanTunnelKeys.at(to3);

    ASSERT_EQ(SAI_STATUS_SUCCESS, createDecapMapEntry(m_vrA, 1000, &m_decapEntry));
    ASSERT_NE(nullptr, vppEntry());
    EXPECT_TRUE(vppEntry()->members.empty());

    vppMock().vxlanTunnelDelFailKeys.insert(to3);

    EXPECT_NE(SAI_STATUS_SUCCESS, m_sw->remove(SAI_OBJECT_TYPE_TUNNEL_MAP_ENTRY, sid(vlanEntry)));
    EXPECT_EQ(0u, vppMock().vxlanTunnels.count(to2Tunnel));
    EXPECT_EQ(1u, vppMock().vxlanTunnels.count(to3Tunnel));
    ASSERT_NE(nullptr, vppEntry());
    ASSERT_EQ(1u, vppEntry()->members.size());
    EXPECT_EQ(memberTo("10.0.0.2"), vppEntry()->members[0]);

    vppMock().vxlanTunnelDelFailKeys.clear();

    EXPECT_EQ(SAI_STATUS_SUCCESS, m_sw->remove(SAI_OBJECT_TYPE_TUNNEL_MAP_ENTRY, sid(vlanEntry)));
    EXPECT_EQ(0u, vppMock().vxlanTunnels.count(to3Tunnel));
    ASSERT_EQ(1u, vppEntry()->members.size());
    EXPECT_EQ(memberTo("10.0.0.2"), vppEntry()->members[0]);
}

/*
 * A protection path leaves a tunnel it shared with a next hop that only
 * sends without decap_any, so an L2VNI can take the tunnel.
 */
TEST_F(SwitchVppBridgePortProtectionVpp, ReleasedProtectionLeavesTheTunnelToAnL2Vni)
{
    vppMock().modelVxlanTunnelKeys = true;

    auto group = createGroup();

    addGroupMember(group, createProtectionNexthop("10.0.0.2"));

    ASSERT_EQ(SAI_STATUS_SUCCESS, setGroup(group));

    uint32_t tunnel = vxlanTunnelTo("10.0.0.2");

    ASSERT_NE(~0u, tunnel);
    ASSERT_TRUE(vppMock().vxlanTunnels.at(tunnel).decapAny);

    sai_object_id_t sendNh;

    ASSERT_EQ(SAI_STATUS_SUCCESS, createNexthop(1000, sendNh, REMOTE_ROUTER_MAC, createUnmappedTunnel()));
    EXPECT_EQ(tunnel, vxlanTunnelTo("10.0.0.2"));

    vppMock().calls.clear();
    vppMock().deletedVxlanTunnels.clear();

    ASSERT_EQ(SAI_STATUS_SUCCESS, setGroup(SAI_NULL_OBJECT_ID));
    EXPECT_EQ(nullptr, vppEntry());
    EXPECT_EQ(1u, vppCallsTo("delete_bvi_interface").size());
    EXPECT_EQ(std::vector<uint32_t>{tunnel}, vppMock().deletedVxlanTunnels);

    tunnel = vxlanTunnelTo("10.0.0.2");

    ASSERT_NE(~0u, tunnel);
    EXPECT_FALSE(vppMock().vxlanTunnels.at(tunnel).decapAny);

    uint32_t sw_if_index = ~0u;

    ASSERT_EQ(SAI_STATUS_SUCCESS, m_sw->m_tunnel_mgr.get_tunnel_if(sendNh, m_vrB, sw_if_index));
    EXPECT_EQ(tunnel, sw_if_index);

    vppMock().calls.clear();

    sai_object_id_t l2Entry;

    ASSERT_EQ(SAI_STATUS_SUCCESS, mapL2Vni("10.0.0.2", 1000, 300, l2Entry));
    EXPECT_TRUE(vppCallsTo("vpp_vxlan_tunnel_add_del").empty());

    auto bridging = bridgingOf(tunnel);

    ASSERT_EQ(1u, bridging.size());
    EXPECT_EQ(300u, bridging[0].id);
    EXPECT_TRUE(bridging[0].flag);
}

/*
 * A protection path through orchagent's P2P tunnel to the peer creates the
 * VPP tunnel with decap_any, so a route next hop through the P2MP VTEP that
 * decapsulates can share it.
 */
TEST_F(SwitchVppBridgePortProtectionVpp, PeerTunnelIsSharedWithRouteNexthops)
{
    vppMock().modelVxlanTunnelKeys = true;

    auto group = createGroup();

    addGroupMember(group, createProtectionNexthop("10.0.0.2", createPeerTunnel("10.0.0.2")));

    ASSERT_EQ(SAI_STATUS_SUCCESS, setGroup(group));
    EXPECT_EQ(1u, tunnelAdds());

    uint32_t tunnel = vxlanTunnelTo("10.0.0.2");

    ASSERT_NE(~0u, tunnel);
    EXPECT_TRUE(vppMock().vxlanTunnels.at(tunnel).decapAny);

    sai_object_id_t routeNh;

    ASSERT_EQ(SAI_STATUS_SUCCESS, createNexthop(1000, routeNh));
    EXPECT_EQ(1u, tunnelAdds());

    uint32_t sw_if_index = ~0u;

    ASSERT_EQ(SAI_STATUS_SUCCESS, m_sw->m_tunnel_mgr.get_tunnel_if(routeNh, m_vrA, sw_if_index));
    EXPECT_EQ(tunnel, sw_if_index);
}

/*
 * A protection path gives decap_any to a tunnel it shares with a next hop
 * that only sends, as a tunnel it created would have, so a route next hop
 * that decapsulates can share the tunnel too; again after its release took
 * decap_any away.
 */
TEST_F(SwitchVppBridgePortProtectionVpp, ProtectionGivesASendOnlyTunnelDecapAny)
{
    vppMock().modelVxlanTunnelKeys = true;

    sai_object_id_t sendNh;

    ASSERT_EQ(SAI_STATUS_SUCCESS, createNexthop(1000, sendNh, REMOTE_ROUTER_MAC, createUnmappedTunnel()));

    uint32_t tunnel = vxlanTunnelTo("10.0.0.2");

    ASSERT_NE(~0u, tunnel);
    ASSERT_FALSE(vppMock().vxlanTunnels.at(tunnel).decapAny);

    auto group = createGroup();

    addGroupMember(group, createProtectionNexthop("10.0.0.2", createPeerTunnel("10.0.0.2")));

    for (bool again : {false, true})
    {
        SCOPED_TRACE(again ? "attached again" : "attached");

        vppMock().deletedVxlanTunnels.clear();

        ASSERT_EQ(SAI_STATUS_SUCCESS, setGroup(group));
        EXPECT_EQ(std::vector<uint32_t>{tunnel}, vppMock().deletedVxlanTunnels);

        tunnel = vxlanTunnelTo("10.0.0.2");

        ASSERT_NE(~0u, tunnel);
        EXPECT_TRUE(vppMock().vxlanTunnels.at(tunnel).decapAny);
        ASSERT_NE(nullptr, vppEntry());
        ASSERT_EQ(1u, vppEntry()->members.size());
        EXPECT_EQ(memberTo("10.0.0.2"), vppEntry()->members[0]);

        uint32_t sw_if_index = ~0u;

        ASSERT_EQ(SAI_STATUS_SUCCESS, m_sw->m_tunnel_mgr.get_tunnel_if(sendNh, m_vrB, sw_if_index));
        EXPECT_EQ(tunnel, sw_if_index);

        vppMock().calls.clear();

        sai_object_id_t routeNh;

        ASSERT_EQ(SAI_STATUS_SUCCESS, createNexthop(1000, routeNh));
        EXPECT_EQ(0u, tunnelAdds());
        ASSERT_EQ(SAI_STATUS_SUCCESS, m_sw->remove(SAI_OBJECT_TYPE_NEXT_HOP, sid(routeNh)));

        vppMock().deletedVxlanTunnels.clear();

        ASSERT_EQ(SAI_STATUS_SUCCESS, setGroup(SAI_NULL_OBJECT_ID));
        EXPECT_EQ(std::vector<uint32_t>{tunnel}, vppMock().deletedVxlanTunnels);

        tunnel = vxlanTunnelTo("10.0.0.2");

        ASSERT_NE(~0u, tunnel);
        EXPECT_FALSE(vppMock().vxlanTunnels.at(tunnel).decapAny);

        ASSERT_EQ(SAI_STATUS_SUCCESS, m_sw->m_tunnel_mgr.get_tunnel_if(sendNh, m_vrB, sw_if_index));
        EXPECT_EQ(tunnel, sw_if_index);
    }
}

/*
 * A protection path that upgraded a send-only tunnel but cannot add its
 * decap takes decap_any away again.
 */
TEST_F(SwitchVppBridgePortProtectionVpp, FailedProtectionDecapTakesDecapAnyBack)
{
    vppMock().modelVxlanTunnelKeys = true;

    sai_object_id_t sendNh;

    ASSERT_EQ(SAI_STATUS_SUCCESS, createNexthop(1000, sendNh, REMOTE_ROUTER_MAC, createUnmappedTunnel()));

    std::string route = createIpv4Route(m_vrB, "192.0.2.0", "255.255.255.0", sendNh);
    const auto routeKey = std::make_pair(tableOf(m_vrB), std::string("192.0.2.0/24"));

    auto group = createGroup();

    addGroupMember(group, createProtectionNexthop("10.0.0.2", createPeerTunnel("10.0.0.2")));

    vppMock().deletedVxlanTunnels.clear();
    vppMock().setVrfResult = -1;

    EXPECT_NE(SAI_STATUS_SUCCESS, setGroup(group));

    vppMock().setVrfResult = 0;

    // recreated with decap_any, then without it
    EXPECT_EQ(2u, vppMock().deletedVxlanTunnels.size());

    uint32_t tunnel = vxlanTunnelTo("10.0.0.2");

    ASSERT_NE(~0u, tunnel);
    EXPECT_FALSE(vppMock().vxlanTunnels.at(tunnel).decapAny);

    uint32_t sw_if_index = ~0u;

    ASSERT_EQ(SAI_STATUS_SUCCESS, m_sw->m_tunnel_mgr.get_tunnel_if(sendNh, m_vrB, sw_if_index));
    EXPECT_EQ(tunnel, sw_if_index);
    // the route follows each recreation
    EXPECT_EQ((std::vector<uint32_t>{tunnel}), vppMock().fibRoutePaths.at(routeKey));

    ASSERT_EQ(SAI_STATUS_SUCCESS, setGroup(group));
    EXPECT_TRUE(vppMock().vxlanTunnels.at(vxlanTunnelTo("10.0.0.2")).decapAny);
    EXPECT_EQ((std::vector<uint32_t>{vxlanTunnelTo("10.0.0.2")}), vppMock().fibRoutePaths.at(routeKey));

    ASSERT_EQ(SAI_STATUS_SUCCESS, setGroup(SAI_NULL_OBJECT_ID));
    ASSERT_EQ(SAI_STATUS_SUCCESS, m_sw->remove(SAI_OBJECT_TYPE_ROUTE_ENTRY, route));
}

/*
 * VPP creates the decap_any tunnel of a protection path and loses the reply.
 * The tunnel would take the source-independent decap entry of the VNI from
 * its IPv4 decap term: the path deletes it by its key, the entry goes back to
 * the term, and the group can be set again.
 */
TEST_F(SwitchVppBridgePortProtectionVpp, LostProtectionTunnelAddReplyGivesTheWildcardBack)
{
    vppMock().modelVxlanTunnelKeys = true;

    // the L3VNI's term again, now with its key in VPP
    ASSERT_EQ(SAI_STATUS_SUCCESS, m_sw->remove(SAI_OBJECT_TYPE_TUNNEL_MAP_ENTRY, sid(m_decapEntry)));

    uint32_t term = ~0u;

    ASSERT_EQ(SAI_STATUS_SUCCESS, createDecapTerm(m_vrA, 1000, &m_decapEntry, term));
    ASSERT_NE(~0u, term);

    auto group = createGroup();

    addGroupMember(group, createProtectionNexthop("10.0.0.2", createPeerTunnel("10.0.0.2")));

    vppMock().deletedVxlanTunnels.clear();
    vppMock().vxlanTunnelAddReplyLostSrcs.insert("10.0.0.1");

    EXPECT_NE(SAI_STATUS_SUCCESS, setGroup(group));
    ASSERT_TRUE(vppMock().vxlanTunnelAddReplyLostSrcs.empty());

    ASSERT_EQ(1u, vppMock().deletedVxlanTunnels.size());
    EXPECT_NE(term, vppMock().deletedVxlanTunnels[0]);
    EXPECT_EQ(~0u, vxlanTunnelTo("10.0.0.2"));
    EXPECT_EQ(term, vppMock().vxlanDecapLookup("10.0.0.1", "10.0.0.2", 1000));
    EXPECT_EQ(term, vppMock().vxlanDecapLookup("10.0.0.1", "10.9.9.9", 1000));

    vppMock().deletedVxlanTunnels.clear();

    ASSERT_EQ(SAI_STATUS_SUCCESS, setGroup(group));
    EXPECT_EQ(0u, vppMock().refusedVxlanTunnelAdds);
    EXPECT_TRUE(vppMock().deletedVxlanTunnels.empty());

    const uint32_t tunnel = vxlanTunnelTo("10.0.0.2");

    ASSERT_NE(~0u, tunnel);
    EXPECT_TRUE(vppMock().vxlanTunnels.at(tunnel).decapAny);
    ASSERT_NE(nullptr, vppEntry());
    ASSERT_EQ(1u, vppEntry()->members.size());
    EXPECT_EQ(memberTo("10.0.0.2"), vppEntry()->members[0]);

    ASSERT_EQ(SAI_STATUS_SUCCESS, setGroup(SAI_NULL_OBJECT_ID));
    EXPECT_EQ(term, vppMock().vxlanDecapLookup("10.0.0.1", "10.9.9.9", 1000));
}

/*
 * VPP refuses a protection path's tunnel to the placeholder of the L3VNI's
 * IPv4 decap term, which has that key: the member is held back, and the group
 * goes on without it. If the refusal is lost, the path leaves the term's
 * tunnel alone.
 */
TEST_F(SwitchVppBridgePortProtectionVpp, ProtectionPathToThePlaceholderOfAnIpv4DecapTermIsHeldBack)
{
    vppMock().modelVxlanTunnelKeys = true;

    // the L3VNI's term again, now with its key in VPP
    ASSERT_EQ(SAI_STATUS_SUCCESS, m_sw->remove(SAI_OBJECT_TYPE_TUNNEL_MAP_ENTRY, sid(m_decapEntry)));

    uint32_t term = ~0u;

    ASSERT_EQ(SAI_STATUS_SUCCESS, createDecapTerm(m_vrA, 1000, &m_decapEntry, term));
    ASSERT_NE(~0u, term);

    const std::string placeholder = vppMock().vxlanTunnels.at(term).dst;
    auto group = createGroup();

    addGroupMember(group, createProtectionNexthop(placeholder.c_str(), createPeerTunnel(placeholder.c_str())));

    for (bool lost : {false, true})
    {
        SCOPED_TRACE(lost ? "the refusal is lost" : "VPP refuses");

        vppMock().refusedVxlanTunnelAdds = 0;
        vppMock().deletedVxlanTunnels.clear();
        vppMock().vxlanTunnelRefusalRepliesLost = lost ? 1 : 0;

        EXPECT_EQ(SAI_STATUS_SUCCESS, setGroup(group));
        EXPECT_EQ(1u, vppMock().refusedVxlanTunnelAdds);
        EXPECT_EQ(0u, vppMock().vxlanTunnelRefusalRepliesLost);
        EXPECT_TRUE(vppMock().deletedVxlanTunnels.empty());
        EXPECT_TRUE(unprotected(PORT_SW_IF_INDEX));
        EXPECT_EQ(1u, vppMock().vxlanTunnels.count(term));
        EXPECT_EQ(term, vppMock().vxlanDecapLookup("10.0.0.1", "10.9.9.9", 1000));
        EXPECT_EQ(term, vppMock().vxlanDecapLookup("10.0.0.1", placeholder, 1000));

        ASSERT_EQ(SAI_STATUS_SUCCESS, setGroup(SAI_NULL_OBJECT_ID));
    }
}

/*
 * VPP's IPv6 tunnel key has no local address, so it refuses a protection
 * path's tunnel to a VTEP that a tunnel from another local VTEP goes to. Once
 * that tunnel goes, the path is made with no other change to the port.
 */
TEST_F(SwitchVppBridgePortProtectionVpp, Ipv6ProtectionPathComesWhenTheTunnelWithItsKeyGoes)
{
    vppMock().modelVxlanTunnelKeys = true;

    const char *peer = "2001:db8:9::2";
    const char *vtep = "2001:db8:1:2::3";

    // the L3VNI is mapped after the group is set, so the group starts with no path
    ASSERT_EQ(SAI_STATUS_SUCCESS, m_sw->remove(SAI_OBJECT_TYPE_TUNNEL_MAP_ENTRY, sid(m_decapEntry)));

    sai_object_id_t sendingNh;

    ASSERT_EQ(SAI_STATUS_SUCCESS,
              createIpv6Nexthop(1000, sendingNh, createIpv6P2pVtep("2001:db8:1:2::1", peer), peer,
                                REMOTE_ROUTER_MAC));

    const uint32_t sending = vxlanTunnelTo(peer);

    ASSERT_NE(~0u, sending);

    auto group = createGroup();

    addGroupMember(group, createProtectionNexthop(peer, createPeerTunnel(peer, vtep)));
    ASSERT_EQ(SAI_STATUS_SUCCESS, setGroup(group));

    vppMock().refusedVxlanTunnelAdds = 0;
    ASSERT_EQ(SAI_STATUS_SUCCESS, createDecapMapEntry(m_vrA, 1000, &m_decapEntry));
    EXPECT_EQ(1u, vppMock().refusedVxlanTunnelAdds);
    EXPECT_EQ(~0u, vxlanTunnelFrom(vtep));
    EXPECT_TRUE(vppEntry() == nullptr || vppEntry()->members.empty());

    vppMock().deletedVxlanTunnels.clear();
    ASSERT_EQ(SAI_STATUS_SUCCESS, m_sw->remove(SAI_OBJECT_TYPE_NEXT_HOP, sid(sendingNh)));
    EXPECT_EQ(std::vector<uint32_t>{sending}, vppMock().deletedVxlanTunnels);

    const uint32_t path = vxlanTunnelFrom(vtep);

    ASSERT_NE(~0u, path);
    EXPECT_EQ(peer, vppMock().vxlanTunnels.at(path).dst);
    EXPECT_TRUE(vppMock().vxlanTunnels.at(path).decapAny);
    ASSERT_NE(nullptr, vppEntry());
    ASSERT_EQ(1u, vppEntry()->members.size());
    EXPECT_EQ(path, vppEntry()->members[0].tunnel);

    ASSERT_EQ(SAI_STATUS_SUCCESS, setGroup(SAI_NULL_OBJECT_ID));
}

/*
 * An IPv6 protection path's tunnel is decap_any, and VPP would let its
 * source-independent entry replace the key of a tunnel to its local VTEP from
 * another one. The path waits, without asking VPP, until that tunnel goes.
 */
TEST_F(SwitchVppBridgePortProtectionVpp, Ipv6ProtectionPathFromTheVtepOfAnExactTunnelWaitsForIt)
{
    vppMock().modelVxlanTunnelKeys = true;

    const char *peer = "2001:db8:9::2";
    const char *vtep = "2001:db8:1:2::3";

    ASSERT_EQ(SAI_STATUS_SUCCESS, m_sw->remove(SAI_OBJECT_TYPE_TUNNEL_MAP_ENTRY, sid(m_decapEntry)));

    sai_object_id_t toVtepNh;

    ASSERT_EQ(SAI_STATUS_SUCCESS,
              createIpv6Nexthop(1000, toVtepNh, createIpv6P2pVtep("2001:db8:1:2::1", vtep), vtep,
                                REMOTE_ROUTER_MAC));

    const uint32_t toVtep = vxlanTunnelTo(vtep);

    ASSERT_NE(~0u, toVtep);

    auto group = createGroup();

    addGroupMember(group, createProtectionNexthop(peer, createPeerTunnel(peer, vtep)));
    ASSERT_EQ(SAI_STATUS_SUCCESS, setGroup(group));

    vppMock().refusedVxlanTunnelAdds = 0;
    vppMock().deletedVxlanTunnels.clear();
    ASSERT_EQ(SAI_STATUS_SUCCESS, createDecapMapEntry(m_vrA, 1000, &m_decapEntry));
    EXPECT_EQ(0u, vppMock().refusedVxlanTunnelAdds);
    EXPECT_TRUE(vppMock().deletedVxlanTunnels.empty());
    EXPECT_EQ(~0u, vxlanTunnelFrom(vtep));
    EXPECT_EQ(toVtep, vppMock().vxlanTunnelKeys.at(std::string("*|") + vtep + "|1000"));

    ASSERT_EQ(SAI_STATUS_SUCCESS, m_sw->remove(SAI_OBJECT_TYPE_NEXT_HOP, sid(toVtepNh)));
    EXPECT_EQ(std::vector<uint32_t>{toVtep}, vppMock().deletedVxlanTunnels);

    const uint32_t path = vxlanTunnelFrom(vtep);

    ASSERT_NE(~0u, path);
    EXPECT_EQ(path, vppMock().vxlanDecapLookup(vtep, "2001:db8:9::9", 1000));
    ASSERT_NE(nullptr, vppEntry());
    ASSERT_EQ(1u, vppEntry()->members.size());
    EXPECT_EQ(path, vppEntry()->members[0].tunnel);

    ASSERT_EQ(SAI_STATUS_SUCCESS, setGroup(SAI_NULL_OBJECT_ID));
}

/*
 * The path waits for the tunnel with its key whether VPP's refusal comes or
 * is lost: then the add times out, and as the tunnel that holds the key is
 * one of ours, the path waits as if the refusal had come, and does not delete
 * it. The sending tunnel has no mappers, so its next hop has no VRF to
 * decapsulate into, and its removal resyncs no group: only the release of
 * the key brings the path.
 */
TEST_F(SwitchVppBridgePortProtectionVpp, Ipv6ProtectionPathComesWhenTheTunnelWithItsKeyGoesAfterALostRefusal)
{
    vppMock().modelVxlanTunnelKeys = true;

    const char *vtep = "2001:db8:1:2::3";

    for (bool lost : {false, true})
    {
        SCOPED_TRACE(lost ? "refusal lost" : "refused");

        const char *peer = lost ? "2001:db8:9::2" : "2001:db8:9::4";

        ASSERT_EQ(SAI_STATUS_SUCCESS, m_sw->remove(SAI_OBJECT_TYPE_TUNNEL_MAP_ENTRY, sid(m_decapEntry)));

        sai_object_id_t sendingNh;

        ASSERT_EQ(SAI_STATUS_SUCCESS,
                  createIpv6Nexthop(1000, sendingNh, createIpv6P2pVtep("2001:db8:1:2::1", peer, false), peer,
                                    REMOTE_ROUTER_MAC));

        const uint32_t sending = vppMock().vxlanTunnelKeys.at(std::string("*|") + peer + "|1000");

        auto group = createGroup();

        addGroupMember(group, createProtectionNexthop(peer, createPeerTunnel(peer, vtep)));
        ASSERT_EQ(SAI_STATUS_SUCCESS, setGroup(group));

        vppMock().refusedVxlanTunnelAdds = 0;
        vppMock().deletedVxlanTunnels.clear();
        vppMock().vxlanTunnelRefusalRepliesLost = lost ? 1 : 0;
        ASSERT_EQ(SAI_STATUS_SUCCESS, createDecapMapEntry(m_vrA, 1000, &m_decapEntry));
        EXPECT_EQ(1u, vppMock().refusedVxlanTunnelAdds);
        EXPECT_EQ(0u, vppMock().vxlanTunnelRefusalRepliesLost);
        EXPECT_TRUE(vppMock().deletedVxlanTunnels.empty());
        EXPECT_EQ(sending, vppMock().vxlanTunnelKeys.at(std::string("*|") + peer + "|1000"));
        EXPECT_EQ(~0u, vxlanTunnelFrom(vtep));
        EXPECT_TRUE(vppEntry() == nullptr || vppEntry()->members.empty());

        ASSERT_EQ(SAI_STATUS_SUCCESS, m_sw->remove(SAI_OBJECT_TYPE_NEXT_HOP, sid(sendingNh)));
        EXPECT_EQ(1u, std::count(vppMock().deletedVxlanTunnels.begin(), vppMock().deletedVxlanTunnels.end(),
                                 sending));
        EXPECT_EQ(1u, vppMock().refusedVxlanTunnelAdds);

        const uint32_t path = vxlanTunnelFrom(vtep);

        ASSERT_NE(~0u, path);
        ASSERT_NE(nullptr, vppEntry());
        ASSERT_EQ(1u, vppEntry()->members.size());
        EXPECT_EQ(path, vppEntry()->members[0].tunnel);

        ASSERT_EQ(SAI_STATUS_SUCCESS, setGroup(SAI_NULL_OBJECT_ID));
    }
}

/*
 * Only the release of a key something waits for tries it again. Other
 * requests leave the waiting path and a decap term held back at its VTEP as
 * they are, and the term is not looked up in VPP while it is held back.
 */
TEST_F(SwitchVppBridgePortProtectionVpp, OnlyTheReleaseOfAWaitedForKeyTriesAgain)
{
    vppMock().modelVxlanTunnelKeys = true;

    const char *peer = "2001:db8:9::2";
    const char *vtep = "2001:db8:1:2::3";
    const char *termVtep = "2001:db8:1:2::7";

    ASSERT_EQ(SAI_STATUS_SUCCESS, m_sw->remove(SAI_OBJECT_TYPE_TUNNEL_MAP_ENTRY, sid(m_decapEntry)));

    // a tunnel with no mappers: no VRF to decapsulate into, so the next
    // hop's removal resyncs no group
    sai_object_id_t sendingNh;

    ASSERT_EQ(SAI_STATUS_SUCCESS,
              createIpv6Nexthop(1000, sendingNh, createIpv6P2pVtep("2001:db8:1:2::1", peer, false), peer,
                                REMOTE_ROUTER_MAC));

    sai_object_id_t toTermVtepNh;

    ASSERT_EQ(SAI_STATUS_SUCCESS,
              createIpv6Nexthop(1000, toTermVtepNh, createIpv6P2pVtep("2001:db8:1:2::5", termVtep, false),
                                termVtep, REMOTE_ROUTER_MAC));
    createIpv6Vtep(termVtep, true);

    auto group = createGroup();

    addGroupMember(group, createProtectionNexthop(peer, createPeerTunnel(peer, vtep)));
    ASSERT_EQ(SAI_STATUS_SUCCESS, setGroup(group));

    vppMock().refusedVxlanTunnelAdds = 0;
    ASSERT_EQ(SAI_STATUS_SUCCESS, createDecapMapEntry(m_vrA, 1000, &m_decapEntry));
    EXPECT_EQ(1u, vppMock().refusedVxlanTunnelAdds);
    EXPECT_EQ(~0u, vxlanTunnelFrom(vtep));
    EXPECT_EQ(~0u, vxlanTunnelFrom(termVtep));

    // a next hop with a decap resyncs the groups when it goes; this one has none
    const unsigned int lookups = vppMock().findByIpCalls;
    sai_object_id_t otherNh;

    ASSERT_EQ(SAI_STATUS_SUCCESS,
              createIpv6Nexthop(3000, otherNh, createIpv6P2pVtep("2001:db8:1:2::1", "2001:db8:9::8", false),
                                "2001:db8:9::8", REMOTE_ROUTER_MAC));
    ASSERT_EQ(SAI_STATUS_SUCCESS, m_sw->remove(SAI_OBJECT_TYPE_NEXT_HOP, sid(otherNh)));
    EXPECT_EQ(1u, vppMock().refusedVxlanTunnelAdds);
    EXPECT_EQ(lookups, vppMock().findByIpCalls);
    EXPECT_EQ(~0u, vxlanTunnelFrom(vtep));
    EXPECT_TRUE(vppEntry() == nullptr || vppEntry()->members.empty());

    // the path comes; the term is still held back, and not looked up
    ASSERT_EQ(SAI_STATUS_SUCCESS, m_sw->remove(SAI_OBJECT_TYPE_NEXT_HOP, sid(sendingNh)));

    const uint32_t path = vxlanTunnelFrom(vtep);

    ASSERT_NE(~0u, path);
    ASSERT_NE(nullptr, vppEntry());
    ASSERT_EQ(1u, vppEntry()->members.size());
    EXPECT_EQ(path, vppEntry()->members[0].tunnel);
    EXPECT_EQ(lookups, vppMock().findByIpCalls);
    EXPECT_EQ(~0u, vxlanTunnelFrom(termVtep));

    ASSERT_EQ(SAI_STATUS_SUCCESS, m_sw->remove(SAI_OBJECT_TYPE_NEXT_HOP, sid(toTermVtepNh)));

    const uint32_t term = vxlanTunnelFrom(termVtep);

    ASSERT_NE(~0u, term);
    EXPECT_EQ(term, vppMock().vxlanDecapLookup(termVtep, "2001:db8:9::9", 1000));
    EXPECT_EQ(path, vppEntry()->members[0].tunnel);

    ASSERT_EQ(SAI_STATUS_SUCCESS, setGroup(SAI_NULL_OBJECT_ID));
}

/*
 * A member's removal gives back its path even while another member of the
 * group waits for a key: the group goes on without both, and the term at the
 * first peer, which waits for that path's key, comes in the same request. The
 * path to the second peer comes once the sending tunnel that holds its key
 * goes.
 */
TEST_F(SwitchVppBridgePortProtectionVpp, RemovedMemberGivesBackItsKeyWhileAnotherWaits)
{
    vppMock().modelVxlanTunnelKeys = true;

    const char *first = "2001:db8:1:2::7";
    const char *second = "2001:db8:9::4";
    const char *vtep = "2001:db8:1:2::3";

    auto group = createGroup();
    auto firstMember = addGroupMember(group, createProtectionNexthop(first, createPeerTunnel(first, vtep)));

    ASSERT_EQ(SAI_STATUS_SUCCESS, setGroup(group));

    const uint32_t firstPath = vxlanTunnelTo(first);

    ASSERT_NE(~0u, firstPath);
    ASSERT_NE(nullptr, vppEntry());
    ASSERT_EQ(1u, vppEntry()->members.size());

    // the term is tried when its VNI is mapped, and waits for the path's key
    const sai_object_id_t termMap = createMap(SAI_TUNNEL_MAP_TYPE_VNI_TO_VIRTUAL_ROUTER_ID);

    createIpv6Vtep(first, true, termMap);
    vppMock().refusedVxlanTunnelAdds = 0;
    ASSERT_EQ(SAI_STATUS_SUCCESS, createDecapMapEntry(m_vrA, 1000, nullptr, termMap));
    EXPECT_EQ(0u, vppMock().refusedVxlanTunnelAdds);
    ASSERT_EQ(~0u, vxlanTunnelFrom(first));

    // on a tunnel with no mappers, the sending next hop has no VRF to
    // decapsulate into, and its removal resyncs no group
    sai_object_id_t sendingNh;

    ASSERT_EQ(SAI_STATUS_SUCCESS,
              createIpv6Nexthop(1000, sendingNh, createIpv6P2pVtep("2001:db8:1:2::1", second, false), second,
                                REMOTE_ROUTER_MAC));

    // not mapped yet: the group goes on without the second path
    const sai_object_id_t secondMap = createMap(SAI_TUNNEL_MAP_TYPE_VNI_TO_VIRTUAL_ROUTER_ID);

    addGroupMember(group, createProtectionNexthop(second, createPeerTunnel(second, vtep, secondMap)));

    vppMock().refusedVxlanTunnelAdds = 0;
    ASSERT_EQ(SAI_STATUS_SUCCESS, createDecapMapEntry(m_vrA, 1000, nullptr, secondMap));
    EXPECT_EQ(1u, vppMock().refusedVxlanTunnelAdds);
    EXPECT_TRUE(protectsWith(PORT_SW_IF_INDEX, firstPath));

    // the group's sync and its resync in the request's retry each ask for
    // the second path again
    ASSERT_EQ(SAI_STATUS_SUCCESS, m_sw->remove(SAI_OBJECT_TYPE_NEXT_HOP_GROUP_MEMBER, sid(firstMember)));
    EXPECT_EQ(3u, vppMock().refusedVxlanTunnelAdds);
    EXPECT_TRUE(unprotected(PORT_SW_IF_INDEX));
    EXPECT_EQ(0u, vppMock().vxlanTunnels.count(firstPath));

    const uint32_t term = vxlanTunnelFrom(first);

    ASSERT_NE(~0u, term);
    EXPECT_EQ(term, vppMock().vxlanDecapLookup(first, "2001:db8:9::9", 1000));

    ASSERT_EQ(SAI_STATUS_SUCCESS, m_sw->remove(SAI_OBJECT_TYPE_NEXT_HOP, sid(sendingNh)));
    EXPECT_TRUE(protectsWith(PORT_SW_IF_INDEX, vxlanTunnelTo(second)));
    EXPECT_EQ(3u, vppMock().refusedVxlanTunnelAdds);
    EXPECT_EQ(term, vxlanTunnelFrom(first));

    ASSERT_EQ(SAI_STATUS_SUCCESS, setGroup(SAI_NULL_OBJECT_ID));
}

// the local VTEP of the waiting path of the group at position link of a chain
static std::string waitingVtep(
        int link)
{
    SWSS_LOG_ENTER();

    return "2001:db8:1:2::1" + std::to_string(link);
}

/*
 * Two groups wait for the key of a third's path. When the third's member
 * goes, the request's retry gives the key to the taker, which resyncs visit
 * first as it was made first, in what is then its last pass, and forgets the
 * take. When the taker gives the key back in the next request, the other
 * gets it.
 */
TEST_F(SwitchVppBridgePortProtectionVpp, KeyTakenInTheLastRetryPassWakesItsWaiterWhenFreed)
{
    vppMock().modelVxlanTunnelKeys = true;

    const char *vtep = "2001:db8:1:2::3";
    const char *peer = "2001:db8:9::23";

    // not mapped yet: the groups go on without their waiting paths
    const sai_object_id_t waitMap = createMap(SAI_TUNNEL_MAP_TYPE_VNI_TO_VIRTUAL_ROUTER_ID);
    std::vector<sai_object_id_t> bridgePorts;
    sai_object_id_t takerMember;

    bridgePorts.push_back(createBridgePort(11));
    createWaitingGroup(bridgePorts.back(), vtep, nullptr, waitingVtep(4), peer, waitMap, nullptr, &takerMember);
    bridgePorts.push_back(createBridgePort(12));
    createWaitingGroup(bridgePorts.back(), vtep, nullptr, waitingVtep(5), peer, waitMap);

    auto holder = createGroup();
    auto holdMember = addGroupMember(holder, createProtectionNexthop(peer, createPeerTunnel(peer, vtep)));

    bridgePorts.push_back(createBridgePort(10));
    ASSERT_EQ(SAI_STATUS_SUCCESS, setGroup(holder, bridgePorts.back()));

    ASSERT_EQ(SAI_STATUS_SUCCESS, createDecapMapEntry(m_vrA, 1000, nullptr, waitMap));
    EXPECT_TRUE(protectsWith(10, vxlanTunnelBetween(vtep, peer)));
    EXPECT_TRUE(unprotected(11));
    EXPECT_TRUE(unprotected(12));

    ASSERT_EQ(SAI_STATUS_SUCCESS, m_sw->remove(SAI_OBJECT_TYPE_NEXT_HOP_GROUP_MEMBER, sid(holdMember)));
    EXPECT_TRUE(unprotected(10));
    EXPECT_TRUE(protectsWith(11, vxlanTunnelBetween(waitingVtep(4), peer)));
    EXPECT_TRUE(unprotected(12));

    // the member's removal resyncs only the taker
    ASSERT_EQ(SAI_STATUS_SUCCESS, m_sw->remove(SAI_OBJECT_TYPE_NEXT_HOP_GROUP_MEMBER, sid(takerMember)));
    EXPECT_TRUE(unprotected(11));
    EXPECT_TRUE(protectsWith(12, vxlanTunnelBetween(waitingVtep(5), peer)));

    for (auto bp: bridgePorts)
    {
        ASSERT_EQ(SAI_STATUS_SUCCESS, setGroup(SAI_NULL_OBJECT_ID, bp));
    }
}

/*
 * Groups wait each for the key of the path the one before has, the first for
 * that of a sending tunnel. They do not wait in a chain: a group gives back
 * the path in the request that removes its member, though its own waiting
 * path still waits, and the group after it gets the key in that request.
 */
TEST_F(SwitchVppBridgePortProtectionVpp, EachGroupOfAWaitingChainMovesOnInTheRequestThatFreesItsKey)
{
    vppMock().modelVxlanTunnelKeys = true;

    const char *vtep = "2001:db8:1:2::3";
    const char *peers[] = {"2001:db8:9::4", "2001:db8:9::21", "2001:db8:9::22", "2001:db8:9::23",
                           "2001:db8:9::24", "2001:db8:9::25"};

    // on a tunnel with no mappers, the sending next hop has no VRF to
    // decapsulate into, and its removal resyncs no group
    sai_object_id_t sendingNh;

    ASSERT_EQ(SAI_STATUS_SUCCESS,
              createIpv6Nexthop(1000, sendingNh, createIpv6P2pVtep("2001:db8:1:2::1", peers[0], false), peers[0],
                                REMOTE_ROUTER_MAC));

    const sai_object_id_t waitMap = createMap(SAI_TUNNEL_MAP_TYPE_VNI_TO_VIRTUAL_ROUTER_ID);
    std::vector<sai_object_id_t> bridgePorts;
    std::vector<sai_object_id_t> firstMembers;

    for (int link = 5; link >= 1; link--)
    {
        sai_object_id_t member;

        bridgePorts.push_back(createBridgePort(7 + link));
        createWaitingGroup(bridgePorts.back(), vtep, peers[link], waitingVtep(link), peers[link - 1], waitMap,
                           &member);
        firstMembers.push_back(member);
    }

    ASSERT_EQ(SAI_STATUS_SUCCESS, createDecapMapEntry(m_vrA, 1000, nullptr, waitMap));

    for (int link = 1; link <= 5; link++)
    {
        EXPECT_TRUE(protectsWith(7 + link, vxlanTunnelBetween(vtep, peers[link])));
    }

    // the last of the chain first
    for (int link = 5; link >= 1; link--)
    {
        SCOPED_TRACE("link " + std::to_string(link));

        ASSERT_EQ(SAI_STATUS_SUCCESS,
                  m_sw->remove(SAI_OBJECT_TYPE_NEXT_HOP_GROUP_MEMBER, sid(firstMembers[5 - link])));
        EXPECT_EQ(~0u, vxlanTunnelBetween(vtep, peers[link]));
        EXPECT_TRUE(unprotected(7 + link));

        if (link < 5)
        {
            EXPECT_TRUE(protectsWith(8 + link, vxlanTunnelBetween(waitingVtep(link + 1), peers[link])));
        }
    }

    ASSERT_EQ(SAI_STATUS_SUCCESS, m_sw->remove(SAI_OBJECT_TYPE_NEXT_HOP, sid(sendingNh)));

    for (int link = 1; link <= 5; link++)
    {
        EXPECT_TRUE(protectsWith(7 + link, vxlanTunnelBetween(waitingVtep(link), peers[link - 1])));
    }

    for (auto bp: bridgePorts)
    {
        ASSERT_EQ(SAI_STATUS_SUCCESS, setGroup(SAI_NULL_OBJECT_ID, bp));
    }
}

/*
 * A member held back for a key is not tried again by requests that free no
 * key, whether a sending tunnel holds the key of its path or the group's own
 * other path does. The group keeps that other path meanwhile, and the member
 * comes once the key's holder goes.
 */
TEST_F(SwitchVppBridgePortProtectionVpp, MemberHeldBackForAKeyIsTriedOnlyWhenItIsFreed)
{
    vppMock().modelVxlanTunnelKeys = true;

    for (bool ownKey : {false, true})
    {
        SCOPED_TRACE(ownKey ? "own key" : "sending tunnel");

        const char *firstPeer = ownKey ? "2001:db8:9::4" : "2001:db8:9::2";
        const char *secondPeer = "2001:db8:9::4";
        const char *firstVtep = ownKey ? "2001:db8:1:2::5" : "2001:db8:1:2::3";
        const char *secondVtep = "2001:db8:1:2::3";

        ASSERT_EQ(SAI_STATUS_SUCCESS, m_sw->remove(SAI_OBJECT_TYPE_TUNNEL_MAP_ENTRY, sid(m_decapEntry)));

        sai_object_id_t sendingNh = SAI_NULL_OBJECT_ID;

        if (!ownKey)
        {
            ASSERT_EQ(SAI_STATUS_SUCCESS,
                      createIpv6Nexthop(1000, sendingNh, createIpv6P2pVtep("2001:db8:1:2::1", secondPeer),
                                        secondPeer, REMOTE_ROUTER_MAC));
        }

        auto group = createGroup();
        auto firstMember = addGroupMember(group,
                createProtectionNexthop(firstPeer, createPeerTunnel(firstPeer, firstVtep)));

        addGroupMember(group, createProtectionNexthop(secondPeer, createPeerTunnel(secondPeer, secondVtep)));
        ASSERT_EQ(SAI_STATUS_SUCCESS, setGroup(group));

        // the fixture's term and the first path
        size_t adds = tunnelAdds();

        vppMock().refusedVxlanTunnelAdds = 0;
        ASSERT_EQ(SAI_STATUS_SUCCESS, createDecapMapEntry(m_vrA, 1000, &m_decapEntry));
        EXPECT_EQ(1u, vppMock().refusedVxlanTunnelAdds);
        EXPECT_EQ(adds + 2, tunnelAdds());

        const uint32_t firstPath = vxlanTunnelBetween(firstVtep, firstPeer);

        EXPECT_TRUE(protectsWith(PORT_SW_IF_INDEX, firstPath));
        EXPECT_EQ(~0u, vxlanTunnelBetween(secondVtep, secondPeer));

        // with no decap, the next hop does not resync the groups when it goes
        adds = tunnelAdds();

        sai_object_id_t otherNh;

        ASSERT_EQ(SAI_STATUS_SUCCESS, createNexthop(3000, otherNh, REMOTE_ROUTER_MAC, SAI_NULL_OBJECT_ID, "10.0.0.9"));
        ASSERT_EQ(SAI_STATUS_SUCCESS, m_sw->remove(SAI_OBJECT_TYPE_NEXT_HOP, sid(otherNh)));
        EXPECT_EQ(adds + 1, tunnelAdds());
        EXPECT_EQ(1u, vppMock().refusedVxlanTunnelAdds);
        EXPECT_TRUE(protectsWith(PORT_SW_IF_INDEX, firstPath));

        if (ownKey)
        {
            ASSERT_EQ(SAI_STATUS_SUCCESS, m_sw->remove(SAI_OBJECT_TYPE_NEXT_HOP_GROUP_MEMBER, sid(firstMember)));
            EXPECT_EQ(0u, vppMock().vxlanTunnels.count(firstPath));
            EXPECT_TRUE(protectsWith(PORT_SW_IF_INDEX, vxlanTunnelBetween(secondVtep, secondPeer)));
        }
        else
        {
            ASSERT_EQ(SAI_STATUS_SUCCESS, m_sw->remove(SAI_OBJECT_TYPE_NEXT_HOP, sid(sendingNh)));
            ASSERT_NE(nullptr, vppEntry());
            EXPECT_EQ(2u, vppEntry()->members.size());
            EXPECT_EQ(1u, vppMock().refusedVxlanTunnelAdds);
        }

        ASSERT_EQ(SAI_STATUS_SUCCESS, setGroup(SAI_NULL_OBJECT_ID));
    }
}

/*
 * Two paths of a group from one VTEP share the source-independent decap
 * entry of their tunnels, which has the key a third path, to that VTEP,
 * needs: the third is held back, and the group keeps the two. Requests that
 * free no key leave it so. VPP hands the entry from the first path to go to
 * the second, and the third comes only once the second goes too.
 */
TEST_F(SwitchVppBridgePortProtectionVpp, PathNeedingTheDecapEntryOfItsGroupsPathsWaitsForTheLastToGo)
{
    vppMock().modelVxlanTunnelKeys = true;

    const char *vtep = "2001:db8:1:2::3";
    const char *otherVtep = "2001:db8:1:2::5";
    const std::string entryKey = std::string("*|") + vtep + "|1000";

    ASSERT_EQ(SAI_STATUS_SUCCESS, m_sw->remove(SAI_OBJECT_TYPE_TUNNEL_MAP_ENTRY, sid(m_decapEntry)));

    auto group = createGroup();
    std::vector<sai_object_id_t> members;

    for (const char *peer : {"2001:db8:9::2", "2001:db8:9::4"})
    {
        members.push_back(addGroupMember(group, createProtectionNexthop(peer, createPeerTunnel(peer, vtep))));
    }
    addGroupMember(group, createProtectionNexthop(vtep, createPeerTunnel(vtep, otherVtep)));
    ASSERT_EQ(SAI_STATUS_SUCCESS, setGroup(group));

    vppMock().refusedVxlanTunnelAdds = 0;
    vppMock().deletedVxlanTunnels.clear();
    ASSERT_EQ(SAI_STATUS_SUCCESS, createDecapMapEntry(m_vrA, 1000, &m_decapEntry));
    EXPECT_EQ(1u, vppMock().refusedVxlanTunnelAdds);
    EXPECT_TRUE(vppMock().deletedVxlanTunnels.empty());
    EXPECT_EQ(~0u, vxlanTunnelFrom(otherVtep));
    EXPECT_EQ(1u, vppMock().vxlanTunnelKeys.count(entryKey));
    ASSERT_NE(nullptr, vppEntry());
    EXPECT_EQ(2u, vppEntry()->members.size());

    // with no decap, the next hop resyncs no group when it comes or goes;
    // the tunnel it makes is the only one it adds
    const size_t adds = tunnelAdds();
    sai_object_id_t otherNh;

    ASSERT_EQ(SAI_STATUS_SUCCESS, createNexthop(3000, otherNh, REMOTE_ROUTER_MAC, SAI_NULL_OBJECT_ID, "10.0.0.9"));
    ASSERT_EQ(SAI_STATUS_SUCCESS, m_sw->remove(SAI_OBJECT_TYPE_NEXT_HOP, sid(otherNh)));
    EXPECT_EQ(adds + 1, tunnelAdds());
    EXPECT_EQ(1u, vppMock().refusedVxlanTunnelAdds);
    EXPECT_EQ(~0u, vxlanTunnelFrom(otherVtep));

    ASSERT_EQ(SAI_STATUS_SUCCESS, m_sw->remove(SAI_OBJECT_TYPE_NEXT_HOP_GROUP_MEMBER, sid(members[0])));
    EXPECT_TRUE(protectsWith(PORT_SW_IF_INDEX, vxlanTunnelBetween(vtep, "2001:db8:9::4")));
    EXPECT_EQ(1u, vppMock().vxlanTunnelKeys.count(entryKey));
    EXPECT_EQ(~0u, vxlanTunnelFrom(otherVtep));

    ASSERT_EQ(SAI_STATUS_SUCCESS, m_sw->remove(SAI_OBJECT_TYPE_NEXT_HOP_GROUP_MEMBER, sid(members[1])));
    EXPECT_EQ(~0u, vxlanTunnelFrom(vtep));
    EXPECT_TRUE(protectsWith(PORT_SW_IF_INDEX, vxlanTunnelBetween(otherVtep, vtep)));

    ASSERT_EQ(SAI_STATUS_SUCCESS, setGroup(SAI_NULL_OBJECT_ID));
}

/*
 * The source-independent decap entry two groups' paths share from a VTEP
 * stays while either has its path: VPP hands it to the one that remains.
 * Only when the last goes may the path a third group has waiting for its key
 * come; the first leaves it waiting, without asking VPP again.
 */
TEST_F(SwitchVppBridgePortProtectionVpp, DecapEntryTwoPathsShareIsFreedByTheLastToGo)
{
    vppMock().modelVxlanTunnelKeys = true;

    const char *vtep = "2001:db8:1:2::3";
    const char *otherVtep = "2001:db8:1:2::5";

    ASSERT_EQ(SAI_STATUS_SUCCESS, m_sw->remove(SAI_OBJECT_TYPE_TUNNEL_MAP_ENTRY, sid(m_decapEntry)));

    std::vector<sai_object_id_t> bridgePorts = {m_bp, createBridgePort(8), createBridgePort(9)};
    std::vector<sai_object_id_t> members;
    const std::vector<std::pair<const char *, const char *>> paths = {
        {vtep, "2001:db8:9::2"}, {vtep, "2001:db8:9::4"}, {otherVtep, vtep}};

    for (size_t i = 0; i < paths.size(); i++)
    {
        auto group = createGroup();

        members.push_back(addGroupMember(group,
                    createProtectionNexthop(paths[i].second, createPeerTunnel(paths[i].second, paths[i].first))));
        ASSERT_EQ(SAI_STATUS_SUCCESS, setGroup(group, bridgePorts[i]));
    }

    vppMock().refusedVxlanTunnelAdds = 0;
    ASSERT_EQ(SAI_STATUS_SUCCESS, createDecapMapEntry(m_vrA, 1000, &m_decapEntry));
    EXPECT_EQ(1u, vppMock().refusedVxlanTunnelAdds);
    EXPECT_TRUE(protectsWith(PORT_SW_IF_INDEX, vxlanTunnelBetween(vtep, "2001:db8:9::2")));
    EXPECT_TRUE(protectsWith(8, vxlanTunnelBetween(vtep, "2001:db8:9::4")));
    EXPECT_TRUE(unprotected(9));

    ASSERT_EQ(SAI_STATUS_SUCCESS, m_sw->remove(SAI_OBJECT_TYPE_NEXT_HOP_GROUP_MEMBER, sid(members[0])));
    EXPECT_TRUE(unprotected(PORT_SW_IF_INDEX));
    EXPECT_EQ(1u, vppMock().refusedVxlanTunnelAdds);
    EXPECT_EQ(~0u, vxlanTunnelFrom(otherVtep));

    ASSERT_EQ(SAI_STATUS_SUCCESS, m_sw->remove(SAI_OBJECT_TYPE_NEXT_HOP_GROUP_MEMBER, sid(members[1])));
    EXPECT_TRUE(unprotected(8));
    EXPECT_EQ(1u, vppMock().refusedVxlanTunnelAdds);
    EXPECT_TRUE(protectsWith(9, vxlanTunnelBetween(otherVtep, vtep)));

    for (auto bp: bridgePorts)
    {
        ASSERT_EQ(SAI_STATUS_SUCCESS, setGroup(SAI_NULL_OBJECT_ID, bp));
    }
}

/*
 * A path that shares a sending tunnel recreates it decap_any. Another path to
 * that peer, from another VTEP, needs the tunnel's key: it is held back, and
 * the group and the route keep the shared tunnel. The tunnel keeps its key
 * throughout, so each later sync of the group asks VPP once more, and no
 * retry asks again. Once the group goes, the route's tunnel is made without
 * decap_any again.
 */
TEST_F(SwitchVppBridgePortProtectionVpp, PathToThePeerOfASharedSendingTunnelWaitsBesideIt)
{
    vppMock().modelVxlanTunnelKeys = true;

    const char *peer = "2001:db8:9::2";
    const char *vtep = "2001:db8:1:2::3";

    ASSERT_EQ(SAI_STATUS_SUCCESS, m_sw->remove(SAI_OBJECT_TYPE_TUNNEL_MAP_ENTRY, sid(m_decapEntry)));

    sai_object_id_t sendNh;

    ASSERT_EQ(SAI_STATUS_SUCCESS,
              createIpv6Nexthop(1000, sendNh, createIpv6P2pVtep(vtep, peer, false), peer, REMOTE_ROUTER_MAC));

    std::string route = createIpv4Route(m_vrB, "192.0.2.0", "255.255.255.0", sendNh);
    const auto routeKey = std::make_pair(tableOf(m_vrB), std::string("192.0.2.0/24"));

    auto group = createGroup();

    addGroupMember(group, createProtectionNexthop(peer, createPeerTunnel(peer, vtep)));
    addGroupMember(group, createProtectionNexthop(peer, createPeerTunnel(peer, "2001:db8:1:2::5")));
    ASSERT_EQ(SAI_STATUS_SUCCESS, setGroup(group));

    vppMock().refusedVxlanTunnelAdds = 0;
    ASSERT_EQ(SAI_STATUS_SUCCESS, createDecapMapEntry(m_vrA, 1000, &m_decapEntry));

    const uint32_t tunnel = vxlanTunnelTo(peer);

    ASSERT_NE(~0u, tunnel);

    sai_attribute_t mac;

    mac.id = SAI_SWITCH_ATTR_SRC_MAC_ADDRESS;
    memset(mac.value.mac, 0x22, sizeof(sai_mac_t));

    for (unsigned int i = 1; i <= 3; i++)
    {
        EXPECT_EQ(tunnel, vxlanTunnelTo(peer));
        EXPECT_TRUE(vppMock().vxlanTunnels.at(tunnel).decapAny);
        EXPECT_EQ((std::vector<uint32_t>{tunnel}), vppMock().fibRoutePaths.at(routeKey));
        EXPECT_TRUE(protectsWith(PORT_SW_IF_INDEX, tunnel));
        EXPECT_EQ(i, vppMock().refusedVxlanTunnelAdds);

        // syncs the group
        ASSERT_EQ(SAI_STATUS_SUCCESS, m_sw->set(SAI_OBJECT_TYPE_SWITCH, sid(m_switchId), &mac));
    }

    ASSERT_EQ(SAI_STATUS_SUCCESS, setGroup(SAI_NULL_OBJECT_ID));

    const uint32_t sending = vxlanTunnelTo(peer);

    ASSERT_NE(~0u, sending);
    EXPECT_FALSE(vppMock().vxlanTunnels.at(sending).decapAny);
    EXPECT_EQ((std::vector<uint32_t>{sending}), vppMock().fibRoutePaths.at(routeKey));

    ASSERT_EQ(SAI_STATUS_SUCCESS, m_sw->remove(SAI_OBJECT_TYPE_ROUTE_ENTRY, route));
}

/*
 * While another path from the VTEP has the source-independent decap entry,
 * recreating a shared sending tunnel decap_any and back hands the entry to
 * and from it: the path waiting for its key is not tried again.
 */
TEST_F(SwitchVppBridgePortProtectionVpp, RecreateBesideAnotherHolderOfTheDecapEntryWakesNothing)
{
    vppMock().modelVxlanTunnelKeys = true;

    const char *vtep = "2001:db8:1:2::3";
    const char *peer = "2001:db8:9::2";

    sai_object_id_t sendNh;

    ASSERT_EQ(SAI_STATUS_SUCCESS,
              createIpv6Nexthop(1000, sendNh, createIpv6P2pVtep(vtep, peer, false), peer, REMOTE_ROUTER_MAC));

    const sai_object_id_t holderBp = createBridgePort(8);
    const sai_object_id_t waiterBp = createBridgePort(9);
    const sai_object_id_t waitMap = createMap(SAI_TUNNEL_MAP_TYPE_VNI_TO_VIRTUAL_ROUTER_ID);
    auto holder = createGroup();
    auto waiter = createGroup();

    addGroupMember(holder, createProtectionNexthop("2001:db8:9::4", createPeerTunnel("2001:db8:9::4", vtep)));
    ASSERT_EQ(SAI_STATUS_SUCCESS, setGroup(holder, holderBp));
    addGroupMember(waiter, createProtectionNexthop(vtep, createPeerTunnel(vtep, "2001:db8:1:2::5", waitMap)));
    ASSERT_EQ(SAI_STATUS_SUCCESS, setGroup(waiter, waiterBp));
    vppMock().refusedVxlanTunnelAdds = 0;
    ASSERT_EQ(SAI_STATUS_SUCCESS, createDecapMapEntry(m_vrA, 1000, nullptr, waitMap));
    ASSERT_EQ(1u, vppMock().refusedVxlanTunnelAdds);
    ASSERT_TRUE(unprotected(9));

    auto group = createGroup();
    auto member = addGroupMember(group, createProtectionNexthop(peer, createPeerTunnel(peer, vtep)));

    ASSERT_EQ(SAI_STATUS_SUCCESS, setGroup(group));
    ASSERT_TRUE(vppMock().vxlanTunnels.at(vxlanTunnelTo(peer)).decapAny);

    ASSERT_EQ(SAI_STATUS_SUCCESS, m_sw->remove(SAI_OBJECT_TYPE_NEXT_HOP_GROUP_MEMBER, sid(member)));
    EXPECT_FALSE(vppMock().vxlanTunnels.at(vxlanTunnelTo(peer)).decapAny);
    EXPECT_EQ(1u, vppMock().refusedVxlanTunnelAdds);
    EXPECT_TRUE(unprotected(9));

    for (auto bp: {m_bp, holderBp, waiterBp})
    {
        ASSERT_EQ(SAI_STATUS_SUCCESS, setGroup(SAI_NULL_OBJECT_ID, bp));
    }
    ASSERT_EQ(SAI_STATUS_SUCCESS, m_sw->remove(SAI_OBJECT_TYPE_NEXT_HOP, sid(sendNh)));
}

/*
 * A shared sending tunnel that VPP twice refuses to recreate without
 * decap_any is gone: restored with it, it would take the source-independent
 * decap entry from another path from the VTEP that still has it. The path
 * waiting for its key is not tried again. The tunnel that is gone has no part
 * in the entry, so when that path goes too, the waiter gets the key.
 */
TEST_F(SwitchVppBridgePortProtectionVpp, FailedRestoreBesideAnotherHolderOfTheDecapEntryWakesNothing)
{
    vppMock().modelVxlanTunnelKeys = true;

    const char *vtep = "2001:db8:1:2::3";
    const char *peer = "2001:db8:9::2";

    sai_object_id_t sendNh;

    ASSERT_EQ(SAI_STATUS_SUCCESS,
              createIpv6Nexthop(1000, sendNh, createIpv6P2pVtep(vtep, peer, false), peer, REMOTE_ROUTER_MAC));

    const sai_object_id_t holderBp = createBridgePort(8);
    const sai_object_id_t waiterBp = createBridgePort(9);
    const sai_object_id_t waitMap = createMap(SAI_TUNNEL_MAP_TYPE_VNI_TO_VIRTUAL_ROUTER_ID);
    auto holder = createGroup();
    auto waiter = createGroup();
    auto holdMember =
        addGroupMember(holder, createProtectionNexthop("2001:db8:9::4", createPeerTunnel("2001:db8:9::4", vtep)));

    ASSERT_EQ(SAI_STATUS_SUCCESS, setGroup(holder, holderBp));
    addGroupMember(waiter, createProtectionNexthop(vtep, createPeerTunnel(vtep, "2001:db8:1:2::5", waitMap)));
    ASSERT_EQ(SAI_STATUS_SUCCESS, setGroup(waiter, waiterBp));
    vppMock().refusedVxlanTunnelAdds = 0;
    ASSERT_EQ(SAI_STATUS_SUCCESS, createDecapMapEntry(m_vrA, 1000, nullptr, waitMap));
    ASSERT_EQ(1u, vppMock().refusedVxlanTunnelAdds);
    ASSERT_TRUE(unprotected(9));

    auto group = createGroup();
    auto member = addGroupMember(group, createProtectionNexthop(peer, createPeerTunnel(peer, vtep)));

    ASSERT_EQ(SAI_STATUS_SUCCESS, setGroup(group));
    ASSERT_TRUE(vppMock().vxlanTunnels.at(vxlanTunnelTo(peer)).decapAny);

    // VPP twice refuses to make the tunnel without decap_any
    vppMock().vxlanTunnelAddFailures = 2;
    vppMock().failedVxlanTunnelAddDecapAny.clear();
    ASSERT_EQ(SAI_STATUS_SUCCESS, m_sw->remove(SAI_OBJECT_TYPE_NEXT_HOP_GROUP_MEMBER, sid(member)));
    EXPECT_EQ(0u, vppMock().vxlanTunnelAddFailures);
    EXPECT_EQ((std::vector<bool>{false, false}), vppMock().failedVxlanTunnelAddDecapAny);
    EXPECT_EQ(~0u, vxlanTunnelTo(peer));
    EXPECT_EQ(1u, vppMock().refusedVxlanTunnelAdds);
    EXPECT_TRUE(unprotected(9));

    ASSERT_EQ(SAI_STATUS_SUCCESS, m_sw->remove(SAI_OBJECT_TYPE_NEXT_HOP_GROUP_MEMBER, sid(holdMember)));
    EXPECT_TRUE(unprotected(8));
    EXPECT_TRUE(protectsWith(9, vxlanTunnelBetween("2001:db8:1:2::5", vtep)));

    for (auto bp: {m_bp, holderBp, waiterBp})
    {
        ASSERT_EQ(SAI_STATUS_SUCCESS, setGroup(SAI_NULL_OBJECT_ID, bp));
    }
}

/*
 * The last protection path through a shared sending tunnel goes beside the
 * decap term of its VTEP, and VPP refuses once to recreate the tunnel without
 * decap_any. Restored with it, the tunnel would take the source-independent
 * decap entry from the term, as VPP points the entry at the tunnel added
 * last, and traffic for the term would reach a tunnel that no longer
 * decapsulates: it is made again without, and the entry stays the term's.
 */
TEST_F(SwitchVppBridgePortProtectionVpp, FailedDowngradeBesideADecapTermLeavesItTheDecapEntry)
{
    vppMock().modelVxlanTunnelKeys = true;

    const char *vtep = "2001:db8:1:2::3";
    const char *peer = "2001:db8:9::2";

    const sai_object_id_t termMap = createMap(SAI_TUNNEL_MAP_TYPE_VNI_TO_VIRTUAL_ROUTER_ID);
    const sai_object_id_t termTunnel = createIpv6Vtep(vtep, true, termMap);
    sai_object_id_t termEntry;

    ASSERT_EQ(SAI_STATUS_SUCCESS, createDecapMapEntry(m_vrA, 1000, &termEntry, termMap));
    const uint32_t term = vxlanTunnelFrom(vtep);
    const std::string wildcard = VppMock::vxlanWildcardKey(vtep, 1000, 4789);

    ASSERT_NE(~0u, term);
    ASSERT_EQ(term, vppMock().vxlanTunnelKeys.at(wildcard));

    sai_object_id_t sendNh;

    ASSERT_EQ(SAI_STATUS_SUCCESS,
              createIpv6Nexthop(1000, sendNh, createIpv6P2pVtep(vtep, peer, false), peer, REMOTE_ROUTER_MAC));
    ASSERT_FALSE(vppMock().vxlanTunnels.at(vxlanTunnelTo(peer)).decapAny);

    auto group = createGroup();
    auto member = addGroupMember(group, createProtectionNexthop(peer, createPeerTunnel(peer, vtep)));

    ASSERT_EQ(SAI_STATUS_SUCCESS, setGroup(group));
    ASSERT_TRUE(vppMock().vxlanTunnels.at(vxlanTunnelTo(peer)).decapAny);
    ASSERT_EQ(vxlanTunnelTo(peer), vppMock().vxlanTunnelKeys.at(wildcard));

    vppMock().vxlanTunnelAddFailures = 1;
    ASSERT_EQ(SAI_STATUS_SUCCESS, m_sw->remove(SAI_OBJECT_TYPE_NEXT_HOP_GROUP_MEMBER, sid(member)));
    EXPECT_EQ(0u, vppMock().vxlanTunnelAddFailures);
    ASSERT_NE(~0u, vxlanTunnelTo(peer));
    EXPECT_FALSE(vppMock().vxlanTunnels.at(vxlanTunnelTo(peer)).decapAny);
    EXPECT_EQ(term, vppMock().vxlanTunnelKeys.at(wildcard));

    ASSERT_EQ(SAI_STATUS_SUCCESS, setGroup(SAI_NULL_OBJECT_ID));
    ASSERT_EQ(SAI_STATUS_SUCCESS, m_sw->remove(SAI_OBJECT_TYPE_NEXT_HOP, sid(sendNh)));
    ASSERT_EQ(SAI_STATUS_SUCCESS, m_sw->remove(SAI_OBJECT_TYPE_TUNNEL_MAP_ENTRY, sid(termEntry)));
    ASSERT_EQ(SAI_STATUS_SUCCESS, m_sw->remove(SAI_OBJECT_TYPE_TUNNEL, sid(termTunnel)));
}

/*
 * As above, but VPP refuses to delete the tunnel, which keeps decap_any and
 * the source-independent decap entry it took from the term. The decap comes
 * back, so that traffic for the term still decapsulates, the path keeps the
 * tunnel, and the release, tried again once VPP takes the delete, leaves the
 * term the entry.
 */
TEST_F(SwitchVppBridgePortProtectionVpp, RefusedDowngradeDeleteBesideADecapTermKeepsTheDecap)
{
    vppMock().modelVxlanTunnelKeys = true;

    const char *vtep = "2001:db8:1:2::3";
    const char *peer = "2001:db8:9::2";

    const sai_object_id_t termMap = createMap(SAI_TUNNEL_MAP_TYPE_VNI_TO_VIRTUAL_ROUTER_ID);
    const sai_object_id_t termTunnel = createIpv6Vtep(vtep, true, termMap);
    sai_object_id_t termEntry;

    ASSERT_EQ(SAI_STATUS_SUCCESS, createDecapMapEntry(m_vrA, 1000, &termEntry, termMap));
    const uint32_t term = vxlanTunnelFrom(vtep);
    const std::string wildcard = VppMock::vxlanWildcardKey(vtep, 1000, 4789);

    ASSERT_NE(~0u, term);

    sai_object_id_t sendNh;

    ASSERT_EQ(SAI_STATUS_SUCCESS,
              createIpv6Nexthop(1000, sendNh, createIpv6P2pVtep(vtep, peer, false), peer, REMOTE_ROUTER_MAC));

    auto group = createGroup();
    auto member = addGroupMember(group, createProtectionNexthop(peer, createPeerTunnel(peer, vtep)));

    ASSERT_EQ(SAI_STATUS_SUCCESS, setGroup(group));

    const uint32_t shared = vxlanTunnelTo(peer);

    ASSERT_TRUE(vppMock().vxlanTunnels.at(shared).decapAny);
    ASSERT_EQ(shared, vppMock().vxlanTunnelKeys.at(wildcard));

    // whether the tunnel's last bridge domain join or leave is a join
    auto bridged = [&]() {
        auto calls = vppCallsTo("set_sw_interface_l2_bridge_shg_by_index");

        for (auto it = calls.rbegin(); it != calls.rend(); ++it)
        {
            if (it->name == std::to_string(shared))
            {
                return it->flag;
            }
        }
        return false;
    };

    ASSERT_TRUE(bridged());

    vppMock().vxlanTunnelDelResult = -EIO;
    ASSERT_EQ(SAI_STATUS_SUCCESS, m_sw->remove(SAI_OBJECT_TYPE_NEXT_HOP_GROUP_MEMBER, sid(member)));
    vppMock().vxlanTunnelDelResult = 0;

    EXPECT_EQ(shared, vxlanTunnelTo(peer));
    EXPECT_TRUE(vppMock().vxlanTunnels.at(shared).decapAny);
    EXPECT_EQ(shared, vppMock().vxlanTunnelKeys.at(wildcard));
    EXPECT_TRUE(bridged());
    ASSERT_EQ(1u, m_sw->m_bp_protection_unreleased.size());

    // the sync taking the group off tries the release again
    ASSERT_EQ(SAI_STATUS_SUCCESS, setGroup(SAI_NULL_OBJECT_ID));
    EXPECT_TRUE(m_sw->m_bp_protection_unreleased.empty());

    const uint32_t downgraded = vxlanTunnelTo(peer);

    ASSERT_NE(~0u, downgraded);
    EXPECT_FALSE(vppMock().vxlanTunnels.at(downgraded).decapAny);
    EXPECT_EQ(term, vppMock().vxlanTunnelKeys.at(wildcard));

    ASSERT_EQ(SAI_STATUS_SUCCESS, m_sw->remove(SAI_OBJECT_TYPE_NEXT_HOP, sid(sendNh)));
    EXPECT_EQ(~0u, vxlanTunnelTo(peer));
    ASSERT_EQ(SAI_STATUS_SUCCESS, m_sw->remove(SAI_OBJECT_TYPE_TUNNEL_MAP_ENTRY, sid(termEntry)));
    ASSERT_EQ(SAI_STATUS_SUCCESS, m_sw->remove(SAI_OBJECT_TYPE_TUNNEL, sid(termTunnel)));
}

/*
 * VPP makes the tunnel without decap_any, but its reply is lost. The tunnel
 * goes again, so that the second add takes its key, and the tunnel saivpp
 * keeps is one that VPP has and that goes with its next hop.
 */
TEST_F(SwitchVppBridgePortProtectionVpp, LostDowngradeReplyBesideADecapTermLeavesNoTunnelBehind)
{
    vppMock().modelVxlanTunnelKeys = true;

    const char *vtep = "2001:db8:1:2::3";
    const char *peer = "2001:db8:9::2";

    const sai_object_id_t termMap = createMap(SAI_TUNNEL_MAP_TYPE_VNI_TO_VIRTUAL_ROUTER_ID);
    const sai_object_id_t termTunnel = createIpv6Vtep(vtep, true, termMap);
    sai_object_id_t termEntry;

    ASSERT_EQ(SAI_STATUS_SUCCESS, createDecapMapEntry(m_vrA, 1000, &termEntry, termMap));
    const uint32_t term = vxlanTunnelFrom(vtep);
    const std::string wildcard = VppMock::vxlanWildcardKey(vtep, 1000, 4789);

    ASSERT_NE(~0u, term);

    sai_object_id_t sendNh;

    ASSERT_EQ(SAI_STATUS_SUCCESS,
              createIpv6Nexthop(1000, sendNh, createIpv6P2pVtep(vtep, peer, false), peer, REMOTE_ROUTER_MAC));

    auto group = createGroup();
    auto member = addGroupMember(group, createProtectionNexthop(peer, createPeerTunnel(peer, vtep)));

    ASSERT_EQ(SAI_STATUS_SUCCESS, setGroup(group));
    ASSERT_TRUE(vppMock().vxlanTunnels.at(vxlanTunnelTo(peer)).decapAny);

    vppMock().vxlanTunnelAddReplyLostSrcs.insert(vtep);
    ASSERT_EQ(SAI_STATUS_SUCCESS, m_sw->remove(SAI_OBJECT_TYPE_NEXT_HOP_GROUP_MEMBER, sid(member)));
    EXPECT_TRUE(vppMock().vxlanTunnelAddReplyLostSrcs.empty());

    const uint32_t downgraded = vxlanTunnelTo(peer);

    ASSERT_NE(~0u, downgraded);
    EXPECT_FALSE(vppMock().vxlanTunnels.at(downgraded).decapAny);
    EXPECT_EQ(term, vppMock().vxlanTunnelKeys.at(wildcard));

    size_t tunnelsToPeer = 0;

    for (const auto& kv : vppMock().vxlanTunnels)
    {
        tunnelsToPeer += kv.second.dst == peer;
    }
    EXPECT_EQ(1u, tunnelsToPeer);

    ASSERT_EQ(SAI_STATUS_SUCCESS, setGroup(SAI_NULL_OBJECT_ID));
    ASSERT_EQ(SAI_STATUS_SUCCESS, m_sw->remove(SAI_OBJECT_TYPE_NEXT_HOP, sid(sendNh)));
    EXPECT_EQ(~0u, vxlanTunnelTo(peer));

    // the key is free for the next tunnel to the peer
    ASSERT_EQ(SAI_STATUS_SUCCESS,
              createIpv6Nexthop(1000, sendNh, createIpv6P2pVtep(vtep, peer, false), peer, REMOTE_ROUTER_MAC));
    EXPECT_NE(~0u, vxlanTunnelTo(peer));

    ASSERT_EQ(SAI_STATUS_SUCCESS, m_sw->remove(SAI_OBJECT_TYPE_NEXT_HOP, sid(sendNh)));
    ASSERT_EQ(SAI_STATUS_SUCCESS, m_sw->remove(SAI_OBJECT_TYPE_TUNNEL_MAP_ENTRY, sid(termEntry)));
    ASSERT_EQ(SAI_STATUS_SUCCESS, m_sw->remove(SAI_OBJECT_TYPE_TUNNEL, sid(termTunnel)));
}

/*
 * VPP twice refuses to recreate a shared sending tunnel, so it is gone, and
 * its next hop stays without one until it goes. No route is added through
 * it. The tunnel's IPv6 key has no local address, and a tunnel from another
 * VTEP to the same remote takes it; the next hop going leaves that tunnel.
 */
TEST_F(SwitchVppBridgePortProtectionVpp, NexthopLeftWithoutATunnelLeavesTheTunnelThatTookItsKey)
{
    vppMock().modelVxlanTunnelKeys = true;

    const char *vtep = "2001:db8:1:2::3";
    const char *otherVtep = "2001:db8:1:2::7";
    const char *peer = "2001:db8:9::2";

    sai_object_id_t sendNh;

    ASSERT_EQ(SAI_STATUS_SUCCESS,
              createIpv6Nexthop(1000, sendNh, createIpv6P2pVtep(vtep, peer, false), peer, REMOTE_ROUTER_MAC));

    auto group = createGroup();
    auto member = addGroupMember(group, createProtectionNexthop(peer, createPeerTunnel(peer, vtep)));

    ASSERT_EQ(SAI_STATUS_SUCCESS, setGroup(group));
    ASSERT_TRUE(vppMock().vxlanTunnels.at(vxlanTunnelTo(peer)).decapAny);

    vppMock().vxlanTunnelAddFailures = 2;
    ASSERT_EQ(SAI_STATUS_SUCCESS, m_sw->remove(SAI_OBJECT_TYPE_NEXT_HOP_GROUP_MEMBER, sid(member)));
    EXPECT_EQ(0u, vppMock().vxlanTunnelAddFailures);
    ASSERT_EQ(~0u, vxlanTunnelTo(peer));

    sai_route_entry_t route = {};

    route.switch_id = m_switchId;
    route.vr_id = m_vrA;
    route.destination.addr_family = SAI_IP_ADDR_FAMILY_IPV4;
    ASSERT_EQ(1, inet_pton(AF_INET, "10.9.0.0", &route.destination.addr.ip4));
    ASSERT_EQ(1, inet_pton(AF_INET, "255.255.0.0", &route.destination.mask.ip4));

    sai_attribute_t attrs[2];

    attrs[0].id = SAI_ROUTE_ENTRY_ATTR_PACKET_ACTION;
    attrs[0].value.s32 = SAI_PACKET_ACTION_FORWARD;
    attrs[1].id = SAI_ROUTE_ENTRY_ATTR_NEXT_HOP_ID;
    attrs[1].value.oid = sendNh;
    vppMock().routeCalls.clear();
    EXPECT_NE(SAI_STATUS_SUCCESS,
              m_sw->create(SAI_OBJECT_TYPE_ROUTE_ENTRY, sai_serialize_route_entry(route), m_switchId, 2, attrs));
    EXPECT_TRUE(vppMock().routeCalls.empty());

    sai_object_id_t otherNh;

    ASSERT_EQ(SAI_STATUS_SUCCESS,
              createIpv6Nexthop(1000, otherNh, createIpv6P2pVtep(otherVtep, peer, false), peer, REMOTE_ROUTER_MAC));

    const uint32_t other = vxlanTunnelBetween(otherVtep, peer);

    ASSERT_NE(~0u, other);

    vppMock().deletedVxlanTunnels.clear();
    ASSERT_EQ(SAI_STATUS_SUCCESS, m_sw->remove(SAI_OBJECT_TYPE_NEXT_HOP, sid(sendNh)));
    EXPECT_TRUE(vppMock().deletedVxlanTunnels.empty());
    EXPECT_EQ(1u, vppMock().vxlanTunnels.count(other));

    ASSERT_EQ(SAI_STATUS_SUCCESS, setGroup(SAI_NULL_OBJECT_ID));
    ASSERT_EQ(SAI_STATUS_SUCCESS, m_sw->remove(SAI_OBJECT_TYPE_NEXT_HOP, sid(otherNh)));
    EXPECT_EQ(std::vector<uint32_t>{other}, vppMock().deletedVxlanTunnels);
}

/*
 * A route through a shared sending tunnel that VPP twice refuses to recreate
 * goes out of VPP with the tunnel and does not come back, as its next hop
 * has no tunnel. Its delete then succeeds, and leaves VPP no path for it.
 */
TEST_F(SwitchVppBridgePortProtectionVpp, RouteThroughANexthopLeftWithoutATunnelCanBeDeleted)
{
    vppMock().modelVxlanTunnelKeys = true;

    const char *vtep = "2001:db8:1:2::3";
    const char *peer = "2001:db8:9::2";

    sai_object_id_t sendNh;

    ASSERT_EQ(SAI_STATUS_SUCCESS,
              createIpv6Nexthop(1000, sendNh, createIpv6P2pVtep(vtep, peer, false), peer, REMOTE_ROUTER_MAC));

    const std::string route = createIpv4Route(m_vrA, "192.0.2.0", "255.255.255.0", sendNh);
    const auto routeKey = std::make_pair(tableOf(m_vrA), std::string("192.0.2.0/24"));

    ASSERT_EQ((std::vector<uint32_t>{vxlanTunnelTo(peer)}), vppMock().fibRoutePaths.at(routeKey));

    auto group = createGroup();
    auto member = addGroupMember(group, createProtectionNexthop(peer, createPeerTunnel(peer, vtep)));

    ASSERT_EQ(SAI_STATUS_SUCCESS, setGroup(group));

    const uint32_t upgraded = vxlanTunnelTo(peer);

    ASSERT_TRUE(vppMock().vxlanTunnels.at(upgraded).decapAny);
    ASSERT_EQ((std::vector<uint32_t>{upgraded}), vppMock().fibRoutePaths.at(routeKey));

    auto noPath = [&]() {
        auto it = vppMock().fibRoutePaths.find(routeKey);
        return it == vppMock().fibRoutePaths.end() || it->second.empty();
    };

    vppMock().vxlanTunnelAddFailures = 2;
    ASSERT_EQ(SAI_STATUS_SUCCESS, m_sw->remove(SAI_OBJECT_TYPE_NEXT_HOP_GROUP_MEMBER, sid(member)));
    ASSERT_EQ(0u, vppMock().vxlanTunnelAddFailures);
    ASSERT_EQ(~0u, vxlanTunnelTo(peer));
    EXPECT_TRUE(noPath());

    vppMock().routeCalls.clear();
    ASSERT_EQ(SAI_STATUS_SUCCESS, m_sw->remove(SAI_OBJECT_TYPE_ROUTE_ENTRY, route));
    ASSERT_FALSE(vppMock().routeCalls.empty());
    for (const auto& call : vppMock().routeCalls)
    {
        EXPECT_FALSE(call.isAdd);
    }
    EXPECT_TRUE(noPath());
    EXPECT_EQ(0u, m_sw->m_objectHash.at(SAI_OBJECT_TYPE_ROUTE_ENTRY).count(route));

    ASSERT_EQ(SAI_STATUS_SUCCESS, setGroup(SAI_NULL_OBJECT_ID));
    ASSERT_EQ(SAI_STATUS_SUCCESS, m_sw->remove(SAI_OBJECT_TYPE_NEXT_HOP, sid(sendNh)));
    EXPECT_EQ(~0u, vxlanTunnelTo(peer));
}

/*
 * A next hop on the same tunnel as one left without a VPP tunnel gets a new
 * one. The next hop without a tunnel has no part in it, so its going leaves
 * that tunnel to the new next hop.
 */
TEST_F(SwitchVppBridgePortProtectionVpp, NexthopLeftWithoutATunnelLeavesANewTunnelOnTheSameKey)
{
    vppMock().modelVxlanTunnelKeys = true;

    const char *vtep = "2001:db8:1:2::3";
    const char *peer = "2001:db8:9::2";
    const sai_object_id_t vtepTunnel = createIpv6P2pVtep(vtep, peer, false);

    sai_object_id_t sendNh;

    ASSERT_EQ(SAI_STATUS_SUCCESS, createIpv6Nexthop(1000, sendNh, vtepTunnel, peer, REMOTE_ROUTER_MAC));

    auto group = createGroup();
    auto member = addGroupMember(group, createProtectionNexthop(peer, createPeerTunnel(peer, vtep)));

    ASSERT_EQ(SAI_STATUS_SUCCESS, setGroup(group));
    vppMock().vxlanTunnelAddFailures = 2;
    ASSERT_EQ(SAI_STATUS_SUCCESS, m_sw->remove(SAI_OBJECT_TYPE_NEXT_HOP_GROUP_MEMBER, sid(member)));
    ASSERT_EQ(0u, vppMock().vxlanTunnelAddFailures);
    ASSERT_EQ(~0u, vxlanTunnelTo(peer));

    sai_object_id_t newNh;

    ASSERT_EQ(SAI_STATUS_SUCCESS, createIpv6Nexthop(1000, newNh, vtepTunnel, peer, REMOTE_ROUTER_MAC));

    const uint32_t fresh = vxlanTunnelTo(peer);

    ASSERT_NE(~0u, fresh);

    vppMock().deletedVxlanTunnels.clear();
    ASSERT_EQ(SAI_STATUS_SUCCESS, m_sw->remove(SAI_OBJECT_TYPE_NEXT_HOP, sid(sendNh)));
    EXPECT_TRUE(vppMock().deletedVxlanTunnels.empty());
    EXPECT_EQ(fresh, vxlanTunnelTo(peer));

    ASSERT_EQ(SAI_STATUS_SUCCESS, setGroup(SAI_NULL_OBJECT_ID));
    ASSERT_EQ(SAI_STATUS_SUCCESS, m_sw->remove(SAI_OBJECT_TYPE_NEXT_HOP, sid(newNh)));
    EXPECT_EQ(std::vector<uint32_t>{fresh}, vppMock().deletedVxlanTunnels);
    EXPECT_EQ(~0u, vxlanTunnelTo(peer));
}

/*
 * VPP twice refuses to recreate with decap_any a sending tunnel that two next
 * hops share, so both are left without a tunnel, and the group is not set.
 * Each goes on its own without a VPP delete, and the group can be set again.
 */
TEST_F(SwitchVppBridgePortProtectionVpp, FailedUpgradeLeavesEveryNexthopOfTheTunnelWithoutOne)
{
    vppMock().modelVxlanTunnelKeys = true;

    const char *vtep = "2001:db8:1:2::3";
    const char *peer = "2001:db8:9::2";
    const sai_object_id_t vtepTunnel = createIpv6P2pVtep(vtep, peer, false);

    sai_object_id_t sendNh;
    sai_object_id_t otherNh;

    ASSERT_EQ(SAI_STATUS_SUCCESS, createIpv6Nexthop(1000, sendNh, vtepTunnel, peer, REMOTE_ROUTER_MAC));
    ASSERT_EQ(SAI_STATUS_SUCCESS, createIpv6Nexthop(1000, otherNh, vtepTunnel, peer, REMOTE_ROUTER_MAC));

    const uint32_t sending = vxlanTunnelTo(peer);

    ASSERT_NE(~0u, sending);
    ASSERT_FALSE(vppMock().vxlanTunnels.at(sending).decapAny);
    ASSERT_EQ(1u, vppMock().vxlanTunnels.size());

    auto group = createGroup();

    addGroupMember(group, createProtectionNexthop(peer, createPeerTunnel(peer, vtep)));

    vppMock().vxlanTunnelAddFailures = 2;
    vppMock().failedVxlanTunnelAddDecapAny.clear();
    EXPECT_NE(SAI_STATUS_SUCCESS, setGroup(group));
    EXPECT_EQ(0u, vppMock().vxlanTunnelAddFailures);
    EXPECT_EQ((std::vector<bool>{true, false}), vppMock().failedVxlanTunnelAddDecapAny);
    EXPECT_EQ(~0u, vxlanTunnelTo(peer));
    EXPECT_TRUE(unprotected(PORT_SW_IF_INDEX));

    for (auto nh: {sendNh, otherNh})
    {
        uint32_t sw_if_index = 0;

        EXPECT_EQ(SAI_STATUS_SUCCESS, m_sw->m_tunnel_mgr.get_tunnel_if(nh, m_vrA, sw_if_index));
        EXPECT_EQ(~0u, sw_if_index);
        EXPECT_NE(SAI_STATUS_SUCCESS, m_sw->m_tunnel_mgr.get_tunnel_if(nh, m_vrA, sw_if_index, true));
    }

    vppMock().deletedVxlanTunnels.clear();
    ASSERT_EQ(SAI_STATUS_SUCCESS, m_sw->remove(SAI_OBJECT_TYPE_NEXT_HOP, sid(sendNh)));
    ASSERT_EQ(SAI_STATUS_SUCCESS, m_sw->remove(SAI_OBJECT_TYPE_NEXT_HOP, sid(otherNh)));
    EXPECT_TRUE(vppMock().deletedVxlanTunnels.empty());
    EXPECT_TRUE(vppMock().vxlanTunnels.empty());

    ASSERT_EQ(SAI_STATUS_SUCCESS, setGroup(group));
    EXPECT_TRUE(vppMock().vxlanTunnels.at(vxlanTunnelTo(peer)).decapAny);
    ASSERT_EQ(SAI_STATUS_SUCCESS, setGroup(SAI_NULL_OBJECT_ID));
}

/*
 * VPP makes the tunnel with decap_any, but the reply is lost: that tunnel
 * goes again, with its source-independent entry, and the tunnel is put back
 * without decap_any. When VPP then refuses the upgrade and the reply to the
 * restore is lost, the restored tunnel goes as well, so the next hop is left
 * without one.
 */
TEST_F(SwitchVppBridgePortProtectionVpp, LostUpgradeOrRestoreReplyLeavesNoTunnelBehind)
{
    vppMock().modelVxlanTunnelKeys = true;

    const char *vtep = "2001:db8:1:2::3";
    const char *peer = "2001:db8:9::2";
    const std::string wildcard = VppMock::vxlanWildcardKey(vtep, 1000, 4789);

    sai_object_id_t sendNh;

    ASSERT_EQ(SAI_STATUS_SUCCESS,
              createIpv6Nexthop(1000, sendNh, createIpv6P2pVtep(vtep, peer, false), peer, REMOTE_ROUTER_MAC));
    ASSERT_NE(~0u, vxlanTunnelTo(peer));

    auto group = createGroup();

    addGroupMember(group, createProtectionNexthop(peer, createPeerTunnel(peer, vtep)));

    vppMock().vxlanTunnelAddReplyLostSrcs.insert(vtep);
    vppMock().deletedVxlanTunnels.clear();
    EXPECT_NE(SAI_STATUS_SUCCESS, setGroup(group));
    EXPECT_TRUE(vppMock().vxlanTunnelAddReplyLostSrcs.empty());
    EXPECT_EQ(2u, vppMock().deletedVxlanTunnels.size());
    ASSERT_EQ(1u, vppMock().vxlanTunnels.size());
    ASSERT_NE(~0u, vxlanTunnelTo(peer));
    EXPECT_FALSE(vppMock().vxlanTunnels.at(vxlanTunnelTo(peer)).decapAny);
    EXPECT_EQ(0u, vppMock().vxlanTunnelKeys.count(wildcard));
    EXPECT_TRUE(unprotected(PORT_SW_IF_INDEX));

    vppMock().vxlanTunnelAddFailures = 1;
    vppMock().vxlanTunnelAddReplyLostSrcs.insert(vtep);
    EXPECT_NE(SAI_STATUS_SUCCESS, setGroup(group));
    EXPECT_EQ(0u, vppMock().vxlanTunnelAddFailures);
    EXPECT_TRUE(vppMock().vxlanTunnelAddReplyLostSrcs.empty());
    EXPECT_TRUE(vppMock().vxlanTunnels.empty());
    EXPECT_EQ(~0u, vxlanTunnelTo(peer));

    uint32_t sw_if_index = 0;

    EXPECT_EQ(SAI_STATUS_SUCCESS, m_sw->m_tunnel_mgr.get_tunnel_if(sendNh, m_vrA, sw_if_index));
    EXPECT_EQ(~0u, sw_if_index);

    vppMock().deletedVxlanTunnels.clear();
    ASSERT_EQ(SAI_STATUS_SUCCESS, m_sw->remove(SAI_OBJECT_TYPE_NEXT_HOP, sid(sendNh)));
    EXPECT_TRUE(vppMock().deletedVxlanTunnels.empty());

    ASSERT_EQ(SAI_STATUS_SUCCESS, setGroup(group));
    EXPECT_TRUE(vppMock().vxlanTunnels.at(vxlanTunnelTo(peer)).decapAny);
    ASSERT_EQ(SAI_STATUS_SUCCESS, setGroup(SAI_NULL_OBJECT_ID));
}

/*
 * A next hop left without a tunnel holds no key: a tunnel with that IPv6 key
 * from another VTEP whose create reply is lost is deleted, as with no such
 * next hop.
 */
TEST_F(SwitchVppBridgePortProtectionVpp, LostAddReplyBesideANexthopWithoutATunnelLeavesNoTunnel)
{
    vppMock().modelVxlanTunnelKeys = true;

    const char *vtep = "2001:db8:1:2::3";
    const char *otherVtep = "2001:db8:1:2::7";
    const char *peer = "2001:db8:9::2";

    sai_object_id_t sendNh;

    ASSERT_EQ(SAI_STATUS_SUCCESS,
              createIpv6Nexthop(1000, sendNh, createIpv6P2pVtep(vtep, peer, false), peer, REMOTE_ROUTER_MAC));

    auto group = createGroup();
    auto member = addGroupMember(group, createProtectionNexthop(peer, createPeerTunnel(peer, vtep)));

    ASSERT_EQ(SAI_STATUS_SUCCESS, setGroup(group));

    vppMock().vxlanTunnelAddFailures = 2;
    ASSERT_EQ(SAI_STATUS_SUCCESS, m_sw->remove(SAI_OBJECT_TYPE_NEXT_HOP_GROUP_MEMBER, sid(member)));
    ASSERT_EQ(~0u, vxlanTunnelTo(peer));

    sai_object_id_t otherNh;

    vppMock().vxlanTunnelAddReplyLostSrcs.insert(otherVtep);
    vppMock().deletedVxlanTunnels.clear();
    EXPECT_NE(SAI_STATUS_SUCCESS,
              createIpv6Nexthop(1000, otherNh, createIpv6P2pVtep(otherVtep, peer, false), peer, REMOTE_ROUTER_MAC));
    EXPECT_TRUE(vppMock().vxlanTunnelAddReplyLostSrcs.empty());
    EXPECT_EQ(1u, vppMock().deletedVxlanTunnels.size());
    EXPECT_EQ(~0u, vxlanTunnelTo(peer));

    ASSERT_EQ(SAI_STATUS_SUCCESS, setGroup(SAI_NULL_OBJECT_ID));
    ASSERT_EQ(SAI_STATUS_SUCCESS, m_sw->remove(SAI_OBJECT_TYPE_NEXT_HOP, sid(sendNh)));
}

/*
 * A next hop left without a tunnel after VPP twice refused to recreate it
 * gets no decap when its VNI is mapped later: VPP has no tunnel to put in the
 * decap's bridge domain, and one recreated for it would be a tunnel no shared
 * tunnel tracks, left in VPP after the next hop goes.
 */
TEST_F(SwitchVppBridgePortProtectionVpp, LateDecapLeavesANexthopWithoutATunnelAsItIs)
{
    vppMock().modelVxlanTunnelKeys = true;

    const char *vtep = "2001:db8:1:2::3";
    const char *peer = "2001:db8:9::2";
    const sai_object_id_t lateMap = createMap(SAI_TUNNEL_MAP_TYPE_VNI_TO_VIRTUAL_ROUTER_ID);
    const sai_object_id_t vtepTunnel = createIpv6Vtep(
        vtep, true, lateMap, createMap(SAI_TUNNEL_MAP_TYPE_VIRTUAL_ROUTER_ID_TO_VNI));

    sai_object_id_t sendNh;

    ASSERT_EQ(SAI_STATUS_SUCCESS, createIpv6Nexthop(1000, sendNh, vtepTunnel, peer, REMOTE_ROUTER_MAC));
    ASSERT_FALSE(vppMock().vxlanTunnels.at(vxlanTunnelBetween(vtep, peer)).decapAny);

    auto group = createGroup();
    auto member = addGroupMember(group, createProtectionNexthop(peer, createPeerTunnel(peer, vtep)));

    ASSERT_EQ(SAI_STATUS_SUCCESS, setGroup(group));
    ASSERT_TRUE(vppMock().vxlanTunnels.at(vxlanTunnelBetween(vtep, peer)).decapAny);

    vppMock().vxlanTunnelAddFailures = 2;
    ASSERT_EQ(SAI_STATUS_SUCCESS, m_sw->remove(SAI_OBJECT_TYPE_NEXT_HOP_GROUP_MEMBER, sid(member)));
    EXPECT_EQ(0u, vppMock().vxlanTunnelAddFailures);
    ASSERT_EQ(~0u, vxlanTunnelBetween(vtep, peer));

    sai_object_id_t lateEntry;

    vppMock().calls.clear();
    ASSERT_EQ(SAI_STATUS_SUCCESS, createDecapMapEntry(m_vrA, 1000, &lateEntry, lateMap));
    EXPECT_EQ(~0u, vxlanTunnelBetween(vtep, peer));
    for (const auto& call : vppMock().calls)
    {
        EXPECT_NE(std::to_string(~0u), call.name) << call.api;
    }

    ASSERT_EQ(SAI_STATUS_SUCCESS, m_sw->remove(SAI_OBJECT_TYPE_NEXT_HOP, sid(sendNh)));
    EXPECT_EQ(~0u, vxlanTunnelBetween(vtep, peer));

    ASSERT_EQ(SAI_STATUS_SUCCESS, setGroup(SAI_NULL_OBJECT_ID));
    ASSERT_EQ(SAI_STATUS_SUCCESS, m_sw->remove(SAI_OBJECT_TYPE_TUNNEL_MAP_ENTRY, sid(lateEntry)));
}

/*
 * A protection path from the remote address of a shared sending tunnel waits
 * for the key of its source-independent decap entry, which the tunnel to that
 * address has. VPP twice refuses to recreate the tunnel, so it is gone, and
 * the path gets the key.
 */
TEST_F(SwitchVppBridgePortProtectionVpp, TunnelGoneAfterAFailedRestoreFreesItsKeyForAWaiter)
{
    vppMock().modelVxlanTunnelKeys = true;

    const char *vtep = "2001:db8:1:2::3";
    const char *peer = "2001:db8:1:2::5";

    sai_object_id_t sendNh;

    ASSERT_EQ(SAI_STATUS_SUCCESS,
              createIpv6Nexthop(1000, sendNh, createIpv6P2pVtep(vtep, peer, false), peer, REMOTE_ROUTER_MAC));

    const sai_object_id_t waiterBp = createBridgePort(9);
    const sai_object_id_t waitMap = createMap(SAI_TUNNEL_MAP_TYPE_VNI_TO_VIRTUAL_ROUTER_ID);
    auto waiter = createGroup();

    addGroupMember(waiter, createProtectionNexthop(vtep, createPeerTunnel(vtep, peer, waitMap)));
    ASSERT_EQ(SAI_STATUS_SUCCESS, setGroup(waiter, waiterBp));
    ASSERT_EQ(SAI_STATUS_SUCCESS, createDecapMapEntry(m_vrA, 1000, nullptr, waitMap));
    ASSERT_TRUE(unprotected(9));

    auto group = createGroup();
    auto member = addGroupMember(group, createProtectionNexthop(peer, createPeerTunnel(peer, vtep)));

    ASSERT_EQ(SAI_STATUS_SUCCESS, setGroup(group));
    ASSERT_TRUE(vppMock().vxlanTunnels.at(vxlanTunnelBetween(vtep, peer)).decapAny);
    ASSERT_TRUE(unprotected(9));

    vppMock().vxlanTunnelAddFailures = 2;
    ASSERT_EQ(SAI_STATUS_SUCCESS, m_sw->remove(SAI_OBJECT_TYPE_NEXT_HOP_GROUP_MEMBER, sid(member)));
    EXPECT_EQ(0u, vppMock().vxlanTunnelAddFailures);
    EXPECT_EQ(~0u, vxlanTunnelBetween(vtep, peer));
    EXPECT_TRUE(protectsWith(9, vxlanTunnelBetween(peer, vtep)));

    for (auto bp: {m_bp, waiterBp})
    {
        ASSERT_EQ(SAI_STATUS_SUCCESS, setGroup(SAI_NULL_OBJECT_ID, bp));
    }
    ASSERT_EQ(SAI_STATUS_SUCCESS, m_sw->remove(SAI_OBJECT_TYPE_NEXT_HOP, sid(sendNh)));
}

/*
 * The decap term of a VTEP and a protection path from it share the
 * source-independent decap entry. The path going leaves it to the term,
 * trying no path that waits for its key; the term going too frees it. The
 * other way round, the path keeps it until it goes. A tunnel's removal
 * resyncs every group, so the waiter is asked for again then, and refused
 * while the path has the entry.
 */
TEST_F(SwitchVppBridgePortProtectionVpp, DecapTermAndPathFromAVtepShareItsDecapEntry)
{
    vppMock().modelVxlanTunnelKeys = true;

    uint32_t swIfIndex = 8;

    for (bool termFirst : {false, true})
    {
        SCOPED_TRACE(termFirst ? "the term goes first" : "the path goes first");

        const std::string vtep = termFirst ? "2001:db8:1:2::13" : "2001:db8:1:2::3";
        const std::string waitVtep = termFirst ? "2001:db8:1:2::15" : "2001:db8:1:2::5";
        const sai_object_id_t termMap = createMap(SAI_TUNNEL_MAP_TYPE_VNI_TO_VIRTUAL_ROUTER_ID);
        const sai_object_id_t termTunnel = createIpv6Vtep(vtep.c_str(), true, termMap);
        sai_object_id_t termEntry;

        // mapping the VNI makes the VTEP's term
        ASSERT_EQ(SAI_STATUS_SUCCESS, createDecapMapEntry(m_vrA, 1000, &termEntry, termMap));
        const uint32_t term = vxlanTunnelFrom(vtep);

        ASSERT_NE(~0u, term);
        ASSERT_TRUE(vppMock().vxlanTunnels.at(term).decapAny);

        const uint32_t holderIf = swIfIndex++;
        const uint32_t waiterIf = swIfIndex++;
        const sai_object_id_t holderBp = createBridgePort(holderIf);
        const sai_object_id_t waiterBp = createBridgePort(waiterIf);
        const sai_object_id_t waitMap = createMap(SAI_TUNNEL_MAP_TYPE_VNI_TO_VIRTUAL_ROUTER_ID);
        auto holder = createGroup();
        auto waiter = createGroup();
        auto holdMember = addGroupMember(holder,
                createProtectionNexthop("2001:db8:9::4", createPeerTunnel("2001:db8:9::4", vtep.c_str())));

        ASSERT_EQ(SAI_STATUS_SUCCESS, setGroup(holder, holderBp));
        ASSERT_TRUE(protectsWith(holderIf, vxlanTunnelBetween(vtep, "2001:db8:9::4")));
        addGroupMember(waiter,
                createProtectionNexthop(vtep.c_str(), createPeerTunnel(vtep.c_str(), waitVtep.c_str(), waitMap)));
        ASSERT_EQ(SAI_STATUS_SUCCESS, setGroup(waiter, waiterBp));
        vppMock().refusedVxlanTunnelAdds = 0;
        ASSERT_EQ(SAI_STATUS_SUCCESS, createDecapMapEntry(m_vrA, 1000, nullptr, waitMap));
        ASSERT_EQ(1u, vppMock().refusedVxlanTunnelAdds);
        ASSERT_TRUE(unprotected(waiterIf));

        if (termFirst)
        {
            ASSERT_EQ(SAI_STATUS_SUCCESS, m_sw->remove(SAI_OBJECT_TYPE_TUNNEL, sid(termTunnel)));
            EXPECT_EQ(0u, vppMock().vxlanTunnels.count(term));
            EXPECT_EQ(2u, vppMock().refusedVxlanTunnelAdds);
            EXPECT_TRUE(protectsWith(holderIf, vxlanTunnelBetween(vtep, "2001:db8:9::4")));
            EXPECT_TRUE(unprotected(waiterIf));

            ASSERT_EQ(SAI_STATUS_SUCCESS, m_sw->remove(SAI_OBJECT_TYPE_NEXT_HOP_GROUP_MEMBER, sid(holdMember)));
        }
        else
        {
            ASSERT_EQ(SAI_STATUS_SUCCESS, m_sw->remove(SAI_OBJECT_TYPE_NEXT_HOP_GROUP_MEMBER, sid(holdMember)));
            EXPECT_TRUE(unprotected(holderIf));
            EXPECT_EQ(1u, vppMock().refusedVxlanTunnelAdds);
            EXPECT_TRUE(unprotected(waiterIf));

            ASSERT_EQ(SAI_STATUS_SUCCESS, m_sw->remove(SAI_OBJECT_TYPE_TUNNEL, sid(termTunnel)));
            EXPECT_EQ(0u, vppMock().vxlanTunnels.count(term));
        }
        EXPECT_TRUE(unprotected(holderIf));
        EXPECT_TRUE(protectsWith(waiterIf, vxlanTunnelBetween(waitVtep, vtep)));

        for (auto bp: {holderBp, waiterBp})
        {
            ASSERT_EQ(SAI_STATUS_SUCCESS, setGroup(SAI_NULL_OBJECT_ID, bp));
        }
    }
}

/*
 * A retry tries the terms of each decap mapper once, not once for every
 * tunnel with the mapper. It forgets the keys it was for: what still waits
 * for one says so again, so a key freed later wakes nothing else.
 */
TEST_F(SwitchVppBridgePortProtectionVpp, RetryTriesAMissingDecapTermOnce)
{
    vppMock().modelVxlanTunnelKeys = true;

    const char *peer = "2001:db8:9::2";
    const char *vtep = "2001:db8:1:2::3";
    const char *termVtep = "2001:db8:1:2::7";

    ASSERT_EQ(SAI_STATUS_SUCCESS, m_sw->remove(SAI_OBJECT_TYPE_TUNNEL_MAP_ENTRY, sid(m_decapEntry)));

    sai_object_id_t sendingNh;

    ASSERT_EQ(SAI_STATUS_SUCCESS,
              createIpv6Nexthop(1000, sendingNh, createIpv6P2pVtep("2001:db8:1:2::1", peer), peer,
                                REMOTE_ROUTER_MAC));

    auto group = createGroup();

    addGroupMember(group, createProtectionNexthop(peer, createPeerTunnel(peer, vtep)));
    ASSERT_EQ(SAI_STATUS_SUCCESS, setGroup(group));

    for (const char *other : {"2001:db8:9::4", "2001:db8:9::6", "2001:db8:9::8"})
    {
        createPeerTunnel(other, vtep);
    }

    vppMock().refusedVxlanTunnelAdds = 0;
    ASSERT_EQ(SAI_STATUS_SUCCESS, createDecapMapEntry(m_vrA, 1000, &m_decapEntry));
    EXPECT_EQ(1u, vppMock().refusedVxlanTunnelAdds);

    // VPP fails to make the term, and then the path
    vppMock().vxlanTunnelAddFailures = 100;
    createIpv6Vtep(termVtep, true);
    ASSERT_EQ(~0u, vxlanTunnelFrom(termVtep));

    const unsigned int lookups = vppMock().findByIpCalls;

    ASSERT_EQ(SAI_STATUS_SUCCESS, m_sw->remove(SAI_OBJECT_TYPE_NEXT_HOP, sid(sendingNh)));
    EXPECT_EQ(lookups + 1, vppMock().findByIpCalls);
    EXPECT_EQ(~0u, vxlanTunnelFrom(termVtep));

    // failed rather than refused, neither the term nor the path waits for
    // the key: the failed group syncs again with the next request, which
    // tries no term
    vppMock().vxlanTunnelAddFailures = 0;

    const unsigned int lookupsAgain = vppMock().findByIpCalls;

    ASSERT_EQ(SAI_STATUS_SUCCESS, createUnrelatedVlan(300));
    EXPECT_NE(~0u, vxlanTunnelFrom(vtep));
    EXPECT_EQ(lookupsAgain, vppMock().findByIpCalls);
    EXPECT_EQ(~0u, vxlanTunnelFrom(termVtep));

    // the path gives the key back, which wakes nothing else
    ASSERT_EQ(SAI_STATUS_SUCCESS, setGroup(SAI_NULL_OBJECT_ID));
    EXPECT_EQ(~0u, vxlanTunnelFrom(vtep));
    EXPECT_EQ(lookupsAgain, vppMock().findByIpCalls);
    EXPECT_EQ(~0u, vxlanTunnelFrom(termVtep));
}

/*
 * A protection path to an unspecified or multicast address fails as an
 * invalid parameter, without asking VPP; so does an L2VNI to one.
 */
TEST_F(SwitchVppBridgePortProtectionVpp, PathOrL2VniToAnUnspecifiedOrMulticastVtepFails)
{
    vppMock().modelVxlanTunnelKeys = true;

    for (const char *peer : {"0.0.0.0", "239.1.1.1", "::", "ff02::1"})
    {
        SCOPED_TRACE(peer);

        auto group = createGroup();

        addGroupMember(group,
                strchr(peer, ':')
                ? createProtectionNexthop(peer, createPeerTunnel(peer, "2001:db8:1:2::3"))
                : createProtectionNexthop(peer));

        vppMock().calls.clear();
        EXPECT_EQ(SAI_STATUS_INVALID_PARAMETER, setGroup(group));
        EXPECT_TRUE(vppCallsTo("vpp_vxlan_tunnel_add_del").empty());
        EXPECT_EQ(nullptr, vppEntry());
    }

    auto vlanMap = createMap(SAI_TUNNEL_MAP_TYPE_VNI_TO_VLAN_ID);

    createL2VniTunnel(vlanMap, "239.1.1.1");

    vppMock().calls.clear();
    createVniToVlanEntry(vlanMap, 1000, 300, SAI_STATUS_INVALID_PARAMETER);
    EXPECT_TRUE(vppCallsTo("vpp_vxlan_tunnel_add_del").empty());
}

/*
 * A tunnel VPP refuses to delete for a recreate stays, with the inner
 * destination MAC of its next hop.
 */
TEST_F(SwitchVppBridgePortProtectionVpp, RejectedTunnelDeleteKeepsTheNeighbor)
{
    vppMock().modelVxlanTunnelKeys = true;

    sai_object_id_t sendNh;

    ASSERT_EQ(SAI_STATUS_SUCCESS, createNexthop(1000, sendNh, REMOTE_ROUTER_MAC, createUnmappedTunnel()));

    std::string route = createIpv4Route(m_vrB, "192.0.2.0", "255.255.255.0", sendNh);
    const auto routeKey = std::make_pair(tableOf(m_vrB), std::string("192.0.2.0/24"));
    const uint32_t tunnel = vxlanTunnelTo("10.0.0.2");

    ASSERT_NE(~0u, tunnel);

    auto group = createGroup();

    addGroupMember(group, createProtectionNexthop("10.0.0.2", createPeerTunnel("10.0.0.2")));

    vppMock().vxlanTunnelDelResult = -EIO;
    vppMock().calls.clear();

    EXPECT_NE(SAI_STATUS_SUCCESS, setGroup(group));

    vppMock().vxlanTunnelDelResult = 0;

    EXPECT_EQ(tunnel, vxlanTunnelTo("10.0.0.2"));
    EXPECT_FALSE(vppMock().vxlanTunnels.at(tunnel).decapAny);

    // taken off for the delete, and put back
    auto nbrs = vppCallsTo("ip4_nbr_add_del");

    ASSERT_EQ(2u, nbrs.size());
    EXPECT_FALSE(nbrs[0].flag);
    EXPECT_TRUE(nbrs[1].flag);

    for (const auto& nbr: nbrs)
    {
        EXPECT_EQ(tunnel, nbr.sub_id);
        EXPECT_EQ("22:36:29:c2:14:f1", nbr.name);
    }

    EXPECT_EQ((std::vector<uint32_t>{tunnel}), vppMock().fibRoutePaths.at(routeKey));

    ASSERT_EQ(SAI_STATUS_SUCCESS, setGroup(group));
    EXPECT_TRUE(vppMock().vxlanTunnels.at(vxlanTunnelTo("10.0.0.2")).decapAny);

    ASSERT_EQ(SAI_STATUS_SUCCESS, setGroup(SAI_NULL_OBJECT_ID));
    ASSERT_EQ(SAI_STATUS_SUCCESS, m_sw->remove(SAI_OBJECT_TYPE_ROUTE_ENTRY, route));
}

/*
 * A route next hop kept out of a protection path's decap into another VRF
 * gets its own when the protection path goes.
 */
TEST_F(SwitchVppBridgePortProtectionVpp, HeldBackDecapIsAddedWhenTheProtectionPathGoes)
{
    vppMock().modelVxlanTunnelKeys = true;

    auto otherMap = createMap(SAI_TUNNEL_MAP_TYPE_VIRTUAL_ROUTER_ID_TO_VNI);

    sai_object_id_t routeNh;

    ASSERT_EQ(SAI_STATUS_SUCCESS, createNexthop(1000, routeNh, REMOTE_ROUTER_MAC, createTunnelWithEncapMap(otherMap)));

    auto group = createGroup();

    addGroupMember(group, createProtectionNexthop("10.0.0.2", createPeerTunnel("10.0.0.2")));

    ASSERT_EQ(SAI_STATUS_SUCCESS, setGroup(group));

    vppMock().calls.clear();

    createEncapMapEntry(m_vrB, 1000, otherMap);

    EXPECT_TRUE(vppCallsTo("create_bvi_interface").empty());

    vppMock().calls.clear();
    vppMock().deletedVxlanTunnels.clear();

    ASSERT_EQ(SAI_STATUS_SUCCESS, setGroup(SAI_NULL_OBJECT_ID));
    expectDecapInto(m_vrB);

    uint32_t tunnel = vxlanTunnelTo("10.0.0.2");

    ASSERT_NE(~0u, tunnel);
    EXPECT_TRUE(vppMock().vxlanTunnels.at(tunnel).decapAny);

    // the tunnel stays, and swaps VRF A's router MAC for VRF B's, the switch MAC
    EXPECT_TRUE(vppMock().deletedVxlanTunnels.empty());

    auto tunMacs = vppCallsTo("sw_interface_set_mac_by_index");

    ASSERT_EQ(1u, tunMacs.size());
    EXPECT_EQ(tunnel, tunMacs[0].id);
    EXPECT_EQ("22:fd:e1:99:49:9e", tunMacs[0].name);
}

/*
 * VPP refuses the delete that takes decap_any from a tunnel a next hop that
 * only sends shares, so the release waits to be tried again. When that next
 * hop goes, with no protection change to come, the request removing it tries
 * the release again, and the tunnel, no longer used, goes.
 */
TEST_F(SwitchVppBridgePortProtectionVpp, PendingReleaseIsRetriedWhenTheSendingNexthopGoes)
{
    vppMock().modelVxlanTunnelKeys = true;

    sai_object_id_t sendNh;

    ASSERT_EQ(SAI_STATUS_SUCCESS, createNexthop(1000, sendNh, REMOTE_ROUTER_MAC, createUnmappedTunnel()));

    auto group = createGroup();

    addGroupMember(group, createProtectionNexthop("10.0.0.2", createPeerTunnel("10.0.0.2")));

    ASSERT_EQ(SAI_STATUS_SUCCESS, setGroup(group));
    ASSERT_TRUE(vppMock().vxlanTunnels.at(vxlanTunnelTo("10.0.0.2")).decapAny);

    vppMock().vxlanTunnelDelResult = -EIO;
    ASSERT_EQ(SAI_STATUS_SUCCESS, setGroup(SAI_NULL_OBJECT_ID));
    vppMock().vxlanTunnelDelResult = 0;

    ASSERT_EQ(1u, m_sw->m_bp_protection_unreleased.size());
    ASSERT_NE(~0u, vxlanTunnelTo("10.0.0.2"));

    ASSERT_EQ(SAI_STATUS_SUCCESS, m_sw->remove(SAI_OBJECT_TYPE_NEXT_HOP, sid(sendNh)));
    EXPECT_TRUE(m_sw->m_bp_protection_unreleased.empty());
    EXPECT_EQ(~0u, vxlanTunnelTo("10.0.0.2"));
}

/*
 * A tunnel VPP gets back when it refuses the one without decap_any has the
 * MAC of a next hop that only sends. Keeping decap_any, it gets its decap,
 * and with it its VRF's router MAC, back until the release, tried again, goes
 * through, and a decap that comes later works on the tunnel left. The VTEP
 * has no decap term, so the restored tunnel takes the source-independent
 * decap entry from no one.
 */
TEST_F(SwitchVppBridgePortProtectionVpp, RestoredTunnelGetsItsDecapBackWithTheRouterMac)
{
    vppMock().modelVxlanTunnelKeys = true;

    // the path decapsulates through a map of its own, which makes no term
    ASSERT_EQ(SAI_STATUS_SUCCESS, m_sw->remove(SAI_OBJECT_TYPE_TUNNEL_MAP_ENTRY, sid(m_decapEntry)));

    const sai_object_id_t pathMap = createMap(SAI_TUNNEL_MAP_TYPE_VNI_TO_VIRTUAL_ROUTER_ID);

    ASSERT_EQ(SAI_STATUS_SUCCESS, createDecapMapEntry(m_vrA, 1000, nullptr, pathMap));

    auto otherMap = createMap(SAI_TUNNEL_MAP_TYPE_VIRTUAL_ROUTER_ID_TO_VNI);

    sai_object_id_t routeNh;

    ASSERT_EQ(SAI_STATUS_SUCCESS, createNexthop(1000, routeNh, REMOTE_ROUTER_MAC, createTunnelWithEncapMap(otherMap)));

    auto group = createGroup();

    addGroupMember(group, createProtectionNexthop("10.0.0.2", createPeerTunnel("10.0.0.2", "10.0.0.1", pathMap)));

    ASSERT_EQ(SAI_STATUS_SUCCESS, setGroup(group));

    vppMock().vxlanTunnelAddFailures = 1;
    vppMock().calls.clear();

    {
        // nested in a request, which would try the release again once done
        TxnScope outer;

        ASSERT_EQ(SAI_STATUS_SUCCESS, setGroup(SAI_NULL_OBJECT_ID));
        outer.commit();
    }

    EXPECT_EQ(0u, vppMock().vxlanTunnelAddFailures);

    uint32_t tunnel = vxlanTunnelTo("10.0.0.2");

    ASSERT_NE(~0u, tunnel);
    EXPECT_TRUE(vppMock().vxlanTunnels.at(tunnel).decapAny);
    EXPECT_EQ(1u, m_sw->m_bp_protection_unreleased.size());
    expectDecapInto(m_vrA);

    auto tunMacs = vppCallsTo("sw_interface_set_mac_by_index");

    ASSERT_LE(2u, tunMacs.size());
    EXPECT_EQ(tunnel, tunMacs[tunMacs.size() - 2].id);
    EXPECT_EQ("22:fd:e1:99:49:9e", tunMacs[tunMacs.size() - 2].name);
    EXPECT_EQ(tunnel, tunMacs.back().id);
    EXPECT_EQ("02:11:22:33:44:55", tunMacs.back().name);

    // the group coming back holds the tunnel again, and taking it off
    // releases both that hold and the one left to try again
    ASSERT_EQ(SAI_STATUS_SUCCESS, setGroup(group));
    ASSERT_EQ(SAI_STATUS_SUCCESS, setGroup(SAI_NULL_OBJECT_ID));
    EXPECT_TRUE(m_sw->m_bp_protection_unreleased.empty());

    tunnel = vxlanTunnelTo("10.0.0.2");

    ASSERT_NE(~0u, tunnel);
    EXPECT_FALSE(vppMock().vxlanTunnels.at(tunnel).decapAny);

    vppMock().calls.clear();

    createEncapMapEntry(m_vrA, 1000, otherMap);
    expectDecapInto(m_vrA);

    tunnel = vxlanTunnelTo("10.0.0.2");
    tunMacs = vppCallsTo("sw_interface_set_mac_by_index");

    ASSERT_FALSE(tunMacs.empty());
    EXPECT_EQ(tunnel, tunMacs.back().id);
    EXPECT_EQ("02:11:22:33:44:55", tunMacs.back().name);
}

/*
 * If VPP refuses the held-back decap when the protection path goes, the
 * protection path still goes, the tunnel only sends, and the VRF's mapping
 * coming back gives the next hop its decap.
 */
TEST_F(SwitchVppBridgePortProtectionVpp, RefusedHeldBackDecapLeavesTheTunnelSendOnly)
{
    vppMock().modelVxlanTunnelKeys = true;

    auto otherMap = createMap(SAI_TUNNEL_MAP_TYPE_VIRTUAL_ROUTER_ID_TO_VNI);

    sai_object_id_t routeNh;

    ASSERT_EQ(SAI_STATUS_SUCCESS, createNexthop(1000, routeNh, REMOTE_ROUTER_MAC, createTunnelWithEncapMap(otherMap)));

    auto group = createGroup();

    addGroupMember(group, createProtectionNexthop("10.0.0.2", createPeerTunnel("10.0.0.2")));

    ASSERT_EQ(SAI_STATUS_SUCCESS, setGroup(group));

    auto mapEntry = createEncapMapEntry(m_vrB, 1000, otherMap);

    vppMock().setVrfResult = -1;

    ASSERT_EQ(SAI_STATUS_SUCCESS, setGroup(SAI_NULL_OBJECT_ID));

    vppMock().setVrfResult = 0;

    EXPECT_EQ(nullptr, vppEntry());

    uint32_t tunnel = vxlanTunnelTo("10.0.0.2");

    ASSERT_NE(~0u, tunnel);
    EXPECT_FALSE(vppMock().vxlanTunnels.at(tunnel).decapAny);

    uint32_t sw_if_index = ~0u;

    ASSERT_EQ(SAI_STATUS_SUCCESS, m_sw->m_tunnel_mgr.get_tunnel_if(routeNh, m_vrB, sw_if_index));
    EXPECT_EQ(tunnel, sw_if_index);

    ASSERT_EQ(SAI_STATUS_SUCCESS, m_sw->remove(SAI_OBJECT_TYPE_TUNNEL_MAP_ENTRY, sid(mapEntry)));

    vppMock().calls.clear();

    createEncapMapEntry(m_vrB, 1000, otherMap);
    expectDecapInto(m_vrB);
    EXPECT_TRUE(vppMock().vxlanTunnels.at(vxlanTunnelTo("10.0.0.2")).decapAny);
}

/*
 * A protection path kept out of a route next hop's decap into another VRF
 * gets the decap when that next hop goes.
 */
TEST_F(SwitchVppBridgePortProtectionVpp, KeptOutProtectionPathGetsTheDecapWhenTheRouteNexthopGoes)
{
    vppMock().modelVxlanTunnelKeys = true;

    ASSERT_EQ(SAI_STATUS_SUCCESS, m_sw->remove(SAI_OBJECT_TYPE_TUNNEL_MAP_ENTRY, sid(m_decapEntry)));

    auto otherMap = createMap(SAI_TUNNEL_MAP_TYPE_VIRTUAL_ROUTER_ID_TO_VNI);

    createEncapMapEntry(m_vrB, 1000, otherMap);

    sai_object_id_t routeNh;

    ASSERT_EQ(SAI_STATUS_SUCCESS, createNexthop(1000, routeNh, REMOTE_ROUTER_MAC, createTunnelWithEncapMap(otherMap)));

    auto group = createGroup();

    addGroupMember(group, createProtectionNexthop("10.0.0.2", createPeerTunnel("10.0.0.2")));

    ASSERT_EQ(SAI_STATUS_SUCCESS, setGroup(group));
    ASSERT_NE(nullptr, vppEntry());
    EXPECT_TRUE(vppEntry()->members.empty());

    // usable now, but the tunnel decapsulates into the other VRF
    ASSERT_EQ(SAI_STATUS_SUCCESS, createDecapMapEntry(m_vrA, 1000, &m_decapEntry));
    EXPECT_TRUE(vppEntry()->members.empty());

    vppMock().calls.clear();

    ASSERT_EQ(SAI_STATUS_SUCCESS, m_sw->remove(SAI_OBJECT_TYPE_NEXT_HOP, sid(routeNh)));
    ASSERT_EQ(1u, vppEntry()->members.size());
    EXPECT_EQ(memberTo("10.0.0.2"), vppEntry()->members[0]);
    expectDecapInto(m_vrA);
}

/*
 * A next hop whose removal fails is put back whole, so it keeps a protection
 * path out of the decap of a tunnel it holds, even though VPP deleted that
 * tunnel before another of its VNIs failed. Its removal lets the path in.
 */
TEST_F(SwitchVppBridgePortProtectionVpp, FailedNexthopRemovalKeepsTheProtectionPathOut)
{
    vppMock().modelVxlanTunnelKeys = true;

    ASSERT_EQ(SAI_STATUS_SUCCESS, m_sw->remove(SAI_OBJECT_TYPE_TUNNEL_MAP_ENTRY, sid(m_decapEntry)));

    auto otherMap = createMap(SAI_TUNNEL_MAP_TYPE_VIRTUAL_ROUTER_ID_TO_VNI);

    createEncapMapEntry(m_vrB, 1000, otherMap);
    createEncapMapEntry(m_vrA, 500, otherMap);

    // a tunnel per VNI of the map
    sai_object_id_t routeNh;

    ASSERT_EQ(SAI_STATUS_SUCCESS, createNexthop(0, routeNh, REMOTE_ROUTER_MAC, createTunnelWithEncapMap(otherMap)));

    auto group = createGroup();

    addGroupMember(group, createProtectionNexthop("10.0.0.2", createPeerTunnel("10.0.0.2")));

    ASSERT_EQ(SAI_STATUS_SUCCESS, setGroup(group));
    ASSERT_EQ(SAI_STATUS_SUCCESS, createDecapMapEntry(m_vrA, 1000, &m_decapEntry));
    ASSERT_NE(nullptr, vppEntry());
    EXPECT_TRUE(vppEntry()->members.empty());

    // VPP fails the VNI 500 tunnel's delete and keeps it
    const std::string vni500 = "10.0.0.1|10.0.0.2|500";

    ASSERT_EQ(1u, vppMock().vxlanTunnelKeys.count(vni500));

    const uint32_t vni500Tunnel = vppMock().vxlanTunnelKeys.at(vni500);

    vppMock().vxlanTunnelDelFailKeys.insert(vni500);
    vppMock().calls.clear();

    EXPECT_NE(SAI_STATUS_SUCCESS, m_sw->remove(SAI_OBJECT_TYPE_NEXT_HOP, sid(routeNh)));
    EXPECT_EQ(1u, vppMock().vxlanTunnels.count(vni500Tunnel));

    // the kept tunnel's neighbor, taken off for the delete, is put back with
    // the next hop's MAC
    std::vector<VppCall> nbrs;

    for (const auto& nbr: vppCallsTo("ip4_nbr_add_del"))
    {
        if (nbr.sub_id == vni500Tunnel)
        {
            nbrs.push_back(nbr);
        }
    }

    ASSERT_EQ(2u, nbrs.size());
    EXPECT_FALSE(nbrs[0].flag);
    EXPECT_TRUE(nbrs[1].flag);
    EXPECT_EQ("22:36:29:c2:14:f1", nbrs[1].name);

    EXPECT_EQ(1u, vppMock().vxlanTunnelKeys.count("10.0.0.1|10.0.0.2|1000"));
    ASSERT_NE(nullptr, vppEntry());
    EXPECT_TRUE(vppEntry()->members.empty());

    vppMock().vxlanTunnelDelFailKeys.clear();

    EXPECT_EQ(SAI_STATUS_SUCCESS, m_sw->remove(SAI_OBJECT_TYPE_NEXT_HOP, sid(routeNh)));
    EXPECT_EQ(0u, vppMock().vxlanTunnels.count(vni500Tunnel));
    ASSERT_NE(nullptr, vppEntry());
    ASSERT_EQ(1u, vppEntry()->members.size());
    EXPECT_EQ(memberTo("10.0.0.2"), vppEntry()->members[0]);
}

/*
 * When the next hop holding a tunnel's decap goes while another next hop
 * still sends through it, the tunnel is created again without decap_any,
 * then with it for the protection path kept out. The sending next hop's
 * route and the protection member both end on the last tunnel.
 */
TEST_F(SwitchVppBridgePortProtectionVpp, KeptOutProtectionPathAndASendingNexthopEndOnOneTunnel)
{
    vppMock().modelVxlanTunnelKeys = true;

    ASSERT_EQ(SAI_STATUS_SUCCESS, m_sw->remove(SAI_OBJECT_TYPE_TUNNEL_MAP_ENTRY, sid(m_decapEntry)));

    auto otherMap = createMap(SAI_TUNNEL_MAP_TYPE_VIRTUAL_ROUTER_ID_TO_VNI);

    createEncapMapEntry(m_vrB, 1000, otherMap);

    sai_object_id_t routeNh;
    sai_object_id_t sendNh;

    ASSERT_EQ(SAI_STATUS_SUCCESS, createNexthop(1000, routeNh, REMOTE_ROUTER_MAC, createTunnelWithEncapMap(otherMap)));
    // no VRF for the VNI on its tunnel, so it only sends
    ASSERT_EQ(SAI_STATUS_SUCCESS, createNexthop(1000, sendNh, REMOTE_ROUTER_MAC, createUnmappedTunnel()));

    std::string route = createIpv4Route(m_vrB, "192.0.2.0", "255.255.255.0", sendNh);
    const auto routeKey = std::make_pair(tableOf(m_vrB), std::string("192.0.2.0/24"));

    auto group = createGroup();

    addGroupMember(group, createProtectionNexthop("10.0.0.2", createPeerTunnel("10.0.0.2")));

    ASSERT_EQ(SAI_STATUS_SUCCESS, setGroup(group));
    ASSERT_EQ(SAI_STATUS_SUCCESS, createDecapMapEntry(m_vrA, 1000, &m_decapEntry));
    ASSERT_NE(nullptr, vppEntry());
    EXPECT_TRUE(vppEntry()->members.empty());

    vppMock().calls.clear();

    ASSERT_EQ(SAI_STATUS_SUCCESS, m_sw->remove(SAI_OBJECT_TYPE_NEXT_HOP, sid(routeNh)));

    std::vector<uint32_t> added;

    for (const auto& c: vppCallsTo("vpp_vxlan_tunnel_add_del"))
    {
        if (c.flag)
        {
            added.push_back(c.sub_id);
        }
    }

    ASSERT_EQ(2u, added.size());
    EXPECT_FALSE(g_vxlanTunnelDecapAny.at(added[0]));

    const uint32_t tunnel = vxlanTunnelTo("10.0.0.2");

    EXPECT_EQ(added[1], tunnel);
    EXPECT_TRUE(vppMock().vxlanTunnels.at(tunnel).decapAny);
    expectDecapInto(m_vrA);

    ASSERT_EQ(1u, vppEntry()->members.size());
    EXPECT_EQ(tunnel, vppEntry()->members[0].tunnel);
    EXPECT_EQ(memberTo("10.0.0.2"), vppEntry()->members[0]);

    uint32_t sw_if_index = ~0u;

    ASSERT_EQ(SAI_STATUS_SUCCESS, m_sw->m_tunnel_mgr.get_tunnel_if(sendNh, m_vrB, sw_if_index));
    EXPECT_EQ(tunnel, sw_if_index);
    EXPECT_EQ((std::vector<uint32_t>{tunnel}), vppMock().fibRoutePaths.at(routeKey));

    ASSERT_EQ(SAI_STATUS_SUCCESS, setGroup(SAI_NULL_OBJECT_ID));
    ASSERT_EQ(SAI_STATUS_SUCCESS, m_sw->remove(SAI_OBJECT_TYPE_ROUTE_ENTRY, route));
}

/*
 * A tunnel's owners are keyed by next hop, so a route next hop cannot also
 * be a protection path.
 */
TEST_F(SwitchVppBridgePortProtectionVpp, ProtectionTakesOnlyABridgePortNexthop)
{
    sai_object_id_t routeNh;

    ASSERT_EQ(SAI_STATUS_SUCCESS, createNexthop(1000, routeNh));

    TunnelManager::ProtectionTunnel out;

    EXPECT_EQ(SAI_STATUS_NOT_SUPPORTED,
            m_sw->m_tunnel_mgr.acquire_protection_vxlan_tunnel(routeNh, m_vrA, out));
}

/*
 * The decap of a tunnel that a protection path holds alone gets a host path
 * when the kernel VRF shows up, and whichever owner of the decap goes last
 * takes the host path down.
 */
TEST_F(SwitchVppBridgePortProtectionVpp, SharedDecapGetsAndTearsDownAHostPath)
{
    // the switch outlives the test body, so the hooks share what they record
    auto kernelMasters = std::make_shared<std::map<std::string, std::string>>();
    auto redirects = std::make_shared<std::vector<std::string>>();
    auto deletedRedirects = std::make_shared<std::vector<std::string>>();

    m_sw->m_tunnel_mgr.m_netdev_master = [kernelMasters](const std::string& netdev)
    {
        SWSS_LOG_ENTER();

        auto it = kernelMasters->find(netdev);

        return it == kernelMasters->end() ? std::string() : it->second;
    };

    m_sw->m_tunnel_mgr.m_disable_ipv6 = [](const std::string&)
    {
        SWSS_LOG_ENTER();

        return SAI_STATUS_SUCCESS;
    };

    m_sw->m_tunnel_mgr.m_add_tc_redirect = [redirects](const std::string& tap, const std::string& dev)
    {
        SWSS_LOG_ENTER();

        redirects->push_back(tap + " " + dev);

        return SAI_STATUS_SUCCESS;
    };

    m_sw->m_tunnel_mgr.m_del_tc_redirect = [deletedRedirects](const std::string& tap)
    {
        SWSS_LOG_ENTER();

        deletedRedirects->push_back(tap);
    };

    auto group = createGroup();

    addGroupMember(group, createProtectionNexthop("10.0.0.2"));

    ASSERT_EQ(SAI_STATUS_SUCCESS, setGroup(group));

    auto bvis = vppCallsTo("create_bvi_interface");

    ASSERT_EQ(1u, bvis.size());

    const std::string bvi = "bvi" + std::to_string(bvis[0].id);
    const std::string pair = bvi + " tap_" + bvi;

    EXPECT_EQ(0u, vppMock().lcpPairs.count(bvi));

    // the VRF's kernel device appears with a RIF of the VRF
    (*kernelMasters)["Vlan200"] = "Vrft";
    vppMock().calls.clear();

    ASSERT_EQ(SAI_STATUS_SUCCESS, createVlanRif(m_vrA, 200));

    int paired = vppCallIndex("configure_lcp_interface", pair);

    ASSERT_NE(-1, paired);
    EXPECT_TRUE(vppMock().calls[paired].flag);
    EXPECT_EQ(1u, vppMock().lcpPairs.count(bvi));
    EXPECT_EQ(1, std::count(redirects->begin(), redirects->end(), "tap_" + bvi + " Vrft"));

    // a next hop shares the decap, and the protection path leaves it
    sai_object_id_t routeNh;

    ASSERT_EQ(SAI_STATUS_SUCCESS, createNexthop(1000, routeNh));

    vppMock().calls.clear();

    ASSERT_EQ(SAI_STATUS_SUCCESS, setGroup(SAI_NULL_OBJECT_ID));
    EXPECT_EQ(-1, vppCallIndex("configure_lcp_interface", pair));
    EXPECT_EQ(1u, vppMock().lcpPairs.count(bvi));
    EXPECT_TRUE(deletedRedirects->empty());

    ASSERT_EQ(SAI_STATUS_SUCCESS, m_sw->remove(SAI_OBJECT_TYPE_NEXT_HOP, sid(routeNh)));

    int unpaired = vppCallIndex("configure_lcp_interface", pair);

    ASSERT_NE(-1, unpaired);
    EXPECT_FALSE(vppMock().calls[unpaired].flag);
    EXPECT_EQ(0u, vppMock().lcpPairs.count(bvi));
    EXPECT_EQ(std::vector<std::string>{"tap_" + bvi}, *deletedRedirects);
}

/*
 * VPP may take the BVI out of its bridge domain for the host tap's pairing
 * without replying. It is put back, so the tunnel still decapsulates into the
 * VRF, and the next RIF of the VRF pairs it.
 */
TEST_F(SwitchVppBridgePortProtectionVpp, LostDetachReplyKeepsTheDecapBridged)
{
    auto kernelMasters = std::make_shared<std::map<std::string, std::string>>();

    m_sw->m_tunnel_mgr.m_netdev_master = [kernelMasters](const std::string& netdev)
    {
        SWSS_LOG_ENTER();

        auto it = kernelMasters->find(netdev);

        return it == kernelMasters->end() ? std::string() : it->second;
    };

    m_sw->m_tunnel_mgr.m_disable_ipv6 = [](const std::string&)
    {
        SWSS_LOG_ENTER();

        return SAI_STATUS_SUCCESS;
    };

    m_sw->m_tunnel_mgr.m_add_tc_redirect = [](const std::string&, const std::string&)
    {
        SWSS_LOG_ENTER();

        return SAI_STATUS_SUCCESS;
    };

    auto group = createGroup();

    addGroupMember(group, createProtectionNexthop("10.0.0.2"));

    ASSERT_EQ(SAI_STATUS_SUCCESS, setGroup(group));

    auto bvis = vppCallsTo("create_bvi_interface");

    ASSERT_EQ(1u, bvis.size());

    const uint32_t bd = bvis[0].id;
    const std::string bvi = "bvi" + std::to_string(bd);

    (*kernelMasters)["Vlan200"] = "Vrft";
    vppMock().bridgeLeaveRepliesLost.insert(bvi);
    vppMock().calls.clear();

    ASSERT_EQ(SAI_STATUS_SUCCESS, createVlanRif(m_vrA, 200));

    std::vector<VppCall> joins;

    for (const auto& c: vppCallsTo("set_sw_interface_l2_bridge"))
    {
        if (c.name == bvi)
        {
            joins.push_back(c);
        }
    }

    ASSERT_EQ(2u, joins.size());
    EXPECT_FALSE(joins[0].flag);
    EXPECT_EQ(bd, joins[1].id);
    EXPECT_TRUE(joins[1].flag);
    EXPECT_EQ(1u, vppMock().bdMembers[bd].count(bvi));
    EXPECT_EQ(0u, vppMock().lcpPairs.count(bvi));
    EXPECT_TRUE(tunnelUp("10.0.0.2"));

    vppMock().bridgeLeaveRepliesLost.clear();

    ASSERT_EQ(SAI_STATUS_SUCCESS, createVlanRif(m_vrA, 201));
    EXPECT_EQ(1u, vppMock().lcpPairs.count(bvi));
    EXPECT_EQ(1u, vppMock().bdMembers[bd].count(bvi));
}

/*
 * VPP may refuse to put the BVI back in its bridge domain after the host
 * tap's pairing. The pairing keeps later RIFs from trying again, so the BVI
 * is joined again after each request until VPP takes it, and the tunnel
 * decapsulates into the VRF again.
 */
TEST_F(SwitchVppBridgePortProtectionVpp, ABviVppRefusesBackAfterPairingIsJoinedAfterARequest)
{
    auto host = protectWithAHostPathToCome();
    const std::string bvi = host.first;
    const uint32_t bd = host.second;

    vppMock().bridgeJoinsRefused.insert(bvi);

    ASSERT_EQ(SAI_STATUS_SUCCESS, createVlanRif(m_vrA, 200));
    EXPECT_EQ(1u, vppMock().lcpPairs.count(bvi));
    EXPECT_EQ(0u, vppMock().bdMembers[bd].count(bvi));

    // still refused: tried again, still out
    vppMock().calls.clear();

    ASSERT_EQ(SAI_STATUS_SUCCESS, createVlanRif(m_vrA, 201));
    EXPECT_EQ(1u, bridgeJoinsOf(bvi));
    EXPECT_EQ(0u, vppMock().bdMembers[bd].count(bvi));

    vppMock().bridgeJoinsRefused.clear();
    vppMock().calls.clear();

    createGroup();
    EXPECT_EQ(1u, bridgeJoinsOf(bvi));
    EXPECT_EQ(1u, vppMock().bdMembers[bd].count(bvi));
    EXPECT_EQ(1u, vppMock().lcpPairs.count(bvi));
    EXPECT_TRUE(tunnelUp("10.0.0.2"));

    // in again: no more tries
    vppMock().calls.clear();

    createGroup();
    EXPECT_EQ(0u, bridgeJoinsOf(bvi));
}

/*
 * When VPP refuses to put back a BVI whose detach reply was lost, the BVI is
 * joined again after the next request too, before any RIF pairs it.
 */
TEST_F(SwitchVppBridgePortProtectionVpp, ABviVppRefusesBackAfterALostDetachIsJoinedAfterARequest)
{
    auto host = protectWithAHostPathToCome();
    const std::string bvi = host.first;
    const uint32_t bd = host.second;

    vppMock().bridgeLeaveRepliesLost.insert(bvi);
    vppMock().bridgeJoinsRefused.insert(bvi);

    ASSERT_EQ(SAI_STATUS_SUCCESS, createVlanRif(m_vrA, 200));
    EXPECT_EQ(0u, vppMock().lcpPairs.count(bvi));
    EXPECT_EQ(0u, vppMock().bdMembers[bd].count(bvi));

    vppMock().bridgeLeaveRepliesLost.clear();
    vppMock().bridgeJoinsRefused.clear();
    vppMock().calls.clear();

    createGroup();
    EXPECT_EQ(1u, bridgeJoinsOf(bvi));
    EXPECT_EQ(1u, vppMock().bdMembers[bd].count(bvi));
    EXPECT_EQ(0u, vppMock().lcpPairs.count(bvi));
}

/*
 * A decap removed while its BVI is out of its bridge domain takes the BVI
 * with it, so it is not joined again.
 */
TEST_F(SwitchVppBridgePortProtectionVpp, ABviOutOfItsBridgeDomainGoesWithItsDecap)
{
    auto host = protectWithAHostPathToCome();
    const std::string bvi = host.first;
    const uint32_t bd = host.second;

    vppMock().bridgeJoinsRefused.insert(bvi);

    ASSERT_EQ(SAI_STATUS_SUCCESS, createVlanRif(m_vrA, 200));
    EXPECT_EQ(0u, vppMock().bdMembers[bd].count(bvi));

    vppMock().calls.clear();

    ASSERT_EQ(SAI_STATUS_SUCCESS, setGroup(SAI_NULL_OBJECT_ID));

    bool deleted = false;

    for (const auto& c: vppCallsTo("delete_bvi_interface"))
    {
        deleted = deleted || c.name == bvi;
    }

    ASSERT_TRUE(deleted);

    vppMock().bridgeJoinsRefused.clear();
    vppMock().calls.clear();

    createGroup();
    EXPECT_EQ(0u, bridgeJoinsOf(bvi));
}

/*
 * When VPP refuses a push the SAI change is refused too: the bridge port
 * reads back as before, VPP keeps what it had, and the tunnels taken for the
 * push are given back.
 */
TEST_F(SwitchVppBridgePortProtectionVpp, VppFailureLeavesTheBridgePortAsItWas)
{
    auto group = createGroup();

    addGroupMember(group, createProtectionNexthop("10.0.0.2"));

    vppMock().l2ProtSetResult = -EIO;

    EXPECT_EQ(SAI_STATUS_FAILURE, setGroup(group));
    EXPECT_EQ(SAI_NULL_OBJECT_ID, bridgePortAttr(SAI_BRIDGE_PORT_ATTR_BRIDGE_PORT_PROTECTION_NEXT_HOP_GROUP_ID).oid);
    EXPECT_EQ(SAI_BRIDGE_PORT_PROTECTION_STATE_NOT_APPLICABLE, state());
    EXPECT_EQ(nullptr, vppEntry());
    EXPECT_EQ(1u, tunnelAdds());
    EXPECT_FALSE(tunnelUp("10.0.0.2"));

    vppMock().l2ProtSetResult = 0;

    ASSERT_EQ(SAI_STATUS_SUCCESS, setGroup(group));

    vppMock().l2ProtSetResult = -EIO;

    EXPECT_EQ(SAI_STATUS_FAILURE, setAdminMode(SAI_BRIDGE_PORT_PROTECTION_ADMIN_MODE_PROTECTION));
    EXPECT_EQ(SAI_BRIDGE_PORT_PROTECTION_ADMIN_MODE_AUTO,
            bridgePortAttr(SAI_BRIDGE_PORT_ATTR_BRIDGE_PORT_PROTECTION_ADMIN_MODE).s32);
    EXPECT_EQ(SAI_BRIDGE_PORT_PROTECTION_STATE_PRIMARY, state());
    ASSERT_NE(nullptr, vppEntry());
    EXPECT_FALSE(vppEntry()->active);
    EXPECT_TRUE(tunnelUp("10.0.0.2"));

    // a bridge port created with the group is not created either
    auto port = registerPort("bobm2", "Ethernet8", 8);
    auto bp = m_mgr->allocateNewObjectId(SAI_OBJECT_TYPE_BRIDGE_PORT, m_switchId);
    auto battrs = bridgePortAttrs(port);

    battrs.emplace_back();
    battrs.back().id = SAI_BRIDGE_PORT_ATTR_BRIDGE_PORT_PROTECTION_NEXT_HOP_GROUP_ID;
    battrs.back().value.oid = group;

    EXPECT_EQ(SAI_STATUS_FAILURE, m_sw->create(SAI_OBJECT_TYPE_BRIDGE_PORT, sid(bp), m_switchId,
                static_cast<uint32_t>(battrs.size()), battrs.data()));
    EXPECT_EQ(0u, m_sw->m_objectHash.at(SAI_OBJECT_TYPE_BRIDGE_PORT).count(sid(bp)));
    EXPECT_EQ(nullptr, vppEntry(8));
}

/*
 * A bridge port created with its group and administrative mode is programmed
 * at once, on the path the mode selects.
 */
TEST_F(SwitchVppBridgePortProtectionVpp, CreateWithTheGroupProgramsTheBridgePort)
{
    auto group = createGroup();
    auto port = registerPort("bobm2", "Ethernet8", 8);
    auto bp = m_mgr->allocateNewObjectId(SAI_OBJECT_TYPE_BRIDGE_PORT, m_switchId);
    auto battrs = bridgePortAttrs(port);

    battrs.emplace_back();
    battrs.back().id = SAI_BRIDGE_PORT_ATTR_BRIDGE_PORT_PROTECTION_NEXT_HOP_GROUP_ID;
    battrs.back().value.oid = group;
    battrs.emplace_back();
    battrs.back().id = SAI_BRIDGE_PORT_ATTR_BRIDGE_PORT_PROTECTION_ADMIN_MODE;
    battrs.back().value.s32 = SAI_BRIDGE_PORT_PROTECTION_ADMIN_MODE_PROTECTION;

    ASSERT_EQ(SAI_STATUS_SUCCESS, m_sw->create(SAI_OBJECT_TYPE_BRIDGE_PORT, sid(bp), m_switchId,
                static_cast<uint32_t>(battrs.size()), battrs.data()));

    ASSERT_NE(nullptr, vppEntry(8));
    EXPECT_TRUE(vppEntry(8)->active);
    EXPECT_TRUE(vppEntry(8)->members.empty());
}

/*
 * VPP fails both the push for a bridge port created with its group and the
 * delete after it, which leaves an entry for a bridge port that is not. The
 * bridge port made again on that port replaces VPP's entry, which the resync
 * taking the entry left behind keeps.
 */
TEST_F(SwitchVppBridgePortProtectionVpp, EntryAFailedCreateLeftKeepsTheNextBridgePortsEntry)
{
    auto group = createGroup();
    auto port = registerPort("bobm2", "Ethernet8", 8);

    auto create = [&](sai_object_id_t& bp) {
        bp = m_mgr->allocateNewObjectId(SAI_OBJECT_TYPE_BRIDGE_PORT, m_switchId);
        auto battrs = bridgePortAttrs(port);

        battrs.emplace_back();
        battrs.back().id = SAI_BRIDGE_PORT_ATTR_BRIDGE_PORT_PROTECTION_NEXT_HOP_GROUP_ID;
        battrs.back().value.oid = group;

        return m_sw->create(SAI_OBJECT_TYPE_BRIDGE_PORT, sid(bp), m_switchId,
                static_cast<uint32_t>(battrs.size()), battrs.data());
    };

    sai_object_id_t failed;

    vppMock().l2ProtSetResult = -EIO;
    vppMock().l2ProtDelResult = -EIO;
    EXPECT_EQ(SAI_STATUS_FAILURE, create(failed));
    vppMock().l2ProtSetResult = 0;
    vppMock().l2ProtDelResult = 0;
    ASSERT_EQ(1u, m_sw->m_bp_protection.count(failed));

    sai_object_id_t bp;

    ASSERT_EQ(SAI_STATUS_SUCCESS, create(bp));
    ASSERT_NE(nullptr, vppEntry(8));

    const auto dels = vppMock().l2ProtDelCalls;

    EXPECT_EQ(SAI_STATUS_SUCCESS, m_sw->resyncBridgePortProtections());
    EXPECT_EQ(0u, m_sw->m_bp_protection.count(failed));
    EXPECT_EQ(dels, vppMock().l2ProtDelCalls);
    ASSERT_NE(nullptr, vppEntry(8));

    ASSERT_EQ(SAI_STATUS_SUCCESS, m_sw->remove(SAI_OBJECT_TYPE_BRIDGE_PORT, sid(bp)));
    EXPECT_EQ(nullptr, vppEntry(8));
}

/*
 * Of two bridge ports on one port, VPP's entry is the one that pushed last:
 * removing it pushes the other's entry, and removing that one deletes it.
 */
TEST_F(SwitchVppBridgePortProtectionVpp, RemovingTheBridgePortThatPushedLastPushesTheOthersEntry)
{
    auto group = createGroup();
    auto port = registerPort("bobm2", "Ethernet8", 8);

    auto create = [&](sai_object_id_t& bp) {
        bp = m_mgr->allocateNewObjectId(SAI_OBJECT_TYPE_BRIDGE_PORT, m_switchId);
        auto battrs = bridgePortAttrs(port);

        battrs.emplace_back();
        battrs.back().id = SAI_BRIDGE_PORT_ATTR_BRIDGE_PORT_PROTECTION_NEXT_HOP_GROUP_ID;
        battrs.back().value.oid = group;

        return m_sw->create(SAI_OBJECT_TYPE_BRIDGE_PORT, sid(bp), m_switchId,
                static_cast<uint32_t>(battrs.size()), battrs.data());
    };

    sai_object_id_t first;
    sai_object_id_t last;

    ASSERT_EQ(SAI_STATUS_SUCCESS, create(first));
    ASSERT_EQ(SAI_STATUS_SUCCESS, create(last));
    ASSERT_TRUE(m_sw->m_bp_protection.at(first).synced);
    ASSERT_NE(nullptr, vppEntry(8));

    const auto dels = vppMock().l2ProtDelCalls;
    const auto sets = vppMock().l2ProtSetCalls;

    ASSERT_EQ(SAI_STATUS_SUCCESS, m_sw->remove(SAI_OBJECT_TYPE_BRIDGE_PORT, sid(last)));
    EXPECT_EQ(dels, vppMock().l2ProtDelCalls);
    EXPECT_EQ(sets + 1, vppMock().l2ProtSetCalls);
    EXPECT_NE(nullptr, vppEntry(8));
    EXPECT_TRUE(m_sw->m_bp_protection.at(first).synced);

    EXPECT_EQ(SAI_STATUS_SUCCESS, m_sw->remove(SAI_OBJECT_TYPE_BRIDGE_PORT, sid(first)));
    EXPECT_EQ(dels + 1, vppMock().l2ProtDelCalls);
    EXPECT_EQ(nullptr, vppEntry(8));
}

/*
 * VPP applies the push for a bridge port created with its group but fails
 * it, and fails the delete after it, which leaves an active entry for a
 * bridge port that is not. The next request, here another bridge port on
 * that port with no group, deletes it, so the port is not left dropping its
 * traffic.
 */
TEST_F(SwitchVppBridgePortProtectionVpp, EntryAFailedCreateLeftGoesAfterTheNextRequest)
{
    auto group = createGroup();
    auto port = registerPort("bobm2", "Ethernet8", 8);

    auto failed = m_mgr->allocateNewObjectId(SAI_OBJECT_TYPE_BRIDGE_PORT, m_switchId);
    auto battrs = bridgePortAttrs(port);

    battrs.emplace_back();
    battrs.back().id = SAI_BRIDGE_PORT_ATTR_BRIDGE_PORT_PROTECTION_NEXT_HOP_GROUP_ID;
    battrs.back().value.oid = group;
    battrs.emplace_back();
    battrs.back().id = SAI_BRIDGE_PORT_ATTR_BRIDGE_PORT_PROTECTION_ADMIN_MODE;
    battrs.back().value.s32 = SAI_BRIDGE_PORT_PROTECTION_ADMIN_MODE_PROTECTION;

    vppMock().l2ProtSetScript.emplace_back(-EIO, true);
    vppMock().l2ProtDelResult = -EIO;
    EXPECT_NE(SAI_STATUS_SUCCESS, m_sw->create(SAI_OBJECT_TYPE_BRIDGE_PORT, sid(failed), m_switchId,
                static_cast<uint32_t>(battrs.size()), battrs.data()));
    vppMock().l2ProtDelResult = 0;

    ASSERT_EQ(1u, m_sw->m_bp_protection.count(failed));
    ASSERT_NE(nullptr, vppEntry(8));
    EXPECT_TRUE(vppEntry(8)->active);

    auto bp = m_mgr->allocateNewObjectId(SAI_OBJECT_TYPE_BRIDGE_PORT, m_switchId);

    battrs = bridgePortAttrs(port);

    ASSERT_EQ(SAI_STATUS_SUCCESS, m_sw->create(SAI_OBJECT_TYPE_BRIDGE_PORT, sid(bp), m_switchId,
                static_cast<uint32_t>(battrs.size()), battrs.data()));
    EXPECT_EQ(0u, m_sw->m_bp_protection.count(failed));
    EXPECT_EQ(nullptr, vppEntry(8));
}

/*
 * An active entry a failed create left on the port of a bridge port with no
 * group would cover a VLAN sub-interface of that bridge port as it joins. The
 * member is refused while VPP fails the delete; once VPP recovers, the
 * cleanup ahead of the next request deletes the entry before it joins.
 */
TEST_F(SwitchVppBridgePortProtectionVpp, AVlanMemberWaitsForTheEntryAFailedCreateLeft)
{
    auto vlan = createVlan(300);
    auto failed = m_mgr->allocateNewObjectId(SAI_OBJECT_TYPE_BRIDGE_PORT, m_switchId);
    auto battrs = bridgePortAttrs(m_port);

    battrs.emplace_back();
    battrs.back().id = SAI_BRIDGE_PORT_ATTR_BRIDGE_PORT_PROTECTION_NEXT_HOP_GROUP_ID;
    battrs.back().value.oid = createGroup();
    battrs.emplace_back();
    battrs.back().id = SAI_BRIDGE_PORT_ATTR_BRIDGE_PORT_PROTECTION_ADMIN_MODE;
    battrs.back().value.s32 = SAI_BRIDGE_PORT_PROTECTION_ADMIN_MODE_PROTECTION;

    vppMock().l2ProtSetScript.emplace_back(-EIO, true);
    vppMock().l2ProtDelResult = -EIO;
    EXPECT_NE(SAI_STATUS_SUCCESS, m_sw->create(SAI_OBJECT_TYPE_BRIDGE_PORT, sid(failed), m_switchId,
                static_cast<uint32_t>(battrs.size()), battrs.data()));

    ASSERT_EQ(1u, m_sw->m_bp_protection.count(failed));
    ASSERT_NE(nullptr, vppEntry());
    ASSERT_TRUE(vppEntry()->active);

    sai_object_id_t member;

    EXPECT_EQ(SAI_STATUS_INSUFFICIENT_RESOURCES, createTaggedVlanMember(vlan, m_bp, member));
    EXPECT_EQ(0u, vppMock().l2ProtAtBridgeJoin.count("bobm1.300"));

    vppMock().l2ProtDelResult = 0;

    ASSERT_EQ(SAI_STATUS_SUCCESS, createTaggedVlanMember(vlan, m_bp, member));
    EXPECT_EQ(1u, vppMock().l2ProtAtBridgeJoin.count("bobm1.300"));
    EXPECT_EQ(nullptr, vppEntryAtJoin("bobm1.300"));
    EXPECT_EQ(0u, m_sw->m_bp_protection.count(failed));
    EXPECT_EQ(nullptr, vppEntry());
}

/*
 * An entry a failed group set left is pushed to the port's new VPP
 * interface by another failed set, whose delete there fails too, so VPP
 * may hold it on the new interface as well: a VLAN member, whose
 * sub-interface is on the new interface, waits for the delete there too.
 */
TEST_F(SwitchVppBridgePortProtectionVpp, AVlanMemberWaitsForALeftEntryVppMayHoldOnTheNewInterface)
{
    ASSERT_EQ(SAI_STATUS_SUCCESS, setAdminMode(SAI_BRIDGE_PORT_PROTECTION_ADMIN_MODE_PROTECTION));

    auto vlan = createVlan(300);
    auto group = createGroup();

    vppMock().l2ProtSetScript.emplace_back(-EIO, true);
    vppMock().l2ProtDelResult = -EIO;
    EXPECT_NE(SAI_STATUS_SUCCESS, setGroup(group));
    ASSERT_EQ(1u, m_sw->m_bp_protection.count(m_bp));
    ASSERT_EQ(PORT_SW_IF_INDEX, m_sw->m_bp_protection.at(m_bp).sw_if_index);

    const uint32_t moved = PORT_SW_IF_INDEX + 100;

    vppMock().swIfIndexByName["bobm1"] = moved;
    vppMock().l2ProtSetScript.emplace_back(-EIO, true);
    EXPECT_NE(SAI_STATUS_SUCCESS, setGroup(group));
    ASSERT_EQ(PORT_SW_IF_INDEX, m_sw->m_bp_protection.at(m_bp).sw_if_index);
    ASSERT_NE(nullptr, vppEntry(moved));
    ASSERT_EQ(1u, m_sw->m_bp_protection_holders.at(moved).count(m_bp));

    sai_object_id_t member;

    EXPECT_EQ(SAI_STATUS_INSUFFICIENT_RESOURCES, createTaggedVlanMember(vlan, m_bp, member));
    EXPECT_EQ(0u, vppMock().l2ProtAtBridgeJoin.count("bobm1.300"));

    vppMock().l2ProtDelResult = 0;

    ASSERT_EQ(SAI_STATUS_SUCCESS, createTaggedVlanMember(vlan, m_bp, member));
    ASSERT_EQ(1u, vppMock().l2ProtAtBridgeJoin.count("bobm1.300"));
    EXPECT_EQ(0u, vppMock().l2ProtAtBridgeJoin.at("bobm1.300").count(moved));
    EXPECT_EQ(0u, m_sw->m_bp_protection.count(m_bp));
    EXPECT_EQ(nullptr, vppEntry(moved));
    EXPECT_EQ(nullptr, vppEntry());
}

/*
 * VPP applies the push for a group set on a bridge port in protection mode
 * but fails it, and fails the delete after it: the bridge port is left with
 * no group but VPP with an active entry. The next request deletes it, so the
 * port is not left dropping its traffic.
 */
TEST_F(SwitchVppBridgePortProtectionVpp, EntryAFailedGroupSetLeftGoesAfterTheNextRequest)
{
    ASSERT_EQ(SAI_STATUS_SUCCESS, setAdminMode(SAI_BRIDGE_PORT_PROTECTION_ADMIN_MODE_PROTECTION));

    auto group = createGroup();

    vppMock().l2ProtSetScript.emplace_back(-EIO, true);
    vppMock().l2ProtDelResult = -EIO;
    EXPECT_NE(SAI_STATUS_SUCCESS, setGroup(group));

    EXPECT_EQ(SAI_NULL_OBJECT_ID, bridgePortAttr(SAI_BRIDGE_PORT_ATTR_BRIDGE_PORT_PROTECTION_NEXT_HOP_GROUP_ID).oid);
    ASSERT_EQ(1u, m_sw->m_bp_protection.count(m_bp));
    ASSERT_NE(nullptr, vppEntry());
    ASSERT_TRUE(vppEntry()->active);

    vppMock().l2ProtDelResult = 0;

    createGroup();

    EXPECT_EQ(0u, m_sw->m_bp_protection.count(m_bp));
    EXPECT_EQ(nullptr, vppEntry());
}

/*
 * Of two bridge ports on one port, the one that pushed last has pushes VPP
 * fails but applies, the one after the request too. VPP's entry is still
 * that one's: removing the other leaves it.
 */
TEST_F(SwitchVppBridgePortProtectionVpp, RemovingABridgePortKeepsTheEntryAnotherFailedPushLeft)
{
    auto first = m_mgr->allocateNewObjectId(SAI_OBJECT_TYPE_BRIDGE_PORT, m_switchId);
    auto battrs = bridgePortAttrs(m_port);

    battrs.emplace_back();
    battrs.back().id = SAI_BRIDGE_PORT_ATTR_BRIDGE_PORT_PROTECTION_NEXT_HOP_GROUP_ID;
    battrs.back().value.oid = createGroup();

    ASSERT_EQ(SAI_STATUS_SUCCESS, m_sw->create(SAI_OBJECT_TYPE_BRIDGE_PORT, sid(first), m_switchId,
                static_cast<uint32_t>(battrs.size()), battrs.data()));

    auto group = createGroup();

    addGroupMember(group, createProtectionNexthop("10.0.0.2"));

    auto member = addGroupMember(group, createProtectionNexthop("10.0.0.3"));

    ASSERT_EQ(SAI_STATUS_SUCCESS, setGroup(group));
    ASSERT_EQ(2u, vppEntry()->members.size());

    vppMock().l2ProtSetResult = -EIO;
    vppMock().l2ProtApplyOnFailure = true;

    const auto sets = vppMock().l2ProtSetCalls;

    ASSERT_EQ(SAI_STATUS_SUCCESS, m_sw->remove(SAI_OBJECT_TYPE_NEXT_HOP_GROUP_MEMBER, sid(member)));
    ASSERT_EQ(sets + 2, vppMock().l2ProtSetCalls);
    ASSERT_FALSE(m_sw->m_bp_protection.at(m_bp).synced);
    ASSERT_EQ(1u, vppEntry()->members.size());

    const auto dels = vppMock().l2ProtDelCalls;

    ASSERT_EQ(SAI_STATUS_SUCCESS, m_sw->remove(SAI_OBJECT_TYPE_BRIDGE_PORT, sid(first)));
    EXPECT_EQ(dels, vppMock().l2ProtDelCalls);
    ASSERT_NE(nullptr, vppEntry());
    EXPECT_EQ(1u, vppEntry()->members.size());

    vppMock().l2ProtSetResult = 0;
    vppMock().l2ProtApplyOnFailure = false;

    ASSERT_EQ(SAI_STATUS_SUCCESS, setGroup(SAI_NULL_OBJECT_ID));
    EXPECT_EQ(nullptr, vppEntry());
}

/*
 * A bridge port created on the port of a protected one fails while VPP fails
 * every set and delete. While VPP fails only sets, what it left stays, as a
 * delete would take the protected bridge port's entry. Once VPP recovers,
 * removing it syncs the protected bridge port in its place.
 */
TEST_F(SwitchVppBridgePortProtectionVpp, EntryAFailedCreateLeftBesideAProtectedBridgePortKeepsItsEntry)
{
    auto group = createGroup();

    addGroupMember(group, createProtectionNexthop("10.0.0.2"));
    addGroupMember(group, createProtectionNexthop("10.0.0.3"));

    ASSERT_EQ(SAI_STATUS_SUCCESS, setGroup(group));
    ASSERT_EQ(2u, vppEntry()->members.size());

    auto failed = createFailedBesideTheBridgePort();

    const auto dels = vppMock().l2ProtDelCalls;

    vppMock().l2ProtSetResult = -EIO;
    createGroup();
    vppMock().l2ProtSetResult = 0;

    EXPECT_EQ(1u, m_sw->m_bp_protection.count(failed));
    EXPECT_EQ(dels, vppMock().l2ProtDelCalls);
    ASSERT_NE(nullptr, vppEntry());
    EXPECT_EQ(2u, vppEntry()->members.size());

    // a request after VPP recovers
    createGroup();

    EXPECT_EQ(0u, m_sw->m_bp_protection.count(failed));
    EXPECT_EQ(dels, vppMock().l2ProtDelCalls);
    ASSERT_NE(nullptr, vppEntry());
    EXPECT_EQ(2u, vppEntry()->members.size());
    EXPECT_TRUE(m_sw->m_bp_protection.at(m_bp).synced);
}

/*
 * As above, but the request after VPP recovers removes a member of the
 * protected bridge port's group, and VPP applies that push though it fails
 * it. Syncing that bridge port in place of the entry left pushes the group
 * as SAI has it, not the entry recorded before the removal.
 */
TEST_F(SwitchVppBridgePortProtectionVpp, EntryAFailedCreateLeftGoesWithoutBringingBackARemovedMember)
{
    auto group = createGroup();

    addGroupMember(group, createProtectionNexthop("10.0.0.2"));
    auto member = addGroupMember(group, createProtectionNexthop("10.0.0.3"));

    ASSERT_EQ(SAI_STATUS_SUCCESS, setGroup(group));
    ASSERT_EQ(2u, vppEntry()->members.size());

    auto failed = createFailedBesideTheBridgePort();

    vppMock().l2ProtSetScript.emplace_back(-EIO, true);
    m_sw->remove(SAI_OBJECT_TYPE_NEXT_HOP_GROUP_MEMBER, sid(member));

    EXPECT_EQ(0u, m_sw->m_bp_protection.count(failed));
    ASSERT_NE(nullptr, vppEntry());
    EXPECT_EQ(1u, vppEntry()->members.size());
    EXPECT_TRUE(m_sw->m_bp_protection.at(m_bp).synced);
}

/*
 * The bridge port of a LAG, a server's links, is protected on the LAG's VPP
 * bond, not on any port, and left unprotected there when its group goes.
 */
TEST_F(SwitchVppBridgePortProtectionVpp, LagBridgePortIsProtectedOnItsBond)
{
    vppMock().modelVxlanTunnelKeys = true;

    const uint32_t bondSwIfIndex = 31;
    auto lag = m_mgr->allocateNewObjectId(SAI_OBJECT_TYPE_LAG, m_switchId);

    ASSERT_EQ(SAI_STATUS_SUCCESS, m_sw->create_internal(SAI_OBJECT_TYPE_LAG, sid(lag), m_switchId, 0, nullptr));
    // what vpp_create_lag() records for PortChannel24
    ASSERT_NE(nullptr, m_sw->m_ifaceRegistry.addLag(24, bondSwIfIndex, lag));
    ASSERT_TRUE(m_sw->m_ifaceRegistry.setTapName("BondEthernet24", "be24"));
    vppMock().swIfIndexByName["BondEthernet24"] = bondSwIfIndex;

    auto bp = m_mgr->allocateNewObjectId(SAI_OBJECT_TYPE_BRIDGE_PORT, m_switchId);
    auto battrs = bridgePortAttrs(lag);

    ASSERT_EQ(SAI_STATUS_SUCCESS,
            m_sw->create_internal(SAI_OBJECT_TYPE_BRIDGE_PORT, sid(bp), m_switchId,
                static_cast<uint32_t>(battrs.size()), battrs.data()));
    addVlanMember(m_vlan, bp);

    auto group = createGroup();

    addGroupMember(group, createProtectionNexthop("10.0.0.2", createPeerTunnel("10.0.0.2")));
    ASSERT_EQ(SAI_STATUS_SUCCESS, setGroup(group, bp));
    EXPECT_TRUE(protectsWith(bondSwIfIndex, vxlanTunnelTo("10.0.0.2")));
    EXPECT_TRUE(unprotected(PORT_SW_IF_INDEX));

    ASSERT_EQ(SAI_STATUS_SUCCESS, setGroup(SAI_NULL_OBJECT_ID, bp));
    EXPECT_TRUE(unprotected(bondSwIfIndex));
}

/*
 * Without the VPP node, or when VPP says it is not supported, protection is
 * NOT_SUPPORTED, and bridge-port groups are only advertised with the node.
 */
TEST_F(SwitchVppBridgePortProtectionVpp, NotSupportedWithoutTheVppNode)
{
    int32_t types[2];
    sai_s32_list_t list = { 1, types };

    EXPECT_EQ(SAI_STATUS_BUFFER_OVERFLOW, m_sw->queryNextHopGroupTypeCapability(&list));
    EXPECT_EQ(2u, list.count);
    ASSERT_EQ(SAI_STATUS_SUCCESS, m_sw->queryNextHopGroupTypeCapability(&list));
    ASSERT_EQ(2u, list.count);
    EXPECT_EQ(SAI_NEXT_HOP_GROUP_TYPE_DYNAMIC_UNORDERED_ECMP, types[0]);
    EXPECT_EQ(SAI_NEXT_HOP_GROUP_TYPE_BRIDGE_PORT, types[1]);

    auto group = createGroup();

    vppMock().l2ProtSetResult = -ENOTSUP;

    EXPECT_EQ(SAI_STATUS_NOT_SUPPORTED, setGroup(group));

    vppMock().l2ProtSetResult = 0;
    vppMock().l2ProtSupported = false;

    EXPECT_EQ(SAI_STATUS_NOT_SUPPORTED, setGroup(group));
    EXPECT_EQ(SAI_NULL_OBJECT_ID, bridgePortAttr(SAI_BRIDGE_PORT_ATTR_BRIDGE_PORT_PROTECTION_NEXT_HOP_GROUP_ID).oid);
    EXPECT_EQ(nullptr, vppEntry());

    list.count = 2;

    ASSERT_EQ(SAI_STATUS_SUCCESS, m_sw->queryNextHopGroupTypeCapability(&list));
    ASSERT_EQ(1u, list.count);
    EXPECT_EQ(SAI_NEXT_HOP_GROUP_TYPE_DYNAMIC_UNORDERED_ECMP, types[0]);
}

/*
 * With the l2-protection feature off in VPP's startup.conf, the node is there
 * but rejects entries, so it is treated as absent. The answer is cached per
 * process, hence the death test, which runs in a fresh one.
 */
TEST_F(SwitchVppBridgePortProtectionVpp, NotSupportedWhenTheFeatureIsOff)
{
    ::testing::FLAGS_gtest_death_test_style = "threadsafe";

    auto check = [this]()
    {
        vppMock().enabledFeatures.erase("l2-protection");

        int32_t types[2];
        sai_s32_list_t list = { 2, types };

        bool ok = m_sw->queryNextHopGroupTypeCapability(&list) == SAI_STATUS_SUCCESS && list.count == 1 &&
            setGroup(createGroup()) == SAI_STATUS_NOT_SUPPORTED && vppMock().l2ProtSetCalls == 0 &&
            vppMock().queriedFeature == "l2-protection";

        _exit(ok ? 0 : 1);
    };

    ASSERT_EXIT(check(), ::testing::ExitedWithCode(0), "");
}

/*
 * A failed query for the l2-protection feature is no answer: attaching a
 * group fails with a status swss retries, rather than as unsupported, and so
 * does the capability query. The next query that succeeds gives the answer.
 * The answer is cached per process, hence the death test.
 */
TEST_F(SwitchVppBridgePortProtectionVpp, FailedFeatureQueryIsRetried)
{
    ::testing::FLAGS_gtest_death_test_style = "threadsafe";

    auto check = [this]()
    {
        int32_t types[2];
        sai_s32_list_t list = { 2, types };
        auto group = createGroup();

        addGroupMember(group, createProtectionNexthop("10.0.0.2"));
        vppMock().featureResult = -99;

        // what swss asks
        auto query = [&]()
        {
            list.count = 2;
            return m_sw->queryAttrEnumValuesCapability(m_switchId, SAI_OBJECT_TYPE_NEXT_HOP_GROUP,
                                                       SAI_NEXT_HOP_GROUP_ATTR_TYPE, &list);
        };

        bool ok = setGroup(group) == SAI_STATUS_FAILURE && vppMock().l2ProtSetCalls == 0 &&
            m_sw->queryNextHopGroupTypeCapability(&list) == SAI_STATUS_FAILURE &&
            query() == SAI_STATUS_FAILURE;

        // a bridge port created with the group is not created either
        auto port = registerPort("bobm2", "Ethernet8", 8);
        auto bp = m_mgr->allocateNewObjectId(SAI_OBJECT_TYPE_BRIDGE_PORT, m_switchId);
        auto battrs = bridgePortAttrs(port);

        battrs.emplace_back();
        battrs.back().id = SAI_BRIDGE_PORT_ATTR_BRIDGE_PORT_PROTECTION_NEXT_HOP_GROUP_ID;
        battrs.back().value.oid = group;

        ok = ok && m_sw->create(SAI_OBJECT_TYPE_BRIDGE_PORT, sid(bp), m_switchId,
                static_cast<uint32_t>(battrs.size()), battrs.data()) == SAI_STATUS_FAILURE &&
            m_sw->m_objectHash.at(SAI_OBJECT_TYPE_BRIDGE_PORT).count(sid(bp)) == 0 &&
            vppMock().l2ProtSetCalls == 0;

        vppMock().featureResult = 0;
        list.count = 2;

        ok = ok && setGroup(group) == SAI_STATUS_SUCCESS && vppMock().l2ProtSetCalls == 1 &&
            m_sw->queryNextHopGroupTypeCapability(&list) == SAI_STATUS_SUCCESS && list.count == 2 &&
            types[1] == SAI_NEXT_HOP_GROUP_TYPE_BRIDGE_PORT;

        types[1] = 0;
        ok = ok && query() == SAI_STATUS_SUCCESS && list.count == 2 &&
            types[1] == SAI_NEXT_HOP_GROUP_TYPE_BRIDGE_PORT;

        _exit(ok ? 0 : 1);
    };

    ASSERT_EXIT(check(), ::testing::ExitedWithCode(0), "");
}

/*
 * A failed query for the l2-protection feature leaves no answer behind, so a
 * later query that finds the feature off makes the platform unable to protect.
 */
TEST_F(SwitchVppBridgePortProtectionVpp, FailedFeatureQueryThenFeatureOff)
{
    ::testing::FLAGS_gtest_death_test_style = "threadsafe";

    auto check = [this]()
    {
        int32_t types[2];
        sai_s32_list_t list = { 2, types };
        auto group = createGroup();

        addGroupMember(group, createProtectionNexthop("10.0.0.2"));
        vppMock().featureResult = -99;

        bool ok = setGroup(group) == SAI_STATUS_FAILURE &&
            m_sw->queryNextHopGroupTypeCapability(&list) == SAI_STATUS_FAILURE;

        vppMock().featureResult = 0;
        vppMock().enabledFeatures.erase("l2-protection");
        list.count = 2;

        ok = ok && setGroup(group) == SAI_STATUS_NOT_SUPPORTED && vppMock().l2ProtSetCalls == 0 &&
            m_sw->queryNextHopGroupTypeCapability(&list) == SAI_STATUS_SUCCESS && list.count == 1 &&
            types[0] == SAI_NEXT_HOP_GROUP_TYPE_DYNAMIC_UNORDERED_ECMP;

        _exit(ok ? 0 : 1);
    };

    ASSERT_EXIT(check(), ::testing::ExitedWithCode(0), "");
}

/*
 * Joining a bridge domain turns VPP's L2 output features off on the
 * interface, so a new VLAN member pushes protection again even though nothing
 * in it changed. Changes elsewhere that leave it as it is push nothing. A
 * member VPP can't take is refused, and doesn't keep the push from happening.
 */
TEST_F(SwitchVppBridgePortProtectionVpp, VlanMembershipRepushesProtection)
{
    auto group = createGroup();

    addGroupMember(group, createProtectionNexthop("10.0.0.2"));

    ASSERT_EQ(SAI_STATUS_SUCCESS, setGroup(group));
    ASSERT_NE(nullptr, vppEntry());

    ASSERT_NE(nullptr, vppEntry());
    auto before = *vppEntry();
    auto sets = vppMock().l2ProtSetCalls;

    addVlanMember(createRoutedVlan(m_vrA, 200), m_bp);

    EXPECT_EQ(sets + 1, vppMock().l2ProtSetCalls);
    EXPECT_EQ(before.members, vppEntry()->members);

    // a VLAN in the members' VRF joins with them
    ASSERT_NE(nullptr, vppEntryAtJoin("bobm1.200"));
    EXPECT_EQ(before.members, vppEntryAtJoin("bobm1.200")->members);

    ASSERT_EQ(SAI_STATUS_SUCCESS, createVlanRif(m_vrB, 300));
    EXPECT_EQ(sets + 1, vppMock().l2ProtSetCalls);

    // VPP refuses the tunnel to a new member
    rejectTunnelTo("10.0.0.3");

    sai_object_id_t member;

    EXPECT_NE(SAI_STATUS_SUCCESS, createGroupMember(group, createProtectionNexthop("10.0.0.3"), member));
    EXPECT_EQ(sets + 1, vppMock().l2ProtSetCalls);

    addVlanMember(createRoutedVlan(m_vrA, 400), m_bp);

    EXPECT_EQ(sets + 2, vppMock().l2ProtSetCalls);
    EXPECT_EQ(before.members, vppEntry()->members);
}

/*
 * VPP takes a frame's members from the table of its bridge domain's BVI, so
 * a port with VLANs routed in two VRFs gets members in each, over that VRF's
 * L3VNI with its table and inner source MAC: the VRFs in OID order, each with
 * the group's members in theirs. A VLAN that leaves takes its VRF's members
 * and their tunnels with it.
 */
TEST_F(SwitchVppBridgePortProtectionVpp, VlansInTwoVrfsGetMembersInEach)
{
    const uint8_t macB[6] = { 0x02, 0x66, 0x77, 0x88, 0x99, 0xaa };
    sai_attribute_t attr;

    attr.id = SAI_VIRTUAL_ROUTER_ATTR_SRC_MAC_ADDRESS;
    memcpy(attr.value.mac, macB, sizeof(sai_mac_t));

    ASSERT_EQ(SAI_STATUS_SUCCESS, m_sw->set(SAI_OBJECT_TYPE_VIRTUAL_ROUTER, sid(m_vrB), &attr));
    ASSERT_EQ(SAI_STATUS_SUCCESS, createDecapMapEntry(m_vrB, 2000));

    auto group = createGroup();

    addGroupMember(group, createProtectionNexthop("10.0.0.2"));
    addGroupMember(group, createProtectionNexthop("10.0.0.3"));

    ASSERT_EQ(SAI_STATUS_SUCCESS, setGroup(group));
    ASSERT_EQ(SAI_STATUS_SUCCESS, setSwitchover());
    ASSERT_NE(nullptr, vppEntry());

    const auto inA = vppEntry()->members;

    ASSERT_EQ(2u, inA.size());
    EXPECT_EQ(memberTo("10.0.0.2"), inA[0]);
    EXPECT_EQ(memberTo("10.0.0.3"), inA[1]);

    auto memberB = addVlanMember(createRoutedVlan(m_vrB, 300), m_bp);

    ASSERT_NE(nullptr, vppEntry());
    EXPECT_TRUE(vppEntry()->active);
    ASSERT_EQ(4u, vppEntry()->members.size());
    EXPECT_EQ(inA[0], vppEntry()->members[0]);
    EXPECT_EQ(inA[1], vppEntry()->members[1]);
    EXPECT_EQ(memberTo("10.0.0.2", 2000, m_vrB), vppEntry()->members[2]);
    EXPECT_EQ(memberTo("10.0.0.3", 2000, m_vrB), vppEntry()->members[3]);
    EXPECT_EQ(tableOf(m_vrA), vppEntry()->members[0].table);
    EXPECT_EQ(tableOf(m_vrB), vppEntry()->members[2].table);
    EXPECT_NE(tableOf(m_vrA), tableOf(m_vrB));
    EXPECT_EQ(macOf(VR_MAC), vppEntry()->members[0].srcMac);
    EXPECT_EQ(macOf(macB), vppEntry()->members[2].srcMac);
    EXPECT_TRUE(tunnelUp("10.0.0.2", 2000));
    EXPECT_TRUE(tunnelUp("10.0.0.3", 2000));

    ASSERT_EQ(SAI_STATUS_SUCCESS, m_sw->remove(SAI_OBJECT_TYPE_VLAN_MEMBER, sid(memberB)));

    ASSERT_NE(nullptr, vppEntry());
    EXPECT_EQ(inA, vppEntry()->members);
    EXPECT_TRUE(tunnelUp("10.0.0.2", 1000));
    EXPECT_FALSE(tunnelUp("10.0.0.2", 2000));
    EXPECT_FALSE(tunnelUp("10.0.0.3", 2000));
}

/*
 * VPP holds at most VPP_L2_PROTECTION_MAX_MEMBERS members in an entry, over
 * all its VRFs, so a group that fits in one VRF can be refused for a port in
 * two.
 */
TEST_F(SwitchVppBridgePortProtectionVpp, MembersOfAllVrfsCountAgainstTheLimit)
{
    ASSERT_EQ(SAI_STATUS_SUCCESS, createDecapMapEntry(m_vrB, 2000));

    auto memberB = addVlanMember(createRoutedVlan(m_vrB, 300), m_bp);
    auto group = createGroup();
    auto nh = createProtectionNexthop("10.0.0.2");
    const int half = VPP_L2_PROTECTION_MAX_MEMBERS / 2 + 1;

    for (int i = 0; i < half; i++)
    {
        addGroupMember(group, nh);
    }

    EXPECT_EQ(SAI_STATUS_INSUFFICIENT_RESOURCES, setGroup(group));
    EXPECT_EQ(nullptr, vppEntry());
    EXPECT_FALSE(tunnelUp("10.0.0.2", 1000));
    EXPECT_FALSE(tunnelUp("10.0.0.2", 2000));

    ASSERT_EQ(SAI_STATUS_SUCCESS, m_sw->remove(SAI_OBJECT_TYPE_VLAN_MEMBER, sid(memberB)));
    ASSERT_EQ(SAI_STATUS_SUCCESS, setGroup(group));
    ASSERT_NE(nullptr, vppEntry());
    EXPECT_EQ(static_cast<size_t>(half), vppEntry()->members.size());
}

/*
 * A forced sync can fail for want of room, here as a VLAN of another VRF
 * brings too many members. If its push of the entry kept fails too, VPP
 * may have the node off: that sync is retried, forced, though the failure
 * itself waits for a SAI change, until the push goes.
 */
TEST_F(SwitchVppBridgePortProtectionVpp, ForcedSyncOutOfRoomRetriesThePushBack)
{
    ASSERT_EQ(SAI_STATUS_SUCCESS, createDecapMapEntry(m_vrB, 2000));

    auto vlanB = createRoutedVlan(m_vrB, 300);
    auto group = createGroup();
    auto nh = createProtectionNexthop("10.0.0.2");
    const int half = VPP_L2_PROTECTION_MAX_MEMBERS / 2 + 1;

    for (int i = 0; i < half; i++)
    {
        addGroupMember(group, nh);
    }

    ASSERT_EQ(SAI_STATUS_SUCCESS, setGroup(group));
    ASSERT_NE(nullptr, vppEntry());
    const auto before = vppEntry()->members;
    auto sets = vppMock().l2ProtSetCalls;

    // VPP refuses the push of the entry kept, and its retry after the request
    vppMock().l2ProtSetScript = { { -EIO, false }, { -EIO, false } };

    addVlanMember(vlanB, m_bp);

    EXPECT_TRUE(vppMock().l2ProtSetScript.empty());
    EXPECT_EQ(sets + 2, vppMock().l2ProtSetCalls);
    EXPECT_TRUE(m_sw->m_bp_protection.at(m_bp).force_pending);
    EXPECT_EQ(1u, m_sw->m_bp_protection_resync_pending.count(group));

    // the retry before the next request makes it, and is the last
    ASSERT_EQ(SAI_STATUS_SUCCESS, createUnrelatedVlan(900));
    EXPECT_EQ(sets + 3, vppMock().l2ProtSetCalls);
    EXPECT_FALSE(m_sw->m_bp_protection.at(m_bp).force_pending);
    EXPECT_TRUE(m_sw->m_bp_protection_resync_pending.empty());
    ASSERT_NE(nullptr, vppEntry());
    EXPECT_EQ(before, vppEntry()->members);

    ASSERT_EQ(SAI_STATUS_SUCCESS, createUnrelatedVlan(901));
    EXPECT_EQ(sets + 3, vppMock().l2ProtSetCalls);
}

/*
 * A group set whose reply is lost leaves VPP maybe holding it. The group put
 * back may have no room to be built any more, here as a VLAN of another VRF
 * came since: the entry kept is pushed instead, and retried until it goes.
 */
TEST_F(SwitchVppBridgePortProtectionVpp, RollbackWithNoRoomPushesTheEntryKept)
{
    ASSERT_EQ(SAI_STATUS_SUCCESS, createDecapMapEntry(m_vrB, 2000));

    auto group = createGroup();
    auto nh = createProtectionNexthop("10.0.0.2");
    const int half = VPP_L2_PROTECTION_MAX_MEMBERS / 2 + 1;

    for (int i = 0; i < half; i++)
    {
        addGroupMember(group, nh);
    }

    ASSERT_EQ(SAI_STATUS_SUCCESS, setGroup(group));
    ASSERT_NE(nullptr, vppEntry());
    const auto before = vppEntry()->members;

    addVlanMember(createRoutedVlan(m_vrB, 300), m_bp);
    ASSERT_NE(nullptr, vppEntry());
    ASSERT_EQ(before, vppEntry()->members);
    ASSERT_FALSE(m_sw->m_bp_protection.at(m_bp).force_pending);

    auto smaller = createGroup();

    addGroupMember(smaller, createProtectionNexthop("10.0.0.3"));

    // VPP takes the smaller group, losing the reply, then refuses the push of
    // the entry kept and its retry after the request
    vppMock().l2ProtSetScript = { { -99, true }, { -EIO, false }, { -EIO, false } };

    EXPECT_NE(SAI_STATUS_SUCCESS, setGroup(smaller));
    EXPECT_TRUE(vppMock().l2ProtSetScript.empty());
    ASSERT_NE(nullptr, vppEntry());
    EXPECT_NE(before, vppEntry()->members);
    EXPECT_TRUE(m_sw->m_bp_protection.at(m_bp).force_pending);

    sai_attribute_t attr;

    attr.id = SAI_BRIDGE_PORT_ATTR_BRIDGE_PORT_PROTECTION_NEXT_HOP_GROUP_ID;

    ASSERT_EQ(SAI_STATUS_SUCCESS, m_sw->get(SAI_OBJECT_TYPE_BRIDGE_PORT, sid(m_bp), 1, &attr));
    EXPECT_EQ(group, attr.value.oid);

    // the retry before the next request pushes the entry kept
    ASSERT_EQ(SAI_STATUS_SUCCESS, createUnrelatedVlan(900));
    ASSERT_NE(nullptr, vppEntry());
    EXPECT_EQ(before, vppEntry()->members);
    EXPECT_FALSE(m_sw->m_bp_protection.at(m_bp).force_pending);
    EXPECT_TRUE(m_sw->m_bp_protection_resync_pending.empty());

    const auto sets = vppMock().l2ProtSetCalls;

    ASSERT_EQ(SAI_STATUS_SUCCESS, createUnrelatedVlan(901));
    EXPECT_EQ(sets, vppMock().l2ProtSetCalls);
}

/*
 * A sync that fails as the port moves to another VRF keeps the members of
 * the old one, and their tunnels: they carry only frames of the old VRF's
 * table, which no VLAN of the port is in now, so its frames drop on the
 * protection path until a sync brings the new VRF's.
 */
TEST_F(SwitchVppBridgePortProtectionVpp, FailedMoveToAnotherVrfKeepsTheMembersOfTheOld)
{
    // the port only in a VLAN with no SVI, so in the default VRF, with an
    // L3VNI of its own
    ASSERT_EQ(0, m_sw->vpp_add_ip_vrf(m_defaultVr, 0));
    createEncapMapEntry(m_defaultVr, 3000);
    ASSERT_EQ(SAI_STATUS_SUCCESS, createDecapMapEntry(m_defaultVr, 3000));
    ASSERT_EQ(SAI_STATUS_SUCCESS, m_sw->remove(SAI_OBJECT_TYPE_VLAN_MEMBER, sid(m_member)));

    auto vlan = createVlan(500);

    addVlanMember(vlan, m_bp);

    auto group = createGroup();

    addGroupMember(group, createProtectionNexthop("10.0.0.2"));

    ASSERT_EQ(SAI_STATUS_SUCCESS, setGroup(group));
    ASSERT_EQ(SAI_STATUS_SUCCESS, setSwitchover());
    ASSERT_NE(nullptr, vppEntry());
    ASSERT_TRUE(vppEntry()->active);
    ASSERT_EQ(1u, vppEntry()->members.size());
    EXPECT_EQ(tunnelIndex("10.0.0.2", 3000), vppEntry()->members[0].tunnel);
    EXPECT_EQ(0u, vppEntry()->members[0].table);

    // the VLAN gets an SVI in VRF A, whose tunnel VPP refuses
    vppMock().vxlanTunnelAddFailures = 1;

    createSvi(m_vrA, vlan);

    EXPECT_EQ(0u, vppMock().vxlanTunnelAddFailures);
    ASSERT_NE(nullptr, vppEntry());
    EXPECT_TRUE(vppEntry()->active);
    ASSERT_EQ(1u, vppEntry()->members.size());
    EXPECT_EQ(tunnelIndex("10.0.0.2", 3000), vppEntry()->members[0].tunnel);
    EXPECT_EQ(0u, vppEntry()->members[0].table);
    EXPECT_TRUE(tunnelUp("10.0.0.2", 3000));
    EXPECT_FALSE(tunnelUp("10.0.0.2", 1000));

    // the next sync brings VRF A's
    addVlanMember(createRoutedVlan(m_vrA, 600), m_bp);
    ASSERT_EQ(1u, vppEntry()->members.size());
    EXPECT_EQ(memberTo("10.0.0.2"), vppEntry()->members[0]);
    EXPECT_FALSE(tunnelUp("10.0.0.2", 3000));

    // a failure in the same VRF keeps the members
    vppMock().l2ProtSetScript = { { -EIO, false } };

    addVlanMember(createRoutedVlan(m_vrA, 700), m_bp);

    EXPECT_TRUE(vppMock().l2ProtSetScript.empty());
    ASSERT_EQ(1u, vppEntry()->members.size());
    EXPECT_EQ(memberTo("10.0.0.2"), vppEntry()->members[0]);
}

/*
 * VPP takes table 0 for a bridge domain with no BVI, so a VLAN of the port
 * with no SVI counts as in the default VRF, as a port in no VLAN does. Beside
 * a VLAN routed in another VRF it brings members in the default VRF once that
 * has an L3VNI; until then the default VRF brings none, and the other keeps
 * its members.
 */
TEST_F(SwitchVppBridgePortProtectionVpp, AVlanWithoutAnSviCountsAsInTheDefaultVrf)
{
    auto group = createGroup();

    addGroupMember(group, createProtectionNexthop("10.0.0.2"));

    ASSERT_EQ(SAI_STATUS_SUCCESS, setGroup(group));
    ASSERT_NE(nullptr, vppEntry());

    const auto inA = memberTo("10.0.0.2");

    auto vlan = createVlan(500);
    auto member = addVlanMember(vlan, m_bp);

    ASSERT_NE(nullptr, vppEntry());
    ASSERT_EQ(1u, vppEntry()->members.size());
    EXPECT_EQ(inA, vppEntry()->members[0]);

    // the default VRF gets an L3VNI
    ASSERT_EQ(0, m_sw->vpp_add_ip_vrf(m_defaultVr, 0));
    createEncapMapEntry(m_defaultVr, 3000);
    ASSERT_EQ(SAI_STATUS_SUCCESS, createDecapMapEntry(m_defaultVr, 3000));
    ASSERT_EQ(SAI_STATUS_SUCCESS, m_sw->resyncBridgePortProtections());

    const auto inDefault = memberTo("10.0.0.2", 3000, m_defaultVr);

    EXPECT_EQ(0u, inDefault.table);
    ASSERT_EQ(2u, vppEntry()->members.size());
    EXPECT_EQ(inDefault, vppEntry()->members[0]);
    EXPECT_EQ(inA, vppEntry()->members[1]);

    // an SVI in VRF A takes the VLAN out of the default VRF, and its removal
    // back
    auto svi = createSvi(m_vrA, vlan);

    ASSERT_EQ(1u, vppEntry()->members.size());
    EXPECT_EQ(inA, vppEntry()->members[0]);
    EXPECT_FALSE(tunnelUp("10.0.0.2", 3000));

    ASSERT_EQ(SAI_STATUS_SUCCESS, m_sw->remove(SAI_OBJECT_TYPE_ROUTER_INTERFACE, sid(svi)));
    ASSERT_EQ(2u, vppEntry()->members.size());
    EXPECT_TRUE(tunnelUp("10.0.0.2", 3000));

    ASSERT_EQ(SAI_STATUS_SUCCESS, m_sw->remove(SAI_OBJECT_TYPE_VLAN_MEMBER, sid(member)));
    ASSERT_EQ(1u, vppEntry()->members.size());
    EXPECT_EQ(inA, vppEntry()->members[0]);
    EXPECT_FALSE(tunnelUp("10.0.0.2", 3000));
}

/*
 * VPP's node covers a VLAN sub-interface with its parent's entry as it is
 * created, ahead of the sync after the member. A VLAN of another VRF joins
 * with the entry as it is, which has no members in its table, so its frames
 * drop on the protection path rather than leave over another VRF's L3VNI,
 * until that sync brings its VRF's.
 */
TEST_F(SwitchVppBridgePortProtectionVpp, AVlanOfAnotherVrfJoinsAsTheEntryIs)
{
    ASSERT_EQ(SAI_STATUS_SUCCESS, createDecapMapEntry(m_vrB, 2000));

    auto group = createGroup();

    addGroupMember(group, createProtectionNexthop("10.0.0.2"));

    ASSERT_EQ(SAI_STATUS_SUCCESS, setGroup(group));
    ASSERT_EQ(SAI_STATUS_SUCCESS, setSwitchover());
    ASSERT_NE(nullptr, vppEntry());

    const auto before = vppEntry()->members;
    const auto sets = vppMock().l2ProtSetCalls;

    ASSERT_EQ(1u, before.size());

    addVlanMember(createRoutedVlan(m_vrB, 300), m_bp);

    ASSERT_NE(nullptr, vppEntryAtJoin("bobm1.300"));
    EXPECT_TRUE(vppEntryAtJoin("bobm1.300")->active);
    EXPECT_EQ(before, vppEntryAtJoin("bobm1.300")->members);
    EXPECT_EQ(sets + 1, vppMock().l2ProtSetCalls);
    ASSERT_NE(nullptr, vppEntry());
    ASSERT_EQ(2u, vppEntry()->members.size());
    EXPECT_EQ(before[0], vppEntry()->members[0]);
    EXPECT_EQ(memberTo("10.0.0.2", 2000, m_vrB), vppEntry()->members[1]);
}

/*
 * So does an untagged member, the port itself joining the VLAN's bridge
 * domain. A VRF whose L3VNI doesn't decapsulate into it yet brings no
 * members, and the others keep theirs until it does.
 */
TEST_F(SwitchVppBridgePortProtectionVpp, AnUntaggedVlanOfAnotherVrfJoinsAsTheEntryIs)
{
    auto group = createGroup();

    addGroupMember(group, createProtectionNexthop("10.0.0.2"));

    ASSERT_EQ(SAI_STATUS_SUCCESS, setGroup(group));
    ASSERT_EQ(SAI_STATUS_SUCCESS, setSwitchover());
    ASSERT_NE(nullptr, vppEntry());

    const auto before = vppEntry()->members;

    ASSERT_EQ(1u, before.size());

    sai_object_id_t member;

    ASSERT_EQ(SAI_STATUS_SUCCESS, createMemberOfVlan(createRoutedVlan(m_vrB, 300), m_bp, member,
                SAI_VLAN_TAGGING_MODE_UNTAGGED));

    ASSERT_NE(nullptr, vppEntryAtJoin("bobm1"));
    EXPECT_TRUE(vppEntryAtJoin("bobm1")->active);
    EXPECT_EQ(before, vppEntryAtJoin("bobm1")->members);
    ASSERT_NE(nullptr, vppEntry());
    EXPECT_EQ(before, vppEntry()->members);
    EXPECT_FALSE(tunnelUp("10.0.0.2", 2000));

    ASSERT_EQ(SAI_STATUS_SUCCESS, createDecapMapEntry(m_vrB, 2000));
    ASSERT_EQ(SAI_STATUS_SUCCESS, m_sw->resyncBridgePortProtections());

    ASSERT_EQ(2u, vppEntry()->members.size());
    EXPECT_EQ(before[0], vppEntry()->members[0]);
    EXPECT_EQ(memberTo("10.0.0.2", 2000, m_vrB), vppEntry()->members[1]);
}

/*
 * A tunnel VPP fails to delete is kept, and its release is retried on the
 * next one, so it is not leaked.
 */
TEST_F(SwitchVppBridgePortProtectionVpp, FailedTunnelReleaseIsRetried)
{
    auto group = createGroup();

    addGroupMember(group, createProtectionNexthop("10.0.0.2"));

    ASSERT_EQ(SAI_STATUS_SUCCESS, setGroup(group));
    ASSERT_TRUE(tunnelUp("10.0.0.2"));

    vppMock().vxlanTunnelDelResult = -EIO;

    ASSERT_EQ(SAI_STATUS_SUCCESS, setGroup(SAI_NULL_OBJECT_ID));
    EXPECT_EQ(nullptr, vppEntry());
    EXPECT_TRUE(tunnelUp("10.0.0.2"));

    vppMock().vxlanTunnelDelResult = 0;

    ASSERT_EQ(SAI_STATUS_SUCCESS, setGroup(group));
    EXPECT_EQ(1u, tunnelAdds());

    ASSERT_EQ(SAI_STATUS_SUCCESS, setGroup(SAI_NULL_OBJECT_ID));
    EXPECT_FALSE(tunnelUp("10.0.0.2"));
    EXPECT_TRUE(m_sw->m_bp_protection_unreleased.empty());
}

/*
 * An entry a failed create left, removed before the next request, leaves a
 * failed tunnel release for after the request, which may take the tunnel
 * again rather than make it anew.
 */
TEST_F(SwitchVppBridgePortProtectionVpp, AnEntryLeftGoingBeforeARequestLeavesTheReleaseForAfterIt)
{
    auto group = createGroup();

    addGroupMember(group, createProtectionNexthop("10.0.0.2"));

    ASSERT_EQ(SAI_STATUS_SUCCESS, setGroup(group));

    vppMock().vxlanTunnelDelResult = -EIO;

    ASSERT_EQ(SAI_STATUS_SUCCESS, setGroup(SAI_NULL_OBJECT_ID));
    ASSERT_TRUE(tunnelUp("10.0.0.2"));
    ASSERT_EQ(1u, m_sw->m_bp_protection_unreleased.size());

    auto port = registerPort("bobm2", "Ethernet8", 8);
    auto failed = m_mgr->allocateNewObjectId(SAI_OBJECT_TYPE_BRIDGE_PORT, m_switchId);
    auto battrs = bridgePortAttrs(port);

    battrs.emplace_back();
    battrs.back().id = SAI_BRIDGE_PORT_ATTR_BRIDGE_PORT_PROTECTION_NEXT_HOP_GROUP_ID;
    battrs.back().value.oid = createGroup();

    vppMock().l2ProtSetScript.emplace_back(-EIO, true);
    vppMock().l2ProtDelResult = -EIO;
    EXPECT_NE(SAI_STATUS_SUCCESS, m_sw->create(SAI_OBJECT_TYPE_BRIDGE_PORT, sid(failed), m_switchId,
                static_cast<uint32_t>(battrs.size()), battrs.data()));
    ASSERT_EQ(1u, m_sw->m_bp_protection.count(failed));
    ASSERT_NE(nullptr, vppEntry(8));

    vppMock().l2ProtDelResult = 0;
    vppMock().vxlanTunnelDelResult = 0;

    ASSERT_EQ(SAI_STATUS_SUCCESS, setGroup(group));
    EXPECT_EQ(0u, m_sw->m_bp_protection.count(failed));
    EXPECT_EQ(nullptr, vppEntry(8));
    EXPECT_EQ(1u, tunnelAdds());
    EXPECT_TRUE(tunnelUp("10.0.0.2"));
    EXPECT_TRUE(m_sw->m_bp_protection_unreleased.empty());
}

/*
 * A decap VPP fails to restore, after it refused the tunnel delete, leaves
 * no bridge domain ID behind: another tunnel's decap can take the ID, and
 * the retried release must not delete that decap.
 */
TEST_F(SwitchVppBridgePortProtectionVpp, FailedDecapRestoreLeavesNoStaleBridgeDomain)
{
    auto group = createGroup();

    addGroupMember(group, createProtectionNexthop("10.0.0.2"));

    const auto creates = vppCallsTo("create_bvi_interface").size();

    ASSERT_EQ(SAI_STATUS_SUCCESS, setGroup(group));
    ASSERT_TRUE(tunnelUp("10.0.0.2"));

    auto bvis = vppCallsTo("create_bvi_interface");

    ASSERT_EQ(creates + 1, bvis.size());

    const std::string bvi = "bvi" + std::to_string(bvis.back().id);

    vppMock().vxlanTunnelDelResult = -EIO;
    // the decap put back takes the ID again; VPP refuses to bring its BVI up,
    // and the BVI goes
    vppMock().adminUpFailures.insert(bvi);

    ASSERT_EQ(SAI_STATUS_SUCCESS, setGroup(SAI_NULL_OBJECT_ID));
    EXPECT_TRUE(tunnelUp("10.0.0.2"));
    // the request tries the release again once done, and VPP fails it again
    EXPECT_EQ(creates + 3, vppCallsTo("create_bvi_interface").size());
    EXPECT_EQ(0u, vppMock().interfaces.count(bvi));
    ASSERT_EQ(1u, m_sw->m_bp_protection_unreleased.size());

    // made while VPP still fails the release, which every request retries
    auto other = createGroup();

    addGroupMember(other, createProtectionNexthop("10.0.0.3"));

    ASSERT_EQ(1u, m_sw->m_bp_protection_unreleased.size());
    ASSERT_EQ(0u, vppMock().interfaces.count(bvi));

    vppMock().vxlanTunnelDelResult = 0;
    vppMock().adminUpFailures.clear();

    // the other tunnel's decap takes the ID, then the release is retried
    // after the request
    ASSERT_EQ(SAI_STATUS_SUCCESS, setGroup(other));

    EXPECT_TRUE(m_sw->m_bp_protection_unreleased.empty());
    EXPECT_FALSE(tunnelUp("10.0.0.2"));
    EXPECT_TRUE(tunnelUp("10.0.0.3"));
    EXPECT_EQ(1u, vppMock().interfaces.count(bvi));
}

/*
 * A group attached again while the release of its protection tunnel waits,
 * after VPP refused the tunnel delete and failed to restore the decap, makes
 * the decap again instead of only taking another reference to the tunnel.
 */
TEST_F(SwitchVppBridgePortProtectionVpp, ReattachAfterAFailedDecapRestoreMakesTheDecapAgain)
{
    auto group = createGroup();

    addGroupMember(group, createProtectionNexthop("10.0.0.2"));

    ASSERT_EQ(SAI_STATUS_SUCCESS, setGroup(group));

    const std::string bvi = "bvi" + std::to_string(vppCallsTo("create_bvi_interface").back().id);

    ASSERT_EQ(1u, vppMock().interfaces.count(bvi));

    vppMock().vxlanTunnelDelResult = -EIO;
    vppMock().adminUpFailures.insert(bvi);

    ASSERT_EQ(SAI_STATUS_SUCCESS, setGroup(SAI_NULL_OBJECT_ID));
    ASSERT_TRUE(tunnelUp("10.0.0.2"));
    ASSERT_EQ(0u, vppMock().interfaces.count(bvi));
    ASSERT_EQ(1u, m_sw->m_bp_protection_unreleased.size());

    vppMock().vxlanTunnelDelResult = 0;
    vppMock().adminUpFailures.clear();

    ASSERT_EQ(SAI_STATUS_SUCCESS, setGroup(group));

    EXPECT_TRUE(m_sw->m_bp_protection_unreleased.empty());
    EXPECT_TRUE(tunnelUp("10.0.0.2"));
    EXPECT_EQ(1u, vppMock().interfaces.count(bvi));
    ASSERT_NE(nullptr, vppEntry());
    ASSERT_EQ(1u, vppEntry()->members.size());
    EXPECT_EQ(memberTo("10.0.0.2"), vppEntry()->members[0]);
}

/*
 * A decap that fails with its BVI or bridge domain left in VPP keeps the
 * bridge domain ID out of use, as VPP would refuse the BVI of every later
 * decap that took the ID. VPP here refuses to bring the BVI up and then to
 * delete it; carries out a BVI create whose reply is lost; refuses to
 * delete the bridge domain of a decap whose VRF bind failed; and refuses
 * to delete the bridge domain it created for a BVI join whose reply is lost.
 */
TEST_F(SwitchVppBridgePortProtectionVpp, FailedDecapKeepsTheIdOfABviLeftInVpp)
{
    auto group = createGroup();

    addGroupMember(group, createProtectionNexthop("10.0.0.2"));

    std::set<uint32_t> left;

    for (int failure = 0; failure < 4; ++failure)
    {
        ASSERT_EQ(SAI_STATUS_SUCCESS, setGroup(group));

        const uint32_t id = vppCallsTo("create_bvi_interface").back().id;
        const std::string bvi = "bvi" + std::to_string(id);

        EXPECT_EQ(0u, left.count(id));

        // the ID goes back, for the next decap
        ASSERT_EQ(SAI_STATUS_SUCCESS, setGroup(SAI_NULL_OBJECT_ID));
        ASSERT_EQ(0u, vppMock().interfaces.count(bvi));

        switch (failure)
        {
            case 0:
                vppMock().adminUpFailures.insert(bvi);
                vppMock().deleteResult = -1;
                break;
            case 1:
                vppMock().bviCreateReplyLost = true;
                break;
            case 2:
                vppMock().setVrfResult = -1;
                vppMock().bdDelResult = -1;
                break;
            default:
                vppMock().bridgeJoinRepliesLost.insert(bvi);
                vppMock().bdDelResult = -1;
                break;
        }

        const size_t creates = vppCallsTo("create_bvi_interface").size();

        EXPECT_NE(SAI_STATUS_SUCCESS, setGroup(group));
        EXPECT_EQ(nullptr, vppEntry());
        ASSERT_EQ(creates + 1, vppCallsTo("create_bvi_interface").size());
        ASSERT_EQ(id, vppCallsTo("create_bvi_interface").back().id);
        EXPECT_EQ(failure < 2 ? 1u : 0u, vppMock().interfaces.count(bvi));

        left.insert(id);

        vppMock().adminUpFailures.clear();
        vppMock().deleteResult = 0;
        vppMock().bviCreateReplyLost = false;
        vppMock().bridgeJoinRepliesLost.clear();
        vppMock().setVrfResult = 0;
        vppMock().bdDelResult = 0;
    }

    ASSERT_EQ(SAI_STATUS_SUCCESS, setGroup(group));
    ASSERT_NE(nullptr, vppEntry());
    EXPECT_TRUE(tunnelUp("10.0.0.2"));
    EXPECT_EQ(0u, left.count(vppCallsTo("create_bvi_interface").back().id));
}

/*
 * A decap whose BVI or bridge domain VPP refuses to delete keeps the ID out
 * of use, and the next decap takes another.
 */
TEST_F(SwitchVppBridgePortProtectionVpp, RefusedDecapRemovalKeepsTheIdOutOfUse)
{
    auto group = createGroup();

    addGroupMember(group, createProtectionNexthop("10.0.0.2"));

    std::set<uint32_t> used;

    for (int refused = 0; refused < 2; ++refused)
    {
        ASSERT_EQ(SAI_STATUS_SUCCESS, setGroup(group));

        const uint32_t bd = vppCallsTo("create_bvi_interface").back().id;

        EXPECT_TRUE(used.insert(bd).second);

        if (refused == 0)
        {
            vppMock().deleteResult = -1;
        }
        else
        {
            vppMock().bdDelResult = -1;
        }

        ASSERT_EQ(SAI_STATUS_SUCCESS, setGroup(SAI_NULL_OBJECT_ID));
        EXPECT_FALSE(tunnelUp("10.0.0.2"));

        vppMock().deleteResult = 0;
        vppMock().bdDelResult = 0;
    }

    ASSERT_EQ(SAI_STATUS_SUCCESS, setGroup(group));
    EXPECT_TRUE(tunnelUp("10.0.0.2"));
    EXPECT_EQ(0u, used.count(vppCallsTo("create_bvi_interface").back().id));
}

/*
 * VPP creates the bridge domain when the BVI joins it, so a join whose
 * reply is lost may leave one. The rollback deletes it, and the ID goes back
 * once VPP confirmed that the BVI and the bridge domain are gone.
 */
TEST_F(SwitchVppBridgePortProtectionVpp, LostBridgeJoinReplyStillDeletesTheBridgeDomain)
{
    auto group = createGroup();

    addGroupMember(group, createProtectionNexthop("10.0.0.2"));

    ASSERT_EQ(SAI_STATUS_SUCCESS, setGroup(group));

    const uint32_t id = vppCallsTo("create_bvi_interface").back().id;
    const std::string bvi = "bvi" + std::to_string(id);

    ASSERT_EQ(SAI_STATUS_SUCCESS, setGroup(SAI_NULL_OBJECT_ID));
    ASSERT_EQ(0u, vppMock().bdMembers.count(id));

    vppMock().bridgeJoinRepliesLost.insert(bvi);

    EXPECT_NE(SAI_STATUS_SUCCESS, setGroup(group));
    EXPECT_EQ(nullptr, vppEntry());
    ASSERT_EQ(id, vppCallsTo("create_bvi_interface").back().id);
    EXPECT_EQ(0u, vppMock().interfaces.count(bvi));
    EXPECT_EQ(0u, vppMock().bdMembers.count(id));

    vppMock().bridgeJoinRepliesLost.clear();

    ASSERT_EQ(SAI_STATUS_SUCCESS, setGroup(group));
    EXPECT_EQ(id, vppCallsTo("create_bvi_interface").back().id);
    EXPECT_TRUE(tunnelUp("10.0.0.2"));
}

/*
 * A decap whose tunnel may have joined the bridge domain, its reply lost,
 * takes the tunnel out again before deleting the bridge domain, which VPP
 * refuses while the tunnel is in it.
 */
TEST_F(SwitchVppBridgePortProtectionVpp, LostTunnelJoinReplyTakesTheTunnelOutAgain)
{
    auto group = createGroup();

    addGroupMember(group, createProtectionNexthop("10.0.0.2"));

    ASSERT_EQ(SAI_STATUS_SUCCESS, setGroup(group));

    const uint32_t id = vppCallsTo("create_bvi_interface").back().id;

    ASSERT_EQ(SAI_STATUS_SUCCESS, setGroup(SAI_NULL_OBJECT_ID));

    vppMock().calls.clear();
    vppMock().bdDeletes.clear();
    vppMock().joinByIndexReplyLost = true;

    EXPECT_NE(SAI_STATUS_SUCCESS, setGroup(group));
    EXPECT_EQ(nullptr, vppEntry());

    vppMock().joinByIndexReplyLost = false;

    const auto& calls = vppMock().calls;
    auto joined = std::find_if(calls.begin(), calls.end(), [&](const VppCall& c) {
        return c.api == "set_sw_interface_l2_bridge_shg_by_index" && c.flag && c.id == id;
    });

    ASSERT_NE(calls.end(), joined);

    auto left = std::find_if(joined, calls.end(), [&](const VppCall& c) {
        return c.api == "set_sw_interface_l2_bridge_shg_by_index" && !c.flag &&
               c.name == joined->name && c.id == id;
    });

    ASSERT_NE(calls.end(), left);

    auto deleted = std::find_if(vppMock().bdDeletes.begin(), vppMock().bdDeletes.end(),
            [&](const std::pair<uint32_t, size_t>& d) { return d.first == id; });

    ASSERT_NE(vppMock().bdDeletes.end(), deleted);
    EXPECT_LT(static_cast<size_t>(left - calls.begin()), deleted->second);

    ASSERT_EQ(SAI_STATUS_SUCCESS, setGroup(group));
    EXPECT_EQ(id, vppCallsTo("create_bvi_interface").back().id);
    EXPECT_TRUE(tunnelUp("10.0.0.2"));
}

/*
 * A decap that fails before its BVI joins the bridge domain has no bridge
 * domain to delete, so its ID goes back once the BVI is gone, even with VPP
 * refusing to delete bridge domains.
 */
TEST_F(SwitchVppBridgePortProtectionVpp, DecapFailingBeforeTheBridgeJoinGivesTheIdBack)
{
    auto group = createGroup();

    addGroupMember(group, createProtectionNexthop("10.0.0.2"));

    ASSERT_EQ(SAI_STATUS_SUCCESS, setGroup(group));

    const uint32_t id = vppCallsTo("create_bvi_interface").back().id;
    const std::string bvi = "bvi" + std::to_string(id);

    ASSERT_EQ(SAI_STATUS_SUCCESS, setGroup(SAI_NULL_OBJECT_ID));

    vppMock().adminUpFailures.insert(bvi);
    vppMock().bdDelResult = -1;

    EXPECT_NE(SAI_STATUS_SUCCESS, setGroup(group));
    EXPECT_EQ(nullptr, vppEntry());
    ASSERT_EQ(id, vppCallsTo("create_bvi_interface").back().id);
    EXPECT_EQ(0u, vppMock().interfaces.count(bvi));

    vppMock().adminUpFailures.clear();
    vppMock().bdDelResult = 0;

    ASSERT_EQ(SAI_STATUS_SUCCESS, setGroup(group));
    EXPECT_EQ(id, vppCallsTo("create_bvi_interface").back().id);
    EXPECT_TRUE(tunnelUp("10.0.0.2"));
}

/*
 * VPP refuses the BVI of a decap whose instance it has already, as one left
 * by an earlier run. The decap deletes nothing of that BVI, keeps the ID out
 * of use, and the next decap takes another.
 */
TEST_F(SwitchVppBridgePortProtectionVpp, RefusedBviLeavesTheInstanceAlone)
{
    auto group = createGroup();

    addGroupMember(group, createProtectionNexthop("10.0.0.2"));

    ASSERT_EQ(SAI_STATUS_SUCCESS, setGroup(group));

    const uint32_t id = vppCallsTo("create_bvi_interface").back().id;
    const std::string bvi = "bvi" + std::to_string(id);

    ASSERT_EQ(SAI_STATUS_SUCCESS, setGroup(SAI_NULL_OBJECT_ID));

    vppMock().interfaces.insert(bvi);

    const auto attempts = vppMock().interfaceCreates;

    EXPECT_NE(SAI_STATUS_SUCCESS, setGroup(group));
    EXPECT_EQ(nullptr, vppEntry());
    EXPECT_EQ(attempts + 1, vppMock().interfaceCreates);
    EXPECT_EQ(1u, vppMock().interfaces.count(bvi));

    ASSERT_EQ(SAI_STATUS_SUCCESS, setGroup(group));
    EXPECT_NE(id, vppCallsTo("create_bvi_interface").back().id);
    EXPECT_TRUE(tunnelUp("10.0.0.2"));
    EXPECT_EQ(1u, vppMock().interfaces.count(bvi));
}

/*
 * A decap put back after a failed tunnel delete takes another ID than the
 * one whose BVI VPP refused to delete, and leaves that BVI alone.
 */
TEST_F(SwitchVppBridgePortProtectionVpp, RestoredDecapTakesAnotherIdThanABviLeftInVpp)
{
    auto group = createGroup();

    addGroupMember(group, createProtectionNexthop("10.0.0.2"));

    ASSERT_EQ(SAI_STATUS_SUCCESS, setGroup(group));

    const uint32_t id = vppCallsTo("create_bvi_interface").back().id;
    const std::string bvi = "bvi" + std::to_string(id);

    vppMock().deleteResult = -1;
    vppMock().vxlanTunnelDelResult = -EIO;

    ASSERT_EQ(SAI_STATUS_SUCCESS, setGroup(SAI_NULL_OBJECT_ID));
    ASSERT_EQ(1u, m_sw->m_bp_protection_unreleased.size());
    EXPECT_TRUE(tunnelUp("10.0.0.2"));

    const uint32_t restored = vppCallsTo("create_bvi_interface").back().id;

    EXPECT_NE(id, restored);
    EXPECT_EQ(1u, vppMock().interfaces.count("bvi" + std::to_string(restored)));
    EXPECT_EQ(1u, vppMock().interfaces.count(bvi));

    vppMock().deleteResult = 0;
    vppMock().vxlanTunnelDelResult = 0;
}

/*
 * The decap terms of L3VNI map entries take their bridge domain IDs from the
 * pool of the protection decaps, so a term that fails or goes with its BVI
 * or bridge domain possibly left in VPP keeps the ID out of use too. VPP
 * here creates the BVI of a term whose reply is lost; refuses to bind the
 * VRF of a term and then to delete its BVI; refuses to delete the BVI of a
 * term that goes; refuses to bind the VRF of a term and then to delete its
 * bridge domain; and refuses to delete the bridge domain of a term that goes.
 * Protection takes another ID each time, at its first attempt.
 */
TEST_F(SwitchVppBridgePortProtectionVpp, FailedDecapTermKeepsTheIdOutOfProtection)
{
    auto group = createGroup();

    addGroupMember(group, createProtectionNexthop("10.0.0.2"));

    std::set<uint32_t> left;

    for (int failure = 0; failure < 5; ++failure)
    {
        sai_object_id_t entry = SAI_NULL_OBJECT_ID;

        if (failure == 0)
        {
            vppMock().bviCreateReplyLost = true;
        }
        else if (failure == 1)
        {
            vppMock().setVrfResult = -1;
            vppMock().deleteResult = -1;
        }
        else if (failure == 3)
        {
            vppMock().setVrfResult = -1;
            vppMock().bdDelResult = -1;
        }

        const size_t creates = vppCallsTo("create_bvi_interface").size();

        ASSERT_EQ(SAI_STATUS_SUCCESS, createDecapMapEntry(m_vrB, 2000 + failure, &entry));
        ASSERT_EQ(creates + 1, vppCallsTo("create_bvi_interface").size());

        const uint32_t id = vppCallsTo("create_bvi_interface").back().id;

        vppMock().bviCreateReplyLost = false;
        vppMock().setVrfResult = 0;

        if (failure == 2)
        {
            vppMock().deleteResult = -1;

            ASSERT_EQ(SAI_STATUS_SUCCESS,
                    m_sw->remove(SAI_OBJECT_TYPE_TUNNEL_MAP_ENTRY, sid(entry)));
        }
        else if (failure == 4)
        {
            vppMock().bdDelResult = -1;

            ASSERT_EQ(SAI_STATUS_SUCCESS,
                    m_sw->remove(SAI_OBJECT_TYPE_TUNNEL_MAP_ENTRY, sid(entry)));
        }

        vppMock().deleteResult = 0;
        vppMock().bdDelResult = 0;

        // the BVI is left only where VPP refused to delete it
        EXPECT_EQ(failure < 3 ? 1u : 0u, vppMock().interfaces.count("bvi" + std::to_string(id)));

        left.insert(id);

        ASSERT_EQ(SAI_STATUS_SUCCESS, setGroup(group));
        EXPECT_TRUE(tunnelUp("10.0.0.2"));
        EXPECT_EQ(0u, left.count(vppCallsTo("create_bvi_interface").back().id));
        ASSERT_EQ(SAI_STATUS_SUCCESS, setGroup(SAI_NULL_OBJECT_ID));
    }
}

/*
 * A decap term whose tunnel may have joined the bridge domain, its reply
 * lost, deletes the tunnel, which takes it out of the bridge domain, before
 * deleting the bridge domain, and the ID goes back.
 */
TEST_F(SwitchVppBridgePortProtectionVpp, LostTunnelJoinReplyDeletesTheTermTunnelFirst)
{
    auto group = createGroup();

    addGroupMember(group, createProtectionNexthop("10.0.0.2"));

    vppMock().calls.clear();
    vppMock().bdDeletes.clear();
    vppMock().joinByIndexReplyLost = true;

    ASSERT_EQ(SAI_STATUS_SUCCESS, createDecapMapEntry(m_vrB, 2000));

    vppMock().joinByIndexReplyLost = false;

    const uint32_t id = vppCallsTo("create_bvi_interface").back().id;
    const auto& calls = vppMock().calls;
    auto joined = std::find_if(calls.begin(), calls.end(), [&](const VppCall& c) {
        return c.api == "set_sw_interface_l2_bridge_shg_by_index" && c.flag && c.id == id;
    });

    ASSERT_NE(calls.end(), joined);

    auto removed = std::find_if(joined, calls.end(), [&](const VppCall& c) {
        return c.api == "vpp_vxlan_tunnel_add_del" && !c.flag && c.id == 2000;
    });

    ASSERT_NE(calls.end(), removed);

    auto deleted = std::find_if(vppMock().bdDeletes.begin(), vppMock().bdDeletes.end(),
            [&](const std::pair<uint32_t, size_t>& d) { return d.first == id; });

    ASSERT_NE(vppMock().bdDeletes.end(), deleted);
    EXPECT_LT(static_cast<size_t>(removed - calls.begin()), deleted->second);
    EXPECT_EQ(0u, vppMock().interfaces.count("bvi" + std::to_string(id)));

    ASSERT_EQ(SAI_STATUS_SUCCESS, setGroup(group));
    EXPECT_EQ(id, vppCallsTo("create_bvi_interface").back().id);
    EXPECT_TRUE(tunnelUp("10.0.0.2"));
}

/*
 * A decap term that fails before its BVI joins the bridge domain has no
 * bridge domain to delete, so its ID goes back once the BVI is gone, even
 * with VPP refusing to delete bridge domains.
 */
TEST_F(SwitchVppBridgePortProtectionVpp, DecapTermFailingBeforeTheBridgeJoinGivesTheIdBack)
{
    auto group = createGroup();

    addGroupMember(group, createProtectionNexthop("10.0.0.2"));

    ASSERT_EQ(SAI_STATUS_SUCCESS, setGroup(group));

    const uint32_t id = vppCallsTo("create_bvi_interface").back().id;
    const std::string bvi = "bvi" + std::to_string(id);

    ASSERT_EQ(SAI_STATUS_SUCCESS, setGroup(SAI_NULL_OBJECT_ID));

    vppMock().adminUpFailures.insert(bvi);
    vppMock().bdDelResult = -1;
    vppMock().bdDeletes.clear();

    ASSERT_EQ(SAI_STATUS_SUCCESS, createDecapMapEntry(m_vrB, 2000));
    ASSERT_EQ(id, vppCallsTo("create_bvi_interface").back().id);
    EXPECT_EQ(0u, vppMock().interfaces.count(bvi));
    EXPECT_TRUE(vppMock().bdDeletes.empty());

    vppMock().adminUpFailures.clear();
    vppMock().bdDelResult = 0;

    ASSERT_EQ(SAI_STATUS_SUCCESS, setGroup(group));
    EXPECT_EQ(id, vppCallsTo("create_bvi_interface").back().id);
    EXPECT_TRUE(tunnelUp("10.0.0.2"));
}

/*
 * A decap term whose BVI may have joined the bridge domain, its reply lost,
 * deletes the bridge domain VPP may have created with the join, and the ID
 * goes back.
 */
TEST_F(SwitchVppBridgePortProtectionVpp, LostBviJoinReplyStillDeletesTheTermBridgeDomain)
{
    auto group = createGroup();

    addGroupMember(group, createProtectionNexthop("10.0.0.2"));

    ASSERT_EQ(SAI_STATUS_SUCCESS, setGroup(group));

    const uint32_t id = vppCallsTo("create_bvi_interface").back().id;
    const std::string bvi = "bvi" + std::to_string(id);

    ASSERT_EQ(SAI_STATUS_SUCCESS, setGroup(SAI_NULL_OBJECT_ID));

    vppMock().bridgeJoinRepliesLost.insert(bvi);
    vppMock().bdDeletes.clear();

    ASSERT_EQ(SAI_STATUS_SUCCESS, createDecapMapEntry(m_vrB, 2000));
    ASSERT_EQ(id, vppCallsTo("create_bvi_interface").back().id);
    EXPECT_EQ(0u, vppMock().interfaces.count(bvi));
    EXPECT_EQ(0u, vppMock().bdMembers.count(id));
    EXPECT_EQ(1, std::count_if(vppMock().bdDeletes.begin(), vppMock().bdDeletes.end(),
            [&](const std::pair<uint32_t, size_t>& d) { return d.first == id; }));

    vppMock().bridgeJoinRepliesLost.clear();

    ASSERT_EQ(SAI_STATUS_SUCCESS, setGroup(group));
    EXPECT_EQ(id, vppCallsTo("create_bvi_interface").back().id);
    EXPECT_TRUE(tunnelUp("10.0.0.2"));
}

/*
 * A protection next hop has no VRF of its own, so a bridge port in another
 * VRF can bring the same one. It does not get the tunnel that decapsulates
 * into the first bridge port's VRF, and gets the tunnel once that one goes.
 */
TEST_F(SwitchVppBridgePortProtectionVpp, SameNexthopInAnotherVrfDoesNotShareTheDecap)
{
    createEncapMapEntry(m_vrB, 1000);
    ASSERT_EQ(SAI_STATUS_SUCCESS, createDecapMapEntry(m_vrB, 1000));

    auto port = registerPort("bobm2", "Ethernet8", 8);
    auto bp = m_mgr->allocateNewObjectId(SAI_OBJECT_TYPE_BRIDGE_PORT, m_switchId);
    auto battrs = bridgePortAttrs(port);

    ASSERT_EQ(SAI_STATUS_SUCCESS, m_sw->create_internal(SAI_OBJECT_TYPE_BRIDGE_PORT, sid(bp), m_switchId,
                static_cast<uint32_t>(battrs.size()), battrs.data()));

    sai_object_id_t rif;

    ASSERT_EQ(SAI_STATUS_SUCCESS, createVlanRif(m_vrB, 200, nullptr, &rif));

    sai_attribute_t attr;

    attr.id = SAI_ROUTER_INTERFACE_ATTR_VLAN_ID;

    ASSERT_EQ(SAI_STATUS_SUCCESS, m_sw->get(SAI_OBJECT_TYPE_ROUTER_INTERFACE, sid(rif), 1, &attr));

    addVlanMember(attr.value.oid, bp);

    auto group = createGroup();
    auto shared = createProtectionNexthop("10.0.0.2");

    addGroupMember(group, shared);

    vppMock().calls.clear();

    ASSERT_EQ(SAI_STATUS_SUCCESS, setGroup(group));
    ASSERT_NE(nullptr, vppEntry());
    ASSERT_EQ(1u, vppEntry()->members.size());

    attr.id = SAI_BRIDGE_PORT_ATTR_BRIDGE_PORT_PROTECTION_NEXT_HOP_GROUP_ID;
    attr.value.oid = group;

    EXPECT_NE(SAI_STATUS_SUCCESS, m_sw->set(SAI_OBJECT_TYPE_BRIDGE_PORT, sid(bp), &attr));
    EXPECT_EQ(nullptr, vppEntry(8));
    expectDecapInto(m_vrA);

    // a member taken before the refused one goes again
    auto mixed = createGroup();

    addGroupMember(mixed, createProtectionNexthop("10.0.0.3"));
    addGroupMember(mixed, shared);

    attr.value.oid = mixed;

    const size_t adds = tunnelAdds();

    EXPECT_NE(SAI_STATUS_SUCCESS, m_sw->set(SAI_OBJECT_TYPE_BRIDGE_PORT, sid(bp), &attr));
    EXPECT_EQ(nullptr, vppEntry(8));
    EXPECT_EQ(adds + 1, tunnelAdds());
    EXPECT_FALSE(tunnelUp("10.0.0.3"));
    ASSERT_EQ(SAI_STATUS_SUCCESS, m_sw->get(SAI_OBJECT_TYPE_BRIDGE_PORT, sid(bp), 1, &attr));
    EXPECT_EQ(SAI_NULL_OBJECT_ID, attr.value.oid);

    attr.value.oid = group;

    ASSERT_EQ(SAI_STATUS_SUCCESS, setGroup(SAI_NULL_OBJECT_ID));
    EXPECT_FALSE(tunnelUp("10.0.0.2"));

    vppMock().calls.clear();

    ASSERT_EQ(SAI_STATUS_SUCCESS, m_sw->set(SAI_OBJECT_TYPE_BRIDGE_PORT, sid(bp), &attr));
    ASSERT_NE(nullptr, vppEntry(8));
    EXPECT_EQ(1u, vppEntry(8)->members.size());
    expectDecapInto(m_vrB);
}

/*
 * A next hop whose tunnel decapsulates into another VRF only refuses the
 * request that brings it. Brought by an earlier one, as here where the
 * bridge port's VLAN puts it in the other VRF, it is left out on its own:
 * the other members reach VPP, nothing retries it, and it is added once
 * that tunnel goes.
 */
TEST_F(SwitchVppBridgePortProtectionVpp, NexthopInAnotherVrfLeftOutUnlessTheRequestBringsIt)
{
    createEncapMapEntry(m_vrB, 1000);
    ASSERT_EQ(SAI_STATUS_SUCCESS, createDecapMapEntry(m_vrB, 1000));

    auto port = registerPort("bobm2", "Ethernet8", 8);
    auto bp = m_mgr->allocateNewObjectId(SAI_OBJECT_TYPE_BRIDGE_PORT, m_switchId);
    auto battrs = bridgePortAttrs(port);

    ASSERT_EQ(SAI_STATUS_SUCCESS, m_sw->create_internal(SAI_OBJECT_TYPE_BRIDGE_PORT, sid(bp), m_switchId,
                static_cast<uint32_t>(battrs.size()), battrs.data()));

    auto shared = createProtectionNexthop("10.0.0.2");
    auto group = createGroup();

    addGroupMember(group, shared);

    ASSERT_EQ(SAI_STATUS_SUCCESS, setGroup(group));
    ASSERT_NE(nullptr, vppEntry());

    // in no VLAN, the bridge port is in the default VRF, which has no L3VNI
    auto mixed = createGroup();

    addGroupMember(mixed, createProtectionNexthop("10.0.0.3"));
    addGroupMember(mixed, shared);

    sai_attribute_t attr;

    attr.id = SAI_BRIDGE_PORT_ATTR_BRIDGE_PORT_PROTECTION_NEXT_HOP_GROUP_ID;
    attr.value.oid = mixed;

    ASSERT_EQ(SAI_STATUS_SUCCESS, m_sw->set(SAI_OBJECT_TYPE_BRIDGE_PORT, sid(bp), &attr));
    EXPECT_FALSE(tunnelUp("10.0.0.3"));

    sai_object_id_t rif;

    ASSERT_EQ(SAI_STATUS_SUCCESS, createVlanRif(m_vrB, 200, nullptr, &rif));

    attr.id = SAI_ROUTER_INTERFACE_ATTR_VLAN_ID;

    ASSERT_EQ(SAI_STATUS_SUCCESS, m_sw->get(SAI_OBJECT_TYPE_ROUTER_INTERFACE, sid(rif), 1, &attr));

    addVlanMember(attr.value.oid, bp);

    ASSERT_NE(nullptr, vppEntry(8));
    EXPECT_EQ(1u, vppEntry(8)->members.size());
    EXPECT_TRUE(tunnelUp("10.0.0.3"));
    EXPECT_TRUE(m_sw->m_bp_protection.at(bp).synced);
    EXPECT_EQ(1u, m_sw->m_bp_protection.at(bp).left_out.size());
    EXPECT_TRUE(m_sw->m_bp_protection_resync_pending.empty());
    ASSERT_NE(nullptr, vppEntry());
    EXPECT_EQ(1u, vppEntry()->members.size());

    const auto sets = vppMock().l2ProtSetCalls;

    ASSERT_EQ(SAI_STATUS_SUCCESS, createUnrelatedVlan(900));
    EXPECT_EQ(sets, vppMock().l2ProtSetCalls);

    // a member that brings one is refused, the group's protection unchanged
    auto other = createProtectionNexthop("10.0.0.4");

    addGroupMember(group, other);
    ASSERT_EQ(2u, vppEntry()->members.size());

    sai_object_id_t member;

    EXPECT_EQ(SAI_STATUS_FAILURE, createGroupMember(mixed, other, member));
    EXPECT_EQ(nullptr, m_sw->get_sai_object(SAI_OBJECT_TYPE_NEXT_HOP_GROUP_MEMBER, sid(member)));
    ASSERT_NE(nullptr, vppEntry(8));
    EXPECT_EQ(1u, vppEntry(8)->members.size());
    EXPECT_TRUE(m_sw->m_bp_protection.at(bp).synced);
    EXPECT_TRUE(m_sw->m_bp_protection_resync_pending.empty());

    // one whose next hop the group has already brings nothing, so it stays
    sai_object_id_t again;

    EXPECT_EQ(SAI_STATUS_SUCCESS, createGroupMember(mixed, shared, again));
    ASSERT_NE(nullptr, vppEntry(8));
    EXPECT_EQ(1u, vppEntry(8)->members.size());
    ASSERT_EQ(SAI_STATUS_SUCCESS, m_sw->remove(SAI_OBJECT_TYPE_NEXT_HOP_GROUP_MEMBER, sid(again)));

    // the tunnels going free the decap, which retries what was left out
    vppMock().calls.clear();

    ASSERT_EQ(SAI_STATUS_SUCCESS, setGroup(SAI_NULL_OBJECT_ID));
    EXPECT_EQ(nullptr, vppEntry());
    EXPECT_FALSE(tunnelUp("10.0.0.4"));
    ASSERT_NE(nullptr, vppEntry(8));
    EXPECT_EQ(2u, vppEntry(8)->members.size());
    EXPECT_TRUE(m_sw->m_bp_protection.at(bp).left_out.empty());
    EXPECT_TRUE(tunnelUp("10.0.0.2"));
    expectDecapInto(m_vrB);
}

/*
 * A group with a member left out may then fail for want of room, here as a
 * VLAN with no SVI brings the default VRF, where all its members fit. The
 * tunnels that failed sync took are released, but they are not what left the
 * member out: nothing retries the group until a SAI change does. When the
 * tunnel that left it out goes, the group wakes; still without room, it gives
 * back the tunnel it took, and that doesn't wake it again. It keeps waiting
 * for that tunnel. Room then comes without a SAI change to the group, as
 * another bridge port's sync takes the decap of some of its members into
 * another VRF, which leaves them out: that wakes the group too.
 */
TEST_F(SwitchVppBridgePortProtectionVpp, FailedSyncDoesNotRetryWhatItLeftOut)
{
    createEncapMapEntry(m_vrB, 1000);
    ASSERT_EQ(SAI_STATUS_SUCCESS, createDecapMapEntry(m_vrB, 1000));

    auto port = registerPort("bobm2", "Ethernet8", 8);
    auto bp = m_mgr->allocateNewObjectId(SAI_OBJECT_TYPE_BRIDGE_PORT, m_switchId);
    auto battrs = bridgePortAttrs(port);

    ASSERT_EQ(SAI_STATUS_SUCCESS, m_sw->create_internal(SAI_OBJECT_TYPE_BRIDGE_PORT, sid(bp), m_switchId,
                static_cast<uint32_t>(battrs.size()), battrs.data()));

    auto shared = createProtectionNexthop("10.0.0.2");
    auto group = createGroup();

    addGroupMember(group, shared);

    ASSERT_EQ(SAI_STATUS_SUCCESS, setGroup(group));

    auto mixed = createGroup();
    auto nh = createProtectionNexthop("10.0.0.3");
    const int half = VPP_L2_PROTECTION_MAX_MEMBERS / 2;

    for (int i = 0; i < half; i++)
    {
        addGroupMember(mixed, nh);
    }

    addGroupMember(mixed, shared);

    ASSERT_EQ(SAI_STATUS_SUCCESS, setGroup(mixed, bp));

    addVlanMember(createRoutedVlan(m_vrB, 200), bp);
    ASSERT_NE(nullptr, vppEntry(8));
    ASSERT_EQ(static_cast<size_t>(half), vppEntry(8)->members.size());
    ASSERT_EQ(1u, m_sw->m_bp_protection.at(bp).left_out.size());

    ASSERT_EQ(0, m_sw->vpp_add_ip_vrf(m_defaultVr, 0));
    createEncapMapEntry(m_defaultVr, 3000);
    ASSERT_EQ(SAI_STATUS_SUCCESS, createDecapMapEntry(m_defaultVr, 3000));

    addVlanMember(createVlan(600), bp);
    ASSERT_NE(nullptr, vppEntry(8));
    EXPECT_EQ(static_cast<size_t>(half), vppEntry(8)->members.size());
    EXPECT_FALSE(tunnelUp("10.0.0.3", 3000));
    EXPECT_EQ(1u, m_sw->m_bp_protection.at(bp).left_out.size());

    vppMock().calls.clear();

    const auto sets = vppMock().l2ProtSetCalls;

    ASSERT_EQ(SAI_STATUS_SUCCESS, createUnrelatedVlan(900));
    ASSERT_EQ(SAI_STATUS_SUCCESS, createUnrelatedVlan(901));
    EXPECT_TRUE(vppCallsTo("vpp_vxlan_tunnel_add_del").empty());
    EXPECT_EQ(sets, vppMock().l2ProtSetCalls);

    // the first bridge port lets the shared tunnel go: the group left out of
    // it wakes, takes it, still has no room, and gives back the tunnel and
    // decap it made, which wakes it no more
    ASSERT_EQ(SAI_STATUS_SUCCESS, setGroup(SAI_NULL_OBJECT_ID));
    EXPECT_EQ(nullptr, vppEntry());
    ASSERT_NE(nullptr, vppEntry(8));
    EXPECT_EQ(static_cast<size_t>(half), vppEntry(8)->members.size());
    EXPECT_EQ(1u, m_sw->m_bp_protection.at(bp).left_out.size());
    EXPECT_FALSE(tunnelUp("10.0.0.2"));
    EXPECT_FALSE(tunnelUp("10.0.0.2", 3000));
    EXPECT_TRUE(tunnelUp("10.0.0.3"));
    EXPECT_FALSE(tunnelUp("10.0.0.3", 3000));
    EXPECT_FALSE(vppCallsTo("vpp_vxlan_tunnel_add_del").empty());

    vppMock().calls.clear();

    ASSERT_EQ(SAI_STATUS_SUCCESS, createUnrelatedVlan(902));
    ASSERT_EQ(SAI_STATUS_SUCCESS, createUnrelatedVlan(903));
    EXPECT_TRUE(vppCallsTo("vpp_vxlan_tunnel_add_del").empty());
    EXPECT_EQ(static_cast<size_t>(half), vppEntry(8)->members.size());

    // a third bridge port, in a VRF of the default VRF's VNI, takes the
    // decap of the group's 512 members there with a sync of its own: the
    // group wakes, and fits with them left out, the shared tunnel in
    auto vrC = createVr();

    createEncapMapEntry(vrC, 3000);
    ASSERT_EQ(SAI_STATUS_SUCCESS, createDecapMapEntry(vrC, 3000));

    auto third = registerPort("bobm3", "Ethernet12", 12);
    auto bp3 = m_mgr->allocateNewObjectId(SAI_OBJECT_TYPE_BRIDGE_PORT, m_switchId);
    auto attrs3 = bridgePortAttrs(third);

    ASSERT_EQ(SAI_STATUS_SUCCESS, m_sw->create_internal(SAI_OBJECT_TYPE_BRIDGE_PORT, sid(bp3), m_switchId,
                static_cast<uint32_t>(attrs3.size()), attrs3.data()));

    addVlanMember(createRoutedVlan(vrC, 300), bp3);

    auto own = createGroup();

    addGroupMember(own, nh);

    EXPECT_FALSE(m_sw->m_bp_protection.at(bp).no_room.empty());
    EXPECT_EQ(static_cast<size_t>(half), vppEntry(8)->members.size());

    // 513 members in its VRF, and the default VRF's one it can take
    ASSERT_EQ(SAI_STATUS_SUCCESS, setGroup(own, bp3));
    ASSERT_NE(nullptr, vppEntry(12));
    EXPECT_EQ(1u, vppEntry(12)->members.size());
    EXPECT_TRUE(tunnelUp("10.0.0.3", 3000));
    ASSERT_NE(nullptr, vppEntry(8));
    EXPECT_EQ(static_cast<size_t>(half + 2), vppEntry(8)->members.size());
    EXPECT_TRUE(m_sw->m_bp_protection.at(bp).synced);
    EXPECT_TRUE(m_sw->m_bp_protection.at(bp).no_room.empty());
    EXPECT_EQ(1u, m_sw->m_bp_protection.at(bp).left_out.size());
    EXPECT_TRUE(tunnelUp("10.0.0.2"));
    EXPECT_TRUE(tunnelUp("10.0.0.2", 3000));
}

/*
 * A release VPP refused is retried by the next release call, which can be a
 * failed sync's give-back of what it took. When that sync shared the decap of
 * the refused release, the retried release is the last, so it still wakes the
 * group that left the tunnel out.
 */
TEST_F(SwitchVppBridgePortProtectionVpp, RetriedReleaseWakesThoughAFailedSyncSharedItsDecap)
{
    createEncapMapEntry(m_vrB, 1000);
    ASSERT_EQ(SAI_STATUS_SUCCESS, createDecapMapEntry(m_vrB, 1000));

    auto port = registerPort("bobm2", "Ethernet8", 8);
    auto bp = m_mgr->allocateNewObjectId(SAI_OBJECT_TYPE_BRIDGE_PORT, m_switchId);
    auto battrs = bridgePortAttrs(port);

    ASSERT_EQ(SAI_STATUS_SUCCESS, m_sw->create_internal(SAI_OBJECT_TYPE_BRIDGE_PORT, sid(bp), m_switchId,
                static_cast<uint32_t>(battrs.size()), battrs.data()));

    auto shared = createProtectionNexthop("10.0.0.2");
    auto group = createGroup();

    addGroupMember(group, shared);

    ASSERT_EQ(SAI_STATUS_SUCCESS, setGroup(group));

    auto nh = createProtectionNexthop("10.0.0.3");
    auto mixed = createGroup();

    addGroupMember(mixed, nh);
    addGroupMember(mixed, shared);

    ASSERT_EQ(SAI_STATUS_SUCCESS, setGroup(mixed, bp));

    addVlanMember(createRoutedVlan(m_vrB, 200), bp);
    ASSERT_NE(nullptr, vppEntry(8));
    ASSERT_EQ(1u, vppEntry(8)->members.size());
    ASSERT_EQ(1u, m_sw->m_bp_protection.at(bp).left_out.size());

    // VPP keeps the shared tunnel when the first bridge port lets it go, so
    // its decap stays, and the release waits to be retried
    vppMock().vxlanTunnelDelFailKeys.insert("10.0.0.1|10.0.0.2|1000");

    ASSERT_EQ(SAI_STATUS_SUCCESS, setGroup(SAI_NULL_OBJECT_ID));
    EXPECT_EQ(nullptr, vppEntry());
    EXPECT_TRUE(tunnelUp("10.0.0.2"));
    EXPECT_EQ(1u, m_sw->m_bp_protection_unreleased.size());

    // a third bridge port in the first's VRF, with a group that takes the
    // shared tunnel, and another next hop, whose tunnel goes into the
    // second's VRF
    auto third = createBridgePort(12);
    auto refused = createGroup();

    addGroupMember(refused, shared);
    addGroupMember(refused, nh);

    ASSERT_EQ(1u, m_sw->m_bp_protection_unreleased.size());
    ASSERT_EQ(1u, vppEntry(8)->members.size());

    vppMock().vxlanTunnelDelFailKeys.clear();

    // its sync shares the decap, and is refused: it gives back the shared
    // tunnel ahead of the retried release, which frees the decap
    EXPECT_EQ(SAI_STATUS_FAILURE, setGroup(refused, third));
    EXPECT_EQ(nullptr, vppEntry(12));
    EXPECT_TRUE(m_sw->m_bp_protection_unreleased.empty());
    ASSERT_NE(nullptr, vppEntry(8));
    EXPECT_EQ(2u, vppEntry(8)->members.size());
    EXPECT_TRUE(m_sw->m_bp_protection.at(bp).left_out.empty());
    EXPECT_TRUE(tunnelUp("10.0.0.2"));
}

/*
 * A changed VXLAN port re-syncs the protection, which takes the tunnels of
 * the new port and gives back those of the old one.
 */
TEST_F(SwitchVppBridgePortProtectionVpp, ProtectionTakesTheTunnelsOfANewVxlanPort)
{
    auto group = createGroup();

    addGroupMember(group, createProtectionNexthop("10.0.0.2"));

    ASSERT_EQ(SAI_STATUS_SUCCESS, setGroup(group));
    ASSERT_NE(nullptr, vppEntry());
    ASSERT_TRUE(tunnelUp("10.0.0.2"));

    sai_attribute_t vxlanPort;

    vxlanPort.id = SAI_SWITCH_ATTR_VXLAN_DEFAULT_PORT;
    vxlanPort.value.u16 = 4790;
    ASSERT_EQ(SAI_STATUS_SUCCESS, m_sw->set(SAI_OBJECT_TYPE_SWITCH, sai_serialize_object_id(m_switchId), &vxlanPort));

    ASSERT_NE(nullptr, vppEntry());
    EXPECT_EQ(1u, vppEntry()->members.size());
    EXPECT_TRUE(m_sw->m_bp_protection.at(m_bp).synced);
    EXPECT_FALSE(tunnelUp("10.0.0.2"));
    EXPECT_EQ(1u, vppMock().activeVxlanTunnels.count("10.0.0.1|10.0.0.2|4790|4790|1000"));
}

/*
 * The bridge port that has a tunnel at the old VXLAN port keeps it at the new
 * one, though a bridge port that left it out for another VRF re-syncs first:
 * that one waits until the owner gives back the old tunnel, then leaves out
 * the new one.
 */
TEST_F(SwitchVppBridgePortProtectionVpp, OwnerKeepsItsTunnelAcrossAVxlanPortChange)
{
    createEncapMapEntry(m_vrB, 1000);
    ASSERT_EQ(SAI_STATUS_SUCCESS, createDecapMapEntry(m_vrB, 1000));

    auto bare = [this](const std::string& name, const std::string& alias, uint32_t lane) {
        auto port = registerPort(name, alias, lane);
        auto id = m_mgr->allocateNewObjectId(SAI_OBJECT_TYPE_BRIDGE_PORT, m_switchId);
        auto attrs = bridgePortAttrs(port);

        EXPECT_EQ(SAI_STATUS_SUCCESS, m_sw->create_internal(SAI_OBJECT_TYPE_BRIDGE_PORT, sid(id), m_switchId,
                    static_cast<uint32_t>(attrs.size()), attrs.data()));

        return id;
    };

    // the waiter re-syncs first
    auto waiterBp = bare("bobm3", "Ethernet12", 12);
    auto ownerBp = bare("bobm2", "Ethernet8", 8);

    ASSERT_LT(waiterBp, ownerBp);

    addVlanMember(createRoutedVlan(m_vrB, 200), ownerBp);

    auto shared = createProtectionNexthop("10.0.0.2");
    auto owner = createGroup();

    addGroupMember(owner, shared);

    ASSERT_EQ(SAI_STATUS_SUCCESS, setGroup(owner, ownerBp));
    ASSERT_NE(nullptr, vppEntry(8));
    ASSERT_EQ(1u, vppEntry(8)->members.size());

    auto waiter = createGroup();

    addGroupMember(waiter, createProtectionNexthop("10.0.0.3"));
    addGroupMember(waiter, shared);

    ASSERT_EQ(SAI_STATUS_SUCCESS, setGroup(waiter, waiterBp));

    addVlanMember(createRoutedVlan(m_vrA, 300), waiterBp);
    ASSERT_NE(nullptr, vppEntry(12));
    ASSERT_EQ(1u, vppEntry(12)->members.size());
    ASSERT_EQ(1u, m_sw->m_bp_protection.at(waiterBp).left_out.size());

    sai_attribute_t vxlanPort;

    vxlanPort.id = SAI_SWITCH_ATTR_VXLAN_DEFAULT_PORT;
    vxlanPort.value.u16 = 4790;
    ASSERT_EQ(SAI_STATUS_SUCCESS, m_sw->set(SAI_OBJECT_TYPE_SWITCH, sai_serialize_object_id(m_switchId), &vxlanPort));

    ASSERT_NE(nullptr, vppEntry(8));
    EXPECT_EQ(1u, vppEntry(8)->members.size());
    EXPECT_TRUE(m_sw->m_bp_protection.at(ownerBp).synced);
    EXPECT_TRUE(m_sw->m_bp_protection.at(ownerBp).left_out.empty());

    ASSERT_NE(nullptr, vppEntry(12));
    EXPECT_EQ(1u, vppEntry(12)->members.size());
    EXPECT_TRUE(m_sw->m_bp_protection.at(waiterBp).synced);
    ASSERT_EQ(1u, m_sw->m_bp_protection.at(waiterBp).left_out.size());
    EXPECT_EQ(4790, m_sw->m_bp_protection.at(waiterBp).left_out.begin()->dst_port);

    EXPECT_FALSE(tunnelUp("10.0.0.2"));
    EXPECT_FALSE(tunnelUp("10.0.0.3"));
    EXPECT_EQ(1u, vppMock().activeVxlanTunnels.count("10.0.0.1|10.0.0.2|4790|4790|1000"));
    EXPECT_EQ(1u, vppMock().activeVxlanTunnels.count("10.0.0.1|10.0.0.3|4790|4790|1000"));
}

/*
 * A route next hop that shares the owner's decap at the old VXLAN port keeps
 * it there, but the owner still takes the tunnel at the new port first. Its
 * last protection path at the old port wakes the bridge port it held off,
 * which then waits for the new port's tunnel, and takes it when the owner's
 * protection goes.
 */
TEST_F(SwitchVppBridgePortProtectionVpp, OwnerKeepsItsTunnelSharedWithARouteNexthopAcrossAVxlanPortChange)
{
    createEncapMapEntry(m_vrB, 1000);
    ASSERT_EQ(SAI_STATUS_SUCCESS, createDecapMapEntry(m_vrB, 1000));

    auto bare = [this](const std::string& name, const std::string& alias, uint32_t lane) {
        auto port = registerPort(name, alias, lane);
        auto id = m_mgr->allocateNewObjectId(SAI_OBJECT_TYPE_BRIDGE_PORT, m_switchId);
        auto attrs = bridgePortAttrs(port);

        EXPECT_EQ(SAI_STATUS_SUCCESS, m_sw->create_internal(SAI_OBJECT_TYPE_BRIDGE_PORT, sid(id), m_switchId,
                    static_cast<uint32_t>(attrs.size()), attrs.data()));

        return id;
    };

    // the waiter re-syncs first
    auto waiterBp = bare("bobm3", "Ethernet12", 12);
    auto ownerBp = bare("bobm2", "Ethernet8", 8);

    ASSERT_LT(waiterBp, ownerBp);

    addVlanMember(createRoutedVlan(m_vrB, 200), ownerBp);

    auto shared = createProtectionNexthop("10.0.0.2");
    auto owner = createGroup();

    addGroupMember(owner, shared);

    ASSERT_EQ(SAI_STATUS_SUCCESS, setGroup(owner, ownerBp));
    ASSERT_NE(nullptr, vppEntry(8));
    ASSERT_EQ(1u, vppEntry(8)->members.size());

    // a route next hop in the owner's VRF shares the tunnel and its decap
    auto otherMap = createMap(SAI_TUNNEL_MAP_TYPE_VIRTUAL_ROUTER_ID_TO_VNI);

    createEncapMapEntry(m_vrB, 1000, otherMap);

    sai_object_id_t routeNh;

    ASSERT_EQ(SAI_STATUS_SUCCESS, createNexthop(1000, routeNh, REMOTE_ROUTER_MAC, createTunnelWithEncapMap(otherMap)));
    ASSERT_EQ(1u, vppMock().activeVxlanTunnels.count("10.0.0.1|10.0.0.2|4789|4789|1000"));

    auto waiter = createGroup();

    addGroupMember(waiter, createProtectionNexthop("10.0.0.3"));
    addGroupMember(waiter, shared);

    ASSERT_EQ(SAI_STATUS_SUCCESS, setGroup(waiter, waiterBp));

    addVlanMember(createRoutedVlan(m_vrA, 300), waiterBp);
    ASSERT_NE(nullptr, vppEntry(12));
    ASSERT_EQ(1u, vppEntry(12)->members.size());
    ASSERT_EQ(1u, m_sw->m_bp_protection.at(waiterBp).left_out.size());

    sai_attribute_t vxlanPort;

    vxlanPort.id = SAI_SWITCH_ATTR_VXLAN_DEFAULT_PORT;
    vxlanPort.value.u16 = 4790;
    ASSERT_EQ(SAI_STATUS_SUCCESS, m_sw->set(SAI_OBJECT_TYPE_SWITCH, sai_serialize_object_id(m_switchId), &vxlanPort));

    ASSERT_NE(nullptr, vppEntry(8));
    EXPECT_EQ(1u, vppEntry(8)->members.size());
    EXPECT_TRUE(m_sw->m_bp_protection.at(ownerBp).left_out.empty());

    ASSERT_NE(nullptr, vppEntry(12));
    EXPECT_EQ(1u, vppEntry(12)->members.size());
    ASSERT_EQ(1u, m_sw->m_bp_protection.at(waiterBp).left_out.size());
    EXPECT_EQ(4790, m_sw->m_bp_protection.at(waiterBp).left_out.begin()->dst_port);

    // the route next hop keeps the old port's tunnel
    EXPECT_EQ(1u, vppMock().activeVxlanTunnels.count("10.0.0.1|10.0.0.2|4789|4789|1000"));
    EXPECT_EQ(1u, vppMock().activeVxlanTunnels.count("10.0.0.1|10.0.0.2|4790|4790|1000"));

    // the owner's protection goes, and frees the new port's decap
    ASSERT_EQ(SAI_STATUS_SUCCESS, setGroup(SAI_NULL_OBJECT_ID, ownerBp));
    ASSERT_NE(nullptr, vppEntry(12));
    EXPECT_EQ(2u, vppEntry(12)->members.size());
    EXPECT_TRUE(m_sw->m_bp_protection.at(waiterBp).left_out.empty());
}

/*
 * A group without room waits for one of its members to be left out. The
 * tunnels it would take are those of the VXLAN port at the time, so after the
 * port changes, a tunnel of the new port that goes into another VRF wakes it.
 */
TEST_F(SwitchVppBridgePortProtectionVpp, GroupWithoutRoomWakesOnATunnelOfTheNewPort)
{
    createEncapMapEntry(m_vrB, 1000);
    ASSERT_EQ(SAI_STATUS_SUCCESS, createDecapMapEntry(m_vrB, 1000));

    auto port = registerPort("bobm2", "Ethernet8", 8);
    auto bp = m_mgr->allocateNewObjectId(SAI_OBJECT_TYPE_BRIDGE_PORT, m_switchId);
    auto battrs = bridgePortAttrs(port);

    ASSERT_EQ(SAI_STATUS_SUCCESS, m_sw->create_internal(SAI_OBJECT_TYPE_BRIDGE_PORT, sid(bp), m_switchId,
                static_cast<uint32_t>(battrs.size()), battrs.data()));

    auto mixed = createGroup();
    auto nh = createProtectionNexthop("10.0.0.3");
    auto other = createProtectionNexthop("10.0.0.2");
    const int half = VPP_L2_PROTECTION_MAX_MEMBERS / 2;

    for (int i = 0; i < half; i++)
    {
        addGroupMember(mixed, nh);
    }

    addGroupMember(mixed, other);

    ASSERT_EQ(SAI_STATUS_SUCCESS, setGroup(mixed, bp));

    addVlanMember(createRoutedVlan(m_vrB, 200), bp);
    ASSERT_NE(nullptr, vppEntry(8));
    ASSERT_EQ(static_cast<size_t>(half + 1), vppEntry(8)->members.size());

    // a bridge port in a VRF of the default VRF's VNI, with no group yet
    ASSERT_EQ(0, m_sw->vpp_add_ip_vrf(m_defaultVr, 0));
    createEncapMapEntry(m_defaultVr, 3000);
    ASSERT_EQ(SAI_STATUS_SUCCESS, createDecapMapEntry(m_defaultVr, 3000));

    auto vrC = createVr();

    createEncapMapEntry(vrC, 3000);
    ASSERT_EQ(SAI_STATUS_SUCCESS, createDecapMapEntry(vrC, 3000));

    auto third = registerPort("bobm3", "Ethernet12", 12);
    auto bp3 = m_mgr->allocateNewObjectId(SAI_OBJECT_TYPE_BRIDGE_PORT, m_switchId);
    auto attrs3 = bridgePortAttrs(third);

    ASSERT_EQ(SAI_STATUS_SUCCESS, m_sw->create_internal(SAI_OBJECT_TYPE_BRIDGE_PORT, sid(bp3), m_switchId,
                static_cast<uint32_t>(attrs3.size()), attrs3.data()));

    addVlanMember(createRoutedVlan(vrC, 300), bp3);

    auto own = createGroup();

    addGroupMember(own, nh);

    // the default VRF doubles the first group's members, past the limit
    addVlanMember(createVlan(600), bp);
    EXPECT_EQ(static_cast<size_t>(half + 1), vppEntry(8)->members.size());
    ASSERT_FALSE(m_sw->m_bp_protection.at(bp).no_room.empty());

    sai_attribute_t vxlanPort;

    vxlanPort.id = SAI_SWITCH_ATTR_VXLAN_DEFAULT_PORT;
    vxlanPort.value.u16 = 4790;
    ASSERT_EQ(SAI_STATUS_SUCCESS, m_sw->set(SAI_OBJECT_TYPE_SWITCH, sai_serialize_object_id(m_switchId), &vxlanPort));
    EXPECT_EQ(static_cast<size_t>(half + 1), vppEntry(8)->members.size());
    EXPECT_FALSE(m_sw->m_bp_protection.at(bp).no_room.empty());

    // the second bridge port takes the decap of the group's 512 members in
    // the default VRF, through a tunnel of the new port
    ASSERT_EQ(SAI_STATUS_SUCCESS, setGroup(own, bp3));
    ASSERT_NE(nullptr, vppEntry(12));
    EXPECT_EQ(1u, vppEntry(12)->members.size());
    EXPECT_EQ(1u, vppMock().activeVxlanTunnels.count("10.0.0.1|10.0.0.3|4790|4790|3000"));

    // the group wakes, and fits with them left out
    ASSERT_NE(nullptr, vppEntry(8));
    EXPECT_EQ(static_cast<size_t>(half + 2), vppEntry(8)->members.size());
    EXPECT_TRUE(m_sw->m_bp_protection.at(bp).synced);
    EXPECT_TRUE(m_sw->m_bp_protection.at(bp).no_room.empty());
    EXPECT_EQ(1u, m_sw->m_bp_protection.at(bp).left_out.size());
}

/*
 * The syncs a cleanup wakes at its end can themselves make room for another
 * group: a retried release frees a decap, which wakes the group that left
 * its tunnel out; that group takes it into its own VRF, which leaves out the
 * members of a group without room. That one wakes in the same cleanup.
 */
TEST_F(SwitchVppBridgePortProtectionVpp, WokenSyncThatTakesATunnelWakesAGroupWithoutRoom)
{
    createEncapMapEntry(m_vrB, 1000);
    ASSERT_EQ(SAI_STATUS_SUCCESS, createDecapMapEntry(m_vrB, 1000));

    auto bare = [this](const std::string& name, const std::string& alias, uint32_t lane) {
        auto port = registerPort(name, alias, lane);
        auto id = m_mgr->allocateNewObjectId(SAI_OBJECT_TYPE_BRIDGE_PORT, m_switchId);
        auto attrs = bridgePortAttrs(port);

        EXPECT_EQ(SAI_STATUS_SUCCESS, m_sw->create_internal(SAI_OBJECT_TYPE_BRIDGE_PORT, sid(id), m_switchId,
                    static_cast<uint32_t>(attrs.size()), attrs.data()));

        return id;
    };

    // a group of 513 members in VRF B
    auto bp = bare("bobm2", "Ethernet8", 8);
    auto mixed = createGroup();
    auto nh = createProtectionNexthop("10.0.0.3");
    auto other = createProtectionNexthop("10.0.0.2");
    const int half = VPP_L2_PROTECTION_MAX_MEMBERS / 2;

    for (int i = 0; i < half; i++)
    {
        addGroupMember(mixed, nh);
    }

    addGroupMember(mixed, other);

    ASSERT_EQ(SAI_STATUS_SUCCESS, setGroup(mixed, bp));

    addVlanMember(createRoutedVlan(m_vrB, 200), bp);
    ASSERT_NE(nullptr, vppEntry(8));
    ASSERT_EQ(static_cast<size_t>(half + 1), vppEntry(8)->members.size());

    ASSERT_EQ(0, m_sw->vpp_add_ip_vrf(m_defaultVr, 0));
    createEncapMapEntry(m_defaultVr, 3000);
    ASSERT_EQ(SAI_STATUS_SUCCESS, createDecapMapEntry(m_defaultVr, 3000));

    auto vrC = createVr();

    createEncapMapEntry(vrC, 3000);
    ASSERT_EQ(SAI_STATUS_SUCCESS, createDecapMapEntry(vrC, 3000));

    // a bridge port in the default VRF takes the tunnel of the next hop there
    auto holder = bare("bobm4", "Ethernet16", 16);
    auto single = createGroup();

    addGroupMember(single, nh);

    ASSERT_EQ(SAI_STATUS_SUCCESS, setGroup(single, holder));
    ASSERT_NE(nullptr, vppEntry(16));
    ASSERT_TRUE(tunnelUp("10.0.0.3", 3000));

    // one in VRF C leaves it out, and keeps another
    auto waiter = bare("bobm3", "Ethernet12", 12);
    auto pair = createGroup();

    addGroupMember(pair, nh);
    addGroupMember(pair, createProtectionNexthop("10.0.0.4"));

    ASSERT_EQ(SAI_STATUS_SUCCESS, setGroup(pair, waiter));

    addVlanMember(createRoutedVlan(vrC, 300), waiter);
    ASSERT_NE(nullptr, vppEntry(12));
    ASSERT_EQ(1u, vppEntry(12)->members.size());
    ASSERT_EQ(1u, m_sw->m_bp_protection.at(waiter).left_out.size());

    // the default VRF has no room for the first group's members
    addVlanMember(createVlan(600), bp);
    EXPECT_EQ(static_cast<size_t>(half + 1), vppEntry(8)->members.size());
    ASSERT_FALSE(m_sw->m_bp_protection.at(bp).no_room.empty());

    // VPP keeps the tunnel when the default VRF's bridge port lets it go
    vppMock().vxlanTunnelDelFailKeys.insert("10.0.0.1|10.0.0.3|3000");

    ASSERT_EQ(SAI_STATUS_SUCCESS, setGroup(SAI_NULL_OBJECT_ID, holder));
    EXPECT_EQ(nullptr, vppEntry(16));
    EXPECT_EQ(1u, m_sw->m_bp_protection_unreleased.size());
    EXPECT_EQ(1u, vppEntry(12)->members.size());
    EXPECT_EQ(static_cast<size_t>(half + 1), vppEntry(8)->members.size());

    vppMock().vxlanTunnelDelFailKeys.clear();

    // the next request retries the release: the bridge port in VRF C takes
    // the tunnel, and the group without room wakes and fits
    ASSERT_EQ(SAI_STATUS_SUCCESS, createUnrelatedVlan(900));
    EXPECT_TRUE(m_sw->m_bp_protection_unreleased.empty());
    EXPECT_EQ(2u, vppEntry(12)->members.size());
    EXPECT_TRUE(m_sw->m_bp_protection.at(waiter).left_out.empty());
    ASSERT_NE(nullptr, vppEntry(8));
    EXPECT_EQ(static_cast<size_t>(half + 2), vppEntry(8)->members.size());
    EXPECT_TRUE(m_sw->m_bp_protection.at(bp).synced);
    EXPECT_TRUE(m_sw->m_bp_protection.at(bp).no_room.empty());
}

/*
 * A bridge port in no routed VLAN is protected in the default VRF, here with
 * an L3VNI of its own. Removing the bridge port removes its protection and
 * tunnels, unless VPP refuses, in which case the bridge port stays.
 */
TEST_F(SwitchVppBridgePortProtectionVpp, DefaultVrfAndBridgePortRemove)
{
    // the first routed interface in the default VR registers its table 0
    ASSERT_EQ(0, m_sw->vpp_add_ip_vrf(m_defaultVr, 0));
    createEncapMapEntry(m_defaultVr, 3000);
    ASSERT_EQ(SAI_STATUS_SUCCESS, createDecapMapEntry(m_defaultVr, 3000));

    auto group = createGroup();

    addGroupMember(group, createProtectionNexthop("10.0.0.2"));

    ASSERT_EQ(SAI_STATUS_SUCCESS, setGroup(group));
    EXPECT_TRUE(tunnelUp("10.0.0.2", 1000));
    EXPECT_FALSE(tunnelUp("10.0.0.2", 3000));

    ASSERT_EQ(SAI_STATUS_SUCCESS, m_sw->remove(SAI_OBJECT_TYPE_VLAN_MEMBER, sid(m_member)));
    EXPECT_FALSE(tunnelUp("10.0.0.2", 1000));
    EXPECT_TRUE(tunnelUp("10.0.0.2", 3000));
    ASSERT_NE(nullptr, vppEntry());
    ASSERT_EQ(1u, vppEntry()->members.size());
    EXPECT_EQ(tunnelIndex("10.0.0.2", 3000), vppEntry()->members[0].tunnel);
    EXPECT_EQ(macOf(SWITCH_MAC), vppEntry()->members[0].srcMac);

    // A VLAN RIF of the VRF lends its MAC as the L3VNI's, until a route
    // through it shows it is a subnet's
    const uint8_t sviMac[6] = { 0x02, 0xaa, 0xbb, 0xcc, 0xdd, 0x04 };
    sai_object_id_t svi = SAI_NULL_OBJECT_ID;

    ASSERT_EQ(SAI_STATUS_SUCCESS, createVlanRif(m_defaultVr, 400, sviMac, &svi));
    EXPECT_EQ(macOf(sviMac), vppEntry()->members[0].srcMac);

    auto route = createIpv4Route(m_defaultVr, "10.4.0.0", "255.255.255.0", svi);

    EXPECT_EQ(macOf(SWITCH_MAC), vppEntry()->members[0].srcMac);
    ASSERT_EQ(SAI_STATUS_SUCCESS, m_sw->remove(SAI_OBJECT_TYPE_ROUTE_ENTRY, route));
    EXPECT_EQ(macOf(sviMac), vppEntry()->members[0].srcMac);

    vppMock().l2ProtDelResult = -EIO;

    EXPECT_EQ(SAI_STATUS_FAILURE, m_sw->remove(SAI_OBJECT_TYPE_BRIDGE_PORT, sid(m_bp)));
    EXPECT_EQ(1u, m_sw->m_objectHash.at(SAI_OBJECT_TYPE_BRIDGE_PORT).count(sid(m_bp)));
    EXPECT_NE(nullptr, vppEntry());
    EXPECT_TRUE(tunnelUp("10.0.0.2", 3000));

    vppMock().l2ProtDelResult = 0;

    ASSERT_EQ(SAI_STATUS_SUCCESS, m_sw->remove(SAI_OBJECT_TYPE_BRIDGE_PORT, sid(m_bp)));
    EXPECT_EQ(0u, m_sw->m_objectHash.at(SAI_OBJECT_TYPE_BRIDGE_PORT).count(sid(m_bp)));
    EXPECT_EQ(nullptr, vppEntry());
    EXPECT_FALSE(tunnelUp("10.0.0.2", 3000));
    EXPECT_TRUE(m_sw->m_bp_protection.empty());
}

/*
 * VPP can apply a push whose reply then times out. The SAI change is refused
 * all the same, and the path SAI keeps is pushed back, so VPP ends on it.
 * While that push fails too, VPP may hold the path SAI says it left: the next
 * push of the path kept is made even though it matches.
 */
TEST_F(SwitchVppBridgePortProtectionVpp, PushVppAppliedButFailedIsRedone)
{
    auto group = createGroup();

    addGroupMember(group, createProtectionNexthop("10.0.0.2"));

    ASSERT_EQ(SAI_STATUS_SUCCESS, setGroup(group));
    ASSERT_NE(nullptr, vppEntry());
    EXPECT_FALSE(vppEntry()->active);

    auto sets = vppMock().l2ProtSetCalls;

    vppMock().l2ProtSetScript = { { -99, true } };

    EXPECT_EQ(SAI_STATUS_FAILURE, setSwitchover());
    EXPECT_EQ(SAI_BRIDGE_PORT_PROTECTION_STATE_PRIMARY, state());
    EXPECT_EQ(sets + 2, vppMock().l2ProtSetCalls);
    ASSERT_NE(nullptr, vppEntry());
    EXPECT_FALSE(vppEntry()->active);
    EXPECT_TRUE(m_sw->m_bp_protection.at(m_bp).synced);

    // VPP applies the switchover without replying, and refuses both the push
    // back and its retry after the request
    vppMock().l2ProtSetScript = { { -99, true }, { -99, false }, { -99, false } };

    EXPECT_EQ(SAI_STATUS_FAILURE, setSwitchover());
    EXPECT_EQ(SAI_BRIDGE_PORT_PROTECTION_STATE_PRIMARY, state());
    EXPECT_EQ(sets + 5, vppMock().l2ProtSetCalls);
    ASSERT_NE(nullptr, vppEntry());
    EXPECT_TRUE(vppEntry()->active);
    EXPECT_FALSE(m_sw->m_bp_protection.at(m_bp).synced);

    // the retry before the next request makes the push; the set itself,
    // which changes nothing, pushes nothing more
    ASSERT_EQ(SAI_STATUS_SUCCESS, setAdminMode(SAI_BRIDGE_PORT_PROTECTION_ADMIN_MODE_PRIMARY));
    EXPECT_EQ(sets + 6, vppMock().l2ProtSetCalls);
    ASSERT_NE(nullptr, vppEntry());
    EXPECT_FALSE(vppEntry()->active);
    EXPECT_TRUE(m_sw->m_bp_protection.at(m_bp).synced);
    EXPECT_EQ(SAI_BRIDGE_PORT_PROTECTION_STATE_PRIMARY, state());
}

/*
 * After a failed push, and a failed push back of what SAI kept, a resync that
 * finds SAI as it was pushes it again, and one after that, with VPP in step,
 * pushes nothing.
 */
TEST_F(SwitchVppBridgePortProtectionVpp, ResyncRepushesAfterAFailedPush)
{
    auto group = createGroup();

    addGroupMember(group, createProtectionNexthop("10.0.0.2"));

    ASSERT_EQ(SAI_STATUS_SUCCESS, setGroup(group));

    // the retry after the request fails too
    vppMock().l2ProtSetScript = { { -99, true }, { -99, false }, { -99, false } };

    EXPECT_EQ(SAI_STATUS_FAILURE, setAdminMode(SAI_BRIDGE_PORT_PROTECTION_ADMIN_MODE_PROTECTION));
    EXPECT_TRUE(vppMock().l2ProtSetScript.empty());
    EXPECT_EQ(SAI_BRIDGE_PORT_PROTECTION_STATE_PRIMARY, state());
    ASSERT_NE(nullptr, vppEntry());
    EXPECT_TRUE(vppEntry()->active);
    EXPECT_FALSE(m_sw->m_bp_protection.at(m_bp).synced);

    auto sets = vppMock().l2ProtSetCalls;

    EXPECT_EQ(SAI_STATUS_SUCCESS, m_sw->resyncBridgePortProtections());
    EXPECT_EQ(sets + 1, vppMock().l2ProtSetCalls);
    ASSERT_NE(nullptr, vppEntry());
    EXPECT_FALSE(vppEntry()->active);
    EXPECT_TRUE(m_sw->m_bp_protection.at(m_bp).synced);

    EXPECT_EQ(SAI_STATUS_SUCCESS, m_sw->resyncBridgePortProtections());
    EXPECT_EQ(sets + 1, vppMock().l2ProtSetCalls);
}

/*
 * A group replaced by one whose push fails, though VPP may have applied it,
 * is pushed back, and the new group's tunnels go. If VPP doesn't take the old
 * group back either, the new group's tunnels stay, as VPP may still use them,
 * until a sync puts VPP in step.
 */
TEST_F(SwitchVppBridgePortProtectionVpp, FailedGroupReplacementPushesTheOldGroupBack)
{
    auto groupA = createGroup();

    addGroupMember(groupA, createProtectionNexthop("10.0.0.2"));

    auto groupB = createGroup();

    addGroupMember(groupB, createProtectionNexthop("10.0.0.3"));

    ASSERT_EQ(SAI_STATUS_SUCCESS, setGroup(groupA));

    ASSERT_NE(nullptr, vppEntry());
    const auto before = vppEntry()->members;
    auto sets = vppMock().l2ProtSetCalls;

    vppMock().l2ProtSetScript = { { -99, true } };

    EXPECT_EQ(SAI_STATUS_FAILURE, setGroup(groupB));
    EXPECT_EQ(groupA, bridgePortAttr(SAI_BRIDGE_PORT_ATTR_BRIDGE_PORT_PROTECTION_NEXT_HOP_GROUP_ID).oid);
    EXPECT_EQ(sets + 2, vppMock().l2ProtSetCalls);
    ASSERT_NE(nullptr, vppEntry());
    EXPECT_EQ(before, vppEntry()->members);
    EXPECT_TRUE(m_sw->m_bp_protection.at(m_bp).synced);
    EXPECT_TRUE(tunnelUp("10.0.0.2"));
    EXPECT_FALSE(tunnelUp("10.0.0.3"));

    // VPP refuses the old group back, and its retry after the request
    vppMock().l2ProtSetScript = { { -99, true }, { -99, false }, { -99, false } };

    EXPECT_EQ(SAI_STATUS_FAILURE, setGroup(groupB));
    EXPECT_EQ(sets + 5, vppMock().l2ProtSetCalls);
    ASSERT_NE(nullptr, vppEntry());
    ASSERT_EQ(1u, vppEntry()->members.size());
    EXPECT_EQ(memberTo("10.0.0.3"), vppEntry()->members[0]);
    EXPECT_FALSE(m_sw->m_bp_protection.at(m_bp).synced);
    EXPECT_TRUE(tunnelUp("10.0.0.2"));
    EXPECT_TRUE(tunnelUp("10.0.0.3"));

    EXPECT_EQ(SAI_STATUS_SUCCESS, m_sw->resyncBridgePortProtections());
    EXPECT_EQ(sets + 6, vppMock().l2ProtSetCalls);
    ASSERT_NE(nullptr, vppEntry());
    EXPECT_EQ(before, vppEntry()->members);
    EXPECT_TRUE(m_sw->m_bp_protection.at(m_bp).synced);
    EXPECT_TRUE(tunnelUp("10.0.0.2"));
    EXPECT_FALSE(tunnelUp("10.0.0.3"));

    ASSERT_EQ(SAI_STATUS_SUCCESS, setGroup(SAI_NULL_OBJECT_ID));
    EXPECT_EQ(nullptr, vppEntry());
    EXPECT_FALSE(tunnelUp("10.0.0.2"));
}

/*
 * Syncs that keep failing while VPP may hold what they pushed keep one
 * reference to each tunnel the entry kept or a push used, however many
 * fail; the first sync VPP takes lets the unused ones go.
 */
TEST_F(SwitchVppBridgePortProtectionVpp, FailingSyncsHoldOneReferencePerTunnel)
{
    auto groupA = createGroup();

    addGroupMember(groupA, createProtectionNexthop("10.0.0.2"));

    auto groupB = createGroup();

    addGroupMember(groupB, createProtectionNexthop("10.0.0.3"));

    ASSERT_EQ(SAI_STATUS_SUCCESS, setGroup(groupA));
    ASSERT_EQ(1u, m_sw->m_bp_protection.at(m_bp).held.size());

    // VPP applies group B without replying, then refuses every push
    vppMock().l2ProtSetScript = { { -99, true } };
    vppMock().l2ProtSetResult = -99;

    EXPECT_EQ(SAI_STATUS_FAILURE, setGroup(groupB));
    ASSERT_FALSE(m_sw->m_bp_protection.at(m_bp).synced);
    EXPECT_EQ(2u, m_sw->m_bp_protection.at(m_bp).held.size());

    for (int i = 0; i < 3; i++)
    {
        EXPECT_EQ(SAI_STATUS_FAILURE, m_sw->resyncBridgePortProtections());
    }

    EXPECT_EQ(2u, m_sw->m_bp_protection.at(m_bp).held.size());
    EXPECT_TRUE(tunnelUp("10.0.0.2"));
    EXPECT_TRUE(tunnelUp("10.0.0.3"));

    vppMock().l2ProtSetResult = 0;

    EXPECT_EQ(SAI_STATUS_SUCCESS, m_sw->resyncBridgePortProtections());
    EXPECT_TRUE(m_sw->m_bp_protection.at(m_bp).synced);
    EXPECT_EQ(1u, m_sw->m_bp_protection.at(m_bp).held.size());
    EXPECT_TRUE(tunnelUp("10.0.0.2"));
    EXPECT_FALSE(tunnelUp("10.0.0.3"));

    ASSERT_EQ(SAI_STATUS_SUCCESS, setGroup(SAI_NULL_OBJECT_ID));
    EXPECT_FALSE(tunnelUp("10.0.0.2"));
}

/*
 * A failed set after a refused move to another VRF, which leaves the entry
 * kept out of step with the old VRF's members, syncs the group put back: VPP
 * gets that group's member in the port's new VRF.
 */
TEST_F(SwitchVppBridgePortProtectionVpp, FailedGroupReplacementSyncsTheGroupPutBackInTheNewVrf)
{
    ASSERT_EQ(0, m_sw->vpp_add_ip_vrf(m_defaultVr, 0));
    createEncapMapEntry(m_defaultVr, 3000);
    ASSERT_EQ(SAI_STATUS_SUCCESS, createDecapMapEntry(m_defaultVr, 3000));
    ASSERT_EQ(SAI_STATUS_SUCCESS, m_sw->remove(SAI_OBJECT_TYPE_VLAN_MEMBER, sid(m_member)));

    auto vlan = createVlan(500);
    auto svi = createSvi(m_vrA, vlan);

    addVlanMember(vlan, m_bp);

    auto groupA = createGroup();

    addGroupMember(groupA, createProtectionNexthop("10.0.0.2"));

    auto groupB = createGroup();

    addGroupMember(groupB, createProtectionNexthop("10.0.0.3"));

    ASSERT_EQ(SAI_STATUS_SUCCESS, setGroup(groupA));
    ASSERT_EQ(SAI_STATUS_SUCCESS, setSwitchover());
    ASSERT_NE(nullptr, vppEntry());
    ASSERT_EQ(1u, vppEntry()->members.size());
    EXPECT_EQ(tunnelIndex("10.0.0.2", 1000), vppEntry()->members[0].tunnel);

    // the SVI goes, taking the port into the default VRF; VPP refuses the
    // member there
    vppMock().l2ProtSetScript = { { -EIO, false } };

    ASSERT_EQ(SAI_STATUS_SUCCESS, m_sw->remove(SAI_OBJECT_TYPE_ROUTER_INTERFACE, sid(svi)));

    EXPECT_TRUE(vppMock().l2ProtSetScript.empty());
    ASSERT_NE(nullptr, vppEntry());
    ASSERT_EQ(1u, vppEntry()->members.size());
    EXPECT_EQ(tunnelIndex("10.0.0.2", 1000), vppEntry()->members[0].tunnel);
    EXPECT_FALSE(m_sw->m_bp_protection.at(m_bp).synced);

    // group B fails ahead of its push, which takes the members of the entry kept
    vppMock().vxlanTunnelAddFailures = 1;

    EXPECT_NE(SAI_STATUS_SUCCESS, setGroup(groupB));

    EXPECT_EQ(0u, vppMock().vxlanTunnelAddFailures);
    ASSERT_NE(nullptr, vppEntry());
    EXPECT_TRUE(vppEntry()->active);
    ASSERT_EQ(1u, vppEntry()->members.size());
    EXPECT_EQ(tunnelIndex("10.0.0.2", 3000), vppEntry()->members[0].tunnel);
    EXPECT_TRUE(m_sw->m_bp_protection.at(m_bp).synced);
    EXPECT_FALSE(tunnelUp("10.0.0.2", 1000));
    EXPECT_FALSE(tunnelUp("10.0.0.3", 3000));
}

/*
 * A failed set that pushes the placeholder a lost first push left still syncs
 * what it put back: with no group, the entry VPP holds goes.
 */
TEST_F(SwitchVppBridgePortProtectionVpp, FailedRetryDeletesThePlaceholderItPushed)
{
    auto group = createGroup();

    addGroupMember(group, createProtectionNexthop("10.0.0.2"));

    // VPP applies the first push without replying, and refuses the delete
    // as the group goes back to none
    vppMock().l2ProtSetScript = { { -99, true } };
    vppMock().l2ProtDelResult = -EIO;

    EXPECT_NE(SAI_STATUS_SUCCESS, setGroup(group));

    EXPECT_TRUE(vppMock().l2ProtSetScript.empty());
    EXPECT_NE(nullptr, vppEntry());
    ASSERT_EQ(1u, m_sw->m_bp_protection.count(m_bp));
    EXPECT_FALSE(m_sw->m_bp_protection.at(m_bp).synced);

    // VPP refuses the retry, then takes the placeholder
    vppMock().l2ProtDelResult = 0;
    vppMock().l2ProtSetScript = { { -EIO, false } };

    EXPECT_NE(SAI_STATUS_SUCCESS, setGroup(group));

    EXPECT_TRUE(vppMock().l2ProtSetScript.empty());
    EXPECT_EQ(nullptr, vppEntry());
    EXPECT_EQ(0u, m_sw->m_bp_protection.count(m_bp));
}

/*
 * Removing the group after a failed move to the port's new VPP interface,
 * whose delete failed too, deletes the push VPP may hold there as well as
 * the entry on the interface it was last pushed on.
 */
TEST_F(SwitchVppBridgePortProtectionVpp, RemovalAfterAFailedMoveDeletesThePushOnTheNewInterface)
{
    auto groupA = createGroup();

    addGroupMember(groupA, createProtectionNexthop("10.0.0.2"));

    auto groupB = createGroup();

    addGroupMember(groupB, createProtectionNexthop("10.0.0.3"));

    ASSERT_EQ(SAI_STATUS_SUCCESS, setGroup(groupA));
    ASSERT_NE(nullptr, vppEntry());

    const uint32_t moved = PORT_SW_IF_INDEX + 100;

    // VPP applies group B on the new interface without replying, then
    // refuses every push and delete
    vppMock().swIfIndexByName["bobm1"] = moved;
    vppMock().l2ProtSetScript = { { -99, true } };
    vppMock().l2ProtSetResult = -99;
    vppMock().l2ProtDelResult = -99;

    EXPECT_EQ(SAI_STATUS_FAILURE, setGroup(groupB));
    ASSERT_NE(nullptr, vppEntry(moved));
    ASSERT_NE(nullptr, vppEntry());
    ASSERT_FALSE(m_sw->m_bp_protection.at(m_bp).synced);

    // the retry queued is dropped, for the removal to find VPP as the
    // failures left it
    m_sw->m_bp_protection_resync_pending.clear();
    vppMock().l2ProtSetResult = 0;
    vppMock().l2ProtDelResult = 0;

    ASSERT_EQ(SAI_STATUS_SUCCESS, setGroup(SAI_NULL_OBJECT_ID));
    EXPECT_EQ(nullptr, vppEntry(moved));
    EXPECT_EQ(nullptr, vppEntry());
    EXPECT_EQ(0u, m_sw->m_bp_protection.count(m_bp));
    EXPECT_TRUE(m_sw->m_bp_protection_holders.empty());
    EXPECT_FALSE(tunnelUp("10.0.0.2"));
    EXPECT_FALSE(tunnelUp("10.0.0.3"));
}

/*
 * Of two bridge ports on one port whose moves to the port's new VPP
 * interface VPP applied but failed, with the deletes after them failing
 * too, removing one deletes nothing VPP may hold for the other there: it
 * syncs the other in its place.
 */
TEST_F(SwitchVppBridgePortProtectionVpp, RemovalAfterFailedMovesKeepsTheOthersPushOnTheNewInterface)
{
    auto groupA = createGroup();

    addGroupMember(groupA, createProtectionNexthop("10.0.0.2"));

    auto groupB = createGroup();

    addGroupMember(groupB, createProtectionNexthop("10.0.0.3"));

    auto port = registerPort("bobm2", "Ethernet8", 8);

    auto create = [&](sai_object_id_t& bp) {
        bp = m_mgr->allocateNewObjectId(SAI_OBJECT_TYPE_BRIDGE_PORT, m_switchId);
        auto battrs = bridgePortAttrs(port);

        battrs.emplace_back();
        battrs.back().id = SAI_BRIDGE_PORT_ATTR_BRIDGE_PORT_PROTECTION_NEXT_HOP_GROUP_ID;
        battrs.back().value.oid = groupA;

        return m_sw->create(SAI_OBJECT_TYPE_BRIDGE_PORT, sid(bp), m_switchId,
                static_cast<uint32_t>(battrs.size()), battrs.data());
    };

    auto setGroupOf = [&](sai_object_id_t bp, sai_object_id_t group) {
        sai_attribute_t attr;

        attr.id = SAI_BRIDGE_PORT_ATTR_BRIDGE_PORT_PROTECTION_NEXT_HOP_GROUP_ID;
        attr.value.oid = group;

        return m_sw->set(SAI_OBJECT_TYPE_BRIDGE_PORT, sid(bp), &attr);
    };

    sai_object_id_t first;
    sai_object_id_t last;

    ASSERT_EQ(SAI_STATUS_SUCCESS, create(first));
    ASSERT_EQ(SAI_STATUS_SUCCESS, create(last));

    const uint32_t moved = 8 + 100;

    // VPP applies each move without replying, then refuses every push and
    // delete; the retries queued are dropped, for what follows to find VPP
    // as the failures left it
    vppMock().swIfIndexByName["bobm2"] = moved;
    vppMock().l2ProtSetResult = -99;
    vppMock().l2ProtDelResult = -99;

    vppMock().l2ProtSetScript = { { -99, true } };
    EXPECT_EQ(SAI_STATUS_FAILURE, setGroupOf(first, groupB));
    m_sw->m_bp_protection_resync_pending.clear();

    vppMock().l2ProtSetScript = { { -99, true } };
    EXPECT_EQ(SAI_STATUS_FAILURE, setGroupOf(last, groupB));
    m_sw->m_bp_protection_resync_pending.clear();
    vppMock().l2ProtSetResult = 0;

    ASSERT_NE(nullptr, vppEntry(moved));
    ASSERT_EQ(8u, m_sw->m_bp_protection.at(first).sw_if_index);
    ASSERT_EQ(8u, m_sw->m_bp_protection.at(last).sw_if_index);
    ASSERT_EQ(1u, m_sw->m_bp_protection_holders.at(moved).count(first));
    ASSERT_EQ(1u, m_sw->m_bp_protection_holders.at(moved).count(last));

    vppMock().l2ProtDelResult = 0;

    ASSERT_EQ(SAI_STATUS_SUCCESS, m_sw->remove(SAI_OBJECT_TYPE_BRIDGE_PORT, sid(first)));
    EXPECT_EQ(0u, m_sw->m_bp_protection.count(first));
    EXPECT_NE(nullptr, vppEntry(moved));
    EXPECT_TRUE(m_sw->m_bp_protection.at(last).synced);
    EXPECT_EQ(moved, m_sw->m_bp_protection.at(last).sw_if_index);
    EXPECT_EQ(nullptr, vppEntry(8));
}

/*
 * After the same failed moves, the sync of the other bridge port onto a
 * third VPP interface of the port deletes the push VPP may hold on the
 * second, which neither uses now.
 */
TEST_F(SwitchVppBridgePortProtectionVpp, SyncAfterFailedMovesDeletesThePushTheyLeftBehind)
{
    auto groupA = createGroup();
    auto groupB = createGroup();
    auto port = registerPort("bobm2", "Ethernet8", 8);

    auto create = [&](sai_object_id_t& bp) {
        bp = m_mgr->allocateNewObjectId(SAI_OBJECT_TYPE_BRIDGE_PORT, m_switchId);
        auto battrs = bridgePortAttrs(port);

        battrs.emplace_back();
        battrs.back().id = SAI_BRIDGE_PORT_ATTR_BRIDGE_PORT_PROTECTION_NEXT_HOP_GROUP_ID;
        battrs.back().value.oid = groupA;

        return m_sw->create(SAI_OBJECT_TYPE_BRIDGE_PORT, sid(bp), m_switchId,
                static_cast<uint32_t>(battrs.size()), battrs.data());
    };

    auto setGroupOf = [&](sai_object_id_t bp, sai_object_id_t group) {
        sai_attribute_t attr;

        attr.id = SAI_BRIDGE_PORT_ATTR_BRIDGE_PORT_PROTECTION_NEXT_HOP_GROUP_ID;
        attr.value.oid = group;

        return m_sw->set(SAI_OBJECT_TYPE_BRIDGE_PORT, sid(bp), &attr);
    };

    sai_object_id_t first;
    sai_object_id_t last;

    ASSERT_EQ(SAI_STATUS_SUCCESS, create(first));
    ASSERT_EQ(SAI_STATUS_SUCCESS, create(last));

    const uint32_t moved = 8 + 100;
    const uint32_t third = 8 + 200;

    // VPP applies each move without replying, then refuses every push and
    // delete; the retries queued are dropped, for what follows to find VPP
    // as the failures left it
    vppMock().swIfIndexByName["bobm2"] = moved;
    vppMock().l2ProtSetResult = -99;
    vppMock().l2ProtDelResult = -99;

    vppMock().l2ProtSetScript = { { -99, true } };
    EXPECT_EQ(SAI_STATUS_FAILURE, setGroupOf(first, groupB));
    m_sw->m_bp_protection_resync_pending.clear();

    vppMock().l2ProtSetScript = { { -99, true } };
    EXPECT_EQ(SAI_STATUS_FAILURE, setGroupOf(last, groupB));
    m_sw->m_bp_protection_resync_pending.clear();
    vppMock().l2ProtSetResult = 0;

    ASSERT_NE(nullptr, vppEntry(moved));
    ASSERT_EQ(1u, m_sw->m_bp_protection_holders.at(moved).count(last));

    vppMock().l2ProtDelResult = 0;
    vppMock().swIfIndexByName["bobm2"] = third;

    ASSERT_EQ(SAI_STATUS_SUCCESS, setGroupOf(last, groupB));
    ASSERT_TRUE(m_sw->m_bp_protection.at(last).synced);
    ASSERT_EQ(third, m_sw->m_bp_protection.at(last).sw_if_index);
    EXPECT_EQ(nullptr, vppEntry(moved));
    EXPECT_EQ(0u, m_sw->m_bp_protection_holders.count(moved));

    ASSERT_EQ(SAI_STATUS_SUCCESS, m_sw->remove(SAI_OBJECT_TYPE_BRIDGE_PORT, sid(first)));
    EXPECT_EQ(0u, m_sw->m_bp_protection.count(first));
    EXPECT_EQ(nullptr, vppEntry(moved));
    EXPECT_NE(nullptr, vppEntry(third));
    EXPECT_TRUE(m_sw->m_bp_protection.at(last).synced);
}

/*
 * A failed push to the port's new VPP interface is deleted there again, as
 * VPP may have applied it. While that delete fails, its tunnels stay, until
 * a sync puts VPP in step.
 */
TEST_F(SwitchVppBridgePortProtectionVpp, FailedMoveToAnotherInterfaceDeletesThePush)
{
    auto groupA = createGroup();

    addGroupMember(groupA, createProtectionNexthop("10.0.0.2"));

    auto groupB = createGroup();

    addGroupMember(groupB, createProtectionNexthop("10.0.0.3"));

    ASSERT_EQ(SAI_STATUS_SUCCESS, setGroup(groupA));

    ASSERT_NE(nullptr, vppEntry());
    const auto before = vppEntry()->members;
    const uint32_t moved = PORT_SW_IF_INDEX + 100;

    // VPP applies group B on the new interface without replying, and refuses
    // group A put back there, and its retry after the request
    vppMock().swIfIndexByName["bobm1"] = moved;
    vppMock().l2ProtSetScript = { { -99, true }, { -EIO, false }, { -EIO, false } };

    EXPECT_EQ(SAI_STATUS_FAILURE, setGroup(groupB));
    EXPECT_TRUE(vppMock().l2ProtSetScript.empty());
    EXPECT_EQ(nullptr, vppEntry(moved));
    ASSERT_NE(nullptr, vppEntry());
    EXPECT_EQ(before, vppEntry()->members);
    EXPECT_TRUE(m_sw->m_bp_protection.at(m_bp).synced);
    EXPECT_FALSE(tunnelUp("10.0.0.3"));

    // the retry, queued to move group A, is dropped, for the next set to
    // move it
    m_sw->m_bp_protection_resync_pending.clear();

    // and the push of group A put back doesn't reach VPP, nor its retry
    vppMock().l2ProtSetScript = { { -99, true } };
    vppMock().l2ProtSetResult = -99;
    vppMock().l2ProtDelResult = -99;

    EXPECT_EQ(SAI_STATUS_FAILURE, setGroup(groupB));
    ASSERT_NE(nullptr, vppEntry(moved));
    ASSERT_EQ(1u, vppEntry(moved)->members.size());
    EXPECT_EQ(memberTo("10.0.0.3"), vppEntry(moved)->members[0]);
    ASSERT_NE(nullptr, vppEntry());
    EXPECT_EQ(before, vppEntry()->members);
    EXPECT_FALSE(m_sw->m_bp_protection.at(m_bp).synced);
    EXPECT_TRUE(tunnelUp("10.0.0.3"));

    vppMock().l2ProtSetResult = 0;
    vppMock().l2ProtDelResult = 0;

    EXPECT_EQ(SAI_STATUS_SUCCESS, m_sw->resyncBridgePortProtections());
    EXPECT_EQ(nullptr, vppEntry());
    ASSERT_NE(nullptr, vppEntry(moved));
    EXPECT_EQ(before, vppEntry(moved)->members);
    EXPECT_TRUE(m_sw->m_bp_protection.at(m_bp).synced);
    EXPECT_TRUE(tunnelUp("10.0.0.2"));
    EXPECT_FALSE(tunnelUp("10.0.0.3"));
}

/*
 * A forced sync that fails before its push pushes the entry kept again, on the
 * port's interface; that leaves the push VPP may hold on the new interface as
 * it is, so the entry stays out of step with the tunnels of that push, until
 * a sync puts VPP in step.
 */
TEST_F(SwitchVppBridgePortProtectionVpp, ForcedSyncFailingEarlyLeavesAnEntryOutOfStep)
{
    const uint32_t moved = PORT_SW_IF_INDEX + 100;

    losePushOnAnotherInterface(moved);

    auto sets = vppMock().l2ProtSetCalls;

    vppMock().missingInterfaces.insert("bobm1");

    EXPECT_EQ(SAI_STATUS_FAILURE, m_sw->syncBridgePortProtection(m_bp, true));
    EXPECT_EQ(sets + 1, vppMock().l2ProtSetCalls);
    EXPECT_FALSE(m_sw->m_bp_protection.at(m_bp).synced);
    EXPECT_TRUE(tunnelUp("10.0.0.3"));

    vppMock().missingInterfaces.clear();
    vppMock().l2ProtDelResult = 0;

    EXPECT_EQ(SAI_STATUS_SUCCESS, m_sw->resyncBridgePortProtections());
    EXPECT_EQ(nullptr, vppEntry());
    ASSERT_NE(nullptr, vppEntry(moved));
    ASSERT_EQ(1u, vppEntry(moved)->members.size());
    EXPECT_EQ(memberTo("10.0.0.2"), vppEntry(moved)->members[0]);
    EXPECT_TRUE(m_sw->m_bp_protection.at(m_bp).synced);
    EXPECT_TRUE(tunnelUp("10.0.0.2"));
    EXPECT_FALSE(tunnelUp("10.0.0.3"));
}

/*
 * A forced sync that fails before its push, here for want of the port's VPP
 * interface, still pushes the entry VPP has again; VPP may have turned the
 * node off. When that push fails too, the next sync makes it.
 */
TEST_F(SwitchVppBridgePortProtectionVpp, ForcedSyncFailingEarlyRepushes)
{
    auto group = createGroup();

    addGroupMember(group, createProtectionNexthop("10.0.0.2"));

    ASSERT_EQ(SAI_STATUS_SUCCESS, setGroup(group));

    ASSERT_NE(nullptr, vppEntry());
    auto before = *vppEntry();
    auto sets = vppMock().l2ProtSetCalls;

    vppMock().missingInterfaces.insert("bobm1");

    EXPECT_EQ(SAI_STATUS_FAILURE, m_sw->syncBridgePortProtection(m_bp, true));
    EXPECT_EQ(sets + 1, vppMock().l2ProtSetCalls);
    EXPECT_TRUE(m_sw->m_bp_protection.at(m_bp).synced);
    ASSERT_NE(nullptr, vppEntry());
    EXPECT_EQ(before.members, vppEntry()->members);
    EXPECT_TRUE(tunnelUp("10.0.0.2"));

    vppMock().l2ProtSetResult = -EIO;

    EXPECT_EQ(SAI_STATUS_FAILURE, m_sw->syncBridgePortProtection(m_bp, true));
    EXPECT_EQ(sets + 2, vppMock().l2ProtSetCalls);
    EXPECT_FALSE(m_sw->m_bp_protection.at(m_bp).synced);

    vppMock().missingInterfaces.clear();
    vppMock().l2ProtSetResult = 0;

    EXPECT_EQ(SAI_STATUS_SUCCESS, m_sw->resyncBridgePortProtections());
    EXPECT_EQ(sets + 3, vppMock().l2ProtSetCalls);
    ASSERT_NE(nullptr, vppEntry());
    EXPECT_EQ(before.members, vppEntry()->members);
    EXPECT_TRUE(m_sw->m_bp_protection.at(m_bp).synced);
}

/*
 * A first push that fails, which VPP may have applied, is deleted from VPP as
 * the group is put back. While that delete fails, an entry holding the
 * tunnels is kept, for the next sync to delete. A bridge port goes even when
 * VPP has no entry for it, or no node to hold one.
 */
TEST_F(SwitchVppBridgePortProtectionVpp, BridgePortGoesWhateverVppHolds)
{
    auto group = createGroup();

    addGroupMember(group, createProtectionNexthop("10.0.0.2"));

    // VPP applied it
    vppMock().l2ProtSetScript = { { -99, true } };

    auto dels = vppMock().l2ProtDelCalls;

    EXPECT_EQ(SAI_STATUS_FAILURE, setGroup(group));
    EXPECT_EQ(dels + 1, vppMock().l2ProtDelCalls);
    EXPECT_EQ(nullptr, vppEntry());
    EXPECT_EQ(0u, m_sw->m_bp_protection.count(m_bp));
    EXPECT_FALSE(tunnelUp("10.0.0.2"));

    // VPP applied it, and the delete fails
    vppMock().l2ProtSetScript = { { -99, true } };
    vppMock().l2ProtDelResult = -99;

    EXPECT_EQ(SAI_STATUS_FAILURE, setGroup(group));
    EXPECT_NE(nullptr, vppEntry());
    ASSERT_EQ(1u, m_sw->m_bp_protection.count(m_bp));
    EXPECT_FALSE(m_sw->m_bp_protection.at(m_bp).synced);
    EXPECT_TRUE(tunnelUp("10.0.0.2"));

    vppMock().l2ProtDelResult = 0;

    EXPECT_EQ(SAI_STATUS_SUCCESS, m_sw->resyncBridgePortProtections());
    EXPECT_EQ(nullptr, vppEntry());
    EXPECT_EQ(0u, m_sw->m_bp_protection.count(m_bp));
    EXPECT_FALSE(tunnelUp("10.0.0.2"));

    auto port = registerPort("bobm2", "Ethernet8", 8);
    auto bp = m_mgr->allocateNewObjectId(SAI_OBJECT_TYPE_BRIDGE_PORT, m_switchId);
    auto battrs = bridgePortAttrs(port);

    ASSERT_EQ(SAI_STATUS_SUCCESS, m_sw->create_internal(SAI_OBJECT_TYPE_BRIDGE_PORT, sid(bp), m_switchId,
                static_cast<uint32_t>(battrs.size()), battrs.data()));

    sai_attribute_t attr;

    attr.id = SAI_BRIDGE_PORT_ATTR_BRIDGE_PORT_PROTECTION_NEXT_HOP_GROUP_ID;
    attr.value.oid = group;

    // VPP didn't apply it
    vppMock().l2ProtSetResult = -EIO;

    EXPECT_EQ(SAI_STATUS_FAILURE, m_sw->set(SAI_OBJECT_TYPE_BRIDGE_PORT, sid(bp), &attr));
    EXPECT_EQ(nullptr, vppEntry(8));
    EXPECT_EQ(0u, m_sw->m_bp_protection.count(bp));

    vppMock().l2ProtSetResult = 0;

    ASSERT_EQ(SAI_STATUS_SUCCESS, m_sw->remove(SAI_OBJECT_TYPE_BRIDGE_PORT, sid(bp)));
    EXPECT_EQ(0u, m_sw->m_objectHash.at(SAI_OBJECT_TYPE_BRIDGE_PORT).count(sid(bp)));
    EXPECT_EQ(0u, m_sw->m_bp_protection.count(bp));

    // VPP with no node to hold it
    ASSERT_EQ(SAI_STATUS_SUCCESS, m_sw->create_internal(SAI_OBJECT_TYPE_BRIDGE_PORT, sid(bp), m_switchId,
                static_cast<uint32_t>(battrs.size()), battrs.data()));
    ASSERT_EQ(SAI_STATUS_SUCCESS, m_sw->set(SAI_OBJECT_TYPE_BRIDGE_PORT, sid(bp), &attr));
    ASSERT_NE(nullptr, vppEntry(8));

    vppMock().l2ProtDelResult = -ENOTSUP;

    ASSERT_EQ(SAI_STATUS_SUCCESS, m_sw->remove(SAI_OBJECT_TYPE_BRIDGE_PORT, sid(bp)));
    EXPECT_EQ(0u, m_sw->m_objectHash.at(SAI_OBJECT_TYPE_BRIDGE_PORT).count(sid(bp)));
    EXPECT_EQ(0u, m_sw->m_bp_protection.count(bp));
}

/*
 * A member moved to another next hop moves the bridge ports using its group
 * along. A next hop they can't take is refused, and the member keeps the one
 * it had.
 */
TEST_F(SwitchVppBridgePortProtectionVpp, MemberNexthopChangeIsFollowed)
{
    auto group = createGroup();
    auto nh2 = createProtectionNexthop("10.0.0.2");
    auto member = addGroupMember(group, nh2);

    ASSERT_EQ(SAI_STATUS_SUCCESS, setGroup(group));

    auto nh3 = createProtectionNexthop("10.0.0.3");

    ASSERT_EQ(SAI_STATUS_SUCCESS, setMemberNexthop(member, nh3));
    EXPECT_EQ(nh3, memberNexthop(member));
    ASSERT_EQ(1u, vppEntry()->members.size());
    EXPECT_EQ(memberTo("10.0.0.3"), vppEntry()->members[0]);
    EXPECT_FALSE(tunnelUp("10.0.0.2"));

    rejectTunnelTo("10.0.0.4");

    auto sets = vppMock().l2ProtSetCalls;

    EXPECT_NE(SAI_STATUS_SUCCESS, setMemberNexthop(member, createProtectionNexthop("10.0.0.4")));
    EXPECT_EQ(nh3, memberNexthop(member));
    EXPECT_EQ(sets, vppMock().l2ProtSetCalls);
    ASSERT_EQ(1u, vppEntry()->members.size());
    EXPECT_EQ(memberTo("10.0.0.3"), vppEntry()->members[0]);
    EXPECT_TRUE(tunnelUp("10.0.0.3"));

    // and the group still follows
    ASSERT_EQ(SAI_STATUS_SUCCESS, setMemberNexthop(member, nh2));
    EXPECT_EQ(memberTo("10.0.0.2"), vppEntry()->members[0]);
    EXPECT_FALSE(tunnelUp("10.0.0.3"));
}

/*
 * A VPP entry holds at most 1024 members, so a bridge-port group takes no more.
 */
TEST_F(SwitchVppBridgePortProtectionVpp, GroupTakesAtMostTheMembersVppCanHold)
{
    auto& members = m_sw->m_objectHash.at(SAI_OBJECT_TYPE_NEXT_HOP_GROUP_MEMBER);
    auto before = members.size();
    auto group = createGroup();
    auto nh = createProtectionNexthop("10.0.0.2");

    for (int i = 0; i < VPP_L2_PROTECTION_MAX_MEMBERS; i++)
    {
        addGroupMember(group, nh);
    }

    sai_object_id_t member;

    EXPECT_EQ(SAI_STATUS_INSUFFICIENT_RESOURCES, createGroupMember(group, nh, member));
    EXPECT_EQ(0u, members.count(sid(member)));
    EXPECT_EQ(before + VPP_L2_PROTECTION_MAX_MEMBERS, members.size());
}

/*
 * A member the bridge ports using its group can't take is not created, so it
 * can't fail what they do next, such as a switchover.
 */
TEST_F(SwitchVppBridgePortProtectionVpp, MemberVppRejectsIsNotCreated)
{
    auto group = createGroup();

    addGroupMember(group, createProtectionNexthop("10.0.0.2"));

    ASSERT_EQ(SAI_STATUS_SUCCESS, setGroup(group));

    rejectTunnelTo("10.0.0.3");

    sai_object_id_t member;

    EXPECT_NE(SAI_STATUS_SUCCESS, createGroupMember(group, createProtectionNexthop("10.0.0.3"), member));
    EXPECT_EQ(0u, m_sw->m_objectHash.at(SAI_OBJECT_TYPE_NEXT_HOP_GROUP_MEMBER).count(sid(member)));
    ASSERT_EQ(1u, vppEntry()->members.size());

    ASSERT_EQ(SAI_STATUS_SUCCESS, setSwitchover());
    EXPECT_TRUE(vppEntry()->active);
    EXPECT_EQ(SAI_BRIDGE_PORT_PROTECTION_STATE_PROTECTION, state());
    ASSERT_EQ(1u, vppEntry()->members.size());
    EXPECT_EQ(memberTo("10.0.0.2"), vppEntry()->members[0]);
}

/*
 * A member is removed even when VPP fails the push without it. VPP may have
 * applied that push, so the member coming back is pushed again.
 */
TEST_F(SwitchVppBridgePortProtectionVpp, MemberRemoveSurvivesAFailedPush)
{
    auto group = createGroup();

    addGroupMember(group, createProtectionNexthop("10.0.0.2"));

    auto nh3 = createProtectionNexthop("10.0.0.3");
    auto member = addGroupMember(group, nh3);

    ASSERT_EQ(SAI_STATUS_SUCCESS, setGroup(group));
    ASSERT_EQ(2u, vppEntry()->members.size());

    vppMock().l2ProtSetResult = -99;
    vppMock().l2ProtApplyOnFailure = true;

    EXPECT_EQ(SAI_STATUS_SUCCESS, m_sw->remove(SAI_OBJECT_TYPE_NEXT_HOP_GROUP_MEMBER, sid(member)));
    EXPECT_EQ(0u, m_sw->m_objectHash.at(SAI_OBJECT_TYPE_NEXT_HOP_GROUP_MEMBER).count(sid(member)));
    EXPECT_EQ(1u, vppEntry()->members.size());

    vppMock().l2ProtSetResult = 0;
    vppMock().l2ProtApplyOnFailure = false;

    addGroupMember(group, nh3);
    ASSERT_EQ(2u, vppEntry()->members.size());
    EXPECT_EQ(memberTo("10.0.0.2"), vppEntry()->members[0]);
    EXPECT_EQ(memberTo("10.0.0.3"), vppEntry()->members[1]);
}

/*
 * A member removal VPP refuses to push is pushed again with the next
 * request, whatever it is, not only when the group changes again.
 */
TEST_F(SwitchVppBridgePortProtectionVpp, RefusedMemberRemovalIsPushedWithTheNextRequest)
{
    auto group = createGroup();

    addGroupMember(group, createProtectionNexthop("10.0.0.2"));

    auto member = addGroupMember(group, createProtectionNexthop("10.0.0.3"));

    ASSERT_EQ(SAI_STATUS_SUCCESS, setGroup(group));
    ASSERT_EQ(2u, vppEntry()->members.size());

    vppMock().l2ProtSetResult = -EIO;

    EXPECT_EQ(SAI_STATUS_SUCCESS, m_sw->remove(SAI_OBJECT_TYPE_NEXT_HOP_GROUP_MEMBER, sid(member)));
    EXPECT_EQ(2u, vppEntry()->members.size());

    vppMock().l2ProtSetResult = 0;

    ASSERT_EQ(SAI_STATUS_SUCCESS, createUnrelatedVlan(300));
    ASSERT_EQ(1u, vppEntry()->members.size());
    EXPECT_EQ(memberTo("10.0.0.2"), vppEntry()->members[0]);
    EXPECT_TRUE(m_sw->m_bp_protection.at(m_bp).synced);
    EXPECT_FALSE(tunnelUp("10.0.0.3"));
}

/*
 * The forced push of a VLAN membership change that VPP refuses is made again
 * with the next request, whatever it is: joining or leaving a bridge domain
 * may have turned protection off on the interface.
 */
TEST_F(SwitchVppBridgePortProtectionVpp, RefusedVlanMembershipPushIsMadeWithTheNextRequest)
{
    auto group = createGroup();

    addGroupMember(group, createProtectionNexthop("10.0.0.2"));

    ASSERT_EQ(SAI_STATUS_SUCCESS, setGroup(group));
    ASSERT_NE(nullptr, vppEntry());

    auto before = *vppEntry();

    vppMock().l2ProtSetResult = -EIO;

    addVlanMember(createRoutedVlan(m_vrA, 200), m_bp);
    EXPECT_FALSE(m_sw->m_bp_protection.at(m_bp).synced);

    vppMock().l2ProtSetResult = 0;

    auto sets = vppMock().l2ProtSetCalls;

    ASSERT_EQ(SAI_STATUS_SUCCESS, createUnrelatedVlan(300));
    EXPECT_EQ(sets + 1, vppMock().l2ProtSetCalls);
    EXPECT_TRUE(m_sw->m_bp_protection.at(m_bp).synced);
    EXPECT_EQ(before.members, vppEntry()->members);
}

/*
 * A bridge port that moves to another interface keeps the tunnels of the
 * entry VPP refuses to delete from the old one, as VPP may still forward
 * over them; the delete is made again with the next request.
 */
TEST_F(SwitchVppBridgePortProtectionVpp, MoveKeepsTheOldTunnelsUntilTheOldEntryGoes)
{
    auto groupA = createGroup();

    addGroupMember(groupA, createProtectionNexthop("10.0.0.2"));

    auto groupB = createGroup();

    addGroupMember(groupB, createProtectionNexthop("10.0.0.3"));

    ASSERT_EQ(SAI_STATUS_SUCCESS, setGroup(groupA));

    const uint32_t moved = PORT_SW_IF_INDEX + 100;

    vppMock().swIfIndexByName["bobm1"] = moved;
    vppMock().l2ProtDelResult = -EIO;

    EXPECT_EQ(SAI_STATUS_SUCCESS, setGroup(groupB));
    ASSERT_NE(nullptr, vppEntry(moved));
    ASSERT_EQ(1u, vppEntry(moved)->members.size());
    EXPECT_EQ(memberTo("10.0.0.3"), vppEntry(moved)->members[0]);
    ASSERT_NE(nullptr, vppEntry());
    ASSERT_EQ(1u, vppEntry()->members.size());
    EXPECT_EQ(memberTo("10.0.0.2"), vppEntry()->members[0]);
    EXPECT_TRUE(tunnelUp("10.0.0.2"));

    vppMock().l2ProtDelResult = 0;

    ASSERT_EQ(SAI_STATUS_SUCCESS, createUnrelatedVlan(300));
    EXPECT_EQ(nullptr, vppEntry());
    ASSERT_NE(nullptr, vppEntry(moved));
    EXPECT_EQ(memberTo("10.0.0.3"), vppEntry(moved)->members[0]);
    EXPECT_FALSE(tunnelUp("10.0.0.2"));
    EXPECT_TRUE(tunnelUp("10.0.0.3"));
}

/*
 * Inside a request, a resync of every group waits for the request to end:
 * the tunnel references protection takes are kept apart from the request,
 * so they must not rely on what its rollback undoes.
 */
TEST_F(SwitchVppBridgePortProtectionVpp, ResyncOfEveryGroupInARequestWaitsForItsEnd)
{
    auto group = createGroup();

    addGroupMember(group, createProtectionNexthop("10.0.0.2"));

    ASSERT_EQ(SAI_STATUS_SUCCESS, setGroup(group));

    m_sw->m_bp_protection.at(m_bp).synced = false;

    auto sets = vppMock().l2ProtSetCalls;

    {
        TxnScope request;

        EXPECT_EQ(SAI_STATUS_SUCCESS, m_sw->resyncBridgePortProtections());
        EXPECT_EQ(sets, vppMock().l2ProtSetCalls);
    }

    ASSERT_EQ(SAI_STATUS_SUCCESS, createUnrelatedVlan(300));
    EXPECT_EQ(sets + 1, vppMock().l2ProtSetCalls);
    EXPECT_TRUE(m_sw->m_bp_protection.at(m_bp).synced);
}

TEST_F(SwitchVppLagFdb, MacLearnedOnTheBondIsReportedOnTheLagBridgePort)
{
    vppMacEvent(VPP_MAC_ACTION_ADD);

    auto bp = fdbBridgePort();

    ASSERT_NE(nullptr, bp);
    EXPECT_EQ(m_bridgePort, bp->getAttr()->value.oid);
}

/*
 * orchagent flushes a LAG by its bridge port when the LAG goes operationally
 * down, or when a MAC is learned on it while it is still down. The flush has to
 * reach VPP: otherwise the bond keeps the MAC in its L2FIB (bridge domains do
 * not age), VPP never reports it again, and SONiC loses the MAC for good while
 * VPP keeps forwarding to it.
 */
TEST_F(SwitchVppLagFdb, FlushOfTheLagBridgePortFlushesTheBondAndTheMacIsLearnedAgain)
{
    vppMacEvent(VPP_MAC_ACTION_ADD);

    ASSERT_NE(nullptr, fdbBridgePort());

    EXPECT_EQ(SAI_STATUS_SUCCESS, flushBridgePort());

    auto flushes = vppCallsTo("l2fib_flush_int");

    ASSERT_EQ(1u, flushes.size());
    EXPECT_EQ(BOND_HWIF, flushes[0].name);
    EXPECT_TRUE(vppCallsTo("l2fib_flush_all").empty());

    // the next frame from the host: VPP learns the MAC again and reports it
    vppMacEvent(VPP_MAC_ACTION_ADD);

    auto bp = fdbBridgePort();

    ASSERT_NE(nullptr, bp);
    EXPECT_EQ(m_bridgePort, bp->getAttr()->value.oid);
}

/*
 * m_vpp_fdb_entries mirrors what VPP's L2FIB holds. When VPP deletes a MAC the
 * mirror must forget it even if SAI no longer tracks the MAC (a flush, or any
 * other path that dropped it on the SAI side first). A stale mirror entry makes
 * every later ADD for that MAC look like a duplicate, so it is never reported.
 */
TEST_F(SwitchVppLagFdb, MacDeletedByVppAfterSaiDroppedItIsLearnedAgain)
{
    vppMacEvent(VPP_MAC_ACTION_ADD);

    ASSERT_NE(nullptr, fdbBridgePort());

    // SAI drops the entry without VPP being told
    m_sw->m_objectHash.at(SAI_OBJECT_TYPE_FDB_ENTRY).clear();
    m_sw->m_fdb_info_set.clear();

    vppMacEvent(VPP_MAC_ACTION_DELETE);
    vppMacEvent(VPP_MAC_ACTION_ADD);

    auto bp = fdbBridgePort();

    ASSERT_NE(nullptr, bp);
    EXPECT_EQ(m_bridgePort, bp->getAttr()->value.oid);
}

TEST_F(SwitchVppLagFdb, StaticEntryOnTheLagBridgePortIsProgrammedOnTheBond)
{
#ifdef SAI_LAG_ATTR_PORT_VLAN_ID
    sai_attribute_t attrs[2];

    attrs[0].id = SAI_FDB_ENTRY_ATTR_TYPE;
    attrs[0].value.s32 = SAI_FDB_ENTRY_TYPE_STATIC;
    attrs[1].id = SAI_FDB_ENTRY_ATTR_BRIDGE_PORT_ID;
    attrs[1].value.oid = m_bridgePort;

    ASSERT_EQ(SAI_STATUS_SUCCESS, m_sw->FdbEntryadd(fdbSid(), m_switchId, 2, attrs));

    auto adds = vppCallsTo("l2fib_add_del");

    ASSERT_EQ(1u, adds.size());
    EXPECT_EQ(std::string(BOND_HWIF) + " 00:50:56:ac:b2:02", adds[0].name);
    EXPECT_EQ(VLAN_ID, adds[0].id);
    EXPECT_TRUE(adds[0].flag);      // is_add
    EXPECT_EQ(1u, adds[0].sub_id);  // is_static_mac

    vppMock().calls.clear();

    ASSERT_EQ(SAI_STATUS_SUCCESS, m_sw->FdbEntrydel(fdbSid()));

    auto dels = vppCallsTo("l2fib_add_del");

    ASSERT_EQ(1u, dels.size());
    EXPECT_EQ(std::string(BOND_HWIF) + " 00:50:56:ac:b2:02", dels[0].name);
    EXPECT_EQ(VLAN_ID, dels[0].id);
    EXPECT_FALSE(dels[0].flag);
#else
    GTEST_SKIP();
#endif
}

/*
 * orchagent removing a learned MAC on the LAG (e.g. a MAC that moved behind a
 * VXLAN tunnel) must clear the mirror, or VPP's next learn of it is dropped as
 * a duplicate.
 */
TEST_F(SwitchVppLagFdb, LearnedEntryRemovedOnTheLagBridgePortIsLearnedAgain)
{
#ifdef SAI_LAG_ATTR_PORT_VLAN_ID
    vppMacEvent(VPP_MAC_ACTION_ADD);

    ASSERT_NE(nullptr, fdbBridgePort());

    ASSERT_EQ(SAI_STATUS_SUCCESS, m_sw->FdbEntrydel(fdbSid()));

    ASSERT_EQ(nullptr, fdbBridgePort());

    vppMacEvent(VPP_MAC_ACTION_ADD);

    EXPECT_NE(nullptr, fdbBridgePort());
#else
    GTEST_SKIP();
#endif
}

/*
 * VPP's L2FIB flushes are lazy: they bump a sequence number and leave the
 * entry until the aging pass reaches it, and a frame from the MAC before that
 * refreshes the entry without a learn event. A MAC with steady traffic, like a
 * node's, then survives the flush and is never reported again. So a flush by
 * bridge port has to delete each MAC we know VPP holds on that port, on the
 * interface VPP reported it on, before the lazy flush that catches the rest. A
 * flush of a VLAN or of the whole switch stays lazy only: deleting one by one
 * would cost a VPP API call per learned MAC on the switch.
 */
class SwitchVppFdbFlushDeletes : public SwitchVppLagFdb
{
    protected:

        // a second MAC VPP holds on the bond, in another bridge domain
        void trackOtherMac()
        {
            SWSS_LOG_ENTER();

            VppFdbKeyAlias key;

            memcpy(key.mac, OTHER_MAC, sizeof(key.mac));
            key.bd_id = OTHER_BD;

            m_sw->m_vpp_fdb_entries[key] = BOND_SW_IF_INDEX;
        }

        // position of the first call to api in vppMock().calls, or -1
        static int callIndex(
                const std::string& api,
                const std::string& name = "")
        {
            SWSS_LOG_ENTER();

            for (size_t i = 0; i < vppMock().calls.size(); i++)
            {
                if (vppMock().calls[i].api == api && (name.empty() || vppMock().calls[i].name == name))
                {
                    return (int)i;
                }
            }

            return -1;
        }

        sai_status_t flushAttrs(
                std::vector<sai_attribute_t> attrs)
        {
            SWSS_LOG_ENTER();

            return m_sw->vpp_fdbentry_flush(m_switchId, (uint32_t)attrs.size(), attrs.data());
        }

        static sai_attribute_t dynamicOnly()
        {
            SWSS_LOG_ENTER();

            sai_attribute_t attr;

            memset(&attr, 0, sizeof(attr));
            attr.id = SAI_FDB_FLUSH_ATTR_ENTRY_TYPE;
            attr.value.s32 = SAI_FDB_FLUSH_ENTRY_TYPE_DYNAMIC;

            return attr;
        }

        using VppFdbKeyAlias = SwitchVpp::VppFdbKey;

        static constexpr uint32_t OTHER_BD = 906;
        static constexpr uint8_t OTHER_MAC[6] = { 0x00, 0x50, 0x56, 0xac, 0xb2, 0x03 };

        const std::string MAC_ON_BOND = std::string(BOND_HWIF) + " 00:50:56:ac:b2:02";
        const std::string OTHER_MAC_ON_BOND = std::string(BOND_HWIF) + " 00:50:56:ac:b2:03";
};

constexpr uint32_t SwitchVppFdbFlushDeletes::OTHER_BD;
constexpr uint8_t SwitchVppFdbFlushDeletes::OTHER_MAC[6];

TEST_F(SwitchVppFdbFlushDeletes, FlushOfTheLagBridgePortDeletesItsMacBeforeTheLazyFlush)
{
    vppMacEvent(VPP_MAC_ACTION_ADD);

    ASSERT_NE(nullptr, fdbBridgePort());

    // a MAC on an interface that is not this bridge port's stays in VPP
    VppFdbKeyAlias elsewhere;
    memcpy(elsewhere.mac, OTHER_MAC, sizeof(elsewhere.mac));
    elsewhere.bd_id = VLAN_ID;
    m_sw->m_vpp_fdb_entries[elsewhere] = 999;

    vppMock().calls.clear();

    EXPECT_EQ(SAI_STATUS_SUCCESS, flushBridgePort());

    auto dels = vppCallsTo("l2fib_add_del");

    ASSERT_EQ(1u, dels.size());
    EXPECT_EQ(MAC_ON_BOND, dels[0].name);
    EXPECT_EQ(VLAN_ID, dels[0].id);
    EXPECT_FALSE(dels[0].flag);         // is_add
    EXPECT_EQ(0u, dels[0].sub_id);      // is_static_mac

    int del = callIndex("l2fib_add_del", MAC_ON_BOND);
    int flush = callIndex("l2fib_flush_int", BOND_HWIF);

    ASSERT_NE(-1, flush);
    EXPECT_LT(del, flush);

    // forgotten as well, so VPP's next learn of it is reported
    EXPECT_EQ(1u, m_sw->m_vpp_fdb_entries.size());
    EXPECT_EQ(1u, m_sw->m_vpp_fdb_entries.count(elsewhere));
}

TEST_F(SwitchVppFdbFlushDeletes, FlushOfABridgeDomainIsLazyOnly)
{
    vppMacEvent(VPP_MAC_ACTION_ADD);

    ASSERT_NE(nullptr, fdbBridgePort());

    trackOtherMac();

    vppMock().calls.clear();

    sai_attribute_t bv;

    memset(&bv, 0, sizeof(bv));
    bv.id = SAI_FDB_FLUSH_ATTR_BV_ID;
    bv.value.u16 = VLAN_ID;     // what vpp_fdbentry_flush() reads the BV_ID as

    EXPECT_EQ(SAI_STATUS_SUCCESS, flushAttrs({bv, dynamicOnly()}));

    EXPECT_TRUE(vppCallsTo("l2fib_add_del").empty());

    auto flushes = vppCallsTo("l2fib_flush_bd");

    ASSERT_EQ(1u, flushes.size());
    EXPECT_EQ(VLAN_ID, flushes[0].id);

    // the bridge domain's MAC is forgotten, the other one is not
    EXPECT_EQ(1u, m_sw->m_vpp_fdb_entries.size());
}

TEST_F(SwitchVppFdbFlushDeletes, FlushAllIsLazyOnly)
{
    vppMacEvent(VPP_MAC_ACTION_ADD);

    ASSERT_NE(nullptr, fdbBridgePort());

    trackOtherMac();

    vppMock().calls.clear();

    EXPECT_EQ(SAI_STATUS_SUCCESS, flushAttrs({dynamicOnly()}));

    EXPECT_TRUE(vppCallsTo("l2fib_add_del").empty());
    EXPECT_EQ(1u, vppCallsTo("l2fib_flush_all").size());
    EXPECT_TRUE(m_sw->m_vpp_fdb_entries.empty());
}

/*
 * A learned MAC that orchagent turns static: SAI keeps a static entry through a
 * dynamic flush, and so must VPP's L2FIB.
 */
TEST_F(SwitchVppFdbFlushDeletes, FlushOfTheLagBridgePortLeavesAMacThatIsStaticInSai)
{
    vppMacEvent(VPP_MAC_ACTION_ADD);

    ASSERT_NE(nullptr, fdbBridgePort());

    sai_attribute_t type;

    type.id = SAI_FDB_ENTRY_ATTR_TYPE;
    type.value.s32 = SAI_FDB_ENTRY_TYPE_STATIC;

    ASSERT_EQ(SAI_STATUS_SUCCESS, m_sw->set_internal(SAI_OBJECT_TYPE_FDB_ENTRY, fdbSid(), &type));

    vppMock().calls.clear();

    // the vslib layer keeps the static entry and hands the flush down
    sai_attribute_t bp;

    memset(&bp, 0, sizeof(bp));
    bp.id = SAI_FDB_FLUSH_ATTR_BRIDGE_PORT_ID;
    bp.value.oid = m_bridgePort;

    EXPECT_EQ(SAI_STATUS_SUCCESS, flushAttrs({bp, dynamicOnly()}));

    EXPECT_TRUE(vppCallsTo("l2fib_add_del").empty());
    EXPECT_EQ(1u, vppCallsTo("l2fib_flush_int").size());
    EXPECT_NE(nullptr, fdbBridgePort());
}

/*
 * A static FDB entry orchagent creates for a MAC VPP learned before, which the
 * mirror still holds (e.g. SAI dropped the learned entry on a path that never
 * reached VPP). VPP now holds the MAC static, so a later flush must not delete
 * it.
 */
TEST_F(SwitchVppFdbFlushDeletes, StaticEntryForALearnedMacIsNotDeletedByAFlush)
{
#ifdef SAI_LAG_ATTR_PORT_VLAN_ID
    vppMacEvent(VPP_MAC_ACTION_ADD);

    ASSERT_NE(nullptr, fdbBridgePort());

    m_sw->m_objectHash.at(SAI_OBJECT_TYPE_FDB_ENTRY).clear();
    m_sw->m_fdb_info_set.clear();

    sai_attribute_t attrs[2];

    attrs[0].id = SAI_FDB_ENTRY_ATTR_TYPE;
    attrs[0].value.s32 = SAI_FDB_ENTRY_TYPE_STATIC;
    attrs[1].id = SAI_FDB_ENTRY_ATTR_BRIDGE_PORT_ID;
    attrs[1].value.oid = m_bridgePort;

    ASSERT_EQ(SAI_STATUS_SUCCESS, m_sw->FdbEntryadd(fdbSid(), m_switchId, 2, attrs));

    EXPECT_TRUE(m_sw->m_vpp_fdb_entries.empty());

    vppMock().calls.clear();

    EXPECT_EQ(SAI_STATUS_SUCCESS, flushBridgePort());

    EXPECT_TRUE(vppCallsTo("l2fib_add_del").empty());
    EXPECT_EQ(1u, vppCallsTo("l2fib_flush_int").size());
#else
    GTEST_SKIP();
#endif
}
