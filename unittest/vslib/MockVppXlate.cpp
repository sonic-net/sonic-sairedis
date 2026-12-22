#include "MockVppXlate.h"

#include <arpa/inet.h>

#include <cerrno>

#include <algorithm>
#include <atomic>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <deque>
#include <mutex>

#include <unistd.h>

namespace
{
std::string macStr(const uint8_t *mac)
{
    SWSS_LOG_ENTER();
    if (!mac)
    {
        return "";
    }
    char buf[18];
    snprintf(buf, sizeof(buf), "%02x:%02x:%02x:%02x:%02x:%02x",
            mac[0], mac[1], mac[2], mac[3], mac[4], mac[5]);
    return buf;
}
    std::atomic<int> g_vppEventWaits{0};
    std::mutex g_vppEventsMutex;
    std::deque<vpp_event_info_t *> g_vppEvents;
    std::vector<VppEventCall> g_vppEventCalls;
    int g_vppPingFailures = 0;

    bool vppEventsPending()
    {
        SWSS_LOG_ENTER();
        std::lock_guard<std::mutex> lock(g_vppEventsMutex);
        return !g_vppEvents.empty();
    }

    int recordVppEventCall(const std::string& api, int result)
    {
        SWSS_LOG_ENTER();
        std::lock_guard<std::mutex> lock(g_vppEventsMutex);
        g_vppEventCalls.push_back({api, result, std::chrono::steady_clock::now()});
        return result;
    }

    int consumeResult(std::vector<int>& results)
    {
        SWSS_LOG_ENTER();

        if (results.empty())
        {
            return 0;
        }

        int result = results.front();
        results.erase(results.begin());
        return result;
    }

    uint32_t lookupSwIfIndex(const char *hwif_name)
    {
        SWSS_LOG_ENTER();

        ++vppMock().interfaceLookups;

        if (!hwif_name || vppMock().missingInterfaces.count(hwif_name))
        {
            return static_cast<uint32_t>(-1);
        }

        auto it = vppMock().swIfIndexByName.find(hwif_name);

        if (it != vppMock().swIfIndexByName.end())
        {
            return it->second;
        }

        uint32_t idx = vppMock().nextSwIfIndex++;
        vppMock().swIfIndexByName[hwif_name] = idx;
        return idx;
    }

    std::string vppIpToString(const vpp_ip_addr_t& addr)
    {
        SWSS_LOG_ENTER();

        char buf[INET6_ADDRSTRLEN] = {};

        if (addr.sa_family == AF_INET)
        {
            inet_ntop(AF_INET, &addr.addr.ip4.sin_addr, buf, sizeof(buf));
        }
        else if (addr.sa_family == AF_INET6)
        {
            inet_ntop(AF_INET6, &addr.addr.ip6.sin6_addr, buf, sizeof(buf));
        }

        return buf;
    }

    std::string greTunnelKey(const vpp_gre_tunnel_t *tunnel)
    {
        SWSS_LOG_ENTER();

        if (!tunnel)
        {
            return "";
        }

        return vppIpToString(tunnel->src) + ">" + vppIpToString(tunnel->dst) + "/" +
            std::to_string(tunnel->outer_table_id) + "/" + std::to_string(tunnel->type);
    }
}

void resetVppEventCalls(int pingFailures)
{
    SWSS_LOG_ENTER();
    std::lock_guard<std::mutex> lock(g_vppEventsMutex);
    for (auto *ev : g_vppEvents)
    {
        free(ev);
    }
    g_vppEvents.clear();
    g_vppEventCalls.clear();
    g_vppPingFailures = pingFailures;
}

std::vector<VppEventCall> vppEventCalls()
{
    SWSS_LOG_ENTER();
    std::lock_guard<std::mutex> lock(g_vppEventsMutex);
    return g_vppEventCalls;
}

void deliverVppEvents(std::initializer_list<vpp_event_info_t *> events)
{
    SWSS_LOG_ENTER();
    std::lock_guard<std::mutex> lock(g_vppEventsMutex);
    g_vppEvents.insert(g_vppEvents.end(), events);
}

bool waitForVppEventsTaken()
{
    SWSS_LOG_ENTER();
    for (int i = 0; i < 500 && vppEventsPending(); i++)
    {
        usleep(10 * 1000);
    }
    if (vppEventsPending())
    {
        return false;
    }
    int waits = g_vppEventWaits.load();
    for (int i = 0; i < 500 && g_vppEventWaits.load() == waits; i++)
    {
        usleep(10 * 1000);
    }
    return g_vppEventWaits.load() != waits;
}

VppMock& vppMock()
{
    SWSS_LOG_ENTER();
    static VppMock mock;
    return mock;
}

void VppMock::reset()
{
    SWSS_LOG_ENTER();
    *this = VppMock{};
}

extern "C" int __wrap_vpp_acl_interface_set_acl_list(const char *name,
        const uint32_t *ingress, uint32_t ingressCount,
        const uint32_t *egress, uint32_t egressCount)
{
    SWSS_LOG_ENTER();
    VppAclListCall call{name, {}, {}};
    if (ingressCount) call.ingress.assign(ingress, ingress + ingressCount);
    if (egressCount) call.egress.assign(egress, egress + egressCount);
    vppMock().aclListCalls.push_back(call);
    vppMock().aclListAdminUp.push_back(vppMock().isAdminUp(name));
    if (ingressCount + egressCount > 255) return -1;
    VppAclListResult response{vppMock().aclListResult, false};
    if (!vppMock().aclListResults.empty())
    {
        response = vppMock().aclListResults.front();
        vppMock().aclListResults.erase(vppMock().aclListResults.begin());
    }
    if (response.result == 0 || response.commitOnError)
    {
        vppMock().aclLists[name] = call;
    }
    return response.result;
}

extern "C" int __wrap_vpp_acl_interface_get_acl_list(const char *name,
        uint32_t *ingress, uint32_t *ingressCount, uint32_t *egress, uint32_t *egressCount)
{
    SWSS_LOG_ENTER();
    if (vppMock().aclListReadResult != 0) return vppMock().aclListReadResult;
    const auto &call = vppMock().aclLists[name];
    std::copy(call.ingress.begin(), call.ingress.end(), ingress);
    std::copy(call.egress.begin(), call.egress.end(), egress);
    *ingressCount = static_cast<uint32_t>(call.ingress.size());
    *egressCount = static_cast<uint32_t>(call.egress.size());
    return 0;
}

/*
 * vpp_acl_add_replace() and vpp_acl_del(), recorded in aclCalls and aclDels,
 * and in calls as name: ACL name, empty for a delete; id: ACL index;
 * flag: replace. A new ACL gets nextAclIndex.
 */
extern "C" int __wrap_vpp_acl_add_replace(vpp_acl_t *acl, uint32_t *acl_index, bool is_replace)
{
    SWSS_LOG_ENTER();

    int result = vppMock().aclAddReplaceResult;

    if (!vppMock().aclAddReplaceResults.empty())
    {
        result = vppMock().aclAddReplaceResults.front();
        vppMock().aclAddReplaceResults.erase(vppMock().aclAddReplaceResults.begin());
    }

    VppAclCall call{is_replace, *acl_index, acl->acl_name ? acl->acl_name : "",
        std::vector<vpp_acl_rule_t>(acl->rules, acl->rules + acl->count)};

    if (result == 0 && !is_replace)
    {
        call.index = vppMock().nextAclIndex++;
        *acl_index = call.index;
    }

    if (result == 0)
    {
        vppMock().acls[call.index] = call.rules;
    }

    vppMock().calls.push_back({"vpp_acl_add_replace", call.name, call.index, 0, is_replace});
    vppMock().aclCalls.push_back(std::move(call));

    return result;
}

extern "C" int __wrap_vpp_acl_del(uint32_t acl_index)
{
    SWSS_LOG_ENTER();

    vppMock().aclDels.push_back(acl_index);
    vppMock().calls.push_back({"vpp_acl_del", "", acl_index, 0, false});

    if (vppMock().aclDelResult == 0)
    {
        vppMock().acls.erase(acl_index);
    }

    return vppMock().aclDelResult;
}

/*
 * vpp_sonic_ext_ip2me_enable_disable(), recorded in the set of enabled
 * interfaces and in calls as name: interface; flag: enable.
 */
extern "C" int __wrap_vpp_sonic_ext_ip2me_enable_disable(const char *hwif_name, bool enable)
{
    SWSS_LOG_ENTER();

    vppMock().calls.push_back({"vpp_sonic_ext_ip2me_enable_disable", hwif_name, 0, 0, enable});

    if (vppMock().ip2meFailures.count({hwif_name, enable}))
    {
        return -1;
    }

    if (enable)
    {
        vppMock().ip2meEnabled.insert(hwif_name);
    }
    else
    {
        vppMock().ip2meEnabled.erase(hwif_name);
    }

    return 0;
}

/*
 * vpp_sonic_ext_egress_mirror_enable_disable(), recorded in egressMirrorEnabled
 * and in calls as flag: enable.
 */
extern "C" int __wrap_vpp_sonic_ext_egress_mirror_enable_disable(bool enable)
{
    SWSS_LOG_ENTER();

    vppMock().calls.push_back({"vpp_sonic_ext_egress_mirror_enable_disable", "", 0, 0, enable});

    if (vppMock().egressMirrorResult == 0)
    {
        vppMock().egressMirrorEnabled = enable;
    }

    return vppMock().egressMirrorResult;
}

bool VppMock::isAdminUp(const std::string& hwif) const
{
    SWSS_LOG_ENTER();
    auto it = adminUp.find(hwif);
    return it != adminUp.end() && it->second;
}

std::vector<VppCall> VppMock::callsTo(const std::string& api, const std::string& name) const
{
    SWSS_LOG_ENTER();
    std::vector<VppCall> matching;
    for (const auto& call : calls)
    {
        if (call.api == api && call.name == name)
        {
            matching.push_back(call);
        }
    }
    return matching;
}

const std::vector<vpp_pbh_rule_t>& VppMock::lastPbhRules() const
{
    SWSS_LOG_ENTER();
    static const std::vector<vpp_pbh_rule_t> none;
    return pbhTableCalls.empty() ? none : pbhTableCalls.back().rules;
}

int TestableSwitchVpp::vs_set_dev_admin_up(const char *, bool)
{
    SWSS_LOG_ENTER();
    return 0;
}

extern "C" int __wrap_ip_route_add_del_get_stats(
        vpp_ip_route_t *route, bool is_add, uint32_t *stats_index)
{
    SWSS_LOG_ENTER();
    std::vector<std::string> next_hops;
    for (uint32_t i = 0; i < route->nexthop_cnt; i++)
    {
        char next_hop[INET6_ADDRSTRLEN] = {};
        const auto& address = route->nexthop[i].addr;
        if (address.sa_family == AF_INET)
        {
            inet_ntop(AF_INET, &address.addr.ip4.sin_addr, next_hop, sizeof(next_hop));
        }
        else
        {
            inet_ntop(AF_INET6, &address.addr.ip6.sin6_addr, next_hop, sizeof(next_hop));
        }
        next_hops.push_back(next_hop);
    }
    auto& mock = vppMock();
    if (mock.routeHook)
    {
        mock.routeHook();
    }
    auto index = mock.routeCalls.size();
    mock.routeCalls.push_back({is_add, route->is_multipath, route->nexthop_cnt, next_hops});
    int result = index < mock.routeResults.size() ? mock.routeResults[index] : 0;
    if (result == 0 && stats_index)
    {
        *stats_index = is_add ? mock.routeStatsIndex : UINT32_MAX;
    }
    if (result == 0 && route->prefix_addr.sa_family == AF_INET && route->nexthop_cnt >= 1)
    {
        char addr[INET_ADDRSTRLEN] = {};
        inet_ntop(AF_INET, &route->prefix_addr.addr.ip4.sin_addr, addr, sizeof(addr));
        auto key = std::make_pair(route->vrf_id,
                std::string(addr) + "/" + std::to_string(route->prefix_len));
        if (is_add)
        {
            auto& paths = mock.fibRoutePaths[key];
            if (!route->is_multipath)
            {
                paths.clear();
            }
            for (uint32_t i = 0; i < route->nexthop_cnt; i++)
            {
                uint32_t sw_if = route->nexthop[i].sw_if_index;
                if (std::find(paths.begin(), paths.end(), sw_if) == paths.end())
                {
                    paths.push_back(sw_if);
                }
            }
        }
        else if (!route->is_multipath)
        {
            mock.fibRoutePaths.erase(key);
        }
        else
        {
            auto it = mock.fibRoutePaths.find(key);
            if (it != mock.fibRoutePaths.end())
            {
                for (uint32_t i = 0; i < route->nexthop_cnt; i++)
                {
                    auto pit = std::find(it->second.begin(), it->second.end(),
                            route->nexthop[i].sw_if_index);
                    if (pit != it->second.end())
                    {
                        it->second.erase(pit);
                    }
                }
                if (it->second.empty())
                {
                    mock.fibRoutePaths.erase(it);
                }
            }
        }
    }
    return result;
}

extern "C" int __wrap_vpp_route_stats_query(uint32_t stats_index, vpp_route_stats_t *stats)
{
    SWSS_LOG_ENTER();
    auto it = vppMock().routeStats.find(stats_index);
    *stats = it == vppMock().routeStats.end() ? vpp_route_stats_t{} : it->second;
    return 0;
}

extern "C" int __wrap_vpp_route_stats_dump_all(vpp_route_stats_cb cb, void *data)
{
    SWSS_LOG_ENTER();
    for (const auto& stats : vppMock().routeStats)
    {
        cb(stats.first, stats.second.packets, stats.second.bytes, data);
    }
    return 0;
}

int TestableSwitchVpp::exec(const std::string& command, std::string& output)
{
    SWSS_LOG_ENTER();
    vppMock().kernelCommands.push_back(command);
    if (vppMock().execHook)
    {
        return vppMock().execHook(command, output);
    }
    if (command.find(" -o link show") != std::string::npos)
    {
        output = vppMock().kernelLinkNames;
        return vppMock().kernelLinkResult;
    }
    const std::string linkCommand = "/sbin/ip link show dev ";
    if (command.compare(0, linkCommand.size(), linkCommand) == 0 &&
            !vppMock().kernelInterfaces.empty() &&
            vppMock().kernelInterfaces.count(command.substr(linkCommand.size())) == 0)
    {
        output.clear();
        return 1;
    }
    output = std::to_string(vppMock().kernelVrfId) + "\n";
    return vppMock().kernelVrfResult;
}

extern "C" int __wrap_get_interface_state(const char *name, vpp_interface_state_t *state)
{
    SWSS_LOG_ENTER();
    const auto& mtu = vppMock().mtus[name];
    std::copy(mtu.begin(), mtu.end(), state->mtu);
    state->admin_up = vppMock().isAdminUp(name);
    return vppMock().settingsResult;
}

extern "C" int __wrap_get_interface_mpls_enabled(const char *name, bool *enabled)
{
    SWSS_LOG_ENTER();
    *enabled = vppMock().mplsReferences[name] != 0;
    if (++vppMock().mplsQueryCalls == vppMock().mplsQueryFailOnCall)
    {
        return -1;
    }
    return vppMock().mplsQueryResult;
}

extern "C" int __wrap_sw_interface_set_mtu(const char *name, uint32_t mtu)
{
    SWSS_LOG_ENTER();
    int ret = vppMock().mtuResult;
    vppMock().mtuResult = 0;
    if (ret == 0)
    {
        vppMock().mtus[name].fill(mtu);
    }
    return ret;
}

extern "C" int __wrap_sw_interface_set_mtu_all(const char *name, const uint32_t mtu[4])
{
    SWSS_LOG_ENTER();
    std::copy(mtu, mtu + 4, vppMock().mtus[name].begin());
    return 0;
}

extern "C" int __wrap_sw_interface_set_mpls_enable(const char *name, bool enabled)
{
    SWSS_LOG_ENTER();
    int ret = vppMock().mplsResult;
    vppMock().mplsResult = 0;
    if (ret == 0)
    {
        // VPP counts enable references; this API is not a boolean setter.
        if (enabled)
        {
            ++vppMock().mplsReferences[name];
        }
        else
        {
            --vppMock().mplsReferences[name];
        }
    }
    return ret;
}

extern "C" int __wrap_mpls_table_add_del(uint32_t table_id, bool)
{
    SWSS_LOG_ENTER();
    vppMock().mplsTableCalls.push_back(table_id);
    return vppMock().mplsTableResult;
}

extern "C" int __wrap_mpls_route_add_del(vpp_mpls_route_t *route, bool is_add)
{
    SWSS_LOG_ENTER();
    auto& mock = vppMock();
    const auto& nh = route->nexthop[0];
    char next_hop[INET6_ADDRSTRLEN] = {};
    if (nh.addr.sa_family == AF_INET)
    {
        inet_ntop(AF_INET, &nh.addr.addr.ip4.sin_addr, next_hop, sizeof(next_hop));
    }
    else
    {
        inet_ntop(AF_INET6, &nh.addr.addr.ip6.sin6_addr, next_hop, sizeof(next_hop));
    }
    auto index = mock.mplsRouteCalls.size();
    mock.mplsRouteCalls.push_back({is_add, route->table_id, route->label, route->eos,
            route->eos_proto_af, next_hop, nh.sw_if_index, nh.hwif_name ? nh.hwif_name : "",
            std::vector<vpp_mpls_label_t>(nh.label_stack, nh.label_stack + nh.n_labels)});
    return index < mock.mplsRouteResults.size() ? mock.mplsRouteResults[index] : 0;
}

extern "C" int __wrap_vpp_sonic_ext_feature_get(const char *feature, bool *enabled)
{
    SWSS_LOG_ENTER();
    ++vppMock().featureCalls;
    vppMock().queriedFeature = feature;
    *enabled = vppMock().queriedFeature == "iface-loopback"
            ? vppMock().loopbackEnabled
            : vppMock().enabledFeatures.count(vppMock().queriedFeature) != 0;
    return vppMock().featureResult;
}

extern "C" int __wrap_sw_interface_feature_enable_disable(const char *name, const char *arc,
        const char *feature, bool enable)
{
    SWSS_LOG_ENTER();
    vppMock().calls.push_back({std::string(arc) + "/" + feature, name, 0, 0, enable});
    return vppMock().featureEnableResult;
}

extern "C" int __wrap_vpp_sonic_ext_copp_neighbor_miss_bind(
        const char *policer_name,
        bool is_bind)
{
    SWSS_LOG_ENTER();
    vppMock().coppNeighborMissBindCalls.push_back({
        policer_name ? policer_name : "", is_bind});
    return vppMock().coppNeighborMissBindResult;
}

extern "C" int __wrap_vpp_sonic_ext_copp_dhcp_bind(
        const char *policer_name,
        bool is_ipv6,
        bool is_bind)
{
    SWSS_LOG_ENTER();
    vppMock().coppDhcpBindCalls.push_back({
        policer_name ? policer_name : "", is_ipv6, is_bind});
    return vppMock().coppDhcpBindResult;
}

/*
 * PBH. The indices are handed out by VPP, so the mock allocates them the same
 * way: an in-index of ~0 asks for a new one, anything else names an existing
 * object to replace or drop.
 */
extern "C" int __wrap_vpp_pbh_profile_add_del(bool is_add, const vpp_pbh_hash_field_t *fields,
        uint32_t n_fields, uint32_t *profile_index)
{
    SWSS_LOG_ENTER();

    VppPbhProfileCall call;

    call.is_add = is_add;
    call.profile_index = *profile_index;

    if (fields != nullptr && n_fields != 0)
    {
        call.fields.assign(fields, fields + n_fields);
    }

    vppMock().pbhProfileCalls.push_back(call);

    if (vppMock().pbhProfileResult != 0)
    {
        return vppMock().pbhProfileResult;
    }

    if (is_add)
    {
        if (*profile_index == ~0u)
        {
            *profile_index = vppMock().nextPbhProfileIndex++;
        }
        vppMock().pbhProfiles.insert(*profile_index);
    }
    else
    {
        vppMock().pbhProfiles.erase(*profile_index);
    }

    return 0;
}

extern "C" int __wrap_vpp_pbh_table_add_replace(const char *name, const vpp_pbh_rule_t *rules,
        uint32_t n_rules, uint32_t *table_index)
{
    SWSS_LOG_ENTER();

    VppPbhTableCall call;

    call.named = name != nullptr;
    call.name = name ? name : "";
    call.table_index = *table_index;

    if (rules != nullptr && n_rules != 0)
    {
        call.rules.assign(rules, rules + n_rules);
    }

    vppMock().pbhTableCalls.push_back(call);

    if (vppMock().pbhTableResult != 0)
    {
        return vppMock().pbhTableResult;
    }

    if (*table_index == ~0u)
    {
        *table_index = vppMock().nextPbhTableIndex++;
    }

    vppMock().pbhTables.insert(*table_index);

    return 0;
}

extern "C" int __wrap_vpp_pbh_table_del(uint32_t table_index)
{
    SWSS_LOG_ENTER();

    vppMock().pbhTableDels.push_back(table_index);

    if (vppMock().pbhTableDelResult != 0)
    {
        return vppMock().pbhTableDelResult;
    }

    vppMock().pbhTables.erase(table_index);

    return 0;
}

extern "C" int __wrap_vpp_pbh_interface_attach_detach(const char *hwif_name,
        uint32_t table_index, bool attach)
{
    SWSS_LOG_ENTER();

    vppMock().pbhAttachCalls.push_back({hwif_name ? hwif_name : "", table_index, attach});

    return vppMock().pbhAttachResult;
}

extern "C" int __wrap_vpp_rule_stats_query(vpp_rule_stats_type_t type, uint32_t table_index,
        uint32_t rule_index, vpp_ace_stats_t *stats)
{
    SWSS_LOG_ENTER();

    vppMock().ruleStatsCalls.push_back({type, table_index, rule_index});

    const auto rule = std::make_pair(table_index, rule_index);

    if (vppMock().ruleStatsFailures.count(rule))
    {
        return -1;
    }

    auto it = vppMock().ruleStats.find(rule);

    if (it != vppMock().ruleStats.end())
    {
        *stats = it->second;
        stats->ace_index = rule_index;

        return 0;
    }

    if (vppMock().pbhStatsResult != 0)
    {
        return vppMock().pbhStatsResult;
    }

    *stats = vppMock().pbhStats;
    stats->ace_index = rule_index;

    return 0;
}

extern "C" int __wrap_vpp_iface_loopback_set_action(const char *name, int action)
{
    SWSS_LOG_ENTER();
    ++vppMock().loopbackCalls;
    vppMock().loopbackAction = action;
    int result = vppMock().loopbackFailures.count({name, action}) ? -1 : vppMock().loopbackResult;
    if (result == 0)
    {
        vppMock().actions[name] = action;
    }
    return result;
}

/*
 * IP-in-IP tunnels, named for their instance as VPP names them. Like VPP, the
 * mock reuses the lowest free instance and the sw_if_index of a deleted tunnel
 * (1000 on, here). A call is recorded with the tunnel's name, its sw_if_index
 * as id and, for an add, its mode as sub_id; the flags of a tunnel are kept by
 * its name. Deleting a tunnel resets its loopback packet action and encap TTL,
 * as the sonic_ext plugin does for any interface VPP deletes.
 */
extern "C" int __wrap_vpp_span_enable_disable(
        uint32_t sw_if_index_from,
        uint32_t sw_if_index_to,
        uint32_t state,
        bool is_l2)
{
    SWSS_LOG_ENTER();

    vppMock().spanCalls.push_back({sw_if_index_from, sw_if_index_to, state, is_l2});
    vppMock().calls.push_back({"vpp_span_enable_disable", "", sw_if_index_from, sw_if_index_to, state != 0});
    return consumeResult(vppMock().spanResults);
}

extern "C" int __wrap_vpp_gre_tunnel_add_del(
        vpp_gre_tunnel_t *tunnel,
        bool is_add,
        uint32_t *sw_if_index)
{
    SWSS_LOG_ENTER();

    const std::string key = greTunnelKey(tunnel);
    const uint32_t instance = tunnel ? tunnel->instance : 0;
    const std::string name = "gre" + std::to_string(instance);
    uint32_t idx = 0;

    if (is_add)
    {
        idx = vppMock().nextSwIfIndex++;
        if (sw_if_index)
        {
            *sw_if_index = idx;
        }
    }
    else
    {
        auto it = vppMock().greTunnels.find(key);
        idx = it == vppMock().greTunnels.end() ? 0 : it->second;
        if (sw_if_index)
        {
            *sw_if_index = idx;
        }
    }

    vppMock().greTunnelCalls.push_back({
            is_add,
            tunnel ? tunnel->type : static_cast<uint8_t>(0),
            instance,
            tunnel ? tunnel->outer_table_id : 0,
            tunnel ? vppIpToString(tunnel->src) : "",
            tunnel ? vppIpToString(tunnel->dst) : "",
            idx});
    vppMock().calls.push_back({"vpp_gre_tunnel_add_del", name, instance,
            tunnel ? tunnel->outer_table_id : 0, is_add});

    int result = consumeResult(vppMock().greTunnelResults);

    if (result != 0)
    {
        return result;
    }

    if (is_add)
    {
        vppMock().greTunnels[key] = idx;
        vppMock().swifNames[idx] = name;
        vppMock().swIfIndexByName[name] = idx;
        return 0;
    }

    if (vppMock().greTunnels.erase(key) == 0)
    {
        return -1;
    }

    vppMock().swifNames.erase(idx);
    vppMock().swIfIndexByName.erase(name);
    return 0;
}

extern "C" int __wrap_vpp_sonic_ext_mirror_encap_fixup_enable_disable(
        uint32_t sw_if_index,
        uint16_t gre_protocol,
        uint8_t ttl,
        bool enable)
{
    SWSS_LOG_ENTER();

    auto it = vppMock().swifNames.find(sw_if_index);
    const std::string name = it == vppMock().swifNames.end() ? "" : it->second;

    vppMock().fixupCalls.push_back({sw_if_index, gre_protocol, ttl, enable});
    vppMock().calls.push_back({"vpp_sonic_ext_mirror_encap_fixup_enable_disable",
            name, sw_if_index, gre_protocol, enable});
    return consumeResult(vppMock().fixupResults);
}

extern "C" int __wrap_interface_set_state_by_index(uint32_t sw_if_index, bool is_up)
{
    SWSS_LOG_ENTER();

    auto it = vppMock().swifNames.find(sw_if_index);
    const std::string name = it == vppMock().swifNames.end() ? "" : it->second;

    vppMock().calls.push_back({"interface_set_state_by_index", name, sw_if_index, 0, is_up});

    int result = consumeResult(vppMock().interfaceSetStateByIndexResults);

    if (result == 0)
    {
        vppMock().adminUp[name] = is_up;
    }

    return result;
}

extern "C" int __wrap_vpp_ipip_tunnel_add(vpp_ipip_tunnel_t *tunnel, uint32_t *sw_if_index)
{
    SWSS_LOG_ENTER();
    const vpp_ip_addr_t &src = tunnel->src_address;
    const vpp_ip_addr_t &dst = tunnel->dst_address;
    if (src.sa_family == dst.sa_family &&
        (src.sa_family == AF_INET6
            ? memcmp(&src.addr.ip6.sin6_addr, &dst.addr.ip6.sin6_addr, sizeof(struct in6_addr)) == 0
            : src.addr.ip4.sin_addr.s_addr == dst.addr.ip4.sin_addr.s_addr))
    {
        return -82; // VNET_API_ERROR_SAME_SRC_DST
    }
    uint32_t instance = 0;
    while (vppMock().swifNames.count(1000 + instance))
    {
        instance++;
    }
    uint32_t idx = 1000 + instance;
    vppMock().swifNames[idx] = "ipip" + std::to_string(instance);
    vppMock().ipipFlags[vppMock().swifNames[idx]] = tunnel->flags;
    *sw_if_index = idx;
    vppMock().calls.push_back({"vpp_ipip_tunnel_add", vppMock().swifNames[idx], idx, tunnel->mode, false});
    return 0;
}

extern "C" int __wrap_vpp_ipip_tunnel_del(uint32_t sw_if_index)
{
    SWSS_LOG_ENTER();
    vppMock().calls.push_back({"vpp_ipip_tunnel_del", vppMock().swifNames[sw_if_index], sw_if_index, 0, false});
    if (vppMock().ipipDelResult != 0)
    {
        return vppMock().ipipDelResult;
    }
    vppMock().actions.erase(vppMock().swifNames[sw_if_index]);
    vppMock().encapTtls.erase(vppMock().swifNames[sw_if_index]);
    vppMock().ipipFlags.erase(vppMock().swifNames[sw_if_index]);
    vppMock().swifNames.erase(sw_if_index);
    return 0;
}

namespace
{
std::string prefixStr(const vpp_ip_addr_t *addr, uint8_t len)
{
    SWSS_LOG_ENTER();
    char buf[INET6_ADDRSTRLEN] = "";
    if (addr->sa_family == AF_INET)
    {
        inet_ntop(AF_INET, &addr->addr.ip4.sin_addr, buf, sizeof(buf));
    }
    else if (addr->sa_family == AF_INET6)
    {
        inet_ntop(AF_INET6, &addr->addr.ip6.sin6_addr, buf, sizeof(buf));
    }
    return std::string(buf) + "/" + std::to_string(len);
}
}

extern "C" bool __wrap_vpp_sonic_ext_subnet_decap_supported()
{
    SWSS_LOG_ENTER();
    return vppMock().subnetDecapSupported;
}

/*
 * Subnet decap entries, kept by table, destination and source prefix. As in the sonic_ext plugin, an
 * add of an existing entry replaces it and a delete of a missing one fails.
 */
extern "C" int __wrap_vpp_sonic_ext_subnet_decap_add_del(bool is_add, uint32_t vrf_id,
        vpp_ip_addr_t *dst, uint8_t dst_len, vpp_ip_addr_t *src, uint8_t src_len,
        uint32_t sw_if_index, uint8_t flags)
{
    SWSS_LOG_ENTER();
    if (!vppMock().subnetDecapSupported)
    {
        return -ENOTSUP;
    }
    VppSubnetDecapCall call{is_add, vrf_id, prefixStr(dst, dst_len), prefixStr(src, src_len),
                            sw_if_index, flags};
    vppMock().subnetDecapCalls.push_back(call);
    const std::string key = std::to_string(vrf_id) + " " + call.dst + " " + call.src;
    if (!is_add)
    {
        return vppMock().subnetDecaps.erase(key) ? 0 : -1;
    }
    if (vppMock().subnetDecapFailures.count(key))
    {
        return -1;
    }
    vppMock().subnetDecaps[key] = {sw_if_index, flags};
    return 0;
}

/*
 * Encap TTL, recorded with the interface's name, its sw_if_index as id and the
 * TTL as sub_id. As in the sonic_ext plugin, TTL 0 removes it.
 */
extern "C" int __wrap_vpp_sonic_ext_tunnel_encap_ttl_set(uint32_t sw_if_index, uint8_t ttl)
{
    SWSS_LOG_ENTER();
    auto it = vppMock().swifNames.find(sw_if_index);
    const std::string name = it == vppMock().swifNames.end() ? "" : it->second;
    vppMock().calls.push_back({"vpp_sonic_ext_tunnel_encap_ttl_set", name, sw_if_index, ttl, false});
    if (vppMock().encapTtlFailures.count({name, ttl}))
    {
        return -1;
    }
    if (ttl != 0)
    {
        vppMock().encapTtls[name] = ttl;
    }
    else
    {
        vppMock().encapTtls.erase(name);
    }
    return 0;
}

extern "C" const char *__wrap_vpp_get_swif_name(const uint32_t swif_idx)
{
    SWSS_LOG_ENTER();
    auto it = vppMock().swifNames.find(swif_idx);
    return it == vppMock().swifNames.end() ? nullptr : it->second.c_str();
}

// No interface has the tunnel's source address unless a test sets findByIpResult = 0
extern "C" int __wrap_vpp_sw_interface_find_by_ip(vpp_ip_addr_t *, uint32_t, uint32_t *out_sw_if_index)
{
    SWSS_LOG_ENTER();
    if (vppMock().findByIpResult == 0 && out_sw_if_index != nullptr)
    {
        *out_sw_if_index = vppMock().findByIpSwIfIndex;
    }
    return vppMock().findByIpResult;
}

extern "C" int __wrap_vpp_my_sid_entry_add_del(vpp_my_sid_entry_t *entry, bool is_del)
{
    SWSS_LOG_ENTER();
    vppMock().mySidCalls.push_back({*entry, is_del});
    return 0;
}

extern "C" int __wrap_vpp_sidlist_add(vpp_sidlist_t *sidlist)
{
    SWSS_LOG_ENTER();
    vppMock().sidlistAdds.push_back(*sidlist);
    return 0;
}

extern "C" int __wrap_vpp_sidlist_del(vpp_ip_addr_t *bsid)
{
    SWSS_LOG_ENTER();
    vppMock().sidlistDeletes.push_back(*bsid);
    return 0;
}

extern "C" int __wrap_vpp_sr_steer_add_del(vpp_sr_steer_t *steer, bool is_del)
{
    SWSS_LOG_ENTER();
    auto& mock = vppMock();
    mock.srSteerCalls.push_back({*steer, is_del});
    mock.calls.push_back({"vpp_sr_steer_add_del", "", 0, 0, !is_del});
    return mock.srSteerResult;
}

extern "C" int __wrap_vpp_sr_set_encap_source(vpp_ip_addr_t *source)
{
    SWSS_LOG_ENTER();
    auto& mock = vppMock();
    mock.srEncapSources.push_back(*source);
    mock.calls.push_back({"vpp_sr_set_encap_source", "", 0, 0, false});
    return mock.srEncapSourceResult;
}

extern "C" int __wrap_sw_interface_set_unnumbered(uint32_t tunnelIndex, uint32_t ownerIndex, bool is_add)
{
    SWSS_LOG_ENTER();

    auto& mock = vppMock();
    mock.calls.push_back({"sw_interface_set_unnumbered", "", tunnelIndex, ownerIndex, is_add});
    return mock.setUnnumberedResult;
}

extern "C" int __wrap_vpp_classify_set_interface_l2_tables_by_index(uint32_t sw_if_index,
        uint32_t ip4_table_index, uint32_t ip6_table_index, uint32_t other_table_index, bool is_input)
{
    SWSS_LOG_ENTER();

    vppMock().l2ClassifyBindings.push_back(
            {sw_if_index, {ip4_table_index, ip6_table_index, other_table_index}, is_input});
    return 0;
}

extern "C" int __wrap_vpp_intf_stats_query(const char *name, vpp_interface_stats_t *stats)
{
    SWSS_LOG_ENTER();
    ++vppMock().statsCalls;
    *stats = vppMock().interfaceStats[name];
    return vppMock().statsResult;
}

extern "C" int __wrap_create_bvi_interface(uint8_t *mac_address, uint32_t instance)
{
    SWSS_LOG_ENTER();
    ++vppMock().interfaceCreates;
    if (!vppMock().interfaces.insert("bvi" + std::to_string(instance)).second)
    {
        return -1;
    }
    vppMock().calls.push_back({"create_bvi_interface", macStr(mac_address), instance, 0, true});
    return 0;
}

extern "C" int __wrap_delete_bvi_interface(const char *name)
{
    SWSS_LOG_ENTER();
    if (vppMock().deleteResult != 0)
    {
        return vppMock().deleteResult;
    }
    vppMock().actions.erase(name);
    vppMock().adminUp.erase(name);
    vppMock().mtus.erase(name);
    vppMock().mplsReferences.erase(name);
    if (vppMock().interfaces.erase(name) != 1)
    {
        return -1;
    }
    vppMock().calls.push_back({"delete_bvi_interface", name ? name : "", 0, 0, false});
    return 0;
}

extern "C" int __wrap_create_sub_interface(const char *parent, uint32_t id, uint16_t vlan)
{
    SWSS_LOG_ENTER();
    ++vppMock().interfaceCreates;
    vppMock().calls.push_back({"create_sub_interface", parent, vlan, id, true});
    return vppMock().interfaces.insert(std::string(parent) + "." + std::to_string(id)).second ? 0 : -1;
}

extern "C" int __wrap_create_vlan_sub_interface(const char *parent, uint32_t id, uint16_t vlan)
{
    SWSS_LOG_ENTER();

    return __wrap_create_sub_interface(parent, id, vlan);
}

extern "C" int __wrap_delete_sub_interface(const char *parent, uint32_t id)
{
    SWSS_LOG_ENTER();
    vppMock().calls.push_back({"delete_sub_interface", parent, id, id, false});
    return __wrap_delete_bvi_interface((std::string(parent) + "." + std::to_string(id)).c_str());
}

extern "C" int __wrap_configure_lcp_interface(const char *name, const char *hostif_name, bool add)
{
    SWSS_LOG_ENTER();
    if (add)
    {
        if (vppMock().lcpResult != 0)
        {
            return vppMock().lcpResult;
        }
        if (!vppMock().lcpPairs.insert(name).second)
        {
            return -1;
        }
        vppMock().calls.push_back({"configure_lcp_interface",
                std::string(name ? name : "") + " " + (hostif_name ? hostif_name : ""), 0, 0, true});
        return 0;
    }
    if (vppMock().lcpPairs.erase(name) != 1)
    {
        return -1;
    }
    vppMock().calls.push_back({"configure_lcp_interface",
            std::string(name ? name : "") + " " + (hostif_name ? hostif_name : ""), 0, 0, false});
    return 0;
}

extern "C" int __wrap_set_sw_interface_l2_bridge(const char *name, uint32_t bd_id, bool add, uint32_t port_type)
{
    SWSS_LOG_ENTER();
    if (add)
    {
        vppMock().bridgePorts.insert(name);
        vppMock().bdMembers[bd_id].insert(name);
    }
    else
    {
        vppMock().bridgePorts.erase(name);
        vppMock().bdMembers[bd_id].erase(name);
    }
    vppMock().calls.push_back({"set_sw_interface_l2_bridge", name ? name : "", bd_id, port_type, add});
    return 0;
}

extern "C" int __wrap_refresh_interfaces_list() {
    SWSS_LOG_ENTER();
    return 0;
}
extern "C" void __wrap_vpp_set_mac_event_cb(vpp_mac_event_cb_fn, void *) {
    SWSS_LOG_ENTER();
}
extern "C" int __wrap_vpp_l2fib_dump(uint32_t, vpp_l2fib_entry_cb_fn cb, void *ctx)
{
    SWSS_LOG_ENTER();
    ++vppMock().l2fibDumpCalls;
    if (vppMock().l2fibDumpFailures > 0)
    {
        --vppMock().l2fibDumpFailures;
        return -1;
    }
    if (vppMock().l2fibDumpResult == 0)
    {
        for (const auto& entry : vppMock().l2fib)
        {
            cb(&entry, ctx);
        }
    }
    return vppMock().l2fibDumpResult;
}
extern "C" int __wrap_vpp_bfd_session_dump(vpp_bfd_session_cb_fn cb, void *ctx)
{
    SWSS_LOG_ENTER();
    ++vppMock().bfdDumpCalls;
    if (vppMock().bfdDumpResult == 0)
    {
        for (const auto& session : vppMock().bfdSessions)
        {
            cb(&session, ctx);
        }
    }
    return vppMock().bfdDumpResult;
}

static std::string vppAddrStr(const vpp_ip_addr_t *addr)
{
    SWSS_LOG_ENTER();
    char buf[INET6_ADDRSTRLEN] = {};
    if (addr->sa_family == AF_INET)
    {
        inet_ntop(AF_INET, &addr->addr.ip4.sin_addr, buf, sizeof(buf));
    }
    else
    {
        inet_ntop(AF_INET6, &addr->addr.ip6.sin6_addr, buf, sizeof(buf));
    }
    return buf;
}

/*
 * bfd_udp_* calls, recorded in bfdCalls and bfdTosCalls, and in calls as
 * name: interface; id: detect multiplier, or the TOS; flag: multihop.
 */
extern "C" int __wrap_bfd_udp_add(bool multihop, const char *hwif_name, vpp_ip_addr_t *local_addr,
        vpp_ip_addr_t *peer_addr, uint8_t detect_mult, uint32_t desired_min_tx, uint32_t required_min_rx)
{
    SWSS_LOG_ENTER();
    std::string hwif = hwif_name ? hwif_name : "";
    vppMock().bfdCalls.push_back({true, multihop, hwif, vppAddrStr(local_addr), vppAddrStr(peer_addr),
            detect_mult, desired_min_tx, required_min_rx});
    vppMock().calls.push_back({"bfd_udp_add", hwif, detect_mult, 0, multihop});
    return vppMock().bfdAddResult;
}

extern "C" int __wrap_bfd_udp_del(bool multihop, const char *hwif_name, vpp_ip_addr_t *local_addr,
        vpp_ip_addr_t *peer_addr)
{
    SWSS_LOG_ENTER();
    std::string hwif = hwif_name ? hwif_name : "";
    vppMock().bfdCalls.push_back({false, multihop, hwif, vppAddrStr(local_addr), vppAddrStr(peer_addr), 0, 0, 0});
    vppMock().calls.push_back({"bfd_udp_del", hwif, 0, 0, multihop});
    return vppMock().bfdDelResult;
}

extern "C" int __wrap_bfd_udp_set_tos(uint8_t tos)
{
    SWSS_LOG_ENTER();
    vppMock().bfdTosCalls.push_back(tos);
    vppMock().calls.push_back({"bfd_udp_set_tos", "", tos, 0, false});
    return vppMock().bfdTosResult;
}
extern "C" int __wrap_vpp_bridge_domain_set_mac_age(uint32_t bd_id, uint8_t mac_age)
{
    SWSS_LOG_ENTER();
    // VPP rejects a bridge domain it doesn't have
    bool fails = vppMock().macAgeFailures.count(bd_id) != 0 || vppMock().bdMembers.count(bd_id) == 0;
    vppMock().calls.push_back({"vpp_bridge_domain_set_mac_age", std::to_string(bd_id), bd_id, mac_age, !fails});
    if (fails)
    {
        return -1;
    }
    vppMock().bdMacAges[bd_id] = mac_age;
    return 0;
}
extern "C" int __wrap_vpp_ip_flow_hash_set(uint32_t vrf_id, uint32_t, int addr_family) {
    SWSS_LOG_ENTER();
    vppMock().calls.push_back({"vpp_ip_flow_hash_set", "", vrf_id, 0, addr_family == AF_INET6});
    return 0;
}
extern "C" int __wrap_set_interface_vrf(const char *name, uint32_t subId, uint32_t table, bool is_ipv6)
{
    SWSS_LOG_ENTER();
    ++vppMock().vrfSetCalls;
    const int result = (vppMock().setVrfFailsIpv6Only && !is_ipv6) ? 0 : vppMock().setVrfResult;
    if (result == 0)
    {
        const auto ifname = std::string(name) + (subId ? "." + std::to_string(subId) : "");
        (is_ipv6 ? vppMock().interfaceVrfs6 : vppMock().interfaceVrfs)[ifname] = table;
        vppMock().calls.push_back({"set_interface_vrf", name ? name : "", table, subId, is_ipv6});
    }
    return result;
}

extern "C" int __wrap_get_interface_vrf(const char *name, bool is_ipv6, uint32_t *table)
{
    SWSS_LOG_ENTER();
    *table = (is_ipv6 ? vppMock().interfaceVrfs6 : vppMock().interfaceVrfs)[name];
    return vppMock().getVrfResult;
}

extern "C" int __wrap_ip_vrf_add(uint32_t table, const char *vrf_name, bool is_ipv6)
{
    SWSS_LOG_ENTER();
    vppMock().calls.push_back({"ip_vrf_add", vrf_name ? vrf_name : "", table, 0, is_ipv6});
    if (vppMock().vrfAddResult != 0)
    {
        return vppMock().vrfAddResult;
    }
    vppMock().vrfTables.insert(table);
    return 0;
}

extern "C" int __wrap_ip_vrf_del(uint32_t table, const char *vrf_name, bool is_ipv6)
{
    SWSS_LOG_ENTER();
    vppMock().calls.push_back({"ip_vrf_del", vrf_name ? vrf_name : "", table, 0, is_ipv6});
    if (vppMock().vrfDelResult != 0 && is_ipv6 == vppMock().vrfDelFailsIpv6)
    {
        return vppMock().vrfDelResult;
    }
    vppMock().vrfTables.erase(table);
    return 0;
}

extern "C" int __wrap_interface_ip_address_del_all(const char *) {
    SWSS_LOG_ENTER();
    return 0;
}

extern "C" {

int __wrap_init_vpp_client() {
    SWSS_LOG_ENTER();
    return 0;
}
// the event thread waits for VPP to write to the event socket between passes
int __wrap_vpp_wait_for_events(int) {
    SWSS_LOG_ENTER();
    g_vppEventWaits++;
    // like poll(): returns once there is something to read, or after the interval
    if (!vppEventsPending())
    {
        usleep(10 * 1000);
    }
    return recordVppEventCall("vpp_wait_for_events", vppEventsPending() ? 1 : 0);
}
int __wrap_vpp_drain_events() {
    SWSS_LOG_ENTER();
    return recordVppEventCall("vpp_drain_events", 0);
}
int __wrap_vpp_sync_for_events() {
    SWSS_LOG_ENTER();
    int result = 0;
    {
        std::lock_guard<std::mutex> lock(g_vppEventsMutex);
        if (g_vppPingFailures > 0)
        {
            --g_vppPingFailures;
            result = -1;
        }
    }
    return recordVppEventCall("vpp_sync_for_events", result);
}
vpp_event_info_t * __wrap_vpp_ev_dequeue() {
    SWSS_LOG_ENTER();
    std::lock_guard<std::mutex> lock(g_vppEventsMutex);
    if (g_vppEvents.empty())
    {
        return NULL;
    }
    auto *ev = g_vppEvents.front();
    g_vppEvents.pop_front();
    return ev;
}

/*
 * VPP's vnet_sw_interface_set_flags() refuses admin up on a sub-interface whose
 * parent ("super-interface") is admin down, and sw_interface_set_flags returns
 * -1 for it. Admin down is always accepted.
 */
int __wrap_interface_set_state(const char *hwif_name, bool is_up)
{
    SWSS_LOG_ENTER();

    std::string name = hwif_name ? hwif_name : "";

    int ret = vppMock().adminResult;
    vppMock().adminResult = 0;

    auto dot = name.rfind('.');

    if (ret == 0 && is_up && dot != std::string::npos && !vppMock().isAdminUp(name.substr(0, dot)))
    {
        ret = -1;
    }
    else if (ret == 0)
    {
        vppMock().adminUp[name] = is_up;
    }

    vppMock().calls.push_back({"interface_set_state", name, 0, (uint32_t)ret, is_up});
    return ret;
}

int __wrap_interface_get_state(const char *hwif_name, bool *link_is_up)
{
    SWSS_LOG_ENTER();
    auto it = vppMock().linkUp.find(hwif_name ? hwif_name : "");
    *link_is_up = it != vppMock().linkUp.end() && it->second;
    return 0;
}

int __wrap_interface_set_promiscuous(const char *hwif_name, bool enable) {
    SWSS_LOG_ENTER();
    return 0;
}

/*
 * IPv6 link enable/disable, recorded as name: interface, sub_id: the returned
 * status, flag: enable. VPP reference counts these, so the mock does too, and
 * it counts them the way VPP does: ip6_link_enable() takes the lock even when
 * it reports VALUE_EXIST for an interface someone else enabled first, while
 * IP6_NOT_ENABLED means ip6_link_disable() found no lock to drop.
 */
int __wrap_sw_interface_ip6_enable_disable(const char *hwif_name, bool enable)
{
    SWSS_LOG_ENTER();

    std::string name = hwif_name ? hwif_name : "";

    const int VPP_API_ERROR_VALUE_EXIST = -81;

    int ret = vppMock().ip6EnableResult;

    if (enable && (ret == 0 || ret == VPP_API_ERROR_VALUE_EXIST))
    {
        vppMock().ip6Locks[name]++;
    }
    else if (!enable && ret == 0)
    {
        vppMock().ip6Locks[name]--;
    }

    vppMock().calls.push_back({"sw_interface_ip6_enable_disable", name, 0, (uint32_t)ret, enable});

    return ret;
}

// Recorded as name: interface, sub_id: the returned status.
int __wrap_sw_interface_set_mac(const char *hwif_name, uint8_t *mac_address)
{
    SWSS_LOG_ENTER();

    std::string name = hwif_name ? hwif_name : "";

    int ret = vppMock().macResult;

    if (ret == 0 && mac_address != nullptr)
    {
        char mac[18];
        snprintf(mac, sizeof(mac), "%02x:%02x:%02x:%02x:%02x:%02x",
                mac_address[0], mac_address[1], mac_address[2],
                mac_address[3], mac_address[4], mac_address[5]);
        vppMock().macs[name] = mac;
    }

    vppMock().calls.push_back({"sw_interface_set_mac", name, 0, (uint32_t)ret, true});

    return ret;
}

/*
 * Neighbor programming. Recorded as name: interface for the interface flag and
 * the adjacency, empty for a route; id: the route's prefix length; sub_id: the
 * returned status; flag: enable or is_add.
 */
int __wrap_sw_interface_set_ip_directed_broadcast(const char *hwif_name, bool enable)
{
    SWSS_LOG_ENTER();

    int ret = vppMock().directedBcastResult;

    vppMock().calls.push_back({"sw_interface_set_ip_directed_broadcast",
            hwif_name ? hwif_name : "", 0, (uint32_t)ret, enable});

    return ret;
}

int __wrap_ip4_nbr_add_del(const char *hwif_name, uint32_t sw_if_index, struct sockaddr_in *addr,
        bool is_static, bool no_fib_entry, uint8_t *mac, bool is_add)
{
    SWSS_LOG_ENTER();

    vppMock().calls.push_back({"ip4_nbr_add_del", hwif_name ? hwif_name : "",
            addr ? addr->sin_addr.s_addr : 0, 0, is_add});

    VppIpv4NeighborCall call{sw_if_index, {}, no_fib_entry, is_add};
    if (mac)
    {
        std::copy_n(mac, call.mac.size(), call.mac.begin());
    }
    vppMock().ipv4NeighborCalls.push_back(call);

    return consumeResult(vppMock().ip4NbrResults);
}

int __wrap_set_l2_interface_vlan_tag_rewrite(const char *hwif_name, uint32_t tag1, uint32_t tag2, uint32_t push_dot1q, uint32_t vtr_op) {
    SWSS_LOG_ENTER();
    return 0;
}
int __wrap_set_bridge_domain_flags(uint32_t bd_id, vpp_bd_flags_t flag, bool enable) {
    SWSS_LOG_ENTER();
    return 0;
}

int __wrap_bridge_domain_get_member_count(uint32_t bd_id, uint32_t *member_count)
{
    SWSS_LOG_ENTER();

    auto bd = vppMock().bdMembers.find(bd_id);

    *member_count = bd == vppMock().bdMembers.end() ? 0 : static_cast<uint32_t>(bd->second.size());
    return 0;
}

int __wrap_vpp_bridge_domain_add_del(uint32_t bridge_id, bool is_add) {
    SWSS_LOG_ENTER();
    if (!is_add)
    {
        vppMock().bdMembers.erase(bridge_id);
        vppMock().bdMacAges.erase(bridge_id);
    }
    return 0;
}
uint32_t __wrap_vpp_get_swif_idx_by_name(const char *hwif_name)
{
    SWSS_LOG_ENTER();

    return lookupSwIfIndex(hwif_name);
}

int __wrap_get_sw_if_idx(const char *ifname)
{
    SWSS_LOG_ENTER();

    uint32_t idx = lookupSwIfIndex(ifname);

    return idx == static_cast<uint32_t>(-1) ? -1 : static_cast<int>(idx);
}

// Replays vppMock().dropReasonStats the way vpp_stats_dump() walks a simple
// counter vector: one callback per thread and index.
int __wrap_vpp_drop_reason_stats_dump(vpp_drop_reason_stats_cb cb, void *data)
{
    SWSS_LOG_ENTER();

    ++vppMock().dropReasonDumpCalls;

    if (vppMock().dropReasonDumpResult != 0)
    {
        return vppMock().dropReasonDumpResult;
    }

    for (const auto& reason: vppMock().dropReasonStats)
    {
        for (const auto& port: reason.second)
        {
            for (auto value: port.second)
            {
                cb(reason.first.c_str(), port.first, value, data);
            }
        }
    }

    return 0;
}

int __wrap_vpp_sonic_ext_copp_ifout_bind(uint16_t ethertype, const char *policer_name,
        bool is_bind, bool match_ip4_ttl_expiring) {
    SWSS_LOG_ENTER();
    vppMock().coppIfoutBindCalls.push_back({ethertype, is_bind});
    return 0;
}

int __wrap_vpp_lcp_ethertype_enable(uint16_t ethertype) {
    SWSS_LOG_ENTER();
    vppMock().lcpEthertypes.push_back(ethertype);
    return vppMock().lcpEthertypeResult;
}

// Adds only the nodes in vppMock().nodeNexts
int __wrap_vpp_add_node_next(const char *node_name, const char *next_name, uint32_t *next_index) {
    SWSS_LOG_ENTER();
    auto next = vppMock().nodeNexts.find(next_name);
    if (next == vppMock().nodeNexts.end())
    {
        return -1;
    }
    *next_index = next->second;
    return 0;
}

/*
 * vpp_nat44_* calls. Recorded as name: interface, or the mapping for a static
 * mapping; id: table, or the session count; flag: is_add or enable.
 */
bool __wrap_vpp_nat44_ed_supported()
{
    SWSS_LOG_ENTER();

    return vppMock().natSupported;
}

int __wrap_vpp_nat44_ed_enable_disable(bool enable, uint32_t sessions)
{
    SWSS_LOG_ENTER();

    vppMock().calls.push_back({"vpp_nat44_ed_enable_disable", "", sessions, 0, enable});
    return 0;
}

int __wrap_vpp_nat44_forwarding_enable_disable(bool enable)
{
    SWSS_LOG_ENTER();

    vppMock().calls.push_back({"vpp_nat44_forwarding_enable_disable", "", 0, 0, enable});
    return 0;
}

int __wrap_vpp_nat44_ed_output_interface_add_del(const char *hwif_name, bool is_add)
{
    SWSS_LOG_ENTER();

    vppMock().calls.push_back({"vpp_nat44_ed_output_interface_add_del", hwif_name ? hwif_name : "", 0, 0, is_add});
    return 0;
}

int __wrap_vpp_nat44_static_mapping_add_del(const vpp_nat44_static_mapping_t *m, bool is_add)
{
    SWSS_LOG_ENTER();

    char l[INET_ADDRSTRLEN], e[INET_ADDRSTRLEN];

    inet_ntop(AF_INET, &m->local, l, sizeof(l));
    inet_ntop(AF_INET, &m->external, e, sizeof(e));

    // name: "local:port>external:port/protocol" (no ports for an address-only mapping); id: table
    std::string name = m->addr_only
        ? std::string(l) + ">" + e
        : std::string(l) + ":" + std::to_string(m->local_port) + ">" + e + ":" +
          std::to_string(m->external_port) + "/" + std::to_string(m->protocol);

    vppMock().calls.push_back({"vpp_nat44_static_mapping_add_del", name, m->vrf_id, 0, is_add});
    return 0;
}

int __wrap_vpp_nat44_user_sessions_dump(struct in_addr inside_addr, uint32_t vrf_id,
                                        vpp_nat44_session_cb_fn cb, void *ctx)
{
    SWSS_LOG_ENTER();

    for (auto &s: vppMock().natSessions[inside_addr.s_addr])
    {
        cb(&s, ctx);
    }

    return 0;
}

int __wrap_vpp_macsec_port_add_del(uint32_t sw_if_index, uint8_t direction,
                                   uint8_t encrypt, uint8_t send_sci,
                                   uint8_t replay_protect, uint32_t replay_window,
                                   bool is_add)
{
    SWSS_LOG_ENTER();

    vppMock().macsecPortCalls.push_back(
            {sw_if_index, direction, encrypt, send_sci, replay_protect,
             replay_window, is_add});
    vppMock().calls.push_back(
            {"vpp_macsec_port_add_del", "", sw_if_index, direction, is_add});

    if (is_add && encrypt == 0)
    {
        return -9;
    }

    return vppMock().macsecPortResult;
}

int __wrap_vpp_macsec_sc_add_del(uint32_t sw_if_index, uint8_t direction,
                                 uint64_t sci, uint8_t cipher_suite,
                                 uint8_t explicit_sci, uint8_t conf_offset,
                                 bool is_add)
{
    SWSS_LOG_ENTER();

    vppMock().macsecScCalls.push_back(
            {sw_if_index, direction, sci, cipher_suite, explicit_sci,
             conf_offset, is_add});
    vppMock().calls.push_back(
            {"vpp_macsec_sc_add_del", "", sw_if_index, direction, is_add});
    return vppMock().macsecScResult;
}

int __wrap_vpp_macsec_sc_set_encoding_an(uint32_t sw_if_index, uint64_t sci,
                                         uint8_t an)
{
    SWSS_LOG_ENTER();

    vppMock().macsecEncodingAnCalls.push_back({sw_if_index, sci, an});
    vppMock().calls.push_back(
            {"vpp_macsec_sc_set_encoding_an", "", sw_if_index, an, false});
    return 0;
}

int __wrap_vpp_macsec_sa_add_del(uint32_t sw_if_index, uint8_t direction,
                                 uint64_t sci, uint8_t an, const uint8_t sak[32],
                                 uint8_t sak_len, const uint8_t salt[12],
                                 uint32_t ssci, uint8_t xpn_en, uint64_t init_xpn,
                                 bool is_add, uint32_t *sa_index)
{
    SWSS_LOG_ENTER();

    VppMacsecSaCall call{};

    call.sw_if_index = sw_if_index;
    call.direction = direction;
    call.sci = sci;
    call.an = an;
    call.sak_len = sak_len;
    call.ssci = ssci;
    call.xpn_en = xpn_en;
    call.init_xpn = init_xpn;
    call.is_add = is_add;

    if (sak)
    {
        memcpy(call.sak, sak, sizeof(call.sak));
    }

    if (salt)
    {
        memcpy(call.salt, salt, sizeof(call.salt));
    }

    if (vppMock().macsecSaResult != 0)
    {
        vppMock().macsecSaCalls.push_back(call);
        return vppMock().macsecSaResult;
    }

    if (is_add)
    {
        call.sa_index = vppMock().nextMacsecSaIndex++;
        if (sa_index)
        {
            *sa_index = call.sa_index;
        }
    }

    vppMock().macsecSaCalls.push_back(call);
    vppMock().calls.push_back(
            {"vpp_macsec_sa_add_del", "", sw_if_index, an, is_add});
    return 0;
}

int __wrap_vpp_macsec_sa_set_xpn(uint32_t sw_if_index, uint8_t direction,
                                 uint64_t sci, uint8_t an, uint64_t xpn)
{
    SWSS_LOG_ENTER();

    vppMock().macsecXpnCalls.push_back({sw_if_index, direction, sci, an, xpn});
    vppMock().calls.push_back(
            {"vpp_macsec_sa_set_xpn", "", sw_if_index, an, false});
    return vppMock().macsecXpnResult;
}

int __wrap_vpp_macsec_sa_get_stats(uint32_t sa_index, vpp_macsec_sa_stats_t *stats)
{
    SWSS_LOG_ENTER();

    if (stats == nullptr)
    {
        return -1;
    }

    auto it = vppMock().macsecSaStats.find(sa_index);

    if (it == vppMock().macsecSaStats.end())
    {
        memset(stats, 0, sizeof(*stats));
        return 0;
    }

    *stats = it->second;
    return 0;
}

int __wrap_vpp_macsec_sa_clear_stats(uint32_t sw_if_index, uint8_t direction,
                                     uint64_t sci, uint8_t an)
{
    SWSS_LOG_ENTER();

    vppMock().calls.push_back(
            {"vpp_macsec_sa_clear_stats", "", sw_if_index, an, false});
    return 0;
}

}
