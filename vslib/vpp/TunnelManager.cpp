#include <algorithm>
#include <cerrno>
#include <climits>
#include <cstring>
#include <functional>

#include <fcntl.h>
#include <limits.h>
#include <unistd.h>

#include "SwitchVppUtils.h"
#include "SwitchVpp.h"
#include "SaiObjectDB.h"
#include "TunnelManager.h"
#include "IpVrfInfo.h"
#include "VppTransaction.h"

#include "meta/sai_serialize.h"

#include "swss/logger.h"

#include "vppxlate/SaiVppXlate.h"

using namespace saivs;

#define CHECK_STATUS_W_MSG(status, msg, ...) {                                  \
    sai_status_t _status = (status);                            \
    if (_status != SAI_STATUS_SUCCESS) { \
        char buffer[512]; \
        snprintf(buffer, 512, msg, ##__VA_ARGS__); \
        SWSS_LOG_ERROR("%s: status %d", buffer, status); \
        return _status; } }

namespace
{
struct VxlanTermMatch
{
    sai_object_id_t tunnel_oid = SAI_NULL_OBJECT_ID;
    sai_ip_address_t local_ip{};
    sai_ip_address_t remote_ip{};
};

sai_status_t get_exact_vxlan_term_match(
    _In_ const SaiObject* term_obj,
    _Out_ VxlanTermMatch& match,
    _Out_ bool& applicable)
{
    SWSS_LOG_ENTER();

    applicable = false;

    sai_attribute_t attr;

    attr.id = SAI_TUNNEL_TERM_TABLE_ENTRY_ATTR_TUNNEL_TYPE;
    if (term_obj->get_attr(attr) != SAI_STATUS_SUCCESS ||
        attr.value.s32 != SAI_TUNNEL_TYPE_VXLAN) {
        return SAI_STATUS_SUCCESS;
    }

    attr.id = SAI_TUNNEL_TERM_TABLE_ENTRY_ATTR_TYPE;
    if (term_obj->get_mandatory_attr(attr) != SAI_STATUS_SUCCESS) {
        return SAI_STATUS_MANDATORY_ATTRIBUTE_MISSING;
    }
    if (attr.value.s32 != SAI_TUNNEL_TERM_TABLE_ENTRY_TYPE_P2P) {
        // Source-independent L2 termination is outside the static T0 scope.
        // Preserve the SAI object without silently widening it in VPP.
        return SAI_STATUS_SUCCESS;
    }

    attr.id = SAI_TUNNEL_TERM_TABLE_ENTRY_ATTR_ACTION_TUNNEL_ID;
    if (term_obj->get_mandatory_attr(attr) != SAI_STATUS_SUCCESS) {
        return SAI_STATUS_MANDATORY_ATTRIBUTE_MISSING;
    }
    match.tunnel_oid = attr.value.oid;

    attr.id = SAI_TUNNEL_TERM_TABLE_ENTRY_ATTR_DST_IP;
    if (term_obj->get_mandatory_attr(attr) != SAI_STATUS_SUCCESS) {
        return SAI_STATUS_MANDATORY_ATTRIBUTE_MISSING;
    }
    match.local_ip = attr.value.ipaddr;

    attr.id = SAI_TUNNEL_TERM_TABLE_ENTRY_ATTR_SRC_IP;
    if (term_obj->get_mandatory_attr(attr) != SAI_STATUS_SUCCESS) {
        return SAI_STATUS_MANDATORY_ATTRIBUTE_MISSING;
    }
    match.remote_ip = attr.value.ipaddr;

    if ((match.local_ip.addr_family != SAI_IP_ADDR_FAMILY_IPV4 &&
         match.local_ip.addr_family != SAI_IP_ADDR_FAMILY_IPV6) ||
        match.remote_ip.addr_family != match.local_ip.addr_family) {
        return SAI_STATUS_INVALID_PARAMETER;
    }

    applicable = true;
    return SAI_STATUS_SUCCESS;
}

// Bind a decap BVI to its VRF in both address families: the tunnel carries
// IPv4 and IPv6, and an inner IPv6 packet would otherwise be routed in
// table 0.
int set_decap_bvi_table(
    _In_ const char *hw_bvi_ifname,
    _In_ uint32_t vrf_id)
{
    SWSS_LOG_ENTER();

    int ret = set_interface_vrf(hw_bvi_ifname, 0, vrf_id, false);
    if (ret == 0) {
        ret = set_interface_vrf(hw_bvi_ifname, 0, vrf_id, true);
    }
    return ret;
}

// VPP creates a bridge domain with its first interface but does not delete it
// with its last, and refuses to delete one with members (BD_IN_USE). Skip the
// delete when a member is left, so the log names the member instead.
int detach_bvi_and_delete_bridge_domain(
    _In_ const char *hw_bvi_ifname,
    _In_ uint32_t bd_id)
{
    SWSS_LOG_ENTER();

    int ret = set_sw_interface_l2_bridge(hw_bvi_ifname, bd_id, false, VPP_API_PORT_TYPE_BVI);
    if (ret != 0) {
        SWSS_LOG_ERROR("Failed to detach %s from bridge domain %u, so the bridge domain is kept",
                       hw_bvi_ifname, bd_id);
        return ret;
    }
    uint32_t member_count = 0;
    if (bridge_domain_get_member_count(bd_id, &member_count) == 0 && member_count != 0) {
        SWSS_LOG_ERROR("Bridge domain %u still has %u members after %s left it, so it is kept",
                       bd_id, member_count, hw_bvi_ifname);
        return -1;
    }
    return vpp_bridge_domain_add_del(bd_id, false);
}

std::vector<std::shared_ptr<SaiDBObject>> get_tunnel_mappers(
    _In_ SwitchVpp* switch_db,
    _In_ const SaiObject* tunnel_obj,
    _In_ sai_attr_id_t link_attr_id)
{
    SWSS_LOG_ENTER();

    std::vector<std::shared_ptr<SaiDBObject>> mappers;
    sai_attribute_t attr;
    sai_object_id_t obj_list[MAX_OBJLIST_LEN];

    attr.id = link_attr_id;
    attr.value.objlist.count = MAX_OBJLIST_LEN;
    attr.value.objlist.list = obj_list;
    if (tunnel_obj->get_attr(attr) != SAI_STATUS_SUCCESS) {
        return mappers;
    }
    for (uint32_t i = 0; i < attr.value.objlist.count; i++) {
        auto mapper = switch_db->get_sai_object(
            SAI_OBJECT_TYPE_TUNNEL_MAP,
            sai_serialize_object_id(attr.value.objlist.list[i]));
        if (mapper) {
            mappers.push_back(mapper);
        }
    }
    return mappers;
}

bool tunnel_uses_mapper(
    _In_ const SaiObject* tunnel_obj,
    _In_ sai_object_id_t tunnel_map_oid)
{
    SWSS_LOG_ENTER();

    const sai_attr_id_t attrs[] = {
        SAI_TUNNEL_ATTR_ENCAP_MAPPERS,
        SAI_TUNNEL_ATTR_DECAP_MAPPERS,
    };
    for (sai_attr_id_t attr_id : attrs) {
        sai_attribute_t attr;
        sai_object_id_t obj_list[MAX_OBJLIST_LEN];

        attr.id = attr_id;
        attr.value.objlist.count = MAX_OBJLIST_LEN;
        attr.value.objlist.list = obj_list;
        if (tunnel_obj->get_attr(attr) != SAI_STATUS_SUCCESS) {
            continue;
        }
        for (uint32_t i = 0; i < attr.value.objlist.count; i++) {
            if (attr.value.objlist.list[i] == tunnel_map_oid) {
                return true;
            }
        }
    }
    return false;
}

}

TunnelManager::TunnelManager(SwitchVpp* switch_db): m_switch_db(switch_db)
{
    SWSS_LOG_ENTER();

    m_router_mac = {0, 0, 0, 0, 0, 1};
    m_vxlan_port = 4789;

    m_netdev_master = TunnelManager::read_netdev_master;
    m_disable_ipv6 = TunnelManager::disable_netdev_ipv6;
    m_add_tc_redirect = [this](const std::string& tap, const std::string& vrf) {
        SWSS_LOG_ENTER();
        return m_switch_db->add_tc_filter_redirect_to_vrf(tap, vrf);
    };
    m_del_tc_redirect = [this](const std::string& tap) {
        SWSS_LOG_ENTER();
        m_switch_db->del_tc_filter_redirect(tap);
    };
}

const std::array<uint8_t, 6>&
TunnelManager::get_router_mac() const
{
    SWSS_LOG_ENTER();

    return m_router_mac;
}

void
TunnelManager::set_router_mac(const sai_attribute_t* attr)
{
    SWSS_LOG_ENTER();

    for (int i = 0; i < 6; ++i) {
        m_router_mac[i] = attr->value.mac[i];
    }
}

void
TunnelManager::set_vxlan_port(const sai_attribute_t* attr)
{
    SWSS_LOG_ENTER();

    // VPP makes a tunnel with port 0 on the default port, and keys it so
    m_vxlan_port = attr->value.u16 ? attr->value.u16 : 4789;
}

sai_status_t
TunnelManager::get_tunnel_if(
    _In_  sai_object_id_t nexthop_oid,
    _In_  sai_object_id_t vrf_oid,
    _Out_ u_int32_t &sw_if_index,
    _In_  bool allow_create,
    _Inout_ sai_ip_address_t *nh_addr)
{
    SWSS_LOG_ENTER();

    auto it = m_tunnel_encap_nexthop_map.find(nexthop_oid);
    if (it != m_tunnel_encap_nexthop_map.end()) {
        auto find_interface = [&]() {
            const auto& entries = it->second;
            if (entries.size() == 1 &&
                (entries.front().any_vrf ||
                 !entries.front().tunnel_data.ip_vrf ||
                 entries.front().tunnel_data.ip_vrf->m_obj_id == vrf_oid)) {
                sw_if_index = entries.front().tunnel_data.sw_if_index;
                if (nh_addr) {
                    *nh_addr = entries.front().nbr_ip;
                }
                return true;
            }
            for (const auto& entry : entries) {
                if (entry.tunnel_data.ip_vrf &&
                    entry.tunnel_data.ip_vrf->m_obj_id == vrf_oid) {
                    sw_if_index = entry.tunnel_data.sw_if_index;
                    if (nh_addr) {
                        *nh_addr = entry.nbr_ip;
                    }
                    return true;
                }
            }
            return false;
        };
        // A route removed keeps the call as it was: VPP no longer has the
        // route through a tunnel that is gone. A route added through it would
        // be a path with no interface, which VPP resolves through the
        // underlay, unencapsulated.
        auto found_status = [&]() -> sai_status_t {
            if (allow_create && sw_if_index == UINT32_MAX) {
                SWSS_LOG_ERROR("VXLAN tunnel of next hop %s is gone from VPP",
                               sai_serialize_object_id(nexthop_oid).c_str());
                return SAI_STATUS_FAILURE;
            }
            return SAI_STATUS_SUCCESS;
        };
        if (find_interface()) {
            return found_status();
        }
        // A later VNET can reuse this next hop in a new VRF. Resolve its
        // current mapper on route creation without replacing active profiles.
        if (allow_create) {
            auto next_hop = m_switch_db->get_sai_object(
                SAI_OBJECT_TYPE_NEXT_HOP, sai_serialize_object_id(nexthop_oid));
            if (!next_hop) {
                return SAI_STATUS_FAILURE;
            }
            sai_status_t status = tunnel_encap_nexthop_action(
                next_hop.get(), Action::UPDATE, vrf_oid);
            if (status != SAI_STATUS_SUCCESS) {
                return status;
            }
            if (find_interface()) {
                return found_status();
            }
        }
        SWSS_LOG_ERROR("No mapped VXLAN VNI for next hop %s in VRF %s",
                       sai_serialize_object_id(nexthop_oid).c_str(),
                       sai_serialize_object_id(vrf_oid).c_str());
        return SAI_STATUS_FAILURE;
    }

    // Fall through to IPIP encap nexthop map
    return m_switch_db->m_tunnel_mgr_ipip.get_tunnel_if(nexthop_oid, sw_if_index);
}

/**
 * VxLAN tunnel is created in response to the creation of a tunnel encap nexthop entry. This assumes VxLAN tunnel is bidirectional and symmetric.
 * The local VTEP sends packet through the tunnel to the remote VTEP. The remote VTEP sends packet back to the local VTEP through the same tunnel with the same VNI.
 * Here is the VS config to be programmed in response to the creation of a tunnel encap nexthop entry:
 *
 * create vxlan tunnel src 1.0.0.1 dst 1.0.0.2 vni 3000
 * ip neighbor vxlan_tunnel0 1.0.0.2 00:00:00:00:00:01 no-fib-entry
 * ip route add 100.1.1.0/24 via 1.0.0.2 vxlan_tunnel0
 *
 * bvi create mac 00:00:00:00:00:01
 * set interface state bvi0 up
 * set interface ip address bvi0 0.0.0.2/32
 * set interface l2 bridge vxlan_tunnel0 3000 1
 * set interface l2 bridge bvi0 3000 bvi
 *
 * corresponding to below sonic config
 *   In CONFIG_DB
 *   "VXLAN_TUNNEL": {
 *        "test": {
 *           "src_ip": "1.0.0.1"
 *       }
 *   }
 *  "VNET": {
 *       "Vnet1": {
 *           "peer_list": "",
 *           "scope": "default",
 *           "vni": "3000",
 *           "vxlan_tunnel": "test"
 *       },
 *   }
 *   In APPL_DB
 *   "VNET_ROUTE_TUNNEL_TABLE:Vnet1:100.1.1.0/24":
 *         {
 *       "endpoint": "1.0.0.2"
 *         }
 */
sai_status_t
TunnelManager::tunnel_encap_nexthop_action(
                    _In_ const SaiObject* tunnel_nh_obj,
                    _In_ Action action,
                    _In_ sai_object_id_t vrf_oid)
{
    SWSS_LOG_ENTER();

    sai_attribute_t attr;
    sai_object_id_t object_id;

    SWSS_LOG_DEBUG("tunnel_encap_nexthop_action %s %s",
        action == Action::CREATE ? "CREATE" :
        action == Action::UPDATE ? "UPDATE" : "DELETE", tunnel_nh_obj->get_id().c_str());
    sai_deserialize_object_id(tunnel_nh_obj->get_id(), object_id);
    auto tunnel_obj = tunnel_nh_obj->get_linked_object(SAI_OBJECT_TYPE_TUNNEL, SAI_NEXT_HOP_ATTR_TUNNEL_ID);
    if (tunnel_obj == nullptr) {
        return SAI_STATUS_FAILURE;
    }
    attr.id = SAI_TUNNEL_ATTR_TYPE;
    CHECK_STATUS_W_MSG(tunnel_obj->get_attr(attr), "Missing SAI_TUNNEL_ATTR_TYPE in tunnel obj");

    if (attr.value.s32 == SAI_TUNNEL_TYPE_IPINIP) {
        return m_switch_db->m_tunnel_mgr_ipip.ipip_encap_nexthop_action(tunnel_nh_obj, tunnel_obj.get(), action);
    }

    if (attr.value.s32 != SAI_TUNNEL_TYPE_VXLAN) {
        SWSS_LOG_ERROR("Unsupported tunnel encap type %d in %s", attr.value.s32,
                        tunnel_obj->get_id().c_str());
        return SAI_STATUS_NOT_IMPLEMENTED;
    }

    if (action == Action::DELETE) {
        auto it = m_tunnel_encap_nexthop_map.find(object_id);
        if (it == m_tunnel_encap_nexthop_map.end()) {
            SWSS_LOG_ERROR("No VXLAN tunnel data for next hop %s",
                           tunnel_nh_obj->get_id().c_str());
            return SAI_STATUS_FAILURE;
        }
        sai_status_t status = remove_vxlan_encap_entries(object_id, it->second);
        if (status == SAI_STATUS_SUCCESS) {
            m_tunnel_encap_nexthop_map.erase(it);
        }
        return status;
    }
    if (action != Action::CREATE && action != Action::UPDATE) {
        return SAI_STATUS_NOT_IMPLEMENTED;
    }
    auto existing = m_tunnel_encap_nexthop_map.find(object_id);
    if (action == Action::CREATE && existing != m_tunnel_encap_nexthop_map.end()) {
        return SAI_STATUS_SUCCESS;
    }
    if (action == Action::UPDATE && existing == m_tunnel_encap_nexthop_map.end()) {
        return SAI_STATUS_FAILURE;
    }

    attr.id = SAI_TUNNEL_ATTR_ENCAP_SRC_IP;
    CHECK_STATUS_W_MSG(tunnel_obj->get_attr(attr), "Missing SAI_TUNNEL_ATTR_ENCAP_SRC_IP in tunnel obj");
    // SAI_TUNNEL_ATTR_ENCAP_TTL_MODE and SAI_TUNNEL_ATTR_ENCAP_TTL_VAL are not supported in vpp
    sai_ip_address_t src_ip = attr.value.ipaddr;

    attr.id = SAI_NEXT_HOP_ATTR_IP;
    CHECK_STATUS_W_MSG(tunnel_nh_obj->get_attr(attr), "Missing SAI_NEXT_HOP_ATTR_IP in %s", tunnel_nh_obj->get_id().c_str());
    sai_ip_address_t dst_ip = attr.value.ipaddr;

    uint32_t override_vni = 0;
    attr.id = SAI_NEXT_HOP_ATTR_TUNNEL_VNI;
    if (tunnel_nh_obj->get_attr(attr) == SAI_STATUS_SUCCESS) {
        override_vni = attr.value.u32;
    }

    std::array<uint8_t, 6> dst_mac = get_router_mac();
    attr.id = SAI_NEXT_HOP_ATTR_TUNNEL_MAC;
    if (tunnel_nh_obj->get_attr(attr) == SAI_STATUS_SUCCESS) {
        std::copy(attr.value.mac, attr.value.mac + dst_mac.size(), dst_mac.begin());
    }

    // SAI_TUNNEL_ATTR_PEER_MODE is CREATE_ONLY with a SAI default of P2MP.
    // decap_any (source-independent decap) is only correct for a P2MP tunnel;
    // a P2P tunnel has a single fixed remote peer (SAI marks ENCAP_DST_IP
    // validonly when PEER_MODE == P2P) and must keep exact outer-source
    // validation. Soft-read and default to P2MP so an omitted attribute
    // (get_attr returns SAI_STATUS_ITEM_NOT_FOUND) does not regress creation.
    bool tunnel_is_p2mp = true;
    attr.id = SAI_TUNNEL_ATTR_PEER_MODE;
    if (tunnel_obj->get_attr(attr) == SAI_STATUS_SUCCESS) {
        tunnel_is_p2mp = (attr.value.s32 == SAI_TUNNEL_PEER_MODE_P2MP);
    }

    std::map<uint32_t, std::shared_ptr<IpVrfInfo>> vni_to_vrf_map;
    if (override_vni != 0) {
        // The next-hop VNI replaces the mapper result, so any route VRF can
        // use this tunnel. The tunnel still needs a decap side: VPP matches
        // the exact (remote, local, VNI) key of this tunnel before the
        // source-independent decap term of the VNI, and a tunnel with no
        // bridge domain drops what it receives. Decapsulate into the VRF
        // that the tunnel's L3 VRF/VNI map entry carrying this VNI names, if
        // there is one; if that map entry arrives later, handle_l2_vxlan_tunnel_map_entry
        // attaches decap then.
        vni_to_vrf_map[override_vni] = find_l3_vxlan_vrf_for_vni(tunnel_obj.get(), override_vni);
    } else {
        auto mappers = tunnel_obj->get_linked_objects(
            SAI_OBJECT_TYPE_TUNNEL_MAP, SAI_TUNNEL_ATTR_ENCAP_MAPPERS);
        for (const auto& mapper : mappers) {
            attr.id = SAI_TUNNEL_MAP_ATTR_TYPE;
            CHECK_STATUS_W_MSG(mapper->get_attr(attr),
                               "Missing SAI_TUNNEL_MAP_ATTR_TYPE in %s",
                               mapper->get_id().c_str());
            if (attr.value.s32 != SAI_TUNNEL_MAP_TYPE_VIRTUAL_ROUTER_ID_TO_VNI) {
                continue;
            }
            auto entries = mapper->get_child_objs(SAI_OBJECT_TYPE_TUNNEL_MAP_ENTRY);
            if (!entries) {
                continue;
            }
            for (const auto& pair : *entries) {
                const auto& entry = pair.second;
                attr.id = SAI_TUNNEL_MAP_ENTRY_ATTR_VNI_ID_VALUE;
                CHECK_STATUS_W_MSG(entry->get_attr(attr),
                                   "Missing VNI in tunnel map entry %s",
                                   entry->get_id().c_str());
                uint32_t vni = attr.value.u32;
                attr.id = SAI_TUNNEL_MAP_ENTRY_ATTR_VIRTUAL_ROUTER_ID_KEY;
                CHECK_STATUS_W_MSG(entry->get_attr(attr),
                                   "Missing VRF in tunnel map entry %s",
                                   entry->get_id().c_str());
                if (action == Action::UPDATE && attr.value.oid != vrf_oid) {
                    continue;
                }
                auto vrf = m_switch_db->vpp_get_ip_vrf(attr.value.oid);
                if (!vrf || vni_to_vrf_map.count(vni)) {
                    SWSS_LOG_ERROR("Invalid or duplicate VNI %u in tunnel map entry %s",
                                   vni, entry->get_id().c_str());
                    return SAI_STATUS_FAILURE;
                }
                vni_to_vrf_map[vni] = vrf;
            }
        }
    }
    if (vni_to_vrf_map.empty()) {
        SWSS_LOG_ERROR("No VXLAN encapsulation VNI for next hop %s",
                       tunnel_nh_obj->get_id().c_str());
        return SAI_STATUS_FAILURE;
    }

    // updateRoutesForNhgMember and reattachRoutesForNexthops skip a route add
    // that fails, so undo the tunnels of a partial create here
    TxnScope scope;
    auto& txn = scope.txn();
    std::vector<VxlanEncapEntry> created;
    for (const auto& pair : vni_to_vrf_map) {
        if (existing != m_tunnel_encap_nexthop_map.end()) {
            auto cached = std::find_if(existing->second.begin(), existing->second.end(),
                [&](const VxlanEncapEntry& entry) { return entry.req.vni == pair.first; });
            if (cached != existing->second.end()) {
                if ((!cached->tunnel_data.ip_vrf && !pair.second) ||
                    (cached->tunnel_data.ip_vrf && pair.second &&
                     cached->tunnel_data.ip_vrf->m_obj_id == pair.second->m_obj_id)) {
                    continue;
                }
                SWSS_LOG_ERROR("VXLAN VNI %u already belongs to another VRF on next hop %s",
                               pair.first, tunnel_nh_obj->get_id().c_str());
                return SAI_STATUS_FAILURE;
            }
        }
        vpp_vxlan_tunnel_t req{};
        req.dst_port = m_vxlan_port;
        req.src_port = m_vxlan_port;
        req.instance = ~0u;
        req.decap_next_index = ~0u;
        req.vni = pair.first;
        req.decap_any = tunnel_is_p2mp && pair.second != nullptr;
        sai_ip_address_t_to_vpp_ip_addr_t(src_ip, req.src_address);
        sai_ip_address_t_to_vpp_ip_addr_t(dst_ip, req.dst_address);

        VxlanEncapEntry entry{};
        sai_status_t acq_status = acquire_shared_vxlan_encap(
            object_id, src_ip, dst_ip, req, pair.second, dst_mac, entry);
        if (acq_status != SAI_STATUS_SUCCESS) {
            return acq_status;
        }
        entry.any_vrf = override_vni != 0;
        created.push_back(entry);
    }

    const bool appended = existing != m_tunnel_encap_nexthop_map.end();
    const size_t count = created.size();
    if (appended) {
        existing->second.insert(existing->second.end(), created.begin(), created.end());
    } else {
        m_tunnel_encap_nexthop_map.emplace(object_id, std::move(created));
    }
    txn.onRollback("VXLAN tunnels of next hop " + tunnel_nh_obj->get_id(),
            [this, object_id, appended, count]()
            {
                auto it = m_tunnel_encap_nexthop_map.find(object_id);
                if (it == m_tunnel_encap_nexthop_map.end() || it->second.size() < count) {
                    return -1;
                }
                if (appended) {
                    it->second.resize(it->second.size() - count);
                } else {
                    m_tunnel_encap_nexthop_map.erase(it);
                }
                return 0;
            });
    scope.commit();
    return SAI_STATUS_SUCCESS;
}

std::shared_ptr<IpVrfInfo>
TunnelManager::find_l3_vxlan_vrf_for_vni(
    _In_ const SaiObject* tunnel_obj,
    _In_ uint32_t vni,
    _In_ sai_object_id_t exclude_entry_oid)
{
    SWSS_LOG_ENTER();

    if (!tunnel_obj || vni == 0) {
        return nullptr;
    }

    sai_attribute_t attr;

    auto encap_mappers = get_tunnel_mappers(
        m_switch_db, tunnel_obj, SAI_TUNNEL_ATTR_ENCAP_MAPPERS);
    for (const auto& mapper : encap_mappers) {
        attr.id = SAI_TUNNEL_MAP_ATTR_TYPE;
        if (mapper->get_attr(attr) != SAI_STATUS_SUCCESS ||
            attr.value.s32 != SAI_TUNNEL_MAP_TYPE_VIRTUAL_ROUTER_ID_TO_VNI) {
            continue;
        }
        auto entries = mapper->get_child_objs(SAI_OBJECT_TYPE_TUNNEL_MAP_ENTRY);
        if (!entries) {
            continue;
        }
        for (const auto& pair : *entries) {
            if (exclude_entry_oid != SAI_NULL_OBJECT_ID) {
                sai_object_id_t entry_oid = SAI_NULL_OBJECT_ID;
                sai_deserialize_object_id(pair.first, entry_oid);
                if (entry_oid == exclude_entry_oid) {
                    continue;
                }
            }
            attr.id = SAI_TUNNEL_MAP_ENTRY_ATTR_VNI_ID_VALUE;
            if (pair.second->get_attr(attr) != SAI_STATUS_SUCCESS ||
                attr.value.u32 != vni) {
                continue;
            }
            attr.id = SAI_TUNNEL_MAP_ENTRY_ATTR_VIRTUAL_ROUTER_ID_KEY;
            if (pair.second->get_attr(attr) == SAI_STATUS_SUCCESS) {
                auto ip_vrf = m_switch_db->vpp_get_ip_vrf(attr.value.oid);
                if (ip_vrf) {
                    return ip_vrf;
                }
            }
        }
    }

    auto decap_mappers = get_tunnel_mappers(
        m_switch_db, tunnel_obj, SAI_TUNNEL_ATTR_DECAP_MAPPERS);
    for (const auto& mapper : decap_mappers) {
        attr.id = SAI_TUNNEL_MAP_ATTR_TYPE;
        if (mapper->get_attr(attr) != SAI_STATUS_SUCCESS ||
            attr.value.s32 != SAI_TUNNEL_MAP_TYPE_VNI_TO_VIRTUAL_ROUTER_ID) {
            continue;
        }
        auto entries = mapper->get_child_objs(SAI_OBJECT_TYPE_TUNNEL_MAP_ENTRY);
        if (!entries) {
            continue;
        }
        for (const auto& pair : *entries) {
            if (exclude_entry_oid != SAI_NULL_OBJECT_ID) {
                sai_object_id_t entry_oid = SAI_NULL_OBJECT_ID;
                sai_deserialize_object_id(pair.first, entry_oid);
                if (entry_oid == exclude_entry_oid) {
                    continue;
                }
            }
            attr.id = SAI_TUNNEL_MAP_ENTRY_ATTR_VNI_ID_KEY;
            if (pair.second->get_attr(attr) != SAI_STATUS_SUCCESS ||
                attr.value.u32 != vni) {
                continue;
            }
            attr.id = SAI_TUNNEL_MAP_ENTRY_ATTR_VIRTUAL_ROUTER_ID_VALUE;
            if (pair.second->get_attr(attr) == SAI_STATUS_SUCCESS) {
                auto ip_vrf = m_switch_db->vpp_get_ip_vrf(attr.value.oid);
                if (ip_vrf) {
                    return ip_vrf;
                }
            }
        }
    }

    return nullptr;
}

sai_status_t
TunnelManager::recreate_vpp_vxlan_encap_with_decap_any(
    _Inout_ VxlanEncapEntry& entry,
    _In_ bool decap_any)
{
    SWSS_LOG_ENTER();

    if (entry.req.decap_any == decap_any) {
        return SAI_STATUS_SUCCESS;
    }

    // A tunnel that could not be restored before has nothing left in VPP to
    // recreate, and its key may since be another tunnel's
    if (entry.tunnel_data.sw_if_index == UINT32_MAX) {
        SWSS_LOG_ERROR("VXLAN tunnel for VNI %u is gone from VPP; "
                       "cannot recreate it with decap_any=%d", entry.req.vni, decap_any);
        return SAI_STATUS_FAILURE;
    }

    // Recreating the tunnel would take it out of the VLAN that bridges it
    if (l2_tunnel_of(entry.key) != nullptr) {
        SWSS_LOG_ERROR("VXLAN tunnel sw_if %u for VNI %u is also an L2 tunnel; "
                       "cannot recreate it with decap_any=%d",
                       entry.tunnel_data.sw_if_index, entry.req.vni, decap_any);
        return SAI_STATUS_FAILURE;
    }

    // Refused before the tunnel goes, so that it stays as it is
    if (decap_any &&
        decap_any_would_replace_held_key(entry.req.src_address, entry.req.vni,
                                         entry.req.dst_port)) {
        return SAI_STATUS_ITEM_ALREADY_EXISTS;
    }

    // Undo a partial recreate here, so a caller that keeps going after a
    // failure finds the tunnel as it was
    TxnScope scope;
    auto& txn = scope.txn();
    const uint32_t old_sw_if_index = entry.tunnel_data.sw_if_index;
    const bool old_decap_any = entry.req.decap_any;

    std::vector<sai_object_id_t> affected_nhs;
    for (const auto& nh_pair : m_tunnel_encap_nexthop_map) {
        for (const auto& candidate : nh_pair.second) {
            if (candidate.tunnel_data.sw_if_index == old_sw_if_index) {
                affected_nhs.push_back(nh_pair.first);
                break;
            }
        }
    }

    // Filled by the rollback detach from the replacement tunnel, which runs
    // before the rollback reattach below
    auto replacement_detached = std::make_shared<SwitchVpp::DetachedNexthopRoutes>();

    SwitchVpp::DetachedNexthopRoutes detached_routes;
    m_switch_db->detachRoutesForNexthops(affected_nhs, detached_routes);
    txn.onRollback("routes over VXLAN tunnel sw_if " + std::to_string(old_sw_if_index),
            [this, detached_routes, replacement_detached]() mutable
            {
                // The routes' counters carried this tunnel's packets forward
                // when they moved; carry the replacement tunnel's instead
                for (const auto& stats : replacement_detached->counter_stats) {
                    detached_routes.counter_stats[stats.first] = stats.second;
                }
                m_switch_db->reattachRoutesForNexthops(detached_routes);
                return 0;
            });

    std::vector<std::pair<vpp_ip_addr_t, std::array<uint8_t, 6>>> active_neighbors;
    auto shared_it = m_shared_encap_tunnels.find(entry.key);
    if (shared_it != m_shared_encap_tunnels.end() && !shared_it->second.owner_neighbors.empty()) {
        for (const auto& kv : shared_it->second.owner_neighbors) {
            sai_ip_address_t nbr_ip = kv.second.nbr_ip;
            vpp_ip_addr_t vpp_nbr{};
            sai_ip_address_t_to_vpp_ip_addr_t(nbr_ip, vpp_nbr);
            active_neighbors.emplace_back(vpp_nbr, kv.second.dst_mac);
        }
    } else {
        sai_ip_address_t nbr_ip = entry.nbr_ip;
        vpp_ip_addr_t vpp_nbr{};
        sai_ip_address_t_to_vpp_ip_addr_t(nbr_ip, vpp_nbr);
        active_neighbors.emplace_back(vpp_nbr, entry.dst_mac);
    }

    // A tunnel losing decap_any no longer decapsulates. Restored with it, it
    // would take the source-independent decap entry from another tunnel that
    // has it and does, as VPP points the entry at the tunnel added last: VPP
    // is asked once more for the tunnel without, and the tunnel stays out if
    // that fails too.
    vpp_vxlan_tunnel_t restore_req = entry.req;
    restore_req.decap_any = true;
    const bool restore_takes_entry =
        old_decap_any && !decap_any && decap_any_entry_shared(restore_req, old_sw_if_index);

    for (size_t i = 1; i < active_neighbors.size(); ++i) {
        if (set_vpp_vxlan_encap_neighbor(active_neighbors[i].first, old_sw_if_index,
                                         active_neighbors[i].second, false) != SAI_STATUS_SUCCESS) {
            for (size_t j = 1; j < i; ++j) {
                set_vpp_vxlan_encap_neighbor(active_neighbors[j].first, old_sw_if_index,
                                             active_neighbors[j].second, true);
            }
            SWSS_LOG_ERROR("Failed to remove extra inner MAC neighbor on VXLAN tunnel sw_if %u before recreate",
                           old_sw_if_index);
            return SAI_STATUS_FAILURE;
        }
    }

    // The tunnel keeps its key: only the source-independent decap entry
    // changes hands, noted below
    VxlanKeyNotesPause notes_pause(*this);

    if (remove_vpp_vxlan_encap(entry.req, entry.tunnel_data, false,
                               active_neighbors[0].second.data(),
                               &active_neighbors[0].first) != SAI_STATUS_SUCCESS) {
        for (size_t i = 1; i < active_neighbors.size(); ++i) {
            set_vpp_vxlan_encap_neighbor(active_neighbors[i].first, old_sw_if_index,
                                         active_neighbors[i].second, true);
        }
        SWSS_LOG_ERROR("Failed to remove VXLAN tunnel sw_if %u for VNI %u before recreate",
                       old_sw_if_index, entry.req.vni);
        return SAI_STATUS_FAILURE;
    }
    const std::shared_ptr<IpVrfInfo> old_vrf = entry.tunnel_data.ip_vrf;
    const bool old_has_encap_router_mac = entry.tunnel_data.has_encap_router_mac;
    const std::array<uint8_t, 6> old_encap_router_mac = entry.tunnel_data.encap_router_mac;

    // An add whose reply is lost leaves a tunnel in VPP that nothing here
    // tracks. It has the key of the tunnel deleted above, so VPP made it in
    // this add: it goes too, so that the next add can take the key.
    auto create = [this](vpp_vxlan_tunnel_t& req, TunnelVPPData& tunnel_data,
                         const std::pair<vpp_ip_addr_t, std::array<uint8_t, 6>>& neighbor) {
        bool vpp_may_hold = false;
        if (create_vpp_vxlan_encap(req, tunnel_data, false, neighbor.second.data(),
                                   &neighbor.first, &vpp_may_hold) == SAI_STATUS_SUCCESS) {
            return true;
        }
        if (vpp_may_hold) {
            TunnelVPPData lost;
            lost.sw_if_index = ~0u;
            if (remove_vpp_vxlan_encap(req, lost, /*skip_neighbor=*/true) != SAI_STATUS_SUCCESS) {
                SWSS_LOG_ERROR("Failed to delete the VXLAN tunnel of a failed add for VNI %u",
                               req.vni);
            }
        }
        return false;
    };

    txn.onRollback("removal of VXLAN tunnel sw_if " + std::to_string(old_sw_if_index),
            [this, old_req = entry.req, old_vrf, active_neighbors, old_sw_if_index,
             restore_takes_entry, key = entry.key, create]() mutable
            {
                // The next hops keep their entries, with no tunnel, until they
                // go. The shared tunnel goes now: VPP no longer has it, and its
                // key, which for IPv6 has no local address, may become another
                // tunnel's, which deleting it again would delete.
                auto stays_out = [&]() {
                    repoint_vxlan_encap_entries(old_sw_if_index, UINT32_MAX, old_req.decap_any,
                                                false, {});
                    m_shared_encap_tunnels.erase(key);
                    note_vxlan_keys_freed(old_req, old_sw_if_index);
                    return -1;
                };
                if (restore_takes_entry) {
                    SWSS_LOG_ERROR("VXLAN tunnel for VNI %u stays out: restored with decap_any, "
                                   "it would take the source-independent decap entry",
                                   old_req.vni);
                    return stays_out();
                }
                TunnelVPPData restored;
                restored.ip_vrf = old_vrf;
                bool created;
                {
                    // the key was never noted freed
                    VxlanKeyNotesPause restore_pause(*this);
                    created = create(old_req, restored, active_neighbors[0]);
                }
                if (!created) {
                    SWSS_LOG_ERROR("Failed to restore VXLAN tunnel for VNI %u with decap_any=%d",
                                   old_req.vni, old_req.decap_any);
                    return stays_out();
                }
                for (size_t i = 1; i < active_neighbors.size(); ++i) {
                    if (set_vpp_vxlan_encap_neighbor(active_neighbors[i].first,
                                                     restored.sw_if_index,
                                                     active_neighbors[i].second, true) != SAI_STATUS_SUCCESS) {
                        SWSS_LOG_ERROR("Failed to restore extra inner MAC neighbor on VXLAN tunnel sw_if %u",
                                       restored.sw_if_index);
                    }
                }
                repoint_vxlan_encap_entries(old_sw_if_index, restored.sw_if_index, old_req.decap_any,
                                            restored.has_encap_router_mac, restored.encap_router_mac);
                return 0;
            });

    vpp_vxlan_tunnel_t new_req = entry.req;
    new_req.decap_any = decap_any;
    TunnelVPPData new_tunnel;
    new_tunnel.ip_vrf = old_vrf;
    bool created = create(new_req, new_tunnel, active_neighbors[0]);
    if (!created && restore_takes_entry) {
        SWSS_LOG_WARN("Failed to recreate VXLAN tunnel for VNI %u without decap_any; "
                      "trying again, as restoring it would take the source-independent "
                      "decap entry", entry.req.vni);
        created = create(new_req, new_tunnel, active_neighbors[0]);
    }
    if (!created) {
        SWSS_LOG_ERROR("Failed to recreate VXLAN tunnel for VNI %u with decap_any=%d",
                       entry.req.vni, decap_any);
        return SAI_STATUS_FAILURE;
    }
    const uint32_t new_sw_if_index = new_tunnel.sw_if_index;

    for (size_t i = 1; i < active_neighbors.size(); ++i) {
        const auto& nbr_addr = active_neighbors[i].first;
        const auto& nbr_mac = active_neighbors[i].second;
        if (txn.run("extra inner destination MAC on VXLAN tunnel sw_if " + std::to_string(new_sw_if_index),
                    [this, nbr_addr, new_sw_if_index, nbr_mac]()
                    {
                        return set_vpp_vxlan_encap_neighbor(nbr_addr, new_sw_if_index, nbr_mac, true)
                            == SAI_STATUS_SUCCESS ? 0 : -1;
                    },
                    [this, nbr_addr, new_sw_if_index, nbr_mac]()
                    {
                        return set_vpp_vxlan_encap_neighbor(nbr_addr, new_sw_if_index, nbr_mac, false)
                            == SAI_STATUS_SUCCESS ? 0 : -1;
                    }) != 0) {
            return SAI_STATUS_FAILURE;
        }
    }

    repoint_vxlan_encap_entries(old_sw_if_index, new_sw_if_index, decap_any,
                                new_tunnel.has_encap_router_mac, new_tunnel.encap_router_mac);
    txn.onRollback("next hops of VXLAN tunnel sw_if " + std::to_string(new_sw_if_index),
            [this, new_sw_if_index, old_sw_if_index, old_decap_any,
             old_has_encap_router_mac, old_encap_router_mac]()
            {
                repoint_vxlan_encap_entries(new_sw_if_index, old_sw_if_index, old_decap_any,
                                            old_has_encap_router_mac, old_encap_router_mac);
                return 0;
            });

    // Only the source-independent decap entry changes hands, and only if no
    // other decap_any tunnel has it. Checked once the entries above say what
    // the tunnel is now, so that it does not count itself.
    vpp_vxlan_tunnel_t any_req = new_req;
    any_req.decap_any = true;
    if (!decap_any_entry_shared(any_req, new_sw_if_index)) {
        const VxlanVppKey any_key =
            vxlan_decap_any_key(new_req.src_address, new_req.vni, new_req.dst_port);
        notes_pause.resume();
        if (decap_any) {
            note_vxlan_key_added(any_key);
        } else {
            note_vxlan_key_freed(any_key);
        }
        txn.onRollback("decap_any note of VXLAN tunnel sw_if " + std::to_string(new_sw_if_index),
                [this, any_key, decap_any]()
                {
                    if (decap_any) {
                        note_vxlan_key_freed(any_key);
                    } else {
                        note_vxlan_key_added(any_key);
                    }
                    return 0;
                });
    }

    m_switch_db->reattachRoutesForNexthops(detached_routes);
    txn.onRollback("routes over VXLAN tunnel sw_if " + std::to_string(new_sw_if_index),
            [this, affected_nhs, replacement_detached]()
            {
                m_switch_db->detachRoutesForNexthops(affected_nhs, *replacement_detached);
                return 0;
            });
    scope.commit();
    return SAI_STATUS_SUCCESS;
}

void
TunnelManager::repoint_vxlan_encap_entries(
    _In_ uint32_t from_sw_if_index,
    _In_ uint32_t to_sw_if_index,
    _In_ bool decap_any,
    _In_ bool has_encap_router_mac,
    _In_ const std::array<uint8_t, 6>& encap_router_mac)
{
    SWSS_LOG_ENTER();

    for (auto& nh_pair : m_tunnel_encap_nexthop_map) {
        for (auto& candidate : nh_pair.second) {
            if (candidate.tunnel_data.sw_if_index == from_sw_if_index) {
                candidate.tunnel_data.sw_if_index = to_sw_if_index;
                candidate.tunnel_data.has_encap_router_mac = has_encap_router_mac;
                candidate.tunnel_data.encap_router_mac = encap_router_mac;
                candidate.req.decap_any = decap_any;
            }
        }
    }
    for (auto& shared_pair : m_shared_encap_tunnels) {
        if (shared_pair.second.tunnel_data.sw_if_index == from_sw_if_index) {
            shared_pair.second.tunnel_data.sw_if_index = to_sw_if_index;
            shared_pair.second.tunnel_data.has_encap_router_mac = has_encap_router_mac;
            shared_pair.second.tunnel_data.encap_router_mac = encap_router_mac;
            shared_pair.second.req.decap_any = decap_any;
        }
    }
}

sai_status_t
TunnelManager::install_nexthop_vxlan_decap_for_vni(
    _In_ sai_object_id_t tunnel_map_oid,
    _In_ uint32_t vni,
    _In_ sai_object_id_t vr_oid)
{
    SWSS_LOG_ENTER();

    if (vni == 0 || tunnel_map_oid == SAI_NULL_OBJECT_ID ||
        vr_oid == SAI_NULL_OBJECT_ID) {
        return SAI_STATUS_SUCCESS;
    }

    // Like install_l3_vxlan_decap_terms, a virtual router with no VRF yet is
    // an incomplete state, not a failure
    auto ip_vrf = m_switch_db->vpp_get_ip_vrf(vr_oid);
    if (!ip_vrf) {
        SWSS_LOG_ERROR("No VRF found for late tunnel map entry VNI %u", vni);
        return SAI_STATUS_SUCCESS;
    }

    // A failure fails the map entry, and the request's transaction undoes the
    // next hops attached before it

    for (auto& nh_pair : m_tunnel_encap_nexthop_map) {
        std::shared_ptr<SaiDBObject> nh_obj;
        std::shared_ptr<SaiDBObject> tunnel_obj;
        bool tunnel_is_p2mp = true;

        for (auto& entry : nh_pair.second) {
            if (!entry.any_vrf || entry.req.vni != vni || entry.has_decap) {
                continue;
            }
            if (!nh_obj) {
                nh_obj = m_switch_db->get_sai_object(
                    SAI_OBJECT_TYPE_NEXT_HOP,
                    sai_serialize_object_id(nh_pair.first));
                if (!nh_obj) {
                    break;
                }
                tunnel_obj = nh_obj->get_linked_object(
                    SAI_OBJECT_TYPE_TUNNEL, SAI_NEXT_HOP_ATTR_TUNNEL_ID);
                if (!tunnel_obj ||
                    !tunnel_uses_mapper(tunnel_obj.get(), tunnel_map_oid)) {
                    break;
                }
                sai_attribute_t peer_attr;
                peer_attr.id = SAI_TUNNEL_ATTR_PEER_MODE;
                if (tunnel_obj->get_attr(peer_attr) == SAI_STATUS_SUCCESS) {
                    tunnel_is_p2mp = (peer_attr.value.s32 == SAI_TUNNEL_PEER_MODE_P2MP);
                }
            }

            sai_status_t status = attach_nexthop_vxlan_decap(nh_pair.first, entry, ip_vrf,
                                                             tunnel_is_p2mp);
            if (status != SAI_STATUS_SUCCESS) {
                return status;
            }
        }
    }
    return SAI_STATUS_SUCCESS;
}

sai_status_t
TunnelManager::attach_nexthop_vxlan_decap(
    _In_ sai_object_id_t nexthop_oid,
    _Inout_ VxlanEncapEntry& entry,
    _In_ const std::shared_ptr<IpVrfInfo>& ip_vrf,
    _In_ bool tunnel_is_p2mp)
{
    SWSS_LOG_ENTER();

    const uint32_t vni = entry.req.vni;
    const std::string nh_id = sai_serialize_object_id(nexthop_oid);

    // Held back, not failed: install_nexthop_vxlan_decap_for_key adds the
    // decap once the tunnel can have it
    if (entry.tunnel_data.sw_if_index == UINT32_MAX) {
        SWSS_LOG_ERROR("VXLAN tunnel VNI %u of next hop %s is gone from VPP; "
                       "not adding decap", vni, nh_id.c_str());
        return SAI_STATUS_SUCCESS;
    }

    TxnScope entry_scope;
    auto shared_it = m_shared_encap_tunnels.find(entry.key);
    if (shared_it != m_shared_encap_tunnels.end() &&
        !shared_it->second.decap_owners.empty()) {
        const auto& shared = shared_it->second;
        const auto& shared_vrf = shared.tunnel_data.ip_vrf;
        if (shared_vrf && shared_vrf->m_obj_id != ip_vrf->m_obj_id) {
            // A protection path decapsulates only while its bridge port is
            // protected, so a mapping does not fail for it: the next hop's
            // decap is held back and added once the protection path goes
            const bool only_protection = std::all_of(
                shared.decap_owners.begin(), shared.decap_owners.end(),
                [&shared](sai_object_id_t owner)
                {
                    return shared.protection_owners.count(owner) != 0;
                });
            SWSS_LOG_ERROR("VXLAN tunnel VNI %u already decapsulates into another VRF; "
                           "not adding decap for next hop %s", vni, nh_id.c_str());
            return only_protection ? SAI_STATUS_SUCCESS : SAI_STATUS_FAILURE;
        }
        entry.tunnel_data = shared_it->second.tunnel_data;
        entry.has_decap = true;
        shared_it->second.decap_owners.insert(nexthop_oid);
        entry_scope.txn().onRollback("shared late decap of VNI " + std::to_string(vni) + " on next hop " + nh_id,
                [this, nexthop_oid, key = entry.key]()
                {
                    auto sit = m_shared_encap_tunnels.find(key);
                    if (sit != m_shared_encap_tunnels.end()) {
                        sit->second.decap_owners.erase(nexthop_oid);
                    }
                    auto it = m_tunnel_encap_nexthop_map.find(nexthop_oid);
                    if (it == m_tunnel_encap_nexthop_map.end()) {
                        return -1;
                    }
                    for (auto& candidate : it->second) {
                        if (candidate.key == key) {
                            candidate.has_decap = false;
                            candidate.tunnel_data.ip_vrf.reset();
                            candidate.tunnel_data.bd_id = 0;
                            candidate.tunnel_data.decap_host_if.clear();
                            return 0;
                        }
                    }
                    return -1;
                });
        entry_scope.commit();
        return SAI_STATUS_SUCCESS;
    }

    // A tunnel in a VLAN's bridge domain cannot decap into a VRF too; held
    // back until the L2 tunnel goes
    if (l2_tunnel_of(entry.key) != nullptr) {
        SWSS_LOG_ERROR("VXLAN tunnel sw_if %u for VNI %u is an L2 tunnel; "
                       "not adding decap into the VRF for next hop %s",
                       entry.tunnel_data.sw_if_index, vni, nh_id.c_str());
        return SAI_STATUS_SUCCESS;
    }

    // VPP reads decap_any only when creating the VXLAN tunnel, so a
    // P2MP tunnel created before its VNI was mapped must be recreated
    // with decap_any enabled while any routes referencing it are rebound.
    if (tunnel_is_p2mp && !entry.req.decap_any) {
        sai_status_t status = recreate_vpp_vxlan_encap_with_decap_any(entry, true);
        // Another tunnel holds the key of the source-independent decap
        // entry: held back, not failed, until that tunnel goes
        if (status == SAI_STATUS_ITEM_ALREADY_EXISTS) {
            SWSS_LOG_ERROR("VXLAN tunnel VNI %u of next hop %s keeps sending only "
                           "while another tunnel holds its decap key", vni, nh_id.c_str());
            return SAI_STATUS_SUCCESS;
        }
        if (status != SAI_STATUS_SUCCESS) {
            SWSS_LOG_ERROR("Failed to enable decap_any for VNI %u on next hop %s",
                           vni, nh_id.c_str());
            return SAI_STATUS_FAILURE;
        }
    }

    // From the shared tunnel's data, not the next hop's copy: a router MAC
    // refresh updates only the former, and the tunnel may be live with the
    // MAC of a VRF it decapsulated into before
    TunnelVPPData decap = shared_it != m_shared_encap_tunnels.end()
        ? shared_it->second.tunnel_data : entry.tunnel_data;
    decap.ip_vrf = ip_vrf;
    if (create_vpp_vxlan_decap(decap) != SAI_STATUS_SUCCESS) {
        SWSS_LOG_ERROR("Failed to attach late decap for VNI %u on next hop %s",
                       vni, nh_id.c_str());
        return SAI_STATUS_FAILURE;
    }
    entry.tunnel_data = decap;
    entry.has_decap = true;
    if (shared_it != m_shared_encap_tunnels.end()) {
        shared_it->second.tunnel_data = decap;
        shared_it->second.decap_owners.insert(nexthop_oid);
    }
    refresh_l3_vni_router_mac(ip_vrf->m_obj_id);
    entry_scope.txn().onRollback("late decap of VNI " + std::to_string(vni) + " on next hop " + nh_id,
            [this, nexthop_oid, key = entry.key]()
            {
                auto sit = m_shared_encap_tunnels.find(key);
                if (sit != m_shared_encap_tunnels.end()) {
                    sit->second.decap_owners.erase(nexthop_oid);
                    if (sit->second.decap_owners.empty()) {
                        sit->second.tunnel_data.ip_vrf.reset();
                        sit->second.tunnel_data.bd_id = 0;
                        sit->second.tunnel_data.decap_host_if.clear();
                        sit->second.tunnel_data.has_decap_router_mac = false;
                        sit->second.tunnel_data.bvi_secondary_macs.clear();
                    }
                }
                // rollback cannot use pointer or iterator because the vector may be resized later
                // by the same request.
                auto it = m_tunnel_encap_nexthop_map.find(nexthop_oid);
                if (it == m_tunnel_encap_nexthop_map.end()) {
                    return -1;
                }
                for (auto& candidate : it->second) {
                    if (candidate.key == key) {
                        candidate.has_decap = false;
                        candidate.tunnel_data.ip_vrf.reset();
                        candidate.tunnel_data.bd_id = 0;
                        candidate.tunnel_data.decap_host_if.clear();
                        candidate.tunnel_data.has_decap_router_mac = false;
                        candidate.tunnel_data.bvi_secondary_macs.clear();
                        return 0;
                    }
                }
                return -1;
            });
    entry_scope.commit();
    return SAI_STATUS_SUCCESS;
}

void
TunnelManager::install_nexthop_vxlan_decap_for_key(
    _In_ const SharedEncapKey& key,
    _In_ sai_object_id_t exclude_entry_oid)
{
    SWSS_LOG_ENTER();

    for (auto& nh_pair : m_tunnel_encap_nexthop_map) {
        for (auto& entry : nh_pair.second) {
            if (!entry.any_vrf || entry.has_decap || !(entry.key == key)) {
                continue;
            }
            auto nh_obj = m_switch_db->get_sai_object(
                SAI_OBJECT_TYPE_NEXT_HOP, sai_serialize_object_id(nh_pair.first));
            if (!nh_obj) {
                break;
            }
            auto tunnel_obj = nh_obj->get_linked_object(
                SAI_OBJECT_TYPE_TUNNEL, SAI_NEXT_HOP_ATTR_TUNNEL_ID);
            if (!tunnel_obj) {
                break;
            }
            // the VRF the next hop would have decapsulated into on creation
            auto ip_vrf = find_l3_vxlan_vrf_for_vni(tunnel_obj.get(), key.endpoint.vni,
                                                    exclude_entry_oid);
            if (!ip_vrf) {
                continue;
            }
            bool tunnel_is_p2mp = true;
            sai_attribute_t peer_attr;
            peer_attr.id = SAI_TUNNEL_ATTR_PEER_MODE;
            if (tunnel_obj->get_attr(peer_attr) == SAI_STATUS_SUCCESS) {
                tunnel_is_p2mp = (peer_attr.value.s32 == SAI_TUNNEL_PEER_MODE_P2MP);
            }
            // best effort: a failure leaves this next hop as it was and
            // the others still get theirs
            attach_nexthop_vxlan_decap(nh_pair.first, entry, ip_vrf, tunnel_is_p2mp);
        }
    }
}

void
TunnelManager::clear_shared_vxlan_decap_any(
    _In_ const SharedEncapKey& key)
{
    SWSS_LOG_ENTER();

    auto shared_it = m_shared_encap_tunnels.find(key);
    if (shared_it == m_shared_encap_tunnels.end() ||
        !shared_it->second.req.decap_any ||
        !shared_it->second.decap_owners.empty() ||
        shared_it->second.owner_neighbors.empty()) {
        return;
    }

    // recreate through a next hop of the tunnel: the recreate keeps the
    // inner destination MAC of each
    const sai_object_id_t owner = shared_it->second.owner_neighbors.begin()->first;
    auto nh_it = m_tunnel_encap_nexthop_map.find(owner);
    if (nh_it == m_tunnel_encap_nexthop_map.end()) {
        return;
    }
    for (auto& entry : nh_it->second) {
        if (entry.key == key) {
            if (recreate_vpp_vxlan_encap_with_decap_any(entry, false) != SAI_STATUS_SUCCESS) {
                SWSS_LOG_ERROR("Failed to clear decap_any of VXLAN tunnel VNI %u with no decap",
                               key.endpoint.vni);
            }
            return;
        }
    }
}

void
TunnelManager::remove_nexthop_vxlan_decap_for_map_entry(
    _In_ const std::string& serializedObjectId)
{
    SWSS_LOG_ENTER();

    auto entry_obj = m_switch_db->get_sai_object(
        SAI_OBJECT_TYPE_TUNNEL_MAP_ENTRY, serializedObjectId);
    if (!entry_obj) {
        return;
    }

    sai_attribute_t attr;
    attr.id = SAI_TUNNEL_MAP_ENTRY_ATTR_TUNNEL_MAP_TYPE;
    if (entry_obj->get_attr(attr) != SAI_STATUS_SUCCESS) {
        return;
    }

    uint32_t vni = 0;
    if (attr.value.s32 == SAI_TUNNEL_MAP_TYPE_VIRTUAL_ROUTER_ID_TO_VNI) {
        attr.id = SAI_TUNNEL_MAP_ENTRY_ATTR_VNI_ID_VALUE;
        if (entry_obj->get_attr(attr) == SAI_STATUS_SUCCESS) {
            vni = attr.value.u32;
        }
    } else if (attr.value.s32 == SAI_TUNNEL_MAP_TYPE_VNI_TO_VIRTUAL_ROUTER_ID) {
        attr.id = SAI_TUNNEL_MAP_ENTRY_ATTR_VNI_ID_KEY;
        if (entry_obj->get_attr(attr) == SAI_STATUS_SUCCESS) {
            vni = attr.value.u32;
        }
    } else {
        return;
    }

    attr.id = SAI_TUNNEL_MAP_ENTRY_ATTR_TUNNEL_MAP;
    if (vni == 0 || entry_obj->get_attr(attr) != SAI_STATUS_SUCCESS ||
        attr.value.oid == SAI_NULL_OBJECT_ID) {
        return;
    }
    sai_object_id_t tunnel_map_oid = attr.value.oid;

    sai_object_id_t map_entry_oid = SAI_NULL_OBJECT_ID;
    sai_deserialize_object_id(serializedObjectId, map_entry_oid);

    std::vector<SharedEncapKey> no_decap_keys;
    for (auto& nh_pair : m_tunnel_encap_nexthop_map) {
        std::shared_ptr<SaiDBObject> nh_obj;
        std::shared_ptr<SaiDBObject> tunnel_obj;

        for (auto& entry : nh_pair.second) {
            if (!entry.any_vrf || entry.req.vni != vni || !entry.has_decap) {
                continue;
            }
            if (!nh_obj) {
                nh_obj = m_switch_db->get_sai_object(
                    SAI_OBJECT_TYPE_NEXT_HOP,
                    sai_serialize_object_id(nh_pair.first));
                if (!nh_obj) {
                    break;
                }
                tunnel_obj = nh_obj->get_linked_object(
                    SAI_OBJECT_TYPE_TUNNEL, SAI_NEXT_HOP_ATTR_TUNNEL_ID);
                if (!tunnel_obj ||
                    !tunnel_uses_mapper(tunnel_obj.get(), tunnel_map_oid)) {
                    break;
                }
            }
            if (find_l3_vxlan_vrf_for_vni(tunnel_obj.get(), vni, map_entry_oid) != nullptr) {
                continue;
            }
            auto shared_it = m_shared_encap_tunnels.find(entry.key);
            if (shared_it != m_shared_encap_tunnels.end()) {
                shared_it->second.decap_owners.erase(nh_pair.first);
            }
            const bool shared_still_has_decap =
                shared_it != m_shared_encap_tunnels.end() &&
                !shared_it->second.decap_owners.empty();
            if (!shared_still_has_decap) {
                // the shared entry's decap is the one the owners' entries copy
                remove_vpp_vxlan_decap(shared_it != m_shared_encap_tunnels.end()
                                           ? shared_it->second.tunnel_data
                                           : entry.tunnel_data);
                if (shared_it != m_shared_encap_tunnels.end()) {
                    shared_it->second.tunnel_data.bd_id = 0;
                    shared_it->second.tunnel_data.ip_vrf.reset();
                    shared_it->second.tunnel_data.has_decap_router_mac = false;
                    shared_it->second.tunnel_data.bvi_secondary_macs.clear();
                    shared_it->second.tunnel_data.decap_host_if.clear();
                    no_decap_keys.push_back(entry.key);
                }
            }
            entry.has_decap = false;
            entry.tunnel_data.ip_vrf.reset();
            entry.tunnel_data.bd_id = 0;
            entry.tunnel_data.decap_host_if.clear();

            if (entry.req.decap_any && !shared_still_has_decap &&
                shared_it == m_shared_encap_tunnels.end()) {
                if (recreate_vpp_vxlan_encap_with_decap_any(entry, false) != SAI_STATUS_SUCCESS) {
                    SWSS_LOG_ERROR("Failed to clear decap_any for VNI %u on next hop %s",
                                   vni, nh_obj->get_id().c_str());
                }
            }
        }
    }

    for (const auto& key : no_decap_keys) {
        // a next hop kept out of the decap into this VRF can have its own
        // now, before decap_any goes
        install_nexthop_vxlan_decap_for_key(key, map_entry_oid);
        clear_shared_vxlan_decap_any(key);
    }
}

bool
TunnelManager::allocate_shared_encap_nbr_ip(
    _In_ const SharedVxlanEncapTunnel& shared,
    _In_ const sai_ip_address_t& default_dst_ip,
    _Out_ sai_ip_address_t& out_ip)
{
    SWSS_LOG_ENTER();

    auto ip_in_use = [&](const sai_ip_address_t& candidate) -> bool {
        for (const auto& kv : shared.owner_neighbors) {
            if (kv.second.nbr_ip.addr_family != candidate.addr_family) {
                continue;
            }
            if (candidate.addr_family == SAI_IP_ADDR_FAMILY_IPV4) {
                if (kv.second.nbr_ip.addr.ip4 == candidate.addr.ip4) {
                    return true;
                }
            } else if (memcmp(kv.second.nbr_ip.addr.ip6, candidate.addr.ip6,
                              sizeof(candidate.addr.ip6)) == 0) {
                return true;
            }
        }
        return false;
    };

    if (!ip_in_use(default_dst_ip)) {
        out_ip = default_dst_ip;
        return true;
    }

    sai_ip_address_t candidate{};
    candidate.addr_family = default_dst_ip.addr_family;
    if (default_dst_ip.addr_family == SAI_IP_ADDR_FAMILY_IPV4) {
        for (uint32_t id = 1; id < 0xffffu; ++id) {
            candidate.addr.ip4 = htonl(0xa9fe0000u | id);
            if (candidate.addr.ip4 != default_dst_ip.addr.ip4 && !ip_in_use(candidate)) {
                out_ip = candidate;
                return true;
            }
        }
    } else {
        candidate.addr.ip6[0] = 0xfe;
        candidate.addr.ip6[1] = 0x80;
        for (uint32_t id = 1; id < 0xffffu; ++id) {
            candidate.addr.ip6[14] = static_cast<uint8_t>((id >> 8) & 0xffu);
            candidate.addr.ip6[15] = static_cast<uint8_t>(id & 0xffu);
            if (memcmp(candidate.addr.ip6, default_dst_ip.addr.ip6,
                       sizeof(candidate.addr.ip6)) != 0 &&
                !ip_in_use(candidate)) {
                out_ip = candidate;
                return true;
            }
        }
    }

    SWSS_LOG_ERROR("Exhausted neighbor IP pool on shared VXLAN encap tunnel");
    return false;
}

sai_status_t
TunnelManager::set_vpp_vxlan_encap_neighbor(
    _In_ const vpp_ip_addr_t& nbr_addr,
    _In_ uint32_t sw_if_index,
    _In_ const std::array<uint8_t, 6>& dst_mac,
    _In_ bool is_add)
{
    SWSS_LOG_ENTER();

    vpp_ip_addr_t addr_copy = nbr_addr;
    std::array<uint8_t, 6> mac_copy = dst_mac;
    int status;
    if (addr_copy.sa_family == AF_INET6) {
        status = ip6_nbr_add_del(NULL, sw_if_index, &addr_copy.addr.ip6,
                                 false, true /*no_fib_entry*/, mac_copy.data(), is_add ? 1 : 0);
    } else {
        status = ip4_nbr_add_del(NULL, sw_if_index, &addr_copy.addr.ip4,
                                 false, true /*no_fib_entry*/, mac_copy.data(), is_add ? 1 : 0);
    }
    if (status != 0) {
        SWSS_LOG_ERROR("Failed to %s inner destination MAC on VXLAN tunnel sw_if %u",
                       is_add ? "set" : "remove", sw_if_index);
        return SAI_STATUS_FAILURE;
    }
    return SAI_STATUS_SUCCESS;
}

sai_status_t
TunnelManager::acquire_shared_vxlan_encap(
    _In_ sai_object_id_t nexthop_oid,
    _In_ const sai_ip_address_t& src_ip,
    _In_ const sai_ip_address_t& dst_ip,
    _In_ vpp_vxlan_tunnel_t& req,
    _In_ const std::shared_ptr<IpVrfInfo>& vrf,
    _In_ const std::array<uint8_t, 6>& dst_mac,
    _Out_ VxlanEncapEntry& out_entry)
{
    SWSS_LOG_ENTER();

    TxnScope scope;
    auto& txn = scope.txn();

    SharedEncapKey key{l2_tunnel_key(src_ip, dst_ip, req.vni), req.src_port, req.dst_port};
    auto shared_it = m_shared_encap_tunnels.find(key);

    if (shared_it == m_shared_encap_tunnels.end()) {
        TunnelVPPData tunnel_data;
        tunnel_data.ip_vrf = vrf;
        tunnel_data.vni = req.vni;

        /*
         * The L2VNI of the VNI kept the VPP tunnel when the last next hop
         * through it went: send through it again, as when the next hop came
         * first. It is in the VLAN's bridge domain and created without
         * decap_any, so it cannot decapsulate into a VRF.
         */
        const L2Tunnel* l2 = l2_tunnel_of(key);
        if (l2) {
            const TunnelVPPData& l2_data = l2->data;
            if (l2_data.tunnel_term_oid != SAI_NULL_OBJECT_ID || vrf || req.decap_any) {
                SWSS_LOG_ERROR("VXLAN tunnel sw_if %u for VNI %u is an L2 tunnel%s; "
                               "a next hop cannot %s through it",
                               l2_data.sw_if_index, req.vni,
                               l2_data.tunnel_term_oid != SAI_NULL_OBJECT_ID
                                   ? " of a static termination" : "",
                               l2_data.tunnel_term_oid != SAI_NULL_OBJECT_ID
                                   ? "send" : "decapsulate into a VRF");
                return req.decap_any ? SAI_STATUS_NOT_SUPPORTED : SAI_STATUS_FAILURE;
            }
            std::array<uint8_t, 6> local_mac{};
            if (get_vxlan_inner_src_mac(SAI_NULL_OBJECT_ID, local_mac) != SAI_STATUS_SUCCESS) {
                return SAI_STATUS_FAILURE;
            }
            sai_ip_address_t dst_ip_nc = dst_ip;
            vpp_ip_addr_t vpp_nbr{};
            sai_ip_address_t_to_vpp_ip_addr_t(dst_ip_nc, vpp_nbr);
            const uint32_t sw_if_index = l2_data.sw_if_index;
            if (txn.run("inner destination MAC on L2 VXLAN tunnel sw_if " + std::to_string(sw_if_index),
                        [this, vpp_nbr, sw_if_index, dst_mac]()
                        {
                            return set_vpp_vxlan_encap_neighbor(vpp_nbr, sw_if_index, dst_mac, true)
                                == SAI_STATUS_SUCCESS ? 0 : -1;
                        },
                        [this, vpp_nbr, sw_if_index, dst_mac]()
                        {
                            return set_vpp_vxlan_encap_neighbor(vpp_nbr, sw_if_index, dst_mac, false)
                                == SAI_STATUS_SUCCESS ? 0 : -1;
                        }) != 0) {
                return SAI_STATUS_FAILURE;
            }
            // VPP uses the tunnel interface MAC as the inner Ethernet source
            if (sw_interface_set_mac_by_index(sw_if_index, local_mac.data()) != 0) {
                SWSS_LOG_ERROR("Failed to set router MAC on VXLAN tunnel sw_if %u",
                               sw_if_index);
                return SAI_STATUS_FAILURE;
            }
            tunnel_data.sw_if_index = sw_if_index;
            tunnel_data.encap_router_mac = local_mac;
            tunnel_data.has_encap_router_mac = true;
            SWSS_LOG_NOTICE("Next hop %s sends through L2 VXLAN tunnel sw_if %u VNI %u",
                            sai_serialize_object_id(nexthop_oid).c_str(),
                            sw_if_index, req.vni);
        } else {
            bool vpp_may_hold = false;
            sai_status_t create_status = create_vpp_vxlan_encap(
                req, tunnel_data, false, dst_mac.data(), nullptr, &vpp_may_hold);
            if (create_status != SAI_STATUS_SUCCESS) {
                if (vpp_may_hold) {
                    remove_vxlan_tunnel_after_failed_add(src_ip, dst_ip, req);
                }
                return create_status == SAI_STATUS_INVALID_PARAMETER
                    ? create_status : SAI_STATUS_FAILURE;
            }
        }
        if (vrf) {
            if (create_vpp_vxlan_decap(tunnel_data) != SAI_STATUS_SUCCESS) {
                return SAI_STATUS_FAILURE;
            }
        }

        SharedVxlanEncapTunnel shared{};
        shared.req = req;
        shared.tunnel_data = tunnel_data;
        SharedEncapOwner owner{};
        owner.nbr_ip = dst_ip;
        owner.dst_mac = dst_mac;
        shared.owner_neighbors.emplace(nexthop_oid, owner);
        if (vrf) {
            shared.decap_owners.insert(nexthop_oid);
        }
        m_shared_encap_tunnels.emplace(key, std::move(shared));
        txn.onRollback("shared VXLAN encap entry for VNI " + std::to_string(req.vni),
                [this, key]()
                {
                    m_shared_encap_tunnels.erase(key);
                    return 0;
                });

        out_entry.key = key;
        out_entry.req = req;
        out_entry.tunnel_data = tunnel_data;
        out_entry.nbr_ip = dst_ip;
        out_entry.dst_mac = dst_mac;
        out_entry.has_decap = (vrf != nullptr);
        scope.commit();
        return SAI_STATUS_SUCCESS;
    }

    SharedVxlanEncapTunnel& shared = shared_it->second;
    if (req.decap_any && !shared.req.decap_any) {
        /*
         * VPP reads decap_any only when it creates a tunnel: recreate the
         * tunnel with it, through a next hop of the tunnel, as for a VRF map
         * that comes after the next hop.
         */
        VxlanEncapEntry* active = nullptr;
        if (l2_tunnel_of(key) == nullptr && shared.decap_owners.empty() &&
            !shared.owner_neighbors.empty()) {
            auto nh_it = m_tunnel_encap_nexthop_map.find(shared.owner_neighbors.begin()->first);
            if (nh_it != m_tunnel_encap_nexthop_map.end()) {
                for (auto& entry : nh_it->second) {
                    if (entry.key == key) {
                        active = &entry;
                        break;
                    }
                }
            }
        }
        if (!active) {
            SWSS_LOG_ERROR("Existing VXLAN encap tunnel VNI %u lacks source-independent decap",
                           req.vni);
            return SAI_STATUS_NOT_SUPPORTED;
        }
        if (recreate_vpp_vxlan_encap_with_decap_any(*active, true) != SAI_STATUS_SUCCESS) {
            return SAI_STATUS_FAILURE;
        }
    }
    if (vrf && !shared.decap_owners.empty() &&
        shared.tunnel_data.ip_vrf && shared.tunnel_data.ip_vrf->m_obj_id != vrf->m_obj_id) {
        SWSS_LOG_ERROR("VXLAN encap tunnel VNI %u already bound to another VRF", req.vni);
        return SAI_STATUS_FAILURE;
    }

    bool created_decap = false;
    TunnelVPPData decap_data = shared.tunnel_data;
    if (vrf && shared.decap_owners.empty()) {
        if (l2_tunnel_of(key) != nullptr) {
            SWSS_LOG_ERROR("VXLAN tunnel sw_if %u for VNI %u is an L2 tunnel; "
                           "it cannot decapsulate into a VRF",
                           shared.tunnel_data.sw_if_index, req.vni);
            return SAI_STATUS_FAILURE;
        }
        decap_data.ip_vrf = vrf;
        if (create_vpp_vxlan_decap(decap_data) != SAI_STATUS_SUCCESS) {
            return SAI_STATUS_FAILURE;
        }
        created_decap = true;
    }

    sai_ip_address_t nbr_ip{};
    auto owner_it = shared.owner_neighbors.find(nexthop_oid);
    if (owner_it != shared.owner_neighbors.end()) {
        nbr_ip = owner_it->second.nbr_ip;
    } else {
        if (!allocate_shared_encap_nbr_ip(shared, dst_ip, nbr_ip)) {
            return SAI_STATUS_TABLE_FULL;
        }
        vpp_ip_addr_t vpp_nbr{};
        sai_ip_address_t_to_vpp_ip_addr_t(nbr_ip, vpp_nbr);
        const uint32_t sw_if_index = shared.tunnel_data.sw_if_index;
        if (txn.run("inner destination MAC on shared VXLAN tunnel sw_if " + std::to_string(sw_if_index),
                    [this, vpp_nbr, sw_if_index, dst_mac]()
                    {
                        return set_vpp_vxlan_encap_neighbor(vpp_nbr, sw_if_index, dst_mac, true)
                            == SAI_STATUS_SUCCESS ? 0 : -1;
                    },
                    [this, vpp_nbr, sw_if_index, dst_mac]()
                    {
                        return set_vpp_vxlan_encap_neighbor(vpp_nbr, sw_if_index, dst_mac, false)
                            == SAI_STATUS_SUCCESS ? 0 : -1;
                    }) != 0) {
            return SAI_STATUS_FAILURE;
        }
        SharedEncapOwner owner{};
        owner.nbr_ip = nbr_ip;
        owner.dst_mac = dst_mac;
        shared.owner_neighbors.emplace(nexthop_oid, owner);
        txn.onRollback("shared VXLAN encap owner for VNI " + std::to_string(req.vni),
                [this, key, nexthop_oid]()
                {
                    auto sit = m_shared_encap_tunnels.find(key);
                    if (sit != m_shared_encap_tunnels.end()) {
                        sit->second.owner_neighbors.erase(nexthop_oid);
                    }
                    return 0;
                });
    }

    if (created_decap) {
        shared.tunnel_data = decap_data;
        txn.onRollback("shared VXLAN decap metadata for VNI " + std::to_string(req.vni),
                [this, key]()
                {
                    auto sit = m_shared_encap_tunnels.find(key);
                    if (sit != m_shared_encap_tunnels.end()) {
                        sit->second.tunnel_data.ip_vrf.reset();
                        sit->second.tunnel_data.bd_id = 0;
                        sit->second.tunnel_data.decap_host_if.clear();
                        sit->second.tunnel_data.has_decap_router_mac = false;
                        sit->second.tunnel_data.bvi_secondary_macs.clear();
                    }
                    return 0;
                });
        refresh_l3_vni_router_mac(vrf->m_obj_id);
    }
    if (vrf && shared.decap_owners.insert(nexthop_oid).second) {
        txn.onRollback("shared VXLAN decap owner for VNI " + std::to_string(req.vni),
                [this, key, nexthop_oid]()
                {
                    auto sit = m_shared_encap_tunnels.find(key);
                    if (sit != m_shared_encap_tunnels.end()) {
                        sit->second.decap_owners.erase(nexthop_oid);
                    }
                    return 0;
                });
    }

    out_entry.key = key;
    out_entry.req = shared.req;
    out_entry.tunnel_data = shared.tunnel_data;
    out_entry.tunnel_data.ip_vrf = vrf;
    out_entry.nbr_ip = nbr_ip;
    out_entry.dst_mac = dst_mac;
    out_entry.has_decap = (vrf != nullptr);
    scope.commit();
    return SAI_STATUS_SUCCESS;
}

sai_status_t
TunnelManager::release_shared_vxlan_encap(
    _In_ sai_object_id_t nexthop_oid,
    _In_ VxlanEncapEntry& entry)
{
    SWSS_LOG_ENTER();

    TxnScope scope;
    auto& txn = scope.txn();

    auto shared_it = m_shared_encap_tunnels.find(entry.key);
    if (shared_it == m_shared_encap_tunnels.end()) {
        scope.commit();
        return SAI_STATUS_SUCCESS;
    }

    SharedVxlanEncapTunnel& shared = shared_it->second;
    auto owner_it = shared.owner_neighbors.find(nexthop_oid);
    const bool owns_encap = owner_it != shared.owner_neighbors.end();
    const bool owns_decap = entry.has_decap && shared.decap_owners.count(nexthop_oid) != 0;
    const bool last_decap = owns_decap && shared.decap_owners.size() == 1;
    const bool last_encap = owns_encap && shared.owner_neighbors.size() == 1;

    vpp_ip_addr_t vpp_nbr{};
    sai_ip_address_t_to_vpp_ip_addr_t(entry.nbr_ip, vpp_nbr);

    // A protection next hop keeps the tunnel; it does not use the neighbor
    if (last_encap && shared.protection_owners.empty()) {
        SharedVxlanEncapTunnel saved_shared = shared;
        // VPP deletes the decap bridge domain only once the tunnel has left it,
        // so the decap goes first, and comes back via transaction rollback if
        // the tunnel delete or a later multi-VNI release fails.
        if (last_decap) {
            TunnelVPPData saved_decap = shared.tunnel_data;
            if (remove_vpp_vxlan_decap(shared.tunnel_data) != SAI_STATUS_SUCCESS) {
                return SAI_STATUS_FAILURE;
            }
            txn.onRollback("decap of VXLAN tunnel sw_if " + std::to_string(saved_decap.sw_if_index),
                    [this, key = entry.key, nexthop_oid, saved_decap]() mutable
                    {
                        auto sit = m_shared_encap_tunnels.find(key);
                        if (sit != m_shared_encap_tunnels.end()) {
                            saved_decap.sw_if_index = sit->second.tunnel_data.sw_if_index;
                        }
                        const bool restored = create_vpp_vxlan_decap(saved_decap) == SAI_STATUS_SUCCESS;
                        if (!restored) {
                            SWSS_LOG_ERROR("Failed to restore decap of VXLAN tunnel sw_if %u VNI %u",
                                           saved_decap.sw_if_index, saved_decap.vni);
                            clear_failed_decap(saved_decap);
                        }
                        sit = m_shared_encap_tunnels.find(key);
                        if (sit != m_shared_encap_tunnels.end()) {
                            sit->second.tunnel_data = saved_decap;
                        }
                        auto nh_it = m_tunnel_encap_nexthop_map.find(nexthop_oid);
                        if (nh_it != m_tunnel_encap_nexthop_map.end()) {
                            for (auto& candidate : nh_it->second) {
                                if (candidate.key == key) {
                                    candidate.tunnel_data = saved_decap;
                                }
                            }
                        }
                        return restored ? 0 : -1;
                    });
        }
        if (l2_tunnel_of(entry.key) != nullptr) {
            // An L2 tunnel in a VLAN still uses the VPP tunnel and deletes it when it goes
            const uint32_t sw_if_index = shared.tunnel_data.sw_if_index;
            if (txn.run("remove inner destination MAC on L2 VXLAN tunnel sw_if " +
                            std::to_string(sw_if_index),
                        [this, vpp_nbr, sw_if_index, dst_mac = entry.dst_mac]()
                        {
                            return set_vpp_vxlan_encap_neighbor(vpp_nbr, sw_if_index, dst_mac, false)
                                == SAI_STATUS_SUCCESS ? 0 : -1;
                        },
                        [this, vpp_nbr, sw_if_index, dst_mac = entry.dst_mac]()
                        {
                            return set_vpp_vxlan_encap_neighbor(vpp_nbr, sw_if_index, dst_mac, true)
                                == SAI_STATUS_SUCCESS ? 0 : -1;
                        }) != 0) {
                return SAI_STATUS_FAILURE;
            }
        } else {
            if (remove_vpp_vxlan_encap(shared.req, shared.tunnel_data, false,
                                       entry.dst_mac.data(), &vpp_nbr) != SAI_STATUS_SUCCESS) {
                return SAI_STATUS_FAILURE;
            }
            txn.onRollback("removed VXLAN tunnel for VNI " + std::to_string(saved_shared.req.vni),
                    [this, key = entry.key, nexthop_oid, saved_req = saved_shared.req,
                     dst_mac = entry.dst_mac, vpp_nbr]() mutable
                    {
                        TunnelVPPData restored;
                        if (create_vpp_vxlan_encap(saved_req, restored, false, dst_mac.data(),
                                                   &vpp_nbr, nullptr) != SAI_STATUS_SUCCESS) {
                            SWSS_LOG_ERROR("Failed to restore VXLAN tunnel for VNI %u", saved_req.vni);
                            return -1;
                        }
                        auto sit = m_shared_encap_tunnels.find(key);
                        if (sit != m_shared_encap_tunnels.end()) {
                            sit->second.tunnel_data.sw_if_index = restored.sw_if_index;
                        }
                        auto nh_it = m_tunnel_encap_nexthop_map.find(nexthop_oid);
                        if (nh_it != m_tunnel_encap_nexthop_map.end()) {
                            for (auto& candidate : nh_it->second) {
                                if (candidate.key == key) {
                                    candidate.tunnel_data.sw_if_index = restored.sw_if_index;
                                }
                            }
                        }
                        return 0;
                    });
        }
        m_shared_encap_tunnels.erase(shared_it);
        txn.onRollback("shared VXLAN encap record for VNI " + std::to_string(saved_shared.req.vni),
                [this, key = entry.key, saved_shared = std::move(saved_shared)]() mutable
                {
                    m_shared_encap_tunnels.emplace(key, std::move(saved_shared));
                    return 0;
                });
        scope.commit();
        return SAI_STATUS_SUCCESS;
    }

    if (owns_encap) {
        const uint32_t sw_if_index = shared.tunnel_data.sw_if_index;
        if (txn.run("remove inner destination MAC on VXLAN tunnel sw_if " + std::to_string(sw_if_index),
                    [this, vpp_nbr, sw_if_index, dst_mac = entry.dst_mac]()
                    {
                        return set_vpp_vxlan_encap_neighbor(vpp_nbr, sw_if_index, dst_mac, false)
                            == SAI_STATUS_SUCCESS ? 0 : -1;
                    },
                    [this, vpp_nbr, sw_if_index, dst_mac = entry.dst_mac]()
                    {
                        return set_vpp_vxlan_encap_neighbor(vpp_nbr, sw_if_index, dst_mac, true)
                            == SAI_STATUS_SUCCESS ? 0 : -1;
                    }) != 0) {
            return SAI_STATUS_FAILURE;
        }
    }

    TunnelVPPData saved_decap;
    if (last_decap) {
        saved_decap = shared.tunnel_data;
        if (remove_vpp_vxlan_decap(shared.tunnel_data) != SAI_STATUS_SUCCESS) {
            return SAI_STATUS_FAILURE;
        }
        txn.onRollback("decap of shared VXLAN tunnel sw_if " + std::to_string(saved_decap.sw_if_index),
                [this, key = entry.key, nexthop_oid, saved_decap]() mutable
                {
                    // a decap_any clear after the release recreates the tunnel
                    auto sit = m_shared_encap_tunnels.find(key);
                    if (sit != m_shared_encap_tunnels.end()) {
                        saved_decap.sw_if_index = sit->second.tunnel_data.sw_if_index;
                    }
                    const bool restored = create_vpp_vxlan_decap(saved_decap) == SAI_STATUS_SUCCESS;
                    if (!restored) {
                        SWSS_LOG_ERROR("Failed to restore decap of shared VXLAN tunnel sw_if %u VNI %u",
                                       saved_decap.sw_if_index, saved_decap.vni);
                        clear_failed_decap(saved_decap);
                    }
                    sit = m_shared_encap_tunnels.find(key);
                    if (sit != m_shared_encap_tunnels.end()) {
                        sit->second.tunnel_data = saved_decap;
                    }
                    auto nh_it = m_tunnel_encap_nexthop_map.find(nexthop_oid);
                    if (nh_it != m_tunnel_encap_nexthop_map.end()) {
                        for (auto& candidate : nh_it->second) {
                            if (candidate.key == key) {
                                candidate.tunnel_data = saved_decap;
                            }
                        }
                    }
                    return restored ? 0 : -1;
                });
    }

    SharedEncapOwner saved_owner{};
    if (owns_encap) {
        saved_owner = owner_it->second;
    }
    if (last_decap) {
        shared.tunnel_data.bd_id = 0;
        shared.tunnel_data.ip_vrf = nullptr;
        shared.tunnel_data.decap_host_if.clear();
        shared.tunnel_data.has_decap_router_mac = false;
        shared.tunnel_data.bvi_secondary_macs.clear();
    }
    if (owns_decap) {
        shared.decap_owners.erase(nexthop_oid);
    }
    if (owns_encap) {
        shared.owner_neighbors.erase(owner_it);
    }
    txn.onRollback("shared VXLAN owner bookkeeping for VNI " + std::to_string(entry.req.vni),
            [this, key = entry.key, nexthop_oid, owns_encap, saved_owner, owns_decap]()
            {
                auto sit = m_shared_encap_tunnels.find(key);
                if (sit != m_shared_encap_tunnels.end()) {
                    if (owns_encap) {
                        sit->second.owner_neighbors[nexthop_oid] = saved_owner;
                    }
                    if (owns_decap) {
                        sit->second.decap_owners.insert(nexthop_oid);
                    }
                }
                return 0;
            });
    if (last_decap) {
        // a next hop kept out of the decap into another VRF can have its own
        install_nexthop_vxlan_decap_for_key(entry.key);
        // the release is done; a tunnel left with decap_any only bars an L2VNI
        clear_shared_vxlan_decap_any(entry.key);
    }
    scope.commit();
    return SAI_STATUS_SUCCESS;
}

sai_status_t
TunnelManager::remove_vxlan_encap_entries(
    _In_ sai_object_id_t nexthop_oid,
    _Inout_ std::vector<VxlanEncapEntry>& entries)
{
    SWSS_LOG_ENTER();

    TxnScope scope;
    for (auto it = entries.rbegin(); it != entries.rend(); ++it) {
        if (release_shared_vxlan_encap(nexthop_oid, *it) != SAI_STATUS_SUCCESS) {
            return SAI_STATUS_FAILURE;
        }
    }
    entries.clear();
    scope.commit();
    return SAI_STATUS_SUCCESS;
}

sai_status_t
TunnelManager::get_vxlan_inner_src_mac(
    _In_ sai_object_id_t vr_oid,
    _Out_ std::array<uint8_t, 6>& mac)
{
    SWSS_LOG_ENTER();

    if (vr_oid != SAI_NULL_OBJECT_ID && get_vr_router_mac(vr_oid, mac)) {
        return SAI_STATUS_SUCCESS;
    }

    sai_attribute_t attr{};
    attr.id = SAI_SWITCH_ATTR_SRC_MAC_ADDRESS;
    sai_status_t status = m_switch_db->get(SAI_OBJECT_TYPE_SWITCH,
                                           m_switch_db->m_switch_id, 1, &attr);
    if (status != SAI_STATUS_SUCCESS) {
        SWSS_LOG_ERROR("Failed to read switch source MAC for VXLAN encapsulation: %d",
                       status);
        return status;
    }
    memcpy(mac.data(), attr.value.mac, mac.size());
    return SAI_STATUS_SUCCESS;
}

sai_status_t
TunnelManager::acquire_protection_vxlan_tunnel(
    _In_ sai_object_id_t nexthop_oid,
    _In_ sai_object_id_t vr_oid,
    _Out_ ProtectionTunnel& out)
{
    SWSS_LOG_ENTER();

    const std::string nh_id = sai_serialize_object_id(nexthop_oid);
    auto nh_obj = m_switch_db->get_sai_object(SAI_OBJECT_TYPE_NEXT_HOP, nh_id);
    if (!nh_obj) {
        SWSS_LOG_ERROR("Protection next hop %s not found", nh_id.c_str());
        return SAI_STATUS_FAILURE;
    }
    sai_attribute_t attr;

    // The tunnel's owners are keyed by next hop: a route next hop must not
    // also own it as a protection path
    attr.id = SAI_NEXT_HOP_ATTR_TYPE;
    if (nh_obj->get_attr(attr) != SAI_STATUS_SUCCESS ||
        attr.value.s32 != SAI_NEXT_HOP_TYPE_BRIDGE_PORT) {
        SWSS_LOG_ERROR("Protection next hop %s is not of type BRIDGE_PORT", nh_id.c_str());
        return SAI_STATUS_NOT_SUPPORTED;
    }

    auto tunnel_obj = nh_obj->get_linked_object(SAI_OBJECT_TYPE_TUNNEL, SAI_NEXT_HOP_ATTR_TUNNEL_ID);
    if (!tunnel_obj) {
        SWSS_LOG_ERROR("Protection next hop %s has no tunnel", nh_id.c_str());
        return SAI_STATUS_FAILURE;
    }

    attr.id = SAI_TUNNEL_ATTR_TYPE;
    if (tunnel_obj->get_attr(attr) != SAI_STATUS_SUCCESS ||
        attr.value.s32 != SAI_TUNNEL_TYPE_VXLAN) {
        SWSS_LOG_ERROR("Protection next hop %s: only a VXLAN tunnel is supported",
                       nh_id.c_str());
        return SAI_STATUS_NOT_SUPPORTED;
    }

    attr.id = SAI_TUNNEL_ATTR_ENCAP_SRC_IP;
    CHECK_STATUS_W_MSG(tunnel_obj->get_attr(attr), "Missing SAI_TUNNEL_ATTR_ENCAP_SRC_IP in %s",
                       tunnel_obj->get_id().c_str());
    const sai_ip_address_t src_ip = attr.value.ipaddr;

    attr.id = SAI_NEXT_HOP_ATTR_IP;
    CHECK_STATUS_W_MSG(nh_obj->get_attr(attr), "Missing SAI_NEXT_HOP_ATTR_IP in %s", nh_id.c_str());
    const sai_ip_address_t dst_ip = attr.value.ipaddr;

    uint32_t vni = 0;
    for (const auto& mapper : get_tunnel_mappers(m_switch_db, tunnel_obj.get(),
                                                 SAI_TUNNEL_ATTR_ENCAP_MAPPERS)) {
        attr.id = SAI_TUNNEL_MAP_ATTR_TYPE;
        if (mapper->get_attr(attr) != SAI_STATUS_SUCCESS ||
            attr.value.s32 != SAI_TUNNEL_MAP_TYPE_VIRTUAL_ROUTER_ID_TO_VNI) {
            continue;
        }
        auto entries = mapper->get_child_objs(SAI_OBJECT_TYPE_TUNNEL_MAP_ENTRY);
        if (!entries) {
            continue;
        }
        for (const auto& pair : *entries) {
            attr.id = SAI_TUNNEL_MAP_ENTRY_ATTR_VIRTUAL_ROUTER_ID_KEY;
            if (pair.second->get_attr(attr) != SAI_STATUS_SUCCESS || attr.value.oid != vr_oid) {
                continue;
            }
            attr.id = SAI_TUNNEL_MAP_ENTRY_ATTR_VNI_ID_VALUE;
            if (pair.second->get_attr(attr) == SAI_STATUS_SUCCESS && attr.value.u32 != 0) {
                vni = attr.value.u32;
                break;
            }
        }
        if (vni != 0) {
            break;
        }
    }

    // The VNI must also decapsulate into the VRF: the backup path's tunnel
    // receives as well as sends, and what the peer VTEP sends back on it
    // has to land in the same VRF.
    bool decaps_to_vrf = false;
    for (const auto& mapper : vni != 0 ? get_tunnel_mappers(m_switch_db, tunnel_obj.get(),
                                                            SAI_TUNNEL_ATTR_DECAP_MAPPERS)
                                       : std::vector<std::shared_ptr<SaiDBObject>>{}) {
        attr.id = SAI_TUNNEL_MAP_ATTR_TYPE;
        if (mapper->get_attr(attr) != SAI_STATUS_SUCCESS ||
            attr.value.s32 != SAI_TUNNEL_MAP_TYPE_VNI_TO_VIRTUAL_ROUTER_ID) {
            continue;
        }
        auto entries = mapper->get_child_objs(SAI_OBJECT_TYPE_TUNNEL_MAP_ENTRY);
        if (!entries) {
            continue;
        }
        for (const auto& pair : *entries) {
            attr.id = SAI_TUNNEL_MAP_ENTRY_ATTR_VNI_ID_KEY;
            if (pair.second->get_attr(attr) != SAI_STATUS_SUCCESS || attr.value.u32 != vni) {
                continue;
            }
            attr.id = SAI_TUNNEL_MAP_ENTRY_ATTR_VIRTUAL_ROUTER_ID_VALUE;
            if (pair.second->get_attr(attr) == SAI_STATUS_SUCCESS && attr.value.oid == vr_oid) {
                decaps_to_vrf = true;
                break;
            }
        }
        if (decaps_to_vrf) {
            break;
        }
    }
    auto vrf = decaps_to_vrf ? m_switch_db->vpp_get_ip_vrf(vr_oid) : nullptr;
    if (!vrf) {
        SWSS_LOG_WARN("Protection next hop %s: VRF %s has no L3VNI on tunnel %s, or no VPP table",
                      nh_id.c_str(), sai_serialize_object_id(vr_oid).c_str(),
                      tunnel_obj->get_id().c_str());
        return SAI_STATUS_ITEM_NOT_FOUND;
    }

    std::array<uint8_t, 6> dst_mac = get_router_mac();
    attr.id = SAI_TUNNEL_ATTR_VXLAN_TUNNEL_MAC;
    if (tunnel_obj->get_attr(attr) == SAI_STATUS_SUCCESS) {
        std::copy(attr.value.mac, attr.value.mac + dst_mac.size(), dst_mac.begin());
    }

    // The protection layer keeps its tunnels consistent across failed
    // requests itself, keeping one VPP may still use: a request that fails
    // after this must not undo the reference
    TxnScope scope{TxnScope::Detached{}};

    SharedEncapKey key{l2_tunnel_key(src_ip, dst_ip, vni), m_vxlan_port, m_vxlan_port};
    auto shared_it = m_shared_encap_tunnels.find(key);

    // the key the caller waits on when this refuses it
    out.key = key;

    // After a VXLAN port change, the protection paths that had the tunnel at
    // the old port take it first at the new one: a path into another VRF
    // waits for the decap they hold there to go, which their sync releases
    auto held_off = [&]() {
        SharedEncapKey other;
        if (!protection_decap_at_another_port(key, vr_oid, &other)) {
            return false;
        }
        SWSS_LOG_NOTICE("VXLAN tunnel VNI %u at UDP port %u waits for the protection paths "
                        "that decapsulate it into another VRF at port %u",
                        vni, key.dst_port, other.dst_port);
        out.key = other;
        return true;
    };

    if (shared_it == m_shared_encap_tunnels.end()) {
        // VPP would refuse a second tunnel for the key of an L2VNI's own
        const L2Tunnel* l2 = l2_tunnel_of(key);
        if (l2) {
            SWSS_LOG_ERROR("VXLAN tunnel sw_if %u for VNI %u is an L2 tunnel; "
                           "it cannot be a protection path into a VRF",
                           l2->data.sw_if_index, vni);
            return SAI_STATUS_OBJECT_IN_USE;
        }
        if (held_off()) {
            return SAI_STATUS_OBJECT_IN_USE;
        }

        vpp_vxlan_tunnel_t req{};
        req.dst_port = m_vxlan_port;
        req.src_port = m_vxlan_port;
        req.instance = ~0u;
        req.decap_next_index = ~0u;
        req.vni = vni;
        // Create the tunnel the way an EVPN route next hop to this peer and
        // L3VNI through the P2MP VTEP does, so that next hop can share it:
        // VPP reads decap_any only when it creates a tunnel. The protection
        // next hop's own tunnel is orchagent's P2P tunnel to the peer, so its
        // peer mode does not decide.
        req.decap_any = true;
        sai_ip_address_t src_addr = src_ip;
        sai_ip_address_t dst_addr = dst_ip;
        sai_ip_address_t_to_vpp_ip_addr_t(src_addr, req.src_address);
        sai_ip_address_t_to_vpp_ip_addr_t(dst_addr, req.dst_address);

        TunnelVPPData tunnel_data;
        tunnel_data.ip_vrf = vrf;
        tunnel_data.vni = vni;

        // The neighbor and the interface MAC are for a route next hop that
        // later shares the tunnel; the protection node does not use them.
        bool vpp_may_hold = false;
        sai_status_t create_status = create_vpp_vxlan_encap(
            req, tunnel_data, false, dst_mac.data(), nullptr, &vpp_may_hold);
        if (create_status != SAI_STATUS_SUCCESS) {
            // a refusal whose reply was lost waits for the key as one that came
            bool waits = create_status == SAI_STATUS_ITEM_ALREADY_EXISTS ||
                (vpp_may_hold && vxlan_tunnel_key_held(src_ip, dst_ip, vni, m_vxlan_port));
            if (vpp_may_hold) {
                remove_vxlan_tunnel_after_failed_add(src_ip, dst_ip, req);
            }
            // a key another tunnel holds is waited for, the path held back
            if (waits) {
                return SAI_STATUS_ITEM_ALREADY_EXISTS;
            }
            return create_status == SAI_STATUS_INVALID_PARAMETER
                ? create_status : SAI_STATUS_FAILURE;
        }
        // a failure here deletes the tunnel with the scope
        if (create_vpp_vxlan_decap(tunnel_data) != SAI_STATUS_SUCCESS) {
            return SAI_STATUS_FAILURE;
        }

        SharedVxlanEncapTunnel shared{};
        shared.req = req;
        shared.tunnel_data = tunnel_data;
        shared.decap_owners.insert(nexthop_oid);
        shared.protection_owners.emplace(nexthop_oid, 1);
        shared_it = m_shared_encap_tunnels.emplace(key, std::move(shared)).first;
    } else {
        SharedVxlanEncapTunnel& shared = shared_it->second;
        // A bridge-port next hop has no VRF of its own: the same next hop
        // can come in the VRF of another bridge port
        if (!shared.decap_owners.empty() && shared.tunnel_data.ip_vrf &&
            shared.tunnel_data.ip_vrf->m_obj_id != vrf->m_obj_id) {
            SWSS_LOG_ERROR("VXLAN tunnel VNI %u already decapsulates into another VRF", vni);
            return SAI_STATUS_OBJECT_IN_USE;
        }
        // A decap VPP failed to restore, after it refused a release's tunnel
        // delete, is made again before another reference relies on it
        if (!shared.decap_owners.empty() && shared.tunnel_data.bd_id == 0) {
            TunnelVPPData decap_data = shared.tunnel_data;
            decap_data.ip_vrf = vrf;
            if (create_vpp_vxlan_decap(decap_data) != SAI_STATUS_SUCCESS) {
                SWSS_LOG_ERROR("Failed to make the decap of VXLAN tunnel sw_if %u VNI %u again",
                               decap_data.sw_if_index, vni);
                return SAI_STATUS_FAILURE;
            }
            const TunnelVPPData no_decap = shared.tunnel_data;
            shared.tunnel_data = decap_data;
            scope.txn().onRollback("decap made again of VXLAN tunnel sw_if " + std::to_string(decap_data.sw_if_index),
                    [this, key, no_decap]()
                    {
                        auto sit = m_shared_encap_tunnels.find(key);
                        if (sit != m_shared_encap_tunnels.end()) {
                            sit->second.tunnel_data = no_decap;
                        }
                        return 0;
                    });
            refresh_l3_vni_router_mac(vrf->m_obj_id);
        }
        auto prot_it = shared.protection_owners.find(nexthop_oid);
        if (prot_it != shared.protection_owners.end()) {
            ++prot_it->second;
        } else {
            if (shared.decap_owners.empty()) {
                if (l2_tunnel_of(key) != nullptr) {
                    SWSS_LOG_ERROR("VXLAN tunnel sw_if %u for VNI %u is an L2 tunnel; "
                                   "it cannot be a protection path into a VRF",
                                   shared.tunnel_data.sw_if_index, vni);
                    return SAI_STATUS_OBJECT_IN_USE;
                }
                if (held_off()) {
                    return SAI_STATUS_OBJECT_IN_USE;
                }
                // Next hops that only send created the tunnel without
                // decap_any. Recreate it with decap_any as a new tunnel would
                // have, or a route next hop that decapsulates could not share
                // it while this decap is there. A failure after it puts the
                // tunnel back with the scope.
                if (!shared.req.decap_any) {
                    VxlanEncapEntry* active = nullptr;
                    auto nh_it = shared.owner_neighbors.empty()
                        ? m_tunnel_encap_nexthop_map.end()
                        : m_tunnel_encap_nexthop_map.find(shared.owner_neighbors.begin()->first);
                    if (nh_it != m_tunnel_encap_nexthop_map.end()) {
                        for (auto& entry : nh_it->second) {
                            if (entry.key == key) {
                                active = &entry;
                                break;
                            }
                        }
                    }
                    sai_status_t recreate_status = active
                        ? recreate_vpp_vxlan_encap_with_decap_any(*active, true) : SAI_STATUS_FAILURE;
                    if (recreate_status != SAI_STATUS_SUCCESS) {
                        SWSS_LOG_ERROR("Failed to enable decap_any on VXLAN tunnel VNI %u for "
                                       "protection next hop %s", vni, nh_id.c_str());
                        return recreate_status == SAI_STATUS_ITEM_ALREADY_EXISTS
                            ? recreate_status : SAI_STATUS_FAILURE;
                    }
                }
                TunnelVPPData decap_data = shared.tunnel_data;
                decap_data.ip_vrf = vrf;
                if (create_vpp_vxlan_decap(decap_data) != SAI_STATUS_SUCCESS) {
                    return SAI_STATUS_FAILURE;
                }
                shared.tunnel_data = decap_data;
                refresh_l3_vni_router_mac(vrf->m_obj_id);
            }
            shared.decap_owners.insert(nexthop_oid);
            shared.protection_owners.emplace(nexthop_oid, 1);
        }
    }

    out.key = key;
    out.sw_if_index = shared_it->second.tunnel_data.sw_if_index;
    out.dst_mac = dst_mac;
    out.table_id = vrf->m_vrf_id;
    scope.commit();
    return SAI_STATUS_SUCCESS;
}

sai_status_t
TunnelManager::release_protection_vxlan_tunnel(
    _In_ sai_object_id_t nexthop_oid,
    _In_ const SharedEncapKey& key,
    _Out_ bool* decap_freed)
{
    SWSS_LOG_ENTER();

    if (decap_freed) {
        *decap_freed = false;
    }

    // as in acquire_protection_vxlan_tunnel
    TxnScope scope{TxnScope::Detached{}};
    auto& txn = scope.txn();

    auto shared_it = m_shared_encap_tunnels.find(key);
    if (shared_it == m_shared_encap_tunnels.end()) {
        scope.commit();
        return SAI_STATUS_SUCCESS;
    }
    SharedVxlanEncapTunnel& shared = shared_it->second;
    auto prot_it = shared.protection_owners.find(nexthop_oid);
    if (prot_it == shared.protection_owners.end()) {
        scope.commit();
        return SAI_STATUS_SUCCESS;
    }
    if (prot_it->second > 1) {
        --prot_it->second;
        scope.commit();
        return SAI_STATUS_SUCCESS;
    }

    const bool last_decap = shared.decap_owners.size() == 1 &&
                            shared.decap_owners.count(nexthop_oid) != 0;
    const bool last_user = shared.owner_neighbors.empty() && shared.protection_owners.size() == 1;
    // the paths held off at the current port wait for the last protection
    // path of a tunnel at another port, whatever route next hops keep there
    const SharedEncapKey current{key.endpoint, m_vxlan_port, m_vxlan_port};
    const bool held_off_freed = shared.protection_owners.size() == 1 && !(key == current);

    // as in release_shared_vxlan_encap: the decap goes before the tunnel,
    // and comes back if the tunnel delete fails
    if (last_decap) {
        TunnelVPPData saved_decap = shared.tunnel_data;
        if (remove_vpp_vxlan_decap(shared.tunnel_data) != SAI_STATUS_SUCCESS) {
            return SAI_STATUS_FAILURE;
        }
        txn.onRollback("decap of protection VXLAN tunnel sw_if " + std::to_string(saved_decap.sw_if_index),
                [this, key, saved_decap]() mutable
                {
                    const bool restored = create_vpp_vxlan_decap(saved_decap) == SAI_STATUS_SUCCESS;
                    if (!restored) {
                        SWSS_LOG_ERROR("Failed to restore decap of VXLAN tunnel sw_if %u VNI %u",
                                       saved_decap.sw_if_index, saved_decap.vni);
                        clear_failed_decap(saved_decap);
                    }
                    auto sit = m_shared_encap_tunnels.find(key);
                    if (sit != m_shared_encap_tunnels.end()) {
                        sit->second.tunnel_data = saved_decap;
                    }
                    return restored ? 0 : -1;
                });
    }
    if (last_user) {
        // VPP deletes a neighbor by its address, whatever its MAC
        if (remove_vpp_vxlan_encap(shared.req, shared.tunnel_data, false,
                                   nullptr) != SAI_STATUS_SUCCESS) {
            return SAI_STATUS_FAILURE;
        }
        m_shared_encap_tunnels.erase(shared_it);
        scope.commit();
        if (decap_freed) {
            *decap_freed = last_decap || held_off_freed;
        }
        return SAI_STATUS_SUCCESS;
    }

    const auto decap_vrf = shared.tunnel_data.ip_vrf;
    if (last_decap) {
        shared.tunnel_data.bd_id = 0;
        shared.tunnel_data.ip_vrf = nullptr;
        shared.tunnel_data.decap_host_if.clear();
        shared.tunnel_data.has_decap_router_mac = false;
        shared.tunnel_data.bvi_secondary_macs.clear();
    }
    shared.decap_owners.erase(nexthop_oid);
    shared.protection_owners.erase(prot_it);
    if (last_decap) {
        // as in release_shared_vxlan_encap
        install_nexthop_vxlan_decap_for_key(key);
        clear_shared_vxlan_decap_any(key);

        // A tunnel VPP did not make again without decap_any, such as one it
        // refused to delete, may have the source-independent decap entry,
        // taken from a decap term of its VTEP, with nothing to decapsulate
        // into. The decap comes back, the path keeps the tunnel, and the
        // release is tried again, as when the tunnel itself fails to go.
        auto kept_it = m_shared_encap_tunnels.find(key);
        if (decap_vrf && kept_it != m_shared_encap_tunnels.end() &&
            kept_it->second.req.decap_any && kept_it->second.decap_owners.empty() &&
            kept_it->second.tunnel_data.sw_if_index != UINT32_MAX) {
            SharedVxlanEncapTunnel& kept = kept_it->second;
            TunnelVPPData decap_data = kept.tunnel_data;
            decap_data.ip_vrf = decap_vrf;
            // a failed create leaves no bridge domain ID, so the retry
            // removes nothing before it tries again
            const bool restored = create_vpp_vxlan_decap(decap_data) == SAI_STATUS_SUCCESS;
            kept.tunnel_data = decap_data;
            kept.decap_owners.insert(nexthop_oid);
            kept.protection_owners.emplace(nexthop_oid, 1);
            if (restored) {
                refresh_l3_vni_router_mac(decap_vrf->m_obj_id);
            } else {
                SWSS_LOG_ERROR("Failed to restore decap of VXLAN tunnel sw_if %u VNI %u "
                               "that kept decap_any", kept.tunnel_data.sw_if_index, kept.req.vni);
            }
            // what is here now is what VPP has: the retry starts from it
            scope.commit();
            return SAI_STATUS_FAILURE;
        }
    }
    scope.commit();
    if (decap_freed) {
        *decap_freed = last_decap || held_off_freed;
    }
    return SAI_STATUS_SUCCESS;
}
bool
TunnelManager::protection_decap_refused(
    _In_ const SharedEncapKey& key,
    _In_ sai_object_id_t vr_oid) const
{
    SWSS_LOG_ENTER();

    // as in acquire_protection_vxlan_tunnel, which takes the current port
    const SharedEncapKey now{key.endpoint, m_vxlan_port, m_vxlan_port};
    auto shared_it = m_shared_encap_tunnels.find(now);
    if (shared_it != m_shared_encap_tunnels.end() && !shared_it->second.decap_owners.empty()) {
        const auto& vrf = shared_it->second.tunnel_data.ip_vrf;
        return vrf && vrf->m_obj_id != vr_oid;
    }
    auto l2_it = m_l2_tunnel_map.find(now.endpoint);
    if (l2_it != m_l2_tunnel_map.end() && l2_it->second.data.vxlan_port == now.dst_port) {
        return true;
    }
    return protection_decap_at_another_port(now, vr_oid, nullptr);
}

bool
TunnelManager::protection_decap_at_another_port(
    _In_ const SharedEncapKey& key,
    _In_ sai_object_id_t vr_oid,
    _Out_ SharedEncapKey* other) const
{
    SWSS_LOG_ENTER();

    // The map sorts by endpoint first, so the tunnels to it at every port
    // follow its key at port 0
    for (auto it = m_shared_encap_tunnels.lower_bound(SharedEncapKey{key.endpoint, 0, 0});
         it != m_shared_encap_tunnels.end() && it->first.endpoint == key.endpoint; ++it) {
        const SharedVxlanEncapTunnel& shared = it->second;
        const auto& vrf = shared.tunnel_data.ip_vrf;
        // A route next hop's decap stays at its port, so only the protection
        // paths there, which re-sync onto the current port, hold a path off;
        // every protection path decapsulates
        if (it->first == key || shared.protection_owners.empty() || !vrf || vrf->m_obj_id == vr_oid) {
            continue;
        }
        if (other) {
            *other = it->first;
        }
        return true;
    }
    return false;
}

sai_status_t
TunnelManager::create_tunnel_encap_nexthop(
                    _In_ const std::string& serializedObjectId,
                    _In_ sai_object_id_t switch_id,
                    _In_ uint32_t attr_count,
                    _In_ const sai_attribute_t *attr_list)
{
    SWSS_LOG_ENTER();

    SaiCachedObject tunnel_nh_obj(m_switch_db, SAI_OBJECT_TYPE_NEXT_HOP, serializedObjectId, attr_count, attr_list);
    return tunnel_encap_nexthop_action(&tunnel_nh_obj, Action::CREATE);
}

bool
TunnelManager::nexthop_has_vxlan_decap(
                _In_ sai_object_id_t nexthop_oid) const
{
    SWSS_LOG_ENTER();

    auto it = m_tunnel_encap_nexthop_map.find(nexthop_oid);
    if (it == m_tunnel_encap_nexthop_map.end()) {
        return false;
    }
    for (const auto& entry : it->second) {
        if (entry.has_decap) {
            return true;
        }
    }
    return false;
}

sai_status_t
TunnelManager::remove_tunnel_encap_nexthop(
                _In_ const std::string& serializedObjectId)
{
    SWSS_LOG_ENTER();

    auto tunnel_nh_obj = m_switch_db->get_sai_object(SAI_OBJECT_TYPE_NEXT_HOP, serializedObjectId);

    if (!tunnel_nh_obj) {
        SWSS_LOG_ERROR("Failed to find SAI_OBJECT_TYPE_NEXT_HOP SaiObject: %s", serializedObjectId.c_str());
        return SAI_STATUS_FAILURE;
    }
    return tunnel_encap_nexthop_action(tunnel_nh_obj.get(), Action::DELETE);
}

static bool
vxlan_remote_unusable(_In_ const vpp_ip_addr_t& remote)
{
    SWSS_LOG_ENTER();

    if (remote.sa_family == AF_INET6) {
        const uint8_t* a = remote.addr.ip6.sin6_addr.s6_addr;
        static const uint8_t unspecified[16] = {};
        return a[0] == 0xff || memcmp(a, unspecified, sizeof(unspecified)) == 0;
    }
    const uint32_t a = ntohl(remote.addr.ip4.sin_addr.s_addr);
    return a == 0 || (a & 0xF0000000u) == 0xE0000000u;
}

sai_status_t
TunnelManager::create_vpp_vxlan_encap(
                    _In_  vpp_vxlan_tunnel_t& req,
                    _Out_ TunnelVPPData& tunnel_data,
                    _In_  bool skip_neighbor,
                    _In_  const uint8_t* inner_dst_mac,
                    _In_  const vpp_ip_addr_t* neighbor_addr,
                    _Out_ bool* vpp_may_hold,
                    _In_  std::shared_ptr<EncapUndoGuard> undo_guard)
{
    SWSS_LOG_ENTER();

    // some callers carry on after a failure, so undo a partial create here
    TxnScope                    scope;
    auto&                       txn = scope.txn();
    int                         vpp_status;
    u_int32_t                   sw_if_index = ~0u;
    char                        src_ip_str[INET6_ADDRSTRLEN];
    char                        dst_ip_str[INET6_ADDRSTRLEN];
    auto                        dst_mac = get_router_mac();
    if (inner_dst_mac) {
        std::copy(inner_dst_mac, inner_dst_mac + dst_mac.size(), dst_mac.begin());
    }
    vpp_ip_addr_t               nbr_addr = neighbor_addr ? *neighbor_addr : req.dst_address;
    std::array<uint8_t, 6>      local_mac = {};
    bool                        may_hold = false;
    if (!vpp_may_hold) {
        vpp_may_hold = &may_hold;
    }
    *vpp_may_hold = false;

    // VPP keys an IPv4 tunnel to 0.0.0.0 like the source-independent decap
    // entry of a decap_any tunnel, and a multicast one by its group alone,
    // which vxlan_tunnel_key_held does not model: neither is a VTEP
    if (vxlan_remote_unusable(req.dst_address)) {
        vpp_ip_addr_t_to_string(&req.dst_address, dst_ip_str, INET6_ADDRSTRLEN);
        SWSS_LOG_ERROR("Remote VTEP %s for VNI %u is unspecified or multicast",
                       dst_ip_str, req.vni);
        return SAI_STATUS_INVALID_PARAMETER;
    }

    if (req.decap_any &&
        decap_any_would_replace_held_key(req.src_address, req.vni, req.dst_port)) {
        return SAI_STATUS_ITEM_ALREADY_EXISTS;
    }

    if (!skip_neighbor) {
        sai_status_t status = get_vxlan_inner_src_mac(
            tunnel_data.ip_vrf ? tunnel_data.ip_vrf->m_obj_id : SAI_NULL_OBJECT_ID, local_mac);
        if (status != SAI_STATUS_SUCCESS) {
            return status;
        }
    }

    vpp_status = vpp_vxlan_tunnel_add_del(&req, 1, &sw_if_index);
    vpp_ip_addr_t_to_string(&req.src_address, src_ip_str, INET6_ADDRSTRLEN);
    vpp_ip_addr_t_to_string(&req.dst_address, dst_ip_str, INET6_ADDRSTRLEN);
    SWSS_LOG_INFO("create vxlan tunnel src %s dst %s vni %d: sw_if_index,%d, status %d",
            src_ip_str, dst_ip_str,
            req.vni, sw_if_index, vpp_status);
    if (vpp_status == VPP_VXLAN_TUNNEL_EXIST) {
        SWSS_LOG_ERROR("Failed to create vxlan tunnel: VPP has one with its key");
        // VPP looks up only the tunnel's key: it adds the source-independent
        // decap entry of a decap_any tunnel over any it finds
        want_vxlan_key(req);
        return SAI_STATUS_ITEM_ALREADY_EXISTS;
    }
    // Only an add that timed out (-99) or ended without its reply (-EAGAIN)
    // may have made the tunnel; one VPP refused made nothing. A tunnel that
    // VPP may keep is not noted: the delete that follows notes nothing
    // either. Without one, a later release at worst tries a waiter once more.
    if (vpp_status != 0) {
        SWSS_LOG_ERROR("Failed to create vxlan tunnel");
        *vpp_may_hold = vpp_status == -99 || vpp_status == -EAGAIN;
        return SAI_STATUS_FAILURE;
    }
    const std::string tunnel_name = "VXLAN tunnel sw_if " + std::to_string(sw_if_index);
    txn.onRollback(tunnel_name, [tunnel = req, sw_if_index, undo_guard]() mutable
            {
                if (undo_guard && undo_guard->keep) {
                    return 0;
                }
                int ret = vpp_vxlan_tunnel_add_del(&tunnel, 0, &sw_if_index);
                if (undo_guard && ret != 0) {
                    undo_guard->delete_failed = true;
                }
                return ret;
            });

    if (!skip_neighbor) {
        /* the neighbour is to build inner ether. use no_fib_entry to avoid creating the nh in the fib, which will mess up underlay forwarding*/
        if (txn.run("inner destination MAC on " + tunnel_name,
                    [&]()
                    {
                        if (nbr_addr.sa_family == AF_INET6) {
                            return ip6_nbr_add_del(NULL, sw_if_index, &nbr_addr.addr.ip6, false,
                                                   true/*no_fib_entry*/, dst_mac.data(), 1);
                        }
                        return ip4_nbr_add_del(NULL, sw_if_index, &nbr_addr.addr.ip4, false,
                                               true/*no_fib_entry*/, dst_mac.data(), 1);
                    },
                    [sw_if_index, nbr_addr, dst_mac]() mutable
                    {
                        if (nbr_addr.sa_family == AF_INET6) {
                            return ip6_nbr_add_del(NULL, sw_if_index, &nbr_addr.addr.ip6, false,
                                                   true, dst_mac.data(), 0);
                        }
                        return ip4_nbr_add_del(NULL, sw_if_index, &nbr_addr.addr.ip4, false,
                                               true, dst_mac.data(), 0);
                    }) != 0) {
            SWSS_LOG_ERROR("Failed to set inner destination MAC on VXLAN tunnel sw_if %u",
                           sw_if_index);
            *vpp_may_hold = scope.rollback() != SAI_STATUS_SUCCESS;
            return SAI_STATUS_FAILURE;
        }
        // VPP uses the tunnel interface MAC as the inner Ethernet source.
        // The VXLAN default router MAC is the inner destination, not source.
        if (sw_interface_set_mac_by_index(sw_if_index, local_mac.data()) != 0) {
            SWSS_LOG_ERROR("Failed to set router MAC on VXLAN tunnel sw_if %u",
                           sw_if_index);
            *vpp_may_hold = scope.rollback() != SAI_STATUS_SUCCESS;
            return SAI_STATUS_FAILURE;
        }
        tunnel_data.encap_router_mac = local_mac;
        tunnel_data.has_encap_router_mac = true;
    }

    tunnel_data.sw_if_index = sw_if_index;
    note_vxlan_keys_added(req, sw_if_index);
    SWSS_LOG_INFO("successfully created encap for vxlan tunnel %d", sw_if_index);
    scope.commit();
    return SAI_STATUS_SUCCESS;
}

sai_status_t
TunnelManager::remove_vpp_vxlan_encap(
                    _In_  vpp_vxlan_tunnel_t& req,
                    _In_ TunnelVPPData& tunnel_data,
                    _In_  bool skip_neighbor,
                    _In_  const uint8_t* inner_dst_mac,
                    _In_  const vpp_ip_addr_t* neighbor_addr)
{
    SWSS_LOG_ENTER();

    int                         vpp_status;
    u_int32_t                   sw_if_index = tunnel_data.sw_if_index;
    char                        src_ip_str[INET6_ADDRSTRLEN];
    char                        dst_ip_str[INET6_ADDRSTRLEN];
    auto                        dst_mac = get_router_mac();
    if (inner_dst_mac) {
        std::copy(inner_dst_mac, inner_dst_mac + dst_mac.size(), dst_mac.begin());
    }
    vpp_ip_addr_t               nbr_addr = neighbor_addr ? *neighbor_addr : req.dst_address;

    if (!skip_neighbor) {
        if (nbr_addr.sa_family == AF_INET6) {
            ip6_nbr_add_del(NULL, tunnel_data.sw_if_index, &nbr_addr.addr.ip6, false, true/*no_fib_entry*/, dst_mac.data(), 0);
        } else {
            ip4_nbr_add_del(NULL, tunnel_data.sw_if_index, &nbr_addr.addr.ip4, false, true/*no_fib_entry*/, dst_mac.data(), 0);
        }
    }

    vpp_status = vpp_vxlan_tunnel_add_del(&req, 0, &sw_if_index);
    vpp_ip_addr_t_to_string(&req.src_address, src_ip_str, INET6_ADDRSTRLEN);
    vpp_ip_addr_t_to_string(&req.dst_address, dst_ip_str, INET6_ADDRSTRLEN);
    SWSS_LOG_INFO("delete vxlan tunnel src %s dst %s vni %d: sw_if_index %d, status %d",
            src_ip_str, dst_ip_str,
            req.vni, sw_if_index, vpp_status);
    if (vpp_status != 0) {
        if (!skip_neighbor) {
            set_vpp_vxlan_encap_neighbor(nbr_addr, tunnel_data.sw_if_index, dst_mac, true);
        }
        SWSS_LOG_ERROR("Failed to delete vxlan tunnel");
        return SAI_STATUS_FAILURE;
    }
    note_vxlan_keys_freed(req, tunnel_data.sw_if_index);
    return SAI_STATUS_SUCCESS;
}
sai_status_t
TunnelManager::create_vpp_vxlan_decap(
                    _Out_ TunnelVPPData& tunnel_data)
{
    SWSS_LOG_ENTER();

    // Undo a partial decap here. tunnel_data changes only on success.
    TxnScope                    scope;
    auto&                       txn = scope.txn();
    TunnelVPPData               td = tunnel_data;
    int                         vpp_status;
    std::array<uint8_t, 6>      router_mac = get_router_mac();
    if (td.ip_vrf) {
        get_vr_router_mac(td.ip_vrf->m_obj_id, router_mac);
    }
    auto                        bvi_mac = router_mac.data();
    vpp_ip_route_t              bvi_ip_prefix;
    uint32_t                    tunnel_if_index = td.sw_if_index;

    // a host path of an earlier decap of this data went with its BVI
    td.decap_host_if.clear();
    td.bvi_secondary_macs.clear();

    //allocate bridge domain ID
    int bd_id = m_switch_db->dynamic_bd_id_pool.alloc();
    if (bd_id == -1) {
        SWSS_LOG_ERROR("Failed to allocate bridge domain ID");
        return SAI_STATUS_FAILURE;
    }
    td.bd_id = bd_id;
    const std::string bvi = "bvi" + std::to_string(bd_id);
    // The next decap takes the lowest free ID, and VPP refuses its BVI while
    // the old one is there, so the ID goes back only once VPP confirmed that
    // the BVI and the bridge domain are gone
    auto id_free = std::make_shared<bool>(true);
    txn.onRollback("bridge domain ID " + std::to_string(bd_id), [this, bd_id, bvi, id_free]()
            {
                if (*id_free) {
                    m_switch_db->dynamic_bd_id_pool.free(bd_id);
                } else {
                    SWSS_LOG_ERROR("VPP may still have %s or its bridge domain; "
                                   "the ID is not used again", bvi.c_str());
                }
                return 0;
            });

    //create bvi interface using instance same as bd_id
    if (txn.run(bvi,
                [&]() { return create_bvi_interface(bvi_mac, bd_id); },
                [bvi, id_free]()
                {
                    int ret = delete_bvi_interface(bvi.c_str());
                    if (ret != 0) {
                        *id_free = false;
                    }
                    refresh_interfaces_list();
                    return ret;
                }) != 0) {
        // VPP refuses an instance it has already, and may have created this
        // one if only its reply was lost
        SWSS_LOG_ERROR("Failed to create bvi interface %s", bvi.c_str());
        *id_free = false;
        return SAI_STATUS_FAILURE;
    }
    td.decap_router_mac = router_mac;
    td.has_decap_router_mac = true;
    // Get new list of physical interfaces from VS
    refresh_interfaces_list();

    //bring up bvi interface
    vpp_status = interface_set_state(bvi.c_str(), true);
    if (vpp_status != 0) {
        SWSS_LOG_ERROR("Failed to bring up bvi interface");
        return SAI_STATUS_FAILURE;
    }

    // Before the BVI joins its bridge domain, see create_decap_host_path.
    // Without a host path the switch's own addresses in the VRF are unreachable
    // over the tunnel, but transit still works, so a failure is not fatal; a
    // failed attempt leaves nothing half-built behind.
    if (create_decap_host_path(td, bvi.c_str()) != SAI_STATUS_SUCCESS) {
        SWSS_LOG_WARN("%s has no host path: the switch's own addresses in the VRF of VNI %u are unreachable over the tunnel",
            bvi.c_str(), td.vni);
    } else if (!td.decap_host_if.empty()) {
        txn.onRollback("host path of " + bvi, [this, bvi, host = td]() mutable
                {
                    remove_decap_host_path(host, bvi.c_str());
                    return 0;
                });
    }

    //Create bridge and set BVI to the BD. VPP creates the bridge domain with
    //the join, and may have done so if only the reply was lost, so the undo
    //goes in first; deleting a bridge domain that is not there succeeds
    txn.onRollback("bridge domain " + std::to_string(bd_id) + " of " + bvi,
                   [bvi, bd_id, id_free]()
                   {
                       int ret = detach_bvi_and_delete_bridge_domain(bvi.c_str(), bd_id);
                       if (ret != 0) {
                           *id_free = false;
                       }
                       return ret;
                   });
    if (set_sw_interface_l2_bridge(bvi.c_str(), bd_id, true, VPP_API_PORT_TYPE_BVI) != 0) {
        SWSS_LOG_ERROR("Failed to add bvi interface to bd");
        return SAI_STATUS_FAILURE;
    }

    if (install_decap_bvi_secondary_macs(txn, td, bvi, router_mac) != SAI_STATUS_SUCCESS) {
        return SAI_STATUS_FAILURE;
    }

    // The VRF binding and the addresses go with the BVI, so they need no undo.
    //bind bvi to vrf
    vpp_status = set_decap_bvi_table(bvi.c_str(), td.ip_vrf->m_vrf_id);
    if (vpp_status != 0) {
        SWSS_LOG_ERROR("Failed to bind VXLAN bvi interface to vrf");
        return SAI_STATUS_FAILURE;
    }

    //set bvi IPv4
    uint16_t offset = (uint16_t)((uint16_t)(bd_id - SwitchVpp::dynamic_bd_id_base) + 2);

    bvi_ip_prefix.prefix_len = 32;
    bvi_ip_prefix.prefix_addr.sa_family = AF_INET;
    struct sockaddr_in *sin =  &bvi_ip_prefix.prefix_addr.addr.ip4;
    sin->sin_addr.s_addr = htonl(offset);
    vpp_status = interface_ip_address_add_del(bvi.c_str(), &bvi_ip_prefix, true);
    if (vpp_status != 0) {
        SWSS_LOG_ERROR("Failed to config IP on bvi interface");
        return SAI_STATUS_FAILURE;
    }

    //set bvi IPv6 (the same tunnel can carry ipv4 or ipv6)
    bvi_ip_prefix.prefix_len = 128;
    bvi_ip_prefix.prefix_addr.sa_family = AF_INET6;
    struct sockaddr_in6 *sin6 =  &bvi_ip_prefix.prefix_addr.addr.ip6;
    memset(&sin6->sin6_addr, 0, sizeof(struct in6_addr));
    sin6->sin6_addr.s6_addr[14] = (uint8_t)(offset >> 8) & 0xFF;
    sin6->sin6_addr.s6_addr[15] = (uint8_t)(offset & 0xFF);
    vpp_status = interface_ip_address_add_del(bvi.c_str(), &bvi_ip_prefix, true);
    if (vpp_status != 0) {
        SWSS_LOG_ERROR("Failed to config IP on bvi interface");
        return SAI_STATUS_FAILURE;
    }

    //set vxlan tunnel to bridge domain; as with the BVI, VPP may have done so
    //if only the reply was lost, and the tunnel leaves the bridge domain
    //before it goes
    txn.onRollback("bridge domain " + std::to_string(bd_id) + " of VXLAN tunnel sw_if " + std::to_string(tunnel_if_index),
                   [tunnel_if_index, bd_id]()
                   {
                       return set_sw_interface_l2_bridge_by_index(tunnel_if_index, bd_id, false, VPP_API_PORT_TYPE_NORMAL);
                   });
    if (set_sw_interface_l2_bridge_by_index(tunnel_if_index, bd_id, true, VPP_API_PORT_TYPE_NORMAL) != 0) {
        SWSS_LOG_ERROR("Failed to add tunnel interface to bd");
        return SAI_STATUS_FAILURE;
    }
    SWSS_LOG_INFO("successfully created decap for vxlan tunnel %d with BD %d",
                        tunnel_if_index, bd_id);
    tunnel_data = td;
    scope.commit();
    return SAI_STATUS_SUCCESS;
}

void
TunnelManager::clear_failed_decap(
                    _Inout_ TunnelVPPData& tunnel_data)
{
    SWSS_LOG_ENTER();

    // A failed create leaves no decap in VPP and gives its bridge domain ID
    // back, which another decap may take: the data keeps none, so a retried
    // removal deletes nothing.
    tunnel_data.bd_id = 0;
    tunnel_data.decap_host_if.clear();
    tunnel_data.bvi_secondary_macs.clear();
}

sai_status_t
TunnelManager::remove_vpp_vxlan_decap(
                    _In_ TunnelVPPData& tunnel_data)
{
    SWSS_LOG_ENTER();

    char                        hw_bvi_ifname[32];

    // no decap, as after a failed restore of one
    if (tunnel_data.bd_id == 0) {
        return SAI_STATUS_SUCCESS;
    }

    snprintf(hw_bvi_ifname, sizeof(hw_bvi_ifname), "bvi%u", tunnel_data.bd_id);

    m_unbridged_bvis.erase(tunnel_data.bd_id);
    remove_decap_host_path(tunnel_data, hw_bvi_ifname);

    remove_decap_bvi_secondary_macs(tunnel_data, hw_bvi_ifname);

    bool gone = delete_bvi_interface(hw_bvi_ifname) == 0;

    // Detach the vxlan tunnel interface from the BD before deleting the BD. The
    // tunnel itself is deleted later by remove_vpp_vxlan_encap; if it is still a
    // member here, vpp_bridge_domain_add_del(is_add=0) fails with -120 (BD in use).
    if (set_sw_interface_l2_bridge_by_index(tunnel_data.sw_if_index, tunnel_data.bd_id,
                                            false, VPP_API_PORT_TYPE_NORMAL) != 0) {
        SWSS_LOG_ERROR("VXLAN decap remove: failed to detach tunnel sw_if %u from BD %u; "
                       "subsequent BD delete may fail with -120 (BD in use)",
                       tunnel_data.sw_if_index, tunnel_data.bd_id);
    }

    refresh_interfaces_list();
    //bd is create automatically when the fist interface is add to it but requires manual deletion
    if (vpp_bridge_domain_add_del(tunnel_data.bd_id, false) != 0) {
        gone = false;
    }
    // The next decap takes the lowest free ID, and VPP refuses its BVI while
    // the old one is there, so an ID goes back only once VPP confirmed that
    // the BVI and the bridge domain are gone
    if (gone) {
        m_switch_db->dynamic_bd_id_pool.free(tunnel_data.bd_id);
    } else {
        SWSS_LOG_ERROR("VPP may still have %s or its bridge domain; "
                       "the ID is not used again", hw_bvi_ifname);
    }
    SWSS_LOG_INFO("successfully deleted decap of vxlan tunnel %d with BD %d",
                        tunnel_data.sw_if_index, tunnel_data.bd_id);
    return SAI_STATUS_SUCCESS;
}

TunnelManager::L2TunnelKey
TunnelManager::l2_tunnel_key(
    _In_ const sai_ip_address_t& src_ip,
    _In_ const sai_ip_address_t& dst_ip,
    _In_ uint32_t vni)
{
    SWSS_LOG_ENTER();

    auto ip_key = [](const sai_ip_address_t& ip) {
        if (ip.addr_family == SAI_IP_ADDR_FAMILY_IPV6) {
            return std::string(1, '6') +
                std::string(reinterpret_cast<const char *>(ip.addr.ip6), sizeof(ip.addr.ip6));
        }
        return std::string(1, '4') +
            std::string(reinterpret_cast<const char *>(&ip.addr.ip4), sizeof(ip.addr.ip4));
    };

    return L2TunnelKey{ip_key(src_ip), ip_key(dst_ip), vni};
}

TunnelManager::L2Tunnel*
TunnelManager::l2_tunnel_of(
    _In_ const SharedEncapKey& key)
{
    SWSS_LOG_ENTER();

    auto it = m_l2_tunnel_map.find(key.endpoint);
    if (it == m_l2_tunnel_map.end() || it->second.data.vxlan_port != key.dst_port) {
        return nullptr;
    }
    return &it->second;
}

std::string
TunnelManager::read_netdev_master(
    _In_ const std::string& netdev)
{
    SWSS_LOG_ENTER();

    std::string link = "/sys/class/net/" + netdev + "/master";
    char target[PATH_MAX];

    ssize_t len = readlink(link.c_str(), target, sizeof(target) - 1);
    if (len <= 0) {
        return "";
    }
    target[len] = '\0';

    // the link reads ../<master>
    const char *slash = strrchr(target, '/');
    return slash ? std::string(slash + 1) : std::string(target);
}

sai_status_t
TunnelManager::disable_netdev_ipv6(
    _In_ const std::string& netdev)
{
    SWSS_LOG_ENTER();

    std::string path = "/proc/sys/net/ipv6/conf/" + netdev + "/disable_ipv6";
    int fd = open(path.c_str(), O_WRONLY);
    if (fd < 0) {
        if (errno == ENOENT) {
            return SAI_STATUS_SUCCESS;
        }
        SWSS_LOG_WARN("Failed to open %s: %s", path.c_str(), strerror(errno));
        return SAI_STATUS_FAILURE;
    }

    ssize_t written = write(fd, "1\n", 2);
    int write_errno = errno;
    close(fd);
    if (written != 2) {
        SWSS_LOG_WARN("Failed to write %s: %s", path.c_str(),
                      written < 0 ? strerror(write_errno) : "short write");
        return SAI_STATUS_FAILURE;
    }
    return SAI_STATUS_SUCCESS;
}

std::string
TunnelManager::get_kernel_vrf(
    _In_ sai_object_id_t vr_oid)
{
    SWSS_LOG_ENTER();

    auto& objects = m_switch_db->m_objectHash;
    auto rifs = objects.find(SAI_OBJECT_TYPE_ROUTER_INTERFACE);

    if (rifs == objects.end()) {
        return "";
    }

    auto vlans = objects.find(SAI_OBJECT_TYPE_VLAN);
    const auto& registry = m_switch_db->getInterfaceRegistry();

    auto md_type = sai_metadata_get_attr_metadata(SAI_OBJECT_TYPE_ROUTER_INTERFACE, SAI_ROUTER_INTERFACE_ATTR_TYPE);
    auto md_vr = sai_metadata_get_attr_metadata(SAI_OBJECT_TYPE_ROUTER_INTERFACE, SAI_ROUTER_INTERFACE_ATTR_VIRTUAL_ROUTER_ID);
    auto md_vlan = sai_metadata_get_attr_metadata(SAI_OBJECT_TYPE_ROUTER_INTERFACE, SAI_ROUTER_INTERFACE_ATTR_VLAN_ID);
    auto md_port = sai_metadata_get_attr_metadata(SAI_OBJECT_TYPE_ROUTER_INTERFACE, SAI_ROUTER_INTERFACE_ATTR_PORT_ID);
    auto md_outer_vlan = sai_metadata_get_attr_metadata(SAI_OBJECT_TYPE_ROUTER_INTERFACE, SAI_ROUTER_INTERFACE_ATTR_OUTER_VLAN_ID);
    auto md_vlan_id = sai_metadata_get_attr_metadata(SAI_OBJECT_TYPE_VLAN, SAI_VLAN_ATTR_VLAN_ID);

    for (auto& rif: rifs->second) {
        auto& attrs = rif.second;
        auto type = attrs.find(md_type->attridname);
        auto vr = attrs.find(md_vr->attridname);

        if (type == attrs.end() || vr == attrs.end() ||
            vr->second->getAttr()->value.oid != vr_oid) {
            continue;
        }

        int32_t rif_type = type->second->getAttr()->value.s32;
        if (rif_type == SAI_ROUTER_INTERFACE_TYPE_VLAN) {
            if (vlans == objects.end()) {
                continue;
            }
            auto vlan = attrs.find(md_vlan->attridname);
            if (vlan == attrs.end()) {
                continue;
            }
            auto vlan_obj = vlans->second.find(sai_serialize_object_id(vlan->second->getAttr()->value.oid));
            if (vlan_obj == vlans->second.end()) {
                continue;
            }
            auto vid = vlan_obj->second.find(md_vlan_id->attridname);
            if (vid == vlan_obj->second.end()) {
                continue;
            }
            // SONiC names a VLAN's SVI Vlan<id>, and enslaves it to the VRF.
            std::string vrf = m_netdev_master("Vlan" + std::to_string(vid->second->getAttr()->value.u16));
            if (!vrf.empty()) {
                return vrf;
            }
        } else if (rif_type == SAI_ROUTER_INTERFACE_TYPE_PORT) {
            auto port = attrs.find(md_port->attridname);
            if (port == attrs.end()) {
                continue;
            }
            std::string osif = registry.resolveOsIf(port->second->getAttr()->value.oid);
            if (osif.empty()) {
                continue;
            }
            std::string vrf = m_netdev_master(osif);
            if (!vrf.empty()) {
                return vrf;
            }
        } else if (rif_type == SAI_ROUTER_INTERFACE_TYPE_SUB_PORT) {
            auto port = attrs.find(md_port->attridname);
            auto outer_vlan = attrs.find(md_outer_vlan->attridname);
            if (port == attrs.end() || outer_vlan == attrs.end()) {
                continue;
            }
            std::string parent_osif = registry.resolveOsIf(port->second->getAttr()->value.oid);
            if (parent_osif.empty()) {
                continue;
            }
            uint16_t vlan_id = outer_vlan->second->getAttr()->value.u16;
            const std::string suffix = "." + std::to_string(vlan_id);

            // Check both long (Ethernet0.10, PortChannel1.10) and short
            // (Po1.10, Eth0.10) SONiC sub-interface netdev spellings.
            std::string vrf = m_netdev_master(parent_osif + suffix);
            if (!vrf.empty()) {
                return vrf;
            }
            std::string short_osif = VppSubInterface::osIfFor(parent_osif, vlan_id);
            if (!short_osif.empty() && short_osif != parent_osif + suffix) {
                vrf = m_netdev_master(short_osif);
                if (!vrf.empty()) {
                    return vrf;
                }
            }
            if (parent_osif.compare(0, 8, "Ethernet") == 0) {
                vrf = m_netdev_master("Eth" + parent_osif.substr(8) + suffix);
                if (!vrf.empty()) {
                    return vrf;
                }
            }
        }
    }
    return "";
}

sai_status_t
TunnelManager::create_decap_host_path(
    _Inout_ TunnelVPPData& tunnel_data,
    _In_ const char* hw_bvi_ifname)
{
    SWSS_LOG_ENTER();

    // A packet decapsulated into the VRF for one of the switch's own addresses
    // (a BGP session to a loopback, say) is punted from the BVI, and without a
    // linux-cp pair VPP has nowhere to punt it and drops it. Pair the BVI with
    // a tap and redirect the tap into the VRF's kernel device, the same tc
    // arrangement vpp_add_lpb uses for a loopback.
    //
    // Unlike a VLAN SVI (bvi<vlan>), where aggr-tap-redirect steers punts to
    // the ingress VLAN member tap whose Vlan<id> netdev is enslaved to the VRF,
    // this BVI's only bridge member is vxlan_tunnel and orig_rx_sw_if_index is
    // the underlay port in the default VRF. Pairing before the BVI joins its
    // bridge domain keeps sonic_ext from enabling aggr-tap-redirect so punts
    // land on tap_bvi<bd_id>, and tc redirect steers them into the kernel VRF
    // device without enslaving tap_bvi<bd_id> as a routable egress interface in
    // that VRF.
    //
    // Disable IPv6 on tap_bvi<bd_id> so the kernel never assigns fe80:: or
    // emits ND/RS/MLD frames onto this internal punt tap, which sonic_ext
    // host-xc would send straight to bvi<bd_id> and out the VXLAN tunnel.
    if (!tunnel_data.ip_vrf || tunnel_data.ip_vrf->m_vrf_id == 0) {
        return SAI_STATUS_SUCCESS;
    }

    std::string vrf = get_kernel_vrf(tunnel_data.ip_vrf->m_obj_id);
    if (vrf.empty()) {
        SWSS_LOG_NOTICE("No kernel VRF found for the VR of VNI %u, %s gets no host path",
            tunnel_data.vni, hw_bvi_ifname);
        return SAI_STATUS_SUCCESS;
    }

    std::string tap = std::string("tap_") + hw_bvi_ifname;

    if (configure_lcp_interface(hw_bvi_ifname, tap.c_str(), true) != 0) {
        SWSS_LOG_ERROR("Failed to pair %s with host tap %s", hw_bvi_ifname, tap.c_str());
        return SAI_STATUS_FAILURE;
    }
    tunnel_data.decap_host_if = tap;

    if (m_disable_ipv6(tap) != SAI_STATUS_SUCCESS) {
        SWSS_LOG_WARN("Failed to disable IPv6 on host tap %s", tap.c_str());
    }

    if (m_add_tc_redirect(tap, vrf) != SAI_STATUS_SUCCESS) {
        SWSS_LOG_ERROR("Failed to redirect host tap %s into VRF %s", tap.c_str(), vrf.c_str());
        // Without the redirect the pair punts into the tap outside the VRF,
        // which is worse than no host path at all. Take it back down.
        remove_decap_host_path(tunnel_data, hw_bvi_ifname);
        return SAI_STATUS_FAILURE;
    }

    SWSS_LOG_NOTICE("%s punts to host tap %s, redirected into VRF %s",
        hw_bvi_ifname, tap.c_str(), vrf.c_str());
    return SAI_STATUS_SUCCESS;
}

void
TunnelManager::remove_decap_host_path(
    _Inout_ TunnelVPPData& tunnel_data,
    _In_ const char* hw_bvi_ifname)
{
    SWSS_LOG_ENTER();

    if (tunnel_data.decap_host_if.empty()) {
        return;
    }

    if (m_del_tc_redirect) {
        m_del_tc_redirect(tunnel_data.decap_host_if);
    }
    configure_lcp_interface(hw_bvi_ifname, tunnel_data.decap_host_if.c_str(), false);
    tunnel_data.decap_host_if.clear();
}

void
TunnelManager::install_pending_decap_host_paths(
    _In_ sai_object_id_t vr_oid)
{
    SWSS_LOG_ENTER();

    if (vr_oid == SAI_NULL_OBJECT_ID) {
        return;
    }

    auto lacks_host_path = [vr_oid](const TunnelVPPData& td) {
        return td.bd_id != 0 && td.decap_host_if.empty() && td.ip_vrf && td.ip_vrf->m_vrf_id != 0 &&
               td.ip_vrf->m_obj_id == vr_oid;
    };

    // The decap of a shared tunnel, which a protection next hop may hold
    // alone, is the shared entry's; the next hops' entries are copies of it
    std::vector<std::pair<TunnelVPPData*, const SharedEncapKey*>> pending;
    for (auto& shared_pair : m_shared_encap_tunnels) {
        if (!shared_pair.second.decap_owners.empty() &&
            lacks_host_path(shared_pair.second.tunnel_data)) {
            pending.emplace_back(&shared_pair.second.tunnel_data, &shared_pair.first);
        }
    }
    for (auto& nh_pair : m_tunnel_encap_nexthop_map) {
        for (auto& entry : nh_pair.second) {
            if (entry.has_decap && m_shared_encap_tunnels.count(entry.key) == 0 &&
                lacks_host_path(entry.tunnel_data)) {
                pending.emplace_back(&entry.tunnel_data, nullptr);
            }
        }
    }
    for (auto& term_pair : m_vxlan_decap_term_map) {
        for (auto& td : term_pair.second) {
            if (lacks_host_path(td)) {
                pending.emplace_back(&td, nullptr);
            }
        }
    }

    if (pending.empty() || get_kernel_vrf(vr_oid).empty()) {
        return;
    }

    for (auto& pending_pair : pending) {
        TunnelVPPData* td = pending_pair.first;
        char hw_bvi_ifname[32];
        snprintf(hw_bvi_ifname, sizeof(hw_bvi_ifname), "bvi%u", td->bd_id);

        // Detach the BVI from its bridge domain while creating the linux-cp
        // pair so sonic_ext sees a plain interface rather than a BVI and does
        // not enable aggr-tap-redirect onto the underlay port tap.
        if (set_sw_interface_l2_bridge(hw_bvi_ifname, td->bd_id, false, VPP_API_PORT_TYPE_BVI) != 0) {
            SWSS_LOG_WARN("Failed to detach %s from bridge domain %u before pairing host tap",
                hw_bvi_ifname, td->bd_id);
            // VPP may have detached it all the same; re-adding a member is harmless
            if (set_sw_interface_l2_bridge(hw_bvi_ifname, td->bd_id, true, VPP_API_PORT_TYPE_BVI) != 0) {
                SWSS_LOG_ERROR("Failed to re-attach %s to bridge domain %u after a failed detach",
                    hw_bvi_ifname, td->bd_id);
                m_unbridged_bvis.insert(td->bd_id);
            } else {
                m_unbridged_bvis.erase(td->bd_id);
            }
            continue;
        }
        if (create_decap_host_path(*td, hw_bvi_ifname) != SAI_STATUS_SUCCESS) {
            SWSS_LOG_WARN("%s has no host path: the switch's own addresses in the VRF of VNI %u are unreachable over the tunnel",
                hw_bvi_ifname, td->vni);
        } else if (pending_pair.second) {
            // whichever copy removes the decap removes the host path too
            for (auto& nh_pair : m_tunnel_encap_nexthop_map) {
                for (auto& entry : nh_pair.second) {
                    if (entry.has_decap && entry.key == *pending_pair.second) {
                        entry.tunnel_data.decap_host_if = td->decap_host_if;
                    }
                }
            }
        }
        if (set_sw_interface_l2_bridge(hw_bvi_ifname, td->bd_id, true, VPP_API_PORT_TYPE_BVI) != 0) {
            SWSS_LOG_ERROR("Failed to re-attach %s to bridge domain %u after pairing host tap",
                hw_bvi_ifname, td->bd_id);
            // the pairing keeps the next router interface from trying again
            m_unbridged_bvis.insert(td->bd_id);
        } else {
            m_unbridged_bvis.erase(td->bd_id);
        }
    }
}

void
TunnelManager::retry_unbridged_bvis()
{
    SWSS_LOG_ENTER();

    for (auto it = m_unbridged_bvis.begin(); it != m_unbridged_bvis.end();) {
        char hw_bvi_ifname[32];
        snprintf(hw_bvi_ifname, sizeof(hw_bvi_ifname), "bvi%u", *it);

        // re-adding a member VPP has is harmless
        if (set_sw_interface_l2_bridge(hw_bvi_ifname, *it, true, VPP_API_PORT_TYPE_BVI) != 0) {
            SWSS_LOG_ERROR("Failed again to re-attach %s to bridge domain %u", hw_bvi_ifname, *it);
            ++it;
            continue;
        }

        SWSS_LOG_NOTICE("%s is back in bridge domain %u", hw_bvi_ifname, *it);
        it = m_unbridged_bvis.erase(it);
    }
}

bool
TunnelManager::get_vr_router_mac(
    _In_ sai_object_id_t vr_oid,
    _Out_ std::array<uint8_t, 6>& mac)
{
    SWSS_LOG_ENTER();

    if (vr_oid == SAI_NULL_OBJECT_ID) {
        return false;
    }

    // Prefer an explicit router MAC configured on the virtual router itself.
    auto vr_mac = m_switch_db->stored_attr(
        SAI_OBJECT_TYPE_VIRTUAL_ROUTER,
        sai_serialize_object_id(vr_oid),
        SAI_VIRTUAL_ROUTER_ATTR_SRC_MAC_ADDRESS);
    if (vr_mac != nullptr) {
        memcpy(mac.data(), vr_mac->value.mac, mac.size());
        return true;
    }

    // Otherwise inherit the MAC of the VRF's unnumbered L3VNI VLAN RIF.
    // vxlanorch maps L2VNIs via SAI_TUNNEL_MAP_TYPE_VNI_TO_VLAN_ID and skips
    // that mapping for L3VNI VLANs; numbered SVIs carry connected routes whose
    // NEXT_HOP_ID is the RIF OID. Excluding both isolates the L3VNI transit SVI
    // without touching anycast-gateway L2VNI or numbered customer SVIs.
    auto& objects = m_switch_db->m_objectHash;
    auto rifs = objects.find(SAI_OBJECT_TYPE_ROUTER_INTERFACE);
    if (rifs == objects.end()) {
        return false;
    }

    std::set<uint16_t> l2vni_vlans;
    auto map_entries = objects.find(SAI_OBJECT_TYPE_TUNNEL_MAP_ENTRY);
    if (map_entries != objects.end()) {
        for (const auto& entry : map_entries->second) {
            auto map_type = m_switch_db->stored_attr(
                SAI_OBJECT_TYPE_TUNNEL_MAP_ENTRY, entry.first,
                SAI_TUNNEL_MAP_ENTRY_ATTR_TUNNEL_MAP_TYPE);
            if (map_type == nullptr || map_type->value.s32 != SAI_TUNNEL_MAP_TYPE_VNI_TO_VLAN_ID) {
                continue;
            }
            auto vlan_val = m_switch_db->stored_attr(
                SAI_OBJECT_TYPE_TUNNEL_MAP_ENTRY, entry.first,
                SAI_TUNNEL_MAP_ENTRY_ATTR_VLAN_ID_VALUE);
            if (vlan_val != nullptr && vlan_val->value.u16 != 0) {
                l2vni_vlans.insert(vlan_val->value.u16);
            }
        }
    }

    std::set<sai_object_id_t> routed_rifs;
    auto routes = objects.find(SAI_OBJECT_TYPE_ROUTE_ENTRY);
    if (routes != objects.end()) {
        for (const auto& route : routes->second) {
            auto nh = m_switch_db->stored_attr(
                SAI_OBJECT_TYPE_ROUTE_ENTRY, route.first,
                SAI_ROUTE_ENTRY_ATTR_NEXT_HOP_ID);
            if (nh != nullptr &&
                nh->value.oid != SAI_NULL_OBJECT_ID &&
                RealObjectIdManager::objectTypeQuery(nh->value.oid) == SAI_OBJECT_TYPE_ROUTER_INTERFACE) {
                routed_rifs.insert(nh->value.oid);
            }
        }
    }

    bool found = false;
    uint16_t best_vlan_id = 0;
    std::array<uint8_t, 6> best_mac = {};

    for (const auto& rif : rifs->second) {
        auto type = m_switch_db->stored_attr(
            SAI_OBJECT_TYPE_ROUTER_INTERFACE, rif.first,
            SAI_ROUTER_INTERFACE_ATTR_TYPE);
        auto vr = m_switch_db->stored_attr(
            SAI_OBJECT_TYPE_ROUTER_INTERFACE, rif.first,
            SAI_ROUTER_INTERFACE_ATTR_VIRTUAL_ROUTER_ID);
        auto vlan = m_switch_db->stored_attr(
            SAI_OBJECT_TYPE_ROUTER_INTERFACE, rif.first,
            SAI_ROUTER_INTERFACE_ATTR_VLAN_ID);
        if (type == nullptr || vr == nullptr || vlan == nullptr ||
            type->value.s32 != SAI_ROUTER_INTERFACE_TYPE_VLAN ||
            vr->value.oid != vr_oid) {
            continue;
        }

        sai_object_id_t rif_oid = SAI_NULL_OBJECT_ID;
        sai_deserialize_object_id(rif.first, rif_oid);
        if (routed_rifs.count(rif_oid)) {
            continue;
        }

        auto vid = m_switch_db->stored_attr(
            SAI_OBJECT_TYPE_VLAN,
            sai_serialize_object_id(vlan->value.oid),
            SAI_VLAN_ATTR_VLAN_ID);
        if (vid == nullptr || vid->value.u16 == 0 || l2vni_vlans.count(vid->value.u16)) {
            continue;
        }

        auto src_mac = m_switch_db->stored_attr(
            SAI_OBJECT_TYPE_ROUTER_INTERFACE, rif.first,
            SAI_ROUTER_INTERFACE_ATTR_SRC_MAC_ADDRESS);
        if (src_mac == nullptr) {
            continue;
        }

        if (!found || vid->value.u16 < best_vlan_id) {
            found = true;
            best_vlan_id = vid->value.u16;
            memcpy(best_mac.data(), src_mac->value.mac, best_mac.size());
        }
    }

    if (found) {
        mac = best_mac;
        return true;
    }

    return false;
}

void
TunnelManager::collect_vr_router_macs(
    _In_ sai_object_id_t vr_oid,
    _In_ const std::array<uint8_t, 6>& primary_mac,
    _Out_ std::set<std::array<uint8_t, 6>>& secondary_macs)
{
    SWSS_LOG_ENTER();

    secondary_macs.clear();

    const std::array<uint8_t, 6> zero_mac = {};
    auto add = [&](const uint8_t* bytes) {
        std::array<uint8_t, 6> mac;
        memcpy(mac.data(), bytes, mac.size());
        if (mac != zero_mac && mac != primary_mac) {
            secondary_macs.insert(mac);
        }
    };

    // Like an ASIC's my-MAC table, accept every router MAC of the VRF: the
    // remote VTEP addresses whichever one its EVPN route carried, and the
    // choice of a single L3VNI SVI can't be relied on (an SVI with no subnet
    // route yet is indistinguishable from the L3VNI one).
    auto& objects = m_switch_db->m_objectHash;
    auto rifs = objects.find(SAI_OBJECT_TYPE_ROUTER_INTERFACE);
    if (rifs != objects.end()) {
        for (const auto& rif : rifs->second) {
            auto vr = m_switch_db->stored_attr(
                SAI_OBJECT_TYPE_ROUTER_INTERFACE, rif.first,
                SAI_ROUTER_INTERFACE_ATTR_VIRTUAL_ROUTER_ID);
            if (vr == nullptr || vr->value.oid != vr_oid) {
                continue;
            }
            auto src_mac = m_switch_db->stored_attr(
                SAI_OBJECT_TYPE_ROUTER_INTERFACE, rif.first,
                SAI_ROUTER_INTERFACE_ATTR_SRC_MAC_ADDRESS);
            if (src_mac != nullptr) {
                add(src_mac->value.mac);
            }
        }
    }

    if (vr_oid != SAI_NULL_OBJECT_ID) {
        auto vr_mac = m_switch_db->stored_attr(
            SAI_OBJECT_TYPE_VIRTUAL_ROUTER,
            sai_serialize_object_id(vr_oid),
            SAI_VIRTUAL_ROUTER_ATTR_SRC_MAC_ADDRESS);
        if (vr_mac != nullptr) {
            add(vr_mac->value.mac);
        }
    }

    auto switch_mac = m_switch_db->stored_attr(
        SAI_OBJECT_TYPE_SWITCH,
        sai_serialize_object_id(m_switch_db->m_switch_id),
        SAI_SWITCH_ATTR_SRC_MAC_ADDRESS);
    if (switch_mac != nullptr) {
        add(switch_mac->value.mac);
    }

    add(get_router_mac().data());
}

sai_status_t
TunnelManager::sync_decap_bvi_macs(
    _Inout_ TunnelVPPData& td,
    _In_ const std::string& bvi_name,
    _In_ const std::array<uint8_t, 6>& primary_mac,
    _In_ const std::set<std::array<uint8_t, 6>>& secondary_macs)
{
    SWSS_LOG_ENTER();

    const char* bvi = bvi_name.c_str();
    const uint32_t bd_id = td.bd_id;
    auto mac_str = [](const std::array<uint8_t, 6>& mac) {
        return sai_serialize_mac(mac.data());
    };

    // VPP keys a BVI L2FIB entry on (MAC, bridge domain), the same key the
    // primary MAC's entry has, so a secondary MAC that becomes the primary
    // goes from the secondaries before the primary changes. Deleting it
    // after would delete the new primary's entry.
    auto promoted = td.bvi_secondary_macs.find(primary_mac);
    if (promoted != td.bvi_secondary_macs.end()) {
        if (l2fib_add_del_bvi(bvi, primary_mac.data(), bd_id, false) != 0 ||
            sw_interface_add_del_mac_address(bvi, primary_mac.data(), false) != 0) {
            SWSS_LOG_ERROR("Failed to remove secondary router MAC %s from decap BVI %s before making it primary",
                           mac_str(primary_mac).c_str(), bvi);
            return SAI_STATUS_FAILURE;
        }
        td.bvi_secondary_macs.erase(promoted);
    }

    if (!td.has_decap_router_mac || td.decap_router_mac != primary_mac) {
        std::array<uint8_t, 6> mac = primary_mac;
        if (sw_interface_set_mac(bvi, mac.data()) != 0) {
            SWSS_LOG_ERROR("Failed to update router MAC on decap BVI %s", bvi);
            return SAI_STATUS_FAILURE;
        }
        td.decap_router_mac = primary_mac;
        td.has_decap_router_mac = true;
    }

    sai_status_t status = SAI_STATUS_SUCCESS;

    for (const auto& mac : secondary_macs) {
        if (mac == primary_mac || td.bvi_secondary_macs.count(mac)) {
            continue;
        }
        if (sw_interface_add_del_mac_address(bvi, mac.data(), true) != 0) {
            SWSS_LOG_ERROR("Failed to add secondary router MAC %s to decap BVI %s",
                           mac_str(mac).c_str(), bvi);
            status = SAI_STATUS_FAILURE;
            continue;
        }
        if (l2fib_add_del_bvi(bvi, mac.data(), bd_id, true) != 0) {
            SWSS_LOG_ERROR("Failed to add BVI L2FIB entry for router MAC %s in bd %u",
                           mac_str(mac).c_str(), bd_id);
            sw_interface_add_del_mac_address(bvi, mac.data(), false);
            status = SAI_STATUS_FAILURE;
            continue;
        }
        td.bvi_secondary_macs.insert(mac);
    }

    std::vector<std::array<uint8_t, 6>> stale;
    for (const auto& mac : td.bvi_secondary_macs) {
        if (!secondary_macs.count(mac)) {
            stale.push_back(mac);
        }
    }
    for (const auto& mac : stale) {
        if (l2fib_add_del_bvi(bvi, mac.data(), bd_id, false) != 0 ||
            sw_interface_add_del_mac_address(bvi, mac.data(), false) != 0) {
            SWSS_LOG_ERROR("Failed to remove secondary router MAC %s from decap BVI %s",
                           mac_str(mac).c_str(), bvi);
            status = SAI_STATUS_FAILURE;
            continue;
        }
        td.bvi_secondary_macs.erase(mac);
    }

    return status;
}

void
TunnelManager::remove_decap_bvi_secondary_macs(
    _Inout_ TunnelVPPData& td,
    _In_ const std::string& bvi_name)
{
    SWSS_LOG_ENTER();

    for (const auto& mac : td.bvi_secondary_macs) {
        if (l2fib_add_del_bvi(bvi_name.c_str(), mac.data(), td.bd_id, false) != 0) {
            SWSS_LOG_ERROR("Failed to delete BVI L2FIB entry for router MAC %s in bd %u",
                           sai_serialize_mac(mac.data()).c_str(), td.bd_id);
        }
        if (sw_interface_add_del_mac_address(bvi_name.c_str(), mac.data(), false) != 0) {
            SWSS_LOG_ERROR("Failed to delete secondary router MAC %s from %s",
                           sai_serialize_mac(mac.data()).c_str(), bvi_name.c_str());
        }
    }
    td.bvi_secondary_macs.clear();
}

sai_status_t
TunnelManager::install_decap_bvi_secondary_macs(
    _In_ VppTransaction& txn,
    _Inout_ TunnelVPPData& td,
    _In_ const std::string& bvi_name,
    _In_ const std::array<uint8_t, 6>& primary_mac)
{
    SWSS_LOG_ENTER();

    // A new BVI holds no secondary MAC addresses.
    td.bvi_secondary_macs.clear();
    if (!td.ip_vrf) {
        return SAI_STATUS_SUCCESS;
    }

    std::set<std::array<uint8_t, 6>> secondary_macs;
    collect_vr_router_macs(td.ip_vrf->m_obj_id, primary_mac, secondary_macs);

    sai_status_t status = sync_decap_bvi_macs(td, bvi_name, primary_mac, secondary_macs);

    if (!td.bvi_secondary_macs.empty()) {
        txn.onRollback("secondary router MACs of " + bvi_name,
                [bvi_name, bd_id = td.bd_id, macs = td.bvi_secondary_macs]()
                {
                    int ret = 0;
                    for (const auto& mac : macs) {
                        if (l2fib_add_del_bvi(bvi_name.c_str(), mac.data(), bd_id, false) != 0) {
                            ret = -1;
                        }
                        if (sw_interface_add_del_mac_address(bvi_name.c_str(), mac.data(), false) != 0) {
                            ret = -1;
                        }
                    }
                    return ret;
                });
    }

    if (status != SAI_STATUS_SUCCESS) {
        SWSS_LOG_ERROR("Failed to give decap BVI %s the router MACs of its VRF", bvi_name.c_str());
    }
    return status;
}

sai_status_t
TunnelManager::refresh_l3_vni_router_mac(
    _In_ sai_object_id_t vr_oid)
{
    SWSS_LOG_ENTER();

    sai_status_t status = SAI_STATUS_SUCCESS;
    bool have_switch_mac = false;
    bool switch_mac_failed = false;
    std::array<uint8_t, 6> switch_mac = {};
    auto read_switch_mac = [&]() -> bool {
        if (have_switch_mac) {
            return true;
        }
        if (switch_mac_failed) {
            return false;
        }
        sai_attribute_t attr{};
        attr.id = SAI_SWITCH_ATTR_SRC_MAC_ADDRESS;
        sai_status_t get_status = m_switch_db->get(SAI_OBJECT_TYPE_SWITCH, m_switch_db->m_switch_id, 1, &attr);
        if (get_status != SAI_STATUS_SUCCESS) {
            SWSS_LOG_ERROR("Failed to read SAI_SWITCH_ATTR_SRC_MAC_ADDRESS for router MAC refresh (status %d)",
                get_status);
            switch_mac_failed = true;
            status = get_status;
            return false;
        }
        memcpy(switch_mac.data(), attr.value.mac, switch_mac.size());
        have_switch_mac = true;
        return true;
    };

    struct CachedVrMac {
        bool has_mac = false;
        std::array<uint8_t, 6> mac = {};
    };
    std::unordered_map<sai_object_id_t, CachedVrMac> vr_mac_cache;
    auto resolve_vr_mac = [&](sai_object_id_t cur_vr_oid, std::array<uint8_t, 6>& out) -> bool {
        auto it = vr_mac_cache.find(cur_vr_oid);
        if (it == vr_mac_cache.end()) {
            CachedVrMac entry;
            entry.has_mac = get_vr_router_mac(cur_vr_oid, entry.mac);
            it = vr_mac_cache.emplace(cur_vr_oid, entry).first;
        }
        out = it->second.mac;
        return it->second.has_mac;
    };

    for (auto& kv : m_shared_encap_tunnels) {
        TunnelVPPData& td = kv.second.tunnel_data;
        if (!td.ip_vrf) {
            continue;
        }
        if (vr_oid != SAI_NULL_OBJECT_ID && td.ip_vrf->m_obj_id != vr_oid) {
            continue;
        }

        std::array<uint8_t, 6> vr_mac = {};
        bool has_vr_mac = resolve_vr_mac(td.ip_vrf->m_obj_id, vr_mac);

        if (td.sw_if_index != UINT32_MAX && (has_vr_mac || read_switch_mac())) {
            std::array<uint8_t, 6> encap_mac = has_vr_mac ? vr_mac : switch_mac;
            if (!td.has_encap_router_mac || td.encap_router_mac != encap_mac) {
                if (sw_interface_set_mac_by_index(td.sw_if_index, encap_mac.data()) == 0) {
                    td.encap_router_mac = encap_mac;
                    td.has_encap_router_mac = true;
                } else {
                    SWSS_LOG_ERROR("Failed to update router MAC on vxlan tunnel sw_if %u", td.sw_if_index);
                    status = SAI_STATUS_FAILURE;
                }
            }
        }

        if (td.bd_id != 0) {
            std::array<uint8_t, 6> decap_mac = has_vr_mac ? vr_mac : get_router_mac();
            std::set<std::array<uint8_t, 6>> secondary_macs;
            collect_vr_router_macs(td.ip_vrf->m_obj_id, decap_mac, secondary_macs);
            const std::string bvi = "bvi" + std::to_string(td.bd_id);
            if (sync_decap_bvi_macs(td, bvi, decap_mac, secondary_macs) != SAI_STATUS_SUCCESS) {
                status = SAI_STATUS_FAILURE;
            }

            // Next hop entries carry a copy of the shared decap state, and
            // remove_vpp_vxlan_decap can be handed one of them.
            for (auto& nh_pair : m_tunnel_encap_nexthop_map) {
                for (auto& entry : nh_pair.second) {
                    if (entry.key == kv.first && entry.has_decap &&
                        entry.tunnel_data.bd_id == td.bd_id) {
                        entry.tunnel_data.decap_router_mac = td.decap_router_mac;
                        entry.tunnel_data.has_decap_router_mac = td.has_decap_router_mac;
                        entry.tunnel_data.bvi_secondary_macs = td.bvi_secondary_macs;
                    }
                }
            }
        }
    }

    for (auto& kv : m_vxlan_decap_term_map) {
        for (auto& td : kv.second) {
            if (!td.ip_vrf || td.bd_id == 0) {
                continue;
            }
            if (vr_oid != SAI_NULL_OBJECT_ID && td.ip_vrf->m_obj_id != vr_oid) {
                continue;
            }

            std::array<uint8_t, 6> vr_mac = {};
            bool has_vr_mac = resolve_vr_mac(td.ip_vrf->m_obj_id, vr_mac);
            std::array<uint8_t, 6> decap_mac = has_vr_mac ? vr_mac : get_router_mac();
            std::set<std::array<uint8_t, 6>> secondary_macs;
            collect_vr_router_macs(td.ip_vrf->m_obj_id, decap_mac, secondary_macs);
            const std::string bvi = "bvi" + std::to_string(td.bd_id);
            if (sync_decap_bvi_macs(td, bvi, decap_mac, secondary_macs) != SAI_STATUS_SUCCESS) {
                status = SAI_STATUS_FAILURE;
            }
        }
    }

    return status;
}

sai_status_t
TunnelManager::create_l2_vxlan_tunnel_for_vni(
    _In_ sai_object_id_t tunnel_oid,
    _In_ sai_ip_address_t src_ip,
    _In_ sai_ip_address_t dst_ip,
    _In_ uint32_t vni,
    _In_ uint16_t vlan_id,
    _Out_ uint32_t& sw_if_index,
    _In_ sai_object_id_t tunnel_term_oid,
    _In_ sai_object_id_t tunnel_map_entry_oid)
{
    SWSS_LOG_ENTER();

    auto& txn = VppTransaction::current();
    sw_if_index = ~0;

    auto key = l2_tunnel_key(src_ip, dst_ip, vni);

    auto existing_it = m_l2_tunnel_map.find(key);
    if (existing_it != m_l2_tunnel_map.end()) {
        const TunnelVPPData& existing = existing_it->second.data;

        const bool existing_term_owned =
            existing.tunnel_term_oid != SAI_NULL_OBJECT_ID;
        const bool requested_term_owned =
            tunnel_term_oid != SAI_NULL_OBJECT_ID;

        // Another SAI P2P tunnel to the same VTEP for the VNI (EVPN) shares
        // the VPP tunnel, which stays until the last of them is removed.
        if (!existing_term_owned && !requested_term_owned) {
            if (existing_it->second.owners.insert(tunnel_oid).second) {
                txn.onRollback("user " + sai_serialize_object_id(tunnel_oid) + " of L2 VXLAN VNI " + std::to_string(vni),
                        [this, key, tunnel_oid]()
                        {
                            auto it = m_l2_tunnel_map.find(key);
                            if (it == m_l2_tunnel_map.end()) {
                                return -1;
                            }
                            it->second.owners.erase(tunnel_oid);
                            return 0;
                        });
            }
            sw_if_index = existing.sw_if_index;
            SWSS_LOG_INFO("L2 VXLAN tunnel for VNI %u to this VTEP exists (sw_if %u)", vni, sw_if_index);
            return SAI_STATUS_SUCCESS;
        }

        // Term-owned tunnels can only be reused by the same term and map entry.
        // Sharing with another SAI object would let either owner remove the
        // VPP tunnel while the other still needs it.
        const bool owner_compatible =
            existing_term_owned && requested_term_owned &&
            existing.tunnel_term_oid == tunnel_term_oid &&
            existing.tunnel_map_entry_oid == tunnel_map_entry_oid;

        if (existing.vlan_id != vlan_id || !owner_compatible) {
            SWSS_LOG_ERROR("VNI %u already has an incompatible L2 VXLAN "
                           "match/owner (existing term=%s, requested term=%s)",
                           vni,
                           sai_serialize_object_id(existing.tunnel_term_oid).c_str(),
                           sai_serialize_object_id(tunnel_term_oid).c_str());
            return SAI_STATUS_NOT_SUPPORTED;
        }

        SWSS_LOG_NOTICE("VNI %u already has the requested L2 VXLAN match", vni);
        sw_if_index = existing.sw_if_index;
        return SAI_STATUS_SUCCESS;
    }

    vpp_vxlan_tunnel_t req;
    TunnelVPPData tunnel_data;

    memset(&req, 0, sizeof(req));
    req.vni = vni;
    req.src_port = m_vxlan_port;
    req.dst_port = m_vxlan_port;
    req.instance = ~0;
    req.decap_next_index = ~0;
    sai_ip_address_t_to_vpp_ip_addr_t(src_ip, req.src_address);
    sai_ip_address_t_to_vpp_ip_addr_t(dst_ip, req.dst_address);

    tunnel_data.vni = vni;
    tunnel_data.src_ip = src_ip;
    tunnel_data.dst_ip = dst_ip;
    tunnel_data.vlan_id = vlan_id;
    tunnel_data.ip_vrf = nullptr;
    tunnel_data.tunnel_term_oid = tunnel_term_oid;
    tunnel_data.tunnel_map_entry_oid = tunnel_map_entry_oid;
    tunnel_data.vxlan_port = m_vxlan_port;

    char src_str[INET6_ADDRSTRLEN], dst_str[INET6_ADDRSTRLEN];
    vpp_ip_addr_t_to_string(&req.src_address, src_str, sizeof(src_str));
    vpp_ip_addr_t_to_string(&req.dst_address, dst_str, sizeof(dst_str));

    /*
     * VPP has one tunnel per (local VTEP, remote VTEP, VNI), and an L3 next
     * hop may hold it already: when an L3VNI loses its VRF, orchagent maps
     * the VNI back to its VLAN while routes through it are still installed.
     * On an ASIC the VLAN map and the tunnel next hop are separate objects,
     * so the L2 tunnel shares the VPP one, and whichever goes last deletes
     * it. The tunnel joins the VLAN's bridge domain, so the L3 side must not
     * be decapsulating into a VRF, which takes a bridge domain of its own.
     */
    auto shared_it = m_shared_encap_tunnels.find(SharedEncapKey{key, req.src_port, req.dst_port});
    const bool shares_l3 = shared_it != m_shared_encap_tunnels.end();
    if (shares_l3) {
        const SharedVxlanEncapTunnel& shared = shared_it->second;
        if (tunnel_term_oid != SAI_NULL_OBJECT_ID ||
            !shared.decap_owners.empty() || shared.req.decap_any) {
            SWSS_LOG_ERROR("VXLAN tunnel src=%s dst=%s VNI=%u (sw_if %u) is an L3 "
                           "tunnel that %s; it cannot also be an L2 tunnel in VLAN %u",
                           src_str, dst_str, vni, shared.tunnel_data.sw_if_index,
                           tunnel_term_oid != SAI_NULL_OBJECT_ID
                               ? "a static termination cannot share"
                               : "decapsulates into a VRF",
                           vlan_id);
            return SAI_STATUS_NOT_SUPPORTED;
        }
        tunnel_data.sw_if_index = shared.tunnel_data.sw_if_index;
        tunnel_data.vxlan_port = shared.req.dst_port;
        SWSS_LOG_NOTICE("L2 VXLAN tunnel src=%s dst=%s VNI=%u shares L3 tunnel sw_if %u",
                        src_str, dst_str, vni, tunnel_data.sw_if_index);
    } else {
        bool vpp_may_hold = false;
        sai_status_t create_status = create_vpp_vxlan_encap(
            req, tunnel_data, /*skip_neighbor=*/true, nullptr, nullptr, &vpp_may_hold);
        if (create_status != SAI_STATUS_SUCCESS) {
            SWSS_LOG_ERROR("Failed to create VPP VXLAN tunnel src=%s dst=%s VNI=%u",
                           src_str, dst_str, vni);
            // A lost reply may leave the tunnel in VPP, where its key would
            // refuse the next try and any next hop to this VTEP for the VNI
            if (vpp_may_hold) {
                remove_vxlan_tunnel_after_failed_add(src_ip, dst_ip, req);
            }
            return create_status == SAI_STATUS_INVALID_PARAMETER
                ? create_status : SAI_STATUS_FAILURE;
        }
    }
    const uint32_t tunnel_if_index = tunnel_data.sw_if_index;
    const std::string tunnel_name = "L2 VXLAN tunnel sw_if " + std::to_string(tunnel_if_index);

    if (tunnel_term_oid != SAI_NULL_OBJECT_ID) {
        // An exact P2P term permits decap, but does not authorize bridge
        // traffic to use this tunnel for encapsulation.
        uint8_t mask[16] = {0xff};
        uint32_t table_index = ~0u;
        if (vpp_classify_table_create(8, 4 * 1024, 0, 1, ~0u,
                                      0 /* output miss: drop */, mask,
                                      sizeof(mask), &table_index) != 0) {
            return SAI_STATUS_FAILURE;
        }
        txn.onRollback("output guard table " + std::to_string(table_index), [table_index]()
                {
                    return vpp_classify_table_delete(table_index);
                });
        tunnel_data.l2_output_drop_table_index = table_index;
        if (txn.run("output guard of " + tunnel_name,
                    [&]()
                    {
                        return vpp_classify_set_interface_l2_tables_by_index(
                            tunnel_if_index, table_index, table_index,
                            table_index, false /* output */);
                    },
                    [tunnel_if_index]()
                    {
                        return vpp_classify_set_interface_l2_tables_by_index(
                            tunnel_if_index, ~0u, ~0u, ~0u, false /* output */);
                    }) != 0) {
            return SAI_STATUS_FAILURE;
        }
    }

    /*
     * Every remote VTEP of an EVPN VNI gets its own tunnel, and this VTEP
     * replicates BUM traffic to each of them itself. A frame that came in on
     * one of them must not be flooded out on the others: the remote VTEP has
     * sent it to all of its peers already, and with split horizon group 0 it
     * would loop around the mesh. Local ports and the BVI stay in group 0, and
     * so does a term-owned tunnel, which never sends.
     */
    tunnel_data.l2_shg = tunnel_term_oid != SAI_NULL_OBJECT_ID ? 0 : L2_TUNNEL_SHG;

    const uint8_t shg = tunnel_data.l2_shg;
    const std::string bd_desc = "bridge domain " + std::to_string(vlan_id) + " of " + tunnel_name;
    auto leave_bd = [tunnel_if_index, vlan_id, shg]()
            {
                return set_sw_interface_l2_bridge_shg_by_index(
                    tunnel_if_index, vlan_id, false, VPP_API_PORT_TYPE_NORMAL, shg);
            };
    int bd_status;
    if (shares_l3) {
        // VPP may have joined the shared tunnel if only the reply was lost,
        // and would flood the VLAN to the peer. Its L3 side only sends, so
        // L3 mode is how it was, as a tunnel delete leaves it.
        txn.onRollback(bd_desc, leave_bd);
        bd_status = set_sw_interface_l2_bridge_shg_by_index(
            tunnel_if_index, vlan_id, true, VPP_API_PORT_TYPE_NORMAL, shg);
    } else {
        // a rollback deletes the tunnel, which takes it out of the bridge domain
        bd_status = txn.run(bd_desc,
                [&]()
                {
                    return set_sw_interface_l2_bridge_shg_by_index(
                        tunnel_if_index, vlan_id, true, VPP_API_PORT_TYPE_NORMAL, shg);
                },
                leave_bd);
    }
    if (bd_status != 0) {
        SWSS_LOG_ERROR("Failed to add tunnel sw_if %u to BD %u",
            tunnel_if_index, vlan_id);
        return SAI_STATUS_FAILURE;
    }

    /*
     * Entering bridge mode enables learning, so turn it off after the bridge
     * attach. A term-owned tunnel is decap-only, so it has nothing to learn.
     * VPP also drops a frame whose source MAC is static on another bridge
     * port, such as a decapsulated frame sourced from the VLAN BVI MAC. For an
     * EVPN tunnel, EVPN is the control plane for the MAC addresses behind the
     * remote VTEP: orchagent programs them as FDB entries on the tunnel
     * bridge port. A MAC VPP learned from the data plane would sit on
     * whichever tunnel a frame last came in on, with no SAI bridge port to
     * report it against.
     */
    if (set_l2_interface_flags_by_index(tunnel_data.sw_if_index,
                                        VPP_BD_FLAG_LEARN, false) != 0) {
        if (tunnel_term_oid == SAI_NULL_OBJECT_ID) {
            SWSS_LOG_WARN("Failed to disable MAC learning on tunnel sw_if %u",
                          tunnel_data.sw_if_index);
        } else {
            SWSS_LOG_ERROR("Failed to disable learning on L2 VXLAN tunnel sw_if %u",
                           tunnel_data.sw_if_index);
            return SAI_STATUS_FAILURE;
        }
    }

    L2Tunnel& tunnel = m_l2_tunnel_map[key];
    tunnel.data = tunnel_data;
    sw_if_index = tunnel_data.sw_if_index;
    txn.onRollback("record of " + tunnel_name, [this, key]()
            {
                m_l2_tunnel_map.erase(key);
                return 0;
            });

    SWSS_LOG_NOTICE("Created L2 VXLAN: src=%s dst=%s VNI=%u VLAN=%u sw_if=%u",
        src_str, dst_str, vni, vlan_id, sw_if_index);

    if (tunnel_term_oid == SAI_NULL_OBJECT_ID) {
        tunnel.owners.insert(tunnel_oid);

        // MAC addresses orchagent already pointed at this VTEP
        m_switch_db->remote_fdb_resync(vlan_id);
        // VPP keeps a provisioned L2FIB entry after its interface is gone
        txn.onRollback("remote FDB entries on " + tunnel_name, [this, tunnel_if_index]()
                {
                    return m_switch_db->remote_fdb_drop_tunnel(tunnel_if_index) ? 0 : -1;
                });
    }

    return SAI_STATUS_SUCCESS;
}

sai_status_t
TunnelManager::remove_l2_vxlan_tunnel(
    _In_ std::map<L2TunnelKey, L2Tunnel>::iterator it)
{
    SWSS_LOG_ENTER();

    TunnelVPPData& tunnel_data = it->second.data;
    const uint32_t vni = tunnel_data.vni;

    // VPP keeps a provisioned L2FIB entry after its interface is gone
    if (!m_switch_db->remote_fdb_drop_tunnel(tunnel_data.sw_if_index)) {
        SWSS_LOG_ERROR("Failed to drop remote FDB entries on L2 VXLAN tunnel "
                       "VNI=%u sw_if=%u", vni, tunnel_data.sw_if_index);
        return SAI_STATUS_FAILURE;
    }

    if (set_sw_interface_l2_bridge_shg_by_index(
            tunnel_data.sw_if_index, tunnel_data.vlan_id,
            false, VPP_API_PORT_TYPE_NORMAL, tunnel_data.l2_shg) != 0) {
        SWSS_LOG_ERROR("Failed to detach L2 VXLAN tunnel VNI=%u sw_if=%u "
                       "from VLAN=%u", vni, tunnel_data.sw_if_index,
                       tunnel_data.vlan_id);
        return SAI_STATUS_FAILURE;
    }

    const uint32_t drop_table = tunnel_data.l2_output_drop_table_index;
    if (drop_table != ~0u &&
        vpp_classify_set_interface_l2_tables_by_index(
            tunnel_data.sw_if_index, ~0u, ~0u, ~0u,
            false /* output */) != 0) {
        SWSS_LOG_ERROR("Failed to unbind L2 VXLAN output guard for VNI=%u; "
                       "leaving the tunnel outside the bridge", vni);
        return SAI_STATUS_FAILURE;
    }

    // An L3 next hop still sends through the VPP tunnel, and deletes it
    const SharedEncapKey shared_key{it->first, tunnel_data.vxlan_port, tunnel_data.vxlan_port};
    if (m_shared_encap_tunnels.count(shared_key) != 0) {
        SWSS_LOG_NOTICE("Removed L2 VXLAN tunnel VNI=%u from VLAN=%u; "
                        "an L3 next hop keeps sw_if=%u", vni,
                        tunnel_data.vlan_id, tunnel_data.sw_if_index);
        m_l2_tunnel_map.erase(it);
        // Out of the VLAN, the tunnel can decapsulate into the VRF that the
        // next hops' VNI maps to, which it could not while it was bridged.
        // Without that, what the peer sends on it would match no bridge
        // domain, before the source-independent decap of the VNI.
        install_nexthop_vxlan_decap_for_key(shared_key);
        return SAI_STATUS_SUCCESS;
    }

    vpp_vxlan_tunnel_t req;
    memset(&req, 0, sizeof(req));
    req.vni = tunnel_data.vni;
    req.src_port = tunnel_data.vxlan_port;
    req.dst_port = tunnel_data.vxlan_port;
    req.instance = ~0;
    req.decap_next_index = ~0;
    sai_ip_address_t_to_vpp_ip_addr_t(tunnel_data.src_ip, req.src_address);
    sai_ip_address_t_to_vpp_ip_addr_t(tunnel_data.dst_ip, req.dst_address);

    if (remove_vpp_vxlan_encap(req, tunnel_data, /*skip_neighbor=*/true) !=
        SAI_STATUS_SUCCESS) {
        if (drop_table != ~0u &&
            vpp_classify_set_interface_l2_tables_by_index(
                tunnel_data.sw_if_index, drop_table, drop_table, drop_table,
                false /* output */) != 0) {
            SWSS_LOG_ERROR("Failed to restore L2 VXLAN output guard for VNI=%u; "
                           "leaving the tunnel outside the bridge", vni);
            return SAI_STATUS_FAILURE;
        }
        if (set_sw_interface_l2_bridge_shg_by_index(
                tunnel_data.sw_if_index, tunnel_data.vlan_id,
                true, VPP_API_PORT_TYPE_NORMAL, tunnel_data.l2_shg) != 0) {
            SWSS_LOG_ERROR("Failed to restore L2 VXLAN tunnel VNI=%u to "
                           "VLAN=%u after delete failure", vni,
                           tunnel_data.vlan_id);
            return SAI_STATUS_FAILURE;
        }
        // Bridge reattachment enables learning, so turn it off again just as
        // on initial creation.
        if (set_l2_interface_flags_by_index(tunnel_data.sw_if_index,
                                            VPP_BD_FLAG_LEARN, false) != 0) {
            SWSS_LOG_ERROR("Failed to disable learning on restored L2 VXLAN "
                           "tunnel VNI=%u sw_if=%u", vni,
                           tunnel_data.sw_if_index);
        }
        return SAI_STATUS_FAILURE;
    }

    if (drop_table != ~0u && vpp_classify_table_delete(drop_table) != 0) {
        SWSS_LOG_ERROR("Failed to delete L2 VXLAN output guard table %u for VNI=%u",
                       drop_table, vni);
    }

    char dst_str[INET6_ADDRSTRLEN];
    vpp_ip_addr_t_to_string(&req.dst_address, dst_str, sizeof(dst_str));

    SWSS_LOG_NOTICE("Removed L2 VXLAN tunnel dst=%s VNI=%u (sw_if=%u, VLAN=%u)",
        dst_str, vni, tunnel_data.sw_if_index, tunnel_data.vlan_id);

    m_l2_tunnel_map.erase(it);

    return SAI_STATUS_SUCCESS;
}

sai_status_t
TunnelManager::release_l2_vxlan_tunnel(
    _In_ std::map<L2TunnelKey, L2Tunnel>::iterator it,
    _In_ sai_object_id_t tunnel_oid)
{
    SWSS_LOG_ENTER();

    if (it->second.owners.count(tunnel_oid) == 0) {
        return SAI_STATUS_SUCCESS;
    }

    if (it->second.owners.size() > 1) {
        it->second.owners.erase(tunnel_oid);
        return SAI_STATUS_SUCCESS;
    }

    // Keep the last owner in `owners` until teardown succeeds so a retry of
    // handle_l2_vxlan_tunnel_removal(tunnel_oid) can still find this entry;
    // remove_l2_vxlan_tunnel erases the whole map entry on success.
    return remove_l2_vxlan_tunnel(it);
}

sai_status_t
TunnelManager::handle_l2_vxlan_tunnel_removal(
    _In_ sai_object_id_t tunnel_oid)
{
    SWSS_LOG_ENTER();

    sai_status_t status = SAI_STATUS_SUCCESS;

    for (auto it = m_l2_tunnel_map.begin(); it != m_l2_tunnel_map.end();) {
        auto next = std::next(it);
        if (it->second.owners.count(tunnel_oid)) {
            sai_status_t rc = release_l2_vxlan_tunnel(it, tunnel_oid);
            if (rc != SAI_STATUS_SUCCESS) {
                status = rc;
            }
        }
        it = next;
    }

    return status;
}

bool
TunnelManager::find_l2_vxlan_tunnel(
    _In_ const sai_ip_address_t& src_ip,
    _In_ const sai_ip_address_t& dst_ip,
    _In_ uint16_t vlan_id,
    _Out_ uint32_t& sw_if_index) const
{
    SWSS_LOG_ENTER();

    for (auto& kv : m_l2_tunnel_map) {
        const TunnelVPPData& data = kv.second.data;
        // a term-owned tunnel is decap-only
        if (data.tunnel_term_oid == SAI_NULL_OBJECT_ID &&
            data.vlan_id == vlan_id &&
            sai_ip_address_equal(data.dst_ip, dst_ip) &&
            sai_ip_address_equal(data.src_ip, src_ip)) {
            sw_if_index = data.sw_if_index;
            return true;
        }
    }

    sw_if_index = ~0;
    return false;
}

sai_status_t
TunnelManager::create_l2_vxlan_tunnels_for_object(
    _In_ const SaiObject* tunnel_obj,
    _In_ sai_ip_address_t local_ip,
    _In_ sai_ip_address_t remote_ip,
    _In_ sai_object_id_t tunnel_term_oid,
    _Out_ uint32_t& sw_if_index)
{
    SWSS_LOG_ENTER();

    sw_if_index = ~0;
    sai_attribute_t attr;

    sai_object_id_t tunnel_oid;
    sai_deserialize_object_id(tunnel_obj->get_id(), tunnel_oid);

    auto decap_mappers = tunnel_obj->get_linked_objects(
        SAI_OBJECT_TYPE_TUNNEL_MAP, SAI_TUNNEL_ATTR_DECAP_MAPPERS);

    for (auto mapper : decap_mappers) {
        attr.id = SAI_TUNNEL_MAP_ATTR_TYPE;
        if (mapper->get_attr(attr) != SAI_STATUS_SUCCESS ||
            attr.value.s32 != SAI_TUNNEL_MAP_TYPE_VNI_TO_VLAN_ID) {
            continue;
        }

        auto entries = mapper->get_child_objs(SAI_OBJECT_TYPE_TUNNEL_MAP_ENTRY);
        if (!entries) {
            continue;
        }

        for (auto& entry_pair : *entries) {
            auto entry = entry_pair.second;
            uint32_t vni = 0;
            uint16_t vlan_id = 0;
            sai_object_id_t map_entry_oid;
            sai_deserialize_object_id(entry_pair.first, map_entry_oid);

            attr.id = SAI_TUNNEL_MAP_ENTRY_ATTR_VNI_ID_KEY;
            if (entry->get_attr(attr) == SAI_STATUS_SUCCESS) {
                vni = attr.value.u32;
            }

            attr.id = SAI_TUNNEL_MAP_ENTRY_ATTR_VLAN_ID_VALUE;
            if (entry->get_attr(attr) == SAI_STATUS_SUCCESS) {
                vlan_id = attr.value.u16;
            }

            if (vni == 0 || vlan_id == 0) {
                continue;
            }

            // a failure fails the request, whose rollback removes the
            // tunnels created so far
            uint32_t vni_sw_if_index;
            CHECK_STATUS(create_l2_vxlan_tunnel_for_vni(
                tunnel_oid, local_ip, remote_ip, vni, vlan_id, vni_sw_if_index,
                tunnel_term_oid, map_entry_oid));

            if (sw_if_index == (uint32_t)~0) {
                sw_if_index = vni_sw_if_index;
            }
        }
    }

    return SAI_STATUS_SUCCESS;
}

sai_status_t
TunnelManager::create_l2_vxlan_tunnel(
    _In_ sai_object_id_t tunnel_oid,
    _Out_ uint32_t& sw_if_index)
{
    SWSS_LOG_ENTER();

    sw_if_index = ~0;

    // Get tunnel object
    auto tunnel_obj = m_switch_db->get_sai_object(SAI_OBJECT_TYPE_TUNNEL,
        sai_serialize_object_id(tunnel_oid));
    if (!tunnel_obj) {
        SWSS_LOG_ERROR("Tunnel %s not found", sai_serialize_object_id(tunnel_oid).c_str());
        return SAI_STATUS_FAILURE;
    }

    // Check tunnel type
    sai_attribute_t attr;
    attr.id = SAI_TUNNEL_ATTR_TYPE;
    if (tunnel_obj->get_attr(attr) != SAI_STATUS_SUCCESS) {
        SWSS_LOG_ERROR("Missing SAI_TUNNEL_ATTR_TYPE");
        return SAI_STATUS_FAILURE;
    }
    if (attr.value.s32 != SAI_TUNNEL_TYPE_VXLAN) {
        SWSS_LOG_NOTICE("Not a VXLAN tunnel (type=%d), skipping", attr.value.s32);
        return SAI_STATUS_SUCCESS;
    }

    // Get src IP
    attr.id = SAI_TUNNEL_ATTR_ENCAP_SRC_IP;
    if (tunnel_obj->get_attr(attr) != SAI_STATUS_SUCCESS) {
        SWSS_LOG_ERROR("Missing ENCAP_SRC_IP");
        return SAI_STATUS_FAILURE;
    }
    sai_ip_address_t src_ip = attr.value.ipaddr;

    // Only an explicit ENCAP_DST_IP makes the tunnel object itself authoritative
    // for an exact remote peer (the EVPN P2P path). Static SONiC tunnels can omit
    // ENCAP_DST_IP even when their subsequently-created termination entry is
    // P2P, so defer those until create_l2_vxlan_tunnel_term sees the term.
    attr.id = SAI_TUNNEL_ATTR_ENCAP_DST_IP;
    if (tunnel_obj->get_attr(attr) != SAI_STATUS_SUCCESS) {
        SWSS_LOG_NOTICE("Tunnel %s has no ENCAP_DST_IP; waiting for its "
                        "termination entry before programming L2 decap",
                        sai_serialize_object_id(tunnel_oid).c_str());
        return SAI_STATUS_SUCCESS;
    }
    sai_ip_address_t dst_ip = attr.value.ipaddr;

    sai_status_t status = create_l2_vxlan_tunnels_for_object(
        tunnel_obj.get(), src_ip, dst_ip, SAI_NULL_OBJECT_ID, sw_if_index);
    if (status != SAI_STATUS_SUCCESS) {
        return status;
    }

    if (sw_if_index == (uint32_t)~0) {
        SWSS_LOG_NOTICE("No VNI-to-VLAN mappings found for tunnel %s. "
            "Not an L2 VXLAN tunnel, skipping.",
            sai_serialize_object_id(tunnel_oid).c_str());
    }

    return SAI_STATUS_SUCCESS;
}

sai_status_t
TunnelManager::create_l2_vxlan_tunnel_term(
    _In_ const std::string& serializedObjectId,
    _In_ uint32_t attr_count,
    _In_ const sai_attribute_t *attr_list)
{
    SWSS_LOG_ENTER();

    SaiCachedObject term_obj(m_switch_db, SAI_OBJECT_TYPE_TUNNEL_TERM_TABLE_ENTRY,
                             serializedObjectId, attr_count, attr_list);

    sai_attribute_t attr;
    attr.id = SAI_TUNNEL_TERM_TABLE_ENTRY_ATTR_TYPE;
    if (term_obj.get_attr(attr) != SAI_STATUS_SUCCESS ||
        attr.value.s32 != SAI_TUNNEL_TERM_TABLE_ENTRY_TYPE_P2P) {
        return SAI_STATUS_SUCCESS;
    }

    attr.id = SAI_TUNNEL_TERM_TABLE_ENTRY_ATTR_ACTION_TUNNEL_ID;
    if (term_obj.get_attr(attr) != SAI_STATUS_SUCCESS) {
        SWSS_LOG_ERROR("VXLAN term %s is missing ACTION_TUNNEL_ID",
                       serializedObjectId.c_str());
        return SAI_STATUS_MANDATORY_ATTRIBUTE_MISSING;
    }
    sai_object_id_t tunnel_oid = attr.value.oid;

    auto tunnel_obj = m_switch_db->get_sai_object(
        SAI_OBJECT_TYPE_TUNNEL, sai_serialize_object_id(tunnel_oid));
    if (!tunnel_obj) {
        SWSS_LOG_ERROR("VXLAN term %s references missing tunnel %s",
                       serializedObjectId.c_str(),
                       sai_serialize_object_id(tunnel_oid).c_str());
        return SAI_STATUS_FAILURE;
    }

    attr.id = SAI_TUNNEL_ATTR_TYPE;
    if (tunnel_obj->get_attr(attr) != SAI_STATUS_SUCCESS ||
        attr.value.s32 != SAI_TUNNEL_TYPE_VXLAN) {
        return SAI_STATUS_INVALID_PARAMETER;
    }

    bool has_l2_decap_mapper = false;
    auto decap_mappers = tunnel_obj->get_linked_objects(
        SAI_OBJECT_TYPE_TUNNEL_MAP, SAI_TUNNEL_ATTR_DECAP_MAPPERS);
    for (const auto& mapper : decap_mappers) {
        attr.id = SAI_TUNNEL_MAP_ATTR_TYPE;
        if (mapper->get_attr(attr) == SAI_STATUS_SUCCESS &&
            attr.value.s32 == SAI_TUNNEL_MAP_TYPE_VNI_TO_VLAN_ID) {
            has_l2_decap_mapper = true;
            break;
        }
    }
    if (!has_l2_decap_mapper) {
        return SAI_STATUS_SUCCESS;
    }

    VxlanTermMatch match;
    bool applicable = false;
    sai_status_t status = get_exact_vxlan_term_match(
        &term_obj, match, applicable);
    if (status != SAI_STATUS_SUCCESS) {
        return status;
    }
    if (!applicable) {
        return SAI_STATUS_SUCCESS;
    }

    // ENCAP_DST_IP identifies the existing EVPN/P2P path. Preserve its
    // object-driven behavior; this handler is only for static tunnels whose
    // exact remote endpoint exists solely on the termination entry.
    attr.id = SAI_TUNNEL_ATTR_ENCAP_DST_IP;
    if (tunnel_obj->get_attr(attr) == SAI_STATUS_SUCCESS) {
        return SAI_STATUS_SUCCESS;
    }

    sai_object_id_t term_oid;
    sai_deserialize_object_id(serializedObjectId, term_oid);

    uint32_t sw_if_index;
    CHECK_STATUS(create_l2_vxlan_tunnels_for_object(
        tunnel_obj.get(), match.local_ip, match.remote_ip,
        term_oid, sw_if_index));

    if (sw_if_index == (uint32_t)~0) {
        SWSS_LOG_NOTICE("VXLAN term %s has no VNI-to-VLAN mappings yet; "
                        "deferring L2 decap creation",
                        serializedObjectId.c_str());
    }

    return SAI_STATUS_SUCCESS;
}

sai_status_t
TunnelManager::install_l3_vxlan_decap_terms(
    _In_ const std::string& map_entry_serialized_oid,
    _In_ uint32_t vni,
    _In_ sai_object_id_t tunnel_map_oid,
    _In_ const SaiObject* map_entry_obj)
{
    SWSS_LOG_ENTER();

    // Best-effort / idempotent by design: this is called both when the decap
    // map entry is created and from the late-tunnel hook when a tunnel that
    // references the mapper appears later, so a legitimately-incomplete
    // intermediate state (mapper present but no tunnel yet, or vice-versa) is
    // expected and must not fail the caller. Every early return here therefore
    // yields SAI_STATUS_SUCCESS; the genuine-error paths (no VRF, per-tunnel
    // decap create failure) log SWSS_LOG_ERROR and are skipped rather than
    // propagated, because the term is re-attempted on the next hook and a hard
    // failure would abort an otherwise valid tunnel-map-entry create.
    if (vni == 0 || tunnel_map_oid == SAI_NULL_OBJECT_ID) {
        return SAI_STATUS_SUCCESS;
    }

    sai_object_id_t term_oid;
    sai_deserialize_object_id(map_entry_serialized_oid, term_oid);

    // Per-(map entry, VTEP) idempotency. The decap terms recorded under this
    // map entry are per-tunnel (one per VTEP src IP), so we must NOT early-
    // return on the entry as a whole: a tunnel created AFTER this entry was
    // first processed (e.g. a second VTEP tunnel referencing the same mapper)
    // still needs its own decap term. Only VTEPs already recorded are skipped
    // in the loop below; a newly-appearing VTEP is installed and appended to
    // the entry's vector.
    auto existing_it = m_vxlan_decap_term_map.find(term_oid);
    const std::vector<TunnelVPPData>* existing =
        (existing_it != m_vxlan_decap_term_map.end()) ? &existing_it->second : nullptr;

    // The map entry VR -> VPP VRF that routes the decapped inner packet.
    sai_attribute_t attr;
    attr.id = SAI_TUNNEL_MAP_ENTRY_ATTR_VIRTUAL_ROUTER_ID_VALUE;
    if (map_entry_obj->get_attr(attr) != SAI_STATUS_SUCCESS) {
        return SAI_STATUS_SUCCESS;
    }
    auto ip_vrf = m_switch_db->vpp_get_ip_vrf(attr.value.oid);
    if (!ip_vrf) {
        SWSS_LOG_ERROR("VXLAN decap map entry %s: no VRF for VNI %u",
                       map_entry_serialized_oid.c_str(), vni);
        return SAI_STATUS_SUCCESS;
    }

    // Find the VXLAN tunnel(s) referencing this decap mapper; each tunnel's
    // ENCAP_SRC_IP is the local VTEP IP to make decappable.
    auto mapper_obj = m_switch_db->get_sai_object(SAI_OBJECT_TYPE_TUNNEL_MAP,
        sai_serialize_object_id(tunnel_map_oid));
    if (!mapper_obj) {
        return SAI_STATUS_SUCCESS;
    }
    auto tunnels = mapper_obj->get_child_objs(SAI_OBJECT_TYPE_TUNNEL);
    if (!tunnels) {
        return SAI_STATUS_SUCCESS;
    }

    std::vector<TunnelVPPData> created;

    // A VTEP already has a decap term if it is recorded under this entry from a
    // prior hook (existing) or was installed earlier in this same loop pass.
    auto vtep_already_termed = [](const std::vector<TunnelVPPData>* vec,
                                  const sai_ip_address_t& vtep) -> bool {
        if (!vec) return false;
        for (const auto& t : *vec) {
            if (sai_ip_address_equal(t.src_ip, vtep)) return true;
        }
        return false;
    };

    for (auto& tunnel_pair : *tunnels) {
        auto tunnel_obj = tunnel_pair.second;

        attr.id = SAI_TUNNEL_ATTR_TYPE;
        if (tunnel_obj->get_attr(attr) != SAI_STATUS_SUCCESS ||
            attr.value.s32 != SAI_TUNNEL_TYPE_VXLAN) continue;

        attr.id = SAI_TUNNEL_ATTR_ENCAP_SRC_IP;
        if (tunnel_obj->get_attr(attr) != SAI_STATUS_SUCCESS) continue;
        sai_ip_address_t vtep_ip = attr.value.ipaddr;

        // A P2P tunnel requires exact outer-source matching, not this
        // source-independent decap path. The SAI default is P2MP.
        attr.id = SAI_TUNNEL_ATTR_PEER_MODE;
        if (tunnel_obj->get_attr(attr) == SAI_STATUS_SUCCESS &&
            attr.value.s32 != SAI_TUNNEL_PEER_MODE_P2MP) continue;

        // Skip VTEPs that already have a decap term under this map entry so a
        // newly-appearing tunnel still gets one (per-VTEP idempotency).
        if (vtep_already_termed(existing, vtep_ip) ||
            vtep_already_termed(&created, vtep_ip)) {
            continue;
        }

        TunnelVPPData td;
        sai_status_t term_status = create_vxlan_decap_term(vtep_ip, vni, ip_vrf, td);
        // A next hop, an L2VNI or VPP may have a tunnel with the key of the
        // term's placeholder; that ID stays out of use, so another try gets
        // another placeholder
        for (int retries = 2; term_status == SAI_STATUS_ITEM_ALREADY_EXISTS && retries > 0; retries--) {
            td = TunnelVPPData();
            term_status = create_vxlan_decap_term(vtep_ip, vni, ip_vrf, td);
        }
        if (term_status != SAI_STATUS_SUCCESS) {
            SWSS_LOG_ERROR("VXLAN decap map entry %s: decap create failed VNI %u",
                           map_entry_serialized_oid.c_str(), vni);
            continue;
        }
        created.push_back(td);
    }

    if (!created.empty()) {
        auto& vec = m_vxlan_decap_term_map[term_oid];
        vec.insert(vec.end(), created.begin(), created.end());
        VppTransaction::current().onRollback("decap terms of " + map_entry_serialized_oid,
                [this, term_oid, count = created.size()]()
                {
                    auto it = m_vxlan_decap_term_map.find(term_oid);
                    if (it == m_vxlan_decap_term_map.end() || it->second.size() < count) {
                        return -1;
                    }
                    it->second.resize(it->second.size() - count);
                    if (it->second.empty()) {
                        m_vxlan_decap_term_map.erase(it);
                    }
                    return 0;
                });
    }
    return SAI_STATUS_SUCCESS;
}

sai_status_t
TunnelManager::handle_l3_vxlan_tunnel_create(
    _In_ sai_object_id_t tunnel_oid)
{
    SWSS_LOG_ENTER();

    // Late-tunnel hook (M3): a TUNNEL_MAP_ENTRY of type VNI_TO_VIRTUAL_ROUTER_ID
    // may be created before the TUNNEL that references its mapper. In that case
    // handle_l2_vxlan_tunnel_map_entry saw no tunnels and installed nothing. Now
    // that the tunnel exists, rescan its L3 decap mappers and install any decap
    // terms still missing. Idempotent via m_vxlan_decap_term_map.
    auto tunnel_obj = m_switch_db->get_sai_object(SAI_OBJECT_TYPE_TUNNEL,
        sai_serialize_object_id(tunnel_oid));
    if (!tunnel_obj) {
        return SAI_STATUS_SUCCESS;
    }

    sai_attribute_t attr;
    attr.id = SAI_TUNNEL_ATTR_TYPE;
    if (tunnel_obj->get_attr(attr) != SAI_STATUS_SUCCESS ||
        attr.value.s32 != SAI_TUNNEL_TYPE_VXLAN) {
        return SAI_STATUS_SUCCESS;
    }

    auto decap_mappers = tunnel_obj->get_linked_objects(
        SAI_OBJECT_TYPE_TUNNEL_MAP, SAI_TUNNEL_ATTR_DECAP_MAPPERS);

    for (auto mapper : decap_mappers) {
        install_l3_vxlan_decap_terms_of_mapper(mapper.get());
    }

    return SAI_STATUS_SUCCESS;
}


sai_status_t
TunnelManager::handle_l3_vxlan_tunnel_removal(
    _In_ sai_object_id_t tunnel_oid)
{
    SWSS_LOG_ENTER();

    // Defense in depth (mirror of handle_l3_vxlan_tunnel_create): sweep the L3
    // VNET decap terms this tunnel's VTEP owns. Normal teardown removes the
    // TUNNEL_MAP_ENTRYs first and handle_l2_vxlan_tunnel_map_entry_removal frees
    // the terms; this covers the case where the TUNNEL is deleted while its map
    // entries are kept. Runs before remove_internal, so the tunnel and its
    // DECAP_MAPPERS links are still in the DB.
    auto tunnel_obj = m_switch_db->get_sai_object(SAI_OBJECT_TYPE_TUNNEL,
        sai_serialize_object_id(tunnel_oid));
    if (!tunnel_obj) {
        return SAI_STATUS_SUCCESS;
    }

    sai_attribute_t attr;
    attr.id = SAI_TUNNEL_ATTR_TYPE;
    if (tunnel_obj->get_attr(attr) != SAI_STATUS_SUCCESS ||
        attr.value.s32 != SAI_TUNNEL_TYPE_VXLAN) {
        return SAI_STATUS_SUCCESS;
    }

    // The VTEP whose decap terms this tunnel owns is its ENCAP_SRC_IP.
    attr.id = SAI_TUNNEL_ATTR_ENCAP_SRC_IP;
    if (tunnel_obj->get_attr(attr) != SAI_STATUS_SUCCESS) {
        return SAI_STATUS_SUCCESS;
    }
    sai_ip_address_t deleted_vtep = attr.value.ipaddr;

    // Refcount guard: install_l3_vxlan_decap_terms deduplicates one term per
    // (map entry, VTEP src) across all tunnels that reference the mapper, so the
    // term must survive as long as any OTHER VXLAN tunnel still references this
    // mapper with the same VTEP source. The tunnel being deleted is still linked
    // at this point, so exclude it by OID.
    auto vtep_still_referenced =
        [&](const std::shared_ptr<SaiDBObject>& mapper) -> bool {
        auto tunnels = mapper->get_child_objs(SAI_OBJECT_TYPE_TUNNEL);
        if (!tunnels) return false;
        for (auto& tp : *tunnels) {
            auto t = tp.second;
            sai_object_id_t t_oid;
            sai_deserialize_object_id(t->get_id(), t_oid);
            if (t_oid == tunnel_oid) continue;
            sai_attribute_t a;
            a.id = SAI_TUNNEL_ATTR_TYPE;
            if (t->get_attr(a) != SAI_STATUS_SUCCESS ||
                a.value.s32 != SAI_TUNNEL_TYPE_VXLAN) continue;
            a.id = SAI_TUNNEL_ATTR_PEER_MODE;
            if (t->get_attr(a) == SAI_STATUS_SUCCESS &&
                a.value.s32 != SAI_TUNNEL_PEER_MODE_P2MP) continue;
            a.id = SAI_TUNNEL_ATTR_ENCAP_SRC_IP;
            if (t->get_attr(a) != SAI_STATUS_SUCCESS) continue;
            if (sai_ip_address_equal(a.value.ipaddr, deleted_vtep)) return true;
        }
        return false;
    };

    auto decap_mappers = tunnel_obj->get_linked_objects(
        SAI_OBJECT_TYPE_TUNNEL_MAP, SAI_TUNNEL_ATTR_DECAP_MAPPERS);

    for (auto mapper : decap_mappers) {
        attr.id = SAI_TUNNEL_MAP_ATTR_TYPE;
        if (mapper->get_attr(attr) != SAI_STATUS_SUCCESS) continue;
        if (attr.value.s32 != SAI_TUNNEL_MAP_TYPE_VNI_TO_VIRTUAL_ROUTER_ID) continue;

        // A surviving tunnel with the same VTEP src still needs this mapper's
        // shared decap terms; leave them in place.
        if (vtep_still_referenced(mapper)) {
            continue;
        }

        auto entries = mapper->get_child_objs(SAI_OBJECT_TYPE_TUNNEL_MAP_ENTRY);
        if (!entries) continue;

        for (auto& entry_pair : *entries) {
            auto entry = entry_pair.second;
            sai_object_id_t term_oid;
            sai_deserialize_object_id(entry->get_id(), term_oid);

            auto term_it = m_vxlan_decap_term_map.find(term_oid);
            if (term_it == m_vxlan_decap_term_map.end()) continue;

            // Free only the terms this tunnel's VTEP src owns; a map entry can
            // hold terms for several VTEP sources.
            auto& vec = term_it->second;
            for (auto it = vec.begin(); it != vec.end();) {
                if (sai_ip_address_equal(it->src_ip, deleted_vtep)) {
                    remove_vxlan_decap_term(*it);
                    it = vec.erase(it);
                } else {
                    ++it;
                }
            }
            if (vec.empty()) {
                m_vxlan_decap_term_map.erase(term_it);
            }
        }
    }

    return SAI_STATUS_SUCCESS;
}


sai_status_t
TunnelManager::handle_l2_vxlan_tunnel_map_entry(
    _In_ const std::string& serializedObjectId,
    _In_ uint32_t attr_count,
    _In_ const sai_attribute_t *attr_list)
{
    SWSS_LOG_ENTER();

    SaiCachedObject map_entry_obj(m_switch_db, SAI_OBJECT_TYPE_TUNNEL_MAP_ENTRY,
                                  serializedObjectId, attr_count, attr_list);

    int32_t tunnel_map_type = -1;
    uint32_t vni = 0;
    uint16_t vlan_id = 0;
    sai_object_id_t tunnel_map_oid = SAI_NULL_OBJECT_ID;

    sai_attribute_t attr;

    attr.id = SAI_TUNNEL_MAP_ENTRY_ATTR_TUNNEL_MAP_TYPE;
    if (map_entry_obj.get_attr(attr) == SAI_STATUS_SUCCESS) {
        tunnel_map_type = attr.value.s32;
    }

    attr.id = SAI_TUNNEL_MAP_ENTRY_ATTR_VNI_ID_KEY;
    if (map_entry_obj.get_attr(attr) == SAI_STATUS_SUCCESS) {
        vni = attr.value.u32;
    }

    attr.id = SAI_TUNNEL_MAP_ENTRY_ATTR_VLAN_ID_VALUE;
    if (map_entry_obj.get_attr(attr) == SAI_STATUS_SUCCESS) {
        vlan_id = attr.value.u16;
    }

    attr.id = SAI_TUNNEL_MAP_ENTRY_ATTR_TUNNEL_MAP;
    if (map_entry_obj.get_attr(attr) == SAI_STATUS_SUCCESS) {
        tunnel_map_oid = attr.value.oid;
    }

    // L3 VNET decap (VNI -> Virtual Router): install decap for each VTEP,
    // including the primary Loopback0 VTEP when no encapsulation NH exists,
    // and attach decap to any explicit-VNI next hop waiting on this VNI.
    if (tunnel_map_type == SAI_TUNNEL_MAP_TYPE_VNI_TO_VIRTUAL_ROUTER_ID) {
        attr.id = SAI_TUNNEL_MAP_ENTRY_ATTR_VIRTUAL_ROUTER_ID_VALUE;
        if (map_entry_obj.get_attr(attr) == SAI_STATUS_SUCCESS) {
            CHECK_STATUS(install_nexthop_vxlan_decap_for_vni(tunnel_map_oid, vni, attr.value.oid));
        }
        return install_l3_vxlan_decap_terms(serializedObjectId, vni, tunnel_map_oid,
                                            &map_entry_obj);
    }

    if (tunnel_map_type == SAI_TUNNEL_MAP_TYPE_VIRTUAL_ROUTER_ID_TO_VNI) {
        uint32_t mapped_vni = 0;
        sai_object_id_t vr_oid = SAI_NULL_OBJECT_ID;

        attr.id = SAI_TUNNEL_MAP_ENTRY_ATTR_VNI_ID_VALUE;
        if (map_entry_obj.get_attr(attr) == SAI_STATUS_SUCCESS) {
            mapped_vni = attr.value.u32;
        }
        attr.id = SAI_TUNNEL_MAP_ENTRY_ATTR_VIRTUAL_ROUTER_ID_KEY;
        if (map_entry_obj.get_attr(attr) == SAI_STATUS_SUCCESS) {
            vr_oid = attr.value.oid;
        }
        return install_nexthop_vxlan_decap_for_vni(tunnel_map_oid, mapped_vni, vr_oid);
    }

    if (tunnel_map_type != SAI_TUNNEL_MAP_TYPE_VNI_TO_VLAN_ID) {
        return SAI_STATUS_SUCCESS;
    }

    if (vni == 0 || vlan_id == 0 || tunnel_map_oid == SAI_NULL_OBJECT_ID) {
        return SAI_STATUS_SUCCESS;
    }

    sai_object_id_t map_entry_oid;
    sai_deserialize_object_id(serializedObjectId, map_entry_oid);

    // A failure fails the map entry create, whose rollback removes the
    // tunnels created so far
    uint32_t vni_sw_if_index;

    // Find tunnels that reference this mapper. EVPN P2P tunnels carry an
    // explicit ENCAP_DST_IP and get a VPP tunnel to that VTEP each; static
    // tunnels defer to their stored exact P2P termination entry.
    auto mapper_obj = m_switch_db->get_sai_object(SAI_OBJECT_TYPE_TUNNEL_MAP,
        sai_serialize_object_id(tunnel_map_oid));
    if (!mapper_obj) {
        SWSS_LOG_ERROR("Tunnel map %s not found in DB",
            sai_serialize_object_id(tunnel_map_oid).c_str());
        return SAI_STATUS_SUCCESS;
    }

    auto tunnels = mapper_obj->get_child_objs(SAI_OBJECT_TYPE_TUNNEL);
    if (!tunnels) {
        return SAI_STATUS_SUCCESS;
    }

    for (auto& tunnel_pair : *tunnels) {
        // A SAI object can have wrapper instances in more than one parent's
        // child map. Resolve it through SaiObjectDB so we get the canonical
        // TUNNEL parent wrapper that owns its termination-entry children.
        auto tunnel_obj = m_switch_db->get_sai_object(
            SAI_OBJECT_TYPE_TUNNEL, tunnel_pair.first);
        if (!tunnel_obj) {
            SWSS_LOG_ERROR("Unable to resolve canonical tunnel object %s",
                           tunnel_pair.first.c_str());
            continue;
        }

        sai_object_id_t tunnel_oid;
        sai_deserialize_object_id(tunnel_obj->get_id(), tunnel_oid);

        attr.id = SAI_TUNNEL_ATTR_TYPE;
        if (tunnel_obj->get_attr(attr) != SAI_STATUS_SUCCESS ||
            attr.value.s32 != SAI_TUNNEL_TYPE_VXLAN) continue;

        attr.id = SAI_TUNNEL_ATTR_ENCAP_DST_IP;
        if (tunnel_obj->get_attr(attr) == SAI_STATUS_SUCCESS) {
            sai_ip_address_t dst_ip = attr.value.ipaddr;

            attr.id = SAI_TUNNEL_ATTR_ENCAP_SRC_IP;
            if (tunnel_obj->get_attr(attr) != SAI_STATUS_SUCCESS) {
                continue;
            }
            sai_ip_address_t src_ip = attr.value.ipaddr;

            SWSS_LOG_NOTICE("Late mapper entry: creating VPP tunnel for VNI=%u VLAN=%u "
                "on existing P2P tunnel %s", vni, vlan_id, tunnel_obj->get_id().c_str());

            CHECK_STATUS(create_l2_vxlan_tunnel_for_vni(
                tunnel_oid, src_ip, dst_ip, vni, vlan_id, vni_sw_if_index,
                SAI_NULL_OBJECT_ID, map_entry_oid));
            continue;
        }

        auto terms = tunnel_obj->get_child_objs(
            SAI_OBJECT_TYPE_TUNNEL_TERM_TABLE_ENTRY);
        if (terms && !terms->empty()) {
            for (auto& term_pair : *terms) {
                VxlanTermMatch match;
                bool applicable = false;
                CHECK_STATUS(get_exact_vxlan_term_match(
                    term_pair.second.get(), match, applicable));
                if (!applicable) {
                    continue;
                }

                sai_object_id_t term_oid;
                sai_deserialize_object_id(term_pair.first, term_oid);

                CHECK_STATUS(create_l2_vxlan_tunnel_for_vni(
                    tunnel_oid, match.local_ip, match.remote_ip, vni, vlan_id,
                    vni_sw_if_index, term_oid, map_entry_oid));
            }
            continue;
        }

        SWSS_LOG_NOTICE("Late mapper entry for VNI %u is waiting for "
                        "tunnel %s termination entry",
                        vni, tunnel_obj->get_id().c_str());
    }

    return SAI_STATUS_SUCCESS;
}

sai_status_t
TunnelManager::remove_l2_vxlan_tunnel_term(
    _In_ const std::string& serializedObjectId)
{
    SWSS_LOG_ENTER();

    sai_object_id_t term_oid;
    sai_deserialize_object_id(serializedObjectId, term_oid);

    for (auto it = m_l2_tunnel_map.begin(); it != m_l2_tunnel_map.end();) {
        auto next = std::next(it);
        if (it->second.data.tunnel_term_oid == term_oid) {
            sai_status_t status = remove_l2_vxlan_tunnel(it);
            if (status != SAI_STATUS_SUCCESS) {
                return status;
            }
        }
        it = next;
    }

    return SAI_STATUS_SUCCESS;
}

sai_status_t
TunnelManager::handle_l2_vxlan_tunnel_map_entry_removal(
    _In_ const std::string& serializedObjectId)
{
    SWSS_LOG_ENTER();

    remove_nexthop_vxlan_decap_for_map_entry(serializedObjectId);

    // L3 VNET decap teardown, keyed by map-entry OID so it works
    // even if the SAI object is already gone from the DB.
    {
        sai_object_id_t term_oid;
        sai_deserialize_object_id(serializedObjectId, term_oid);
        auto term_it = m_vxlan_decap_term_map.find(term_oid);
        if (term_it != m_vxlan_decap_term_map.end()) {
            for (auto& td : term_it->second) {
                remove_vxlan_decap_term(td);
            }
            m_vxlan_decap_term_map.erase(term_it);
            return SAI_STATUS_SUCCESS;
        }
    }

    sai_object_id_t map_entry_oid;
    sai_deserialize_object_id(serializedObjectId, map_entry_oid);
    auto entry_obj = m_switch_db->get_sai_object(
        SAI_OBJECT_TYPE_TUNNEL_MAP_ENTRY, serializedObjectId);
    if (!entry_obj) {
        return SAI_STATUS_SUCCESS;
    }

    // Only handle VNI_TO_VLAN_ID type
    sai_attribute_t attr;
    attr.id = SAI_TUNNEL_MAP_ENTRY_ATTR_TUNNEL_MAP_TYPE;
    if (entry_obj->get_attr(attr) != SAI_STATUS_SUCCESS ||
        attr.value.s32 != SAI_TUNNEL_MAP_TYPE_VNI_TO_VLAN_ID) {
        return SAI_STATUS_SUCCESS;
    }

    // Get VNI
    attr.id = SAI_TUNNEL_MAP_ENTRY_ATTR_VNI_ID_KEY;
    if (entry_obj->get_attr(attr) != SAI_STATUS_SUCCESS) {
        return SAI_STATUS_SUCCESS;
    }
    uint32_t vni = attr.value.u32;

    sai_status_t status = SAI_STATUS_SUCCESS;

    // A term-owned tunnel goes with the map entry that created it
    for (auto it = m_l2_tunnel_map.begin(); it != m_l2_tunnel_map.end();) {
        auto next = std::next(it);
        if (it->first.vni == vni &&
            it->second.data.tunnel_term_oid != SAI_NULL_OBJECT_ID &&
            it->second.data.tunnel_map_entry_oid == map_entry_oid) {
            sai_status_t remove_status = remove_l2_vxlan_tunnel(it);
            if (remove_status != SAI_STATUS_SUCCESS) {
                return remove_status;
            }
        }
        it = next;
    }

    attr.id = SAI_TUNNEL_MAP_ENTRY_ATTR_TUNNEL_MAP;
    if (entry_obj->get_attr(attr) != SAI_STATUS_SUCCESS) {
        return SAI_STATUS_SUCCESS;
    }

    auto mapper_obj = m_switch_db->get_sai_object(SAI_OBJECT_TYPE_TUNNEL_MAP,
        sai_serialize_object_id(attr.value.oid));
    if (!mapper_obj) {
        return SAI_STATUS_SUCCESS;
    }

    auto tunnels = mapper_obj->get_child_objs(SAI_OBJECT_TYPE_TUNNEL);
    if (!tunnels) {
        return SAI_STATUS_SUCCESS;
    }

    // The VNI goes away on every remote VTEP whose SAI tunnel uses the mapper
    for (auto& tunnel_pair : *tunnels) {
        sai_object_id_t tunnel_oid;
        sai_deserialize_object_id(tunnel_pair.second->get_id(), tunnel_oid);

        for (auto it = m_l2_tunnel_map.begin(); it != m_l2_tunnel_map.end();) {
            auto next = std::next(it);
            if (it->first.vni == vni && it->second.owners.count(tunnel_oid)) {
                SWSS_LOG_NOTICE("Releasing L2 VXLAN tunnel VNI=%u sw_if=%u on map entry deletion",
                    vni, it->second.data.sw_if_index);
                sai_status_t release_status = release_l2_vxlan_tunnel(it, tunnel_oid);
                if (release_status != SAI_STATUS_SUCCESS) {
                    status = release_status;
                }
            }
            it = next;
        }
    }

    return status;
}

sai_status_t
TunnelManager::vxlan_secondary_vtep_local_receive(
                    _In_ const sai_ip_address_t& vtep_ip,
                    _In_ bool is_add)
{
    SWSS_LOG_ENTER();

    bool is_v6 = (vtep_ip.addr_family == SAI_IP_ADDR_FAMILY_IPV6);

    // Refcount key: address family byte + raw address bytes. Multiple decap
    // terms (distinct VNIs) can share one secondary VTEP IP; the VRF0 local-
    // receive must be programmed once (first ref) and torn down once (last
    // ref), otherwise removing one term breaks decap for its siblings.
    std::string key(1, is_v6 ? '6' : '4');
    if (is_v6) {
        key.append(reinterpret_cast<const char *>(vtep_ip.addr.ip6), 16);
    } else {
        key.append(reinterpret_cast<const char *>(&vtep_ip.addr.ip4), 4);
    }

    if (is_add) {
        auto it = m_vtep_local_receive_refcount.find(key);
        if (it != m_vtep_local_receive_refcount.end()) {
            it->second++;   // route already present; just take a reference
            return SAI_STATUS_SUCCESS;
        }
        // first user: fall through and program the route below
    } else {
        auto it = m_vtep_local_receive_refcount.find(key);
        if (it == m_vtep_local_receive_refcount.end()) {
            return SAI_STATUS_SUCCESS;   // nothing programmed for this VTEP
        }
        if (--it->second > 0) {
            return SAI_STATUS_SUCCESS;   // other terms still need the route
        }
        m_vtep_local_receive_refcount.erase(it);
        // last user: fall through and delete the route below
    }

    vpp_ip_route_t *route = (vpp_ip_route_t *)
        calloc(1, sizeof(vpp_ip_route_t) + sizeof(vpp_ip_nexthop_t));
    if (!route) {
        SWSS_LOG_ERROR("Failed to allocate memory for VTEP local-receive route");
        return SAI_STATUS_FAILURE;
    }

    route->vrf_id = 0;          // underlay / default VRF
    route->is_multipath = false;
    route->nexthop_cnt = 1;

    if (is_v6) {
        route->prefix_len = 128;
        route->prefix_addr.sa_family = AF_INET6;
        memcpy(route->prefix_addr.addr.ip6.sin6_addr.s6_addr, vtep_ip.addr.ip6,
               sizeof(route->prefix_addr.addr.ip6.sin6_addr.s6_addr));
        route->nexthop[0].addr.sa_family = AF_INET6;
    } else {
        route->prefix_len = 32;
        route->prefix_addr.sa_family = AF_INET;
        route->prefix_addr.addr.ip4.sin_addr.s_addr = vtep_ip.addr.ip4;
        route->nexthop[0].addr.sa_family = AF_INET;
    }
    route->nexthop[0].type = VPP_NEXTHOP_LOCAL;
    route->nexthop[0].sw_if_index = (uint32_t)~0;

    int ret = ip_route_add_del(route, is_add);
    free(route);

    if (ret != 0) {
        SWSS_LOG_ERROR("Failed to %s VRF0 local-receive for secondary VTEP (ret %d)",
                       is_add ? "add" : "remove", ret);
        // Adjust the refcount to match the actual programmed state so a retry
        // can re-attempt (add failure = no ref held; delete failure = keep it).
        if (is_add) {
            m_vtep_local_receive_refcount.erase(key);
        } else {
            m_vtep_local_receive_refcount[key] = 1;
        }
        return SAI_STATUS_FAILURE;
    }

    if (is_add) {
        m_vtep_local_receive_refcount[key] = 1;
    }
    return SAI_STATUS_SUCCESS;
}

/*
 * Fill the decap-only VXLAN tunnel's destination address.
 *
 * VPP derives a tunnel's address-family from its SOURCE and then REJECTS any
 * tunnel whose src/dst families differ (vxlan_add_del_tunnel_clean_input:
 * "ip46_address_is_ip4(src) != ip46_address_is_ip4(dst)"). For IPv6 the
 * unspecified :: is misclassified as IPv4 by ip46_address_is_ip4() (its top 12
 * bytes are zero), which would fail the family-match check and reject the
 * tunnel.
 *
 * VPP keys an IPv6 tunnel on (remote, port/fib/vni) without the local address,
 * and patch 0017 keys the source-independent entry of a decap_any tunnel on
 * (local, port/fib/vni) in the same table. So the IPv6 dst must not be an
 * address a real peer or VTEP can have, or the term blocks an EVPN tunnel to
 * that peer with TUNNEL_EXIST, and it must differ per term, since two VTEPs
 * can have a term for the same VNI. It is the term's bridge domain ID in the
 * discard-only prefix 100::/64 (RFC 6666): never a real address, never
 * multicast, IPv6-classified, and never src. No two terms VPP may have get
 * the same one, as an ID is not used again while VPP may still have the
 * term's tunnel.
 *
 * IPv4 cannot use 0.0.0.0 either. VPP keys an IPv4 tunnel on
 * (remote | local << 32, port/fib/vni), and patch 0017 keys the
 * source-independent entry of a decap_any tunnel on the same key with
 * remote 0. A 0.0.0.0 dst makes the term's own key equal to that wildcard key:
 *  - a decap_any EVPN next-hop tunnel from the same VTEP and VNI, created
 *    first, owns the wildcard key and VPP rejects the term as a duplicate;
 *  - created after the term, it overwrites that key, and deleting the term
 *    then looks the key up and deletes the next-hop tunnel instead.
 * The IPv4 dst is the term's bridge domain ID in 240.0.0.0/8, which is
 * reserved (class E), so no real VTEP should use it, and not multicast.
 * Should a next hop or an L2VNI have a tunnel to a placeholder all the same,
 * to a class E peer, the term leaves that ID out of use and
 * install_l3_vxlan_decap_terms tries the next, without asking VPP: were VPP's
 * refusal of the term's add lost, the rollback would delete that tunnel by
 * its key. A tunnel VPP has that neither holds makes VPP refuse the term with
 * TUNNEL_EXIST, with the same outcome. A next hop to a class E peer whose
 * placeholder a term has already is refused in turn. As for IPv6,
 * a tunnel VPP still has from a term that failed, or that went while VPP
 * refused the delete, then doesn't keep the VTEP's next term for the VNI out.
 * SONiC starts VPP with "no-class-e-drop", so the FIB does not drop it:
 * create_vxlan_decap_term binds an L2 output drop table to the term so it
 * never sends anything.
 *
 * The dst is never used for forwarding - decap matches the source-independent
 * (src, vni) wildcard that patch 0017 registers on tunnel add.
 */
static void
vxlan_decap_term_set_dst(_In_ const vpp_ip_addr_t& src, _In_ uint32_t bd_id, _Out_ vpp_ip_addr_t& dst)
{
    SWSS_LOG_ENTER();

    if (src.sa_family == AF_INET6) {
        uint8_t* d = dst.addr.ip6.sin6_addr.s6_addr;
        const uint32_t id = htonl(bd_id);

        dst.sa_family = AF_INET6;
        memset(d, 0, 16);
        d[0] = 0x01;                                   /* 100::/64 */
        memcpy(d + 12, &id, sizeof(id));
    } else {
        dst.sa_family = AF_INET;
        dst.addr.ip4.sin_addr.s_addr = htonl(0xF0000000u | (bd_id & 0x00FFFFFFu)); /* 240.0.0.0/8 */
    }
}

bool
TunnelManager::vxlan_tunnel_key_held(
    _In_ const sai_ip_address_t& src_ip,
    _In_ const sai_ip_address_t& dst_ip,
    _In_ uint32_t vni,
    _In_ uint16_t port,
    _In_ bool exact_only) const
{
    SWSS_LOG_ENTER();

    const bool with_src = src_ip.addr_family == SAI_IP_ADDR_FAMILY_IPV4;
    L2TunnelKey key = l2_tunnel_key(src_ip, dst_ip, vni);
    const std::string src = key.src;

    auto same_key = [&](const L2TunnelKey& other, uint16_t other_port) {
        return other_port == port && (!with_src || other.src == src);
    };

    // VPP keys the source-independent decap entry of an IPv6 decap_any
    // tunnel like a tunnel to its local address
    if (!with_src && !exact_only) {
        for (const auto& kv : m_shared_encap_tunnels) {
            if (kv.first.endpoint.vni == vni && kv.first.endpoint.src == key.dst &&
                kv.second.req.decap_any && kv.second.req.dst_port == port) {
                return true;
            }
        }
    }

    // The maps sort by (VNI, remote, local) first, so the keys at or after an
    // empty local address and port 0 are those of the tunnels to dst_ip
    key.src.clear();
    for (auto it = m_shared_encap_tunnels.lower_bound(SharedEncapKey{key, 0, 0});
         it != m_shared_encap_tunnels.end() && it->first.endpoint.vni == vni &&
         it->first.endpoint.dst == key.dst; ++it) {
        if (same_key(it->first.endpoint, it->second.req.dst_port)) {
            return true;
        }
    }
    for (auto it = m_l2_tunnel_map.lower_bound(key);
         it != m_l2_tunnel_map.end() && it->first.vni == vni && it->first.dst == key.dst; ++it) {
        if (same_key(it->first, it->second.data.vxlan_port)) {
            return true;
        }
    }

    // A decap term's remote is the placeholder of its bridge domain ID
    for (const auto& term : m_vxlan_decap_term_map) {
        for (const auto& td : term.second) {
            if (td.vni != vni || td.vxlan_port != port ||
                td.src_ip.addr_family != src_ip.addr_family) {
                continue;
            }
            sai_ip_address_t term_src = td.src_ip;
            vpp_ip_addr_t vpp_src;
            vpp_ip_addr_t vpp_placeholder;
            sai_ip_address_t placeholder;

            sai_ip_address_t_to_vpp_ip_addr_t(term_src, vpp_src);
            vxlan_decap_term_set_dst(vpp_src, td.bd_id, vpp_placeholder);
            vpp_ip_addr_t_to_sai_ip_address_t(vpp_placeholder, placeholder);

            const L2TunnelKey term_key = l2_tunnel_key(term_src, placeholder, vni);
            if (term_key.dst == key.dst && same_key(term_key, td.vxlan_port)) {
                return true;
            }
            // a term is decap_any
            if (!with_src && !exact_only && term_key.src == key.dst) {
                return true;
            }
        }
    }
    return false;
}

TunnelManager::VxlanVppKey
TunnelManager::vxlan_vpp_key(
    _In_ const vpp_ip_addr_t& local,
    _In_ const vpp_ip_addr_t& remote,
    _In_ uint32_t vni,
    _In_ uint16_t port)
{
    SWSS_LOG_ENTER();

    char local_str[INET6_ADDRSTRLEN] = "";
    char remote_str[INET6_ADDRSTRLEN];
    vpp_ip_addr_t local_nc = local;
    vpp_ip_addr_t remote_nc = remote;

    if (remote.sa_family != AF_INET6) {
        vpp_ip_addr_t_to_string(&local_nc, local_str, sizeof(local_str));
    }
    vpp_ip_addr_t_to_string(&remote_nc, remote_str, sizeof(remote_str));
    return VxlanVppKey(local_str, remote_str, vni, port);
}

TunnelManager::VxlanVppKey
TunnelManager::vxlan_decap_any_key(
    _In_ const vpp_ip_addr_t& local,
    _In_ uint32_t vni,
    _In_ uint16_t port)
{
    SWSS_LOG_ENTER();

    vpp_ip_addr_t any = {};
    any.sa_family = local.sa_family;
    return local.sa_family == AF_INET6
        ? vxlan_vpp_key(local, local, vni, port)
        : vxlan_vpp_key(local, any, vni, port);
}

void
TunnelManager::note_vxlan_keys_added(
    _In_ const vpp_vxlan_tunnel_t& req,
    _In_ uint32_t sw_if_index)
{
    SWSS_LOG_ENTER();

    // A source-independent decap entry that another decap_any tunnel has is
    // not taken from free: VPP hands it from one to the other
    note_vxlan_key_added(vxlan_vpp_key(req.src_address, req.dst_address, req.vni, req.dst_port));
    if (req.decap_any && !decap_any_entry_shared(req, sw_if_index)) {
        note_vxlan_key_added(vxlan_decap_any_key(req.src_address, req.vni, req.dst_port));
    }
}

void
TunnelManager::note_vxlan_keys_freed(
    _In_ const vpp_vxlan_tunnel_t& req,
    _In_ uint32_t sw_if_index)
{
    SWSS_LOG_ENTER();

    // An add that failed on the tunnel's key, or on that of its
    // source-independent decap entry, may get it now. VPP points that entry
    // at another decap_any tunnel from the same local address with the same
    // VNI and port, if there is one, and the entry stays.
    note_vxlan_key_freed(vxlan_vpp_key(req.src_address, req.dst_address, req.vni, req.dst_port));
    if (req.decap_any && !decap_any_entry_shared(req, sw_if_index)) {
        note_vxlan_key_freed(vxlan_decap_any_key(req.src_address, req.vni, req.dst_port));
    }
}

bool
TunnelManager::decap_any_entry_shared(
    _In_ const vpp_vxlan_tunnel_t& req,
    _In_ uint32_t sw_if_index) const
{
    SWSS_LOG_ENTER();

    const VxlanVppKey key = vxlan_decap_any_key(req.src_address, req.vni, req.dst_port);

    for (const auto& kv : m_shared_encap_tunnels) {
        const auto& other = kv.second;
        if (other.req.decap_any && other.tunnel_data.sw_if_index != sw_if_index &&
            vxlan_decap_any_key(other.req.src_address, other.req.vni, other.req.dst_port) == key) {
            return true;
        }
    }
    for (const auto& term : m_vxlan_decap_term_map) {
        for (const auto& td : term.second) {
            if (td.sw_if_index == sw_if_index) {
                continue;
            }
            sai_ip_address_t src_nc = td.src_ip;
            vpp_ip_addr_t src;

            sai_ip_address_t_to_vpp_ip_addr_t(src_nc, src);
            if (vxlan_decap_any_key(src, td.vni, td.vxlan_port) == key) {
                return true;
            }
        }
    }
    return false;
}

void
TunnelManager::want_vxlan_key(
    _In_ const vpp_vxlan_tunnel_t& req)
{
    SWSS_LOG_ENTER();

    m_vxlan_keys_wanted.insert(
        vxlan_vpp_key(req.src_address, req.dst_address, req.vni, req.dst_port));
}

void
TunnelManager::note_vxlan_key_added(
    _In_ const VxlanVppKey& key)
{
    SWSS_LOG_ENTER();

    if (!m_vxlan_key_notes_paused) {
        m_vxlan_keys_added.insert(key);
    }
}

void
TunnelManager::note_vxlan_key_freed(
    _In_ const VxlanVppKey& key)
{
    SWSS_LOG_ENTER();

    if (m_vxlan_key_notes_paused || m_vxlan_keys_added.erase(key) != 0) {
        return;
    }
    if (m_vxlan_keys_wanted.count(key) != 0) {
        m_vxlan_key_retry_due = true;
    }
}

bool
TunnelManager::take_vxlan_key_retry(
    _In_ bool may_retry)
{
    SWSS_LOG_ENTER();

    m_vxlan_keys_added.clear();
    if (!may_retry || !m_vxlan_key_retry_due) {
        return false;
    }
    m_vxlan_key_retry_due = false;
    m_vxlan_keys_wanted.clear();
    return true;
}

void
TunnelManager::install_l3_vxlan_decap_terms_of_mapper(
    _In_ const SaiDBObject* mapper)
{
    SWSS_LOG_ENTER();

    sai_attribute_t attr;
    attr.id = SAI_TUNNEL_MAP_ATTR_TYPE;
    if (mapper->get_attr(attr) != SAI_STATUS_SUCCESS ||
        attr.value.s32 != SAI_TUNNEL_MAP_TYPE_VNI_TO_VIRTUAL_ROUTER_ID) {
        return;
    }

    sai_object_id_t mapper_oid;
    sai_deserialize_object_id(mapper->get_id(), mapper_oid);

    auto entries = mapper->get_child_objs(SAI_OBJECT_TYPE_TUNNEL_MAP_ENTRY);
    if (!entries) {
        return;
    }

    for (auto& entry_pair : *entries) {
        auto entry = entry_pair.second;

        uint32_t vni = 0;
        attr.id = SAI_TUNNEL_MAP_ENTRY_ATTR_VNI_ID_KEY;
        if (entry->get_attr(attr) == SAI_STATUS_SUCCESS) {
            vni = attr.value.u32;
        }

        install_l3_vxlan_decap_terms(entry->get_id(), vni, mapper_oid,
                                     entry.get());
    }
}

void
TunnelManager::retry_vxlan_decaps()
{
    SWSS_LOG_ENTER();

    // By mapper rather than by tunnel: install_l3_vxlan_decap_terms covers
    // every tunnel with the mapper, which many P2P tunnels may share
    std::vector<std::string> mappers;
    auto& objects = m_switch_db->m_objectHash;
    auto map_objs = objects.find(SAI_OBJECT_TYPE_TUNNEL_MAP);
    if (map_objs != objects.end()) {
        for (const auto& kv : map_objs->second) {
            mappers.push_back(kv.first);
        }
    }
    for (const auto& id : mappers) {
        auto mapper = m_switch_db->get_sai_object(SAI_OBJECT_TYPE_TUNNEL_MAP, id);
        if (mapper) {
            install_l3_vxlan_decap_terms_of_mapper(mapper.get());
        }
    }

    std::set<SharedEncapKey> keys;
    for (const auto& nh_pair : m_tunnel_encap_nexthop_map) {
        for (const auto& entry : nh_pair.second) {
            if (entry.any_vrf && !entry.has_decap) {
                keys.insert(entry.key);
            }
        }
    }
    for (const auto& key : keys) {
        install_nexthop_vxlan_decap_for_key(key);
    }
}

bool
TunnelManager::decap_any_would_replace_held_key(
    _In_ const vpp_ip_addr_t& local,
    _In_ uint32_t vni,
    _In_ uint16_t port)
{
    SWSS_LOG_ENTER();

    if (local.sa_family != AF_INET6) {
        return false;
    }
    vpp_ip_addr_t local_nc = local;
    sai_ip_address_t local_ip;
    vpp_ip_addr_t_to_sai_ip_address_t(local_nc, local_ip);
    // Another decap_any tunnel from local has the same entry, which VPP
    // hands to the one that remains when either goes
    if (!vxlan_tunnel_key_held(local_ip, local_ip, vni, port, /*exact_only=*/true)) {
        return false;
    }
    char local_str[INET6_ADDRSTRLEN];
    vpp_ip_addr_t_to_string(&local_nc, local_str, sizeof(local_str));
    SWSS_LOG_ERROR("A VXLAN tunnel to %s VNI %u port %u has the key of the "
                   "source-independent decap entry of a tunnel from it",
                   local_str, vni, port);
    m_vxlan_keys_wanted.insert(vxlan_vpp_key(local, local, vni, port));
    return true;
}

void
TunnelManager::remove_vxlan_tunnel_after_failed_add(
    _In_ const sai_ip_address_t& src_ip,
    _In_ const sai_ip_address_t& dst_ip,
    _In_ vpp_vxlan_tunnel_t& req)
{
    SWSS_LOG_ENTER();

    // A held tunnel with the key means VPP refused the add, its reply lost.
    // The add waits for that tunnel as if the refusal had come.
    if (vxlan_tunnel_key_held(src_ip, dst_ip, req.vni, req.dst_port)) {
        want_vxlan_key(req);
        return;
    }
    // A decap_any tunnel would also hold the source-independent decap entry
    // of the VNI that a decap term has, and drop what it decapsulates, as it
    // is in no bridge domain. A retry would hit its key. What VPP may have
    // made is taken and given back in this request, so the delete notes
    // nothing, whether or not VPP had the tunnel.
    const bool notes_were_paused = m_vxlan_key_notes_paused;
    m_vxlan_key_notes_paused = true;
    TunnelVPPData tunnel_data;
    tunnel_data.sw_if_index = ~0u;
    const sai_status_t status = remove_vpp_vxlan_encap(req, tunnel_data, /*skip_neighbor=*/true);
    m_vxlan_key_notes_paused = notes_were_paused;
    if (status != SAI_STATUS_SUCCESS) {
        SWSS_LOG_ERROR("Failed to delete the VXLAN tunnel of a failed add for VNI %u", req.vni);
    }
}

sai_status_t
TunnelManager::create_vxlan_decap_term(
                    _In_  const sai_ip_address_t& vtep_ip,
                    _In_  uint32_t vni,
                    _In_  std::shared_ptr<IpVrfInfo> ip_vrf,
                    _Out_ TunnelVPPData& tunnel_data)
{
    SWSS_LOG_ENTER();

    // install_l3_vxlan_decap_terms carries on after a failure, so undo a
    // partial term here. tunnel_data changes only on success.
    TxnScope        scope;
    auto&           txn = scope.txn();
    TunnelVPPData   td = tunnel_data;
    std::array<uint8_t, 6> router_mac = get_router_mac();
    if (ip_vrf) {
        get_vr_router_mac(ip_vrf->m_obj_id, router_mac);
    }
    auto            bvi_mac = router_mac.data();
    vpp_ip_route_t  bvi_ip_prefix;

    // Before an ID is taken: install_l3_vxlan_decap_terms would try again
    // on ITEM_ALREADY_EXISTS, and the ID would stay out of use. And before
    // VPP is asked anything, as a retry tries a waiting term again.
    {
        vpp_ip_addr_t src_addr;
        sai_ip_address_t vtep_nc = vtep_ip;

        sai_ip_address_t_to_vpp_ip_addr_t(vtep_nc, src_addr);
        if (decap_any_would_replace_held_key(src_addr, vni, m_vxlan_port)) {
            return SAI_STATUS_FAILURE;
        }
    }

    // A local VTEP already has an interface receive route. A secondary VTEP
    // needs one installed below; both need this decap tunnel because a VNET
    // can have a decap mapper without any encapsulation next hop.
    bool is_local_vtep = false;
    refresh_interfaces_list();
    {
        vpp_ip_addr_t    probe_ip;
        sai_ip_address_t vtep_probe = vtep_ip;
        sai_ip_address_t_to_vpp_ip_addr_t(vtep_probe, probe_ip);
        uint32_t owner_if = 0;
        if (vpp_sw_interface_find_by_ip(&probe_ip, 0, &owner_if) == 0) {
            is_local_vtep = true;
        }
    }

    // Allocate a BD + BVI so the decapped inner packet is L3-routed by a BVI
    // bound to the decap-mapper VRF (mirrors create_vpp_vxlan_decap).
    int bd_id = m_switch_db->dynamic_bd_id_pool.alloc();
    if (bd_id == -1) {
        SWSS_LOG_ERROR("Failed to allocate bridge domain ID for vxlan decap term");
        return SAI_STATUS_FAILURE;
    }

    // The tunnel of a next hop, an L2VNI or another term with the key the
    // term's would have (VPP's IPv4 key has the local address, its IPv6 key
    // does not, and both have the UDP port) makes VPP refuse the term's add,
    // and were that reply lost, the rollback would delete that tunnel by the
    // key. The ID stays out of use, so install_l3_vxlan_decap_terms tries
    // the next one.
    {
        vpp_ip_addr_t src_addr;
        vpp_ip_addr_t placeholder;
        sai_ip_address_t vtep_nc = vtep_ip;
        sai_ip_address_t placeholder_ip;

        sai_ip_address_t_to_vpp_ip_addr_t(vtep_nc, src_addr);
        vxlan_decap_term_set_dst(src_addr, bd_id, placeholder);
        vpp_ip_addr_t_to_sai_ip_address_t(placeholder, placeholder_ip);
        if (vxlan_tunnel_key_held(vtep_ip, placeholder_ip, vni, m_vxlan_port)) {
            SWSS_LOG_ERROR("VXLAN decap term: a tunnel held here has the key of the "
                           "placeholder of ID %d for VNI %u; the ID is not used again",
                           bd_id, vni);
            return SAI_STATUS_ITEM_ALREADY_EXISTS;
        }
    }

    const std::string bvi = "bvi" + std::to_string(bd_id);
    // The bridge domain IDs are shared with create_vpp_vxlan_decap, which
    // has the rules for giving one back. The ID names the term's tunnel too,
    // so it stays out of use while VPP may still have that tunnel.
    auto id_free = std::make_shared<bool>(true);
    txn.onRollback("bridge domain ID " + std::to_string(bd_id), [this, bd_id, bvi, id_free]()
            {
                if (*id_free) {
                    m_switch_db->dynamic_bd_id_pool.free(bd_id);
                } else {
                    SWSS_LOG_ERROR("VPP may still have %s, its bridge domain or its tunnel; "
                                   "the ID is not used again", bvi.c_str());
                }
                return 0;
            });
    td.bd_id = bd_id;
    td.ip_vrf = ip_vrf;
    td.vni = vni;
    td.src_ip = vtep_ip;
    memset(&td.dst_ip, 0, sizeof(td.dst_ip));
    td.dst_ip.addr_family = vtep_ip.addr_family;

    if (txn.run(bvi,
                [&]() { return create_bvi_interface(bvi_mac, bd_id); },
                [bvi, id_free]()
                {
                    int ret = delete_bvi_interface(bvi.c_str());
                    if (ret != 0) {
                        *id_free = false;
                    }
                    refresh_interfaces_list();
                    return ret;
                }) != 0) {
        // VPP refuses an instance it has already, and may have created this
        // one if only its reply was lost
        SWSS_LOG_ERROR("Failed to create bvi interface %s for vxlan decap term", bvi.c_str());
        *id_free = false;
        return SAI_STATUS_FAILURE;
    }
    td.decap_router_mac = router_mac;
    td.has_decap_router_mac = true;
    refresh_interfaces_list();

    if (interface_set_state(bvi.c_str(), true) != 0) {
        SWSS_LOG_ERROR("VXLAN decap term: failed to set BVI %s up for VNI %u",
                       bvi.c_str(), vni);
        return SAI_STATUS_FAILURE;
    }
    if (create_decap_host_path(td, bvi.c_str()) != SAI_STATUS_SUCCESS) {
        SWSS_LOG_WARN("%s has no host path: the switch's own addresses in the VRF of VNI %u are unreachable over the tunnel",
            bvi.c_str(), vni);
    } else if (!td.decap_host_if.empty()) {
        txn.onRollback("host path of " + bvi, [this, bvi, host = td]() mutable
                {
                    remove_decap_host_path(host, bvi.c_str());
                    return 0;
                });
    }
    // VPP creates the bridge domain with the join, and may have done so if
    // only the reply was lost, so the undo goes in first
    txn.onRollback("bridge domain " + std::to_string(bd_id) + " of " + bvi,
                   [bvi, bd_id, id_free]()
                   {
                       int ret = detach_bvi_and_delete_bridge_domain(bvi.c_str(), bd_id);
                       if (ret != 0) {
                           *id_free = false;
                       }
                       return ret;
                   });
    if (set_sw_interface_l2_bridge(bvi.c_str(), bd_id, true, VPP_API_PORT_TYPE_BVI) != 0) {
        SWSS_LOG_ERROR("VXLAN decap term: failed to bridge BVI %s into bd %u for VNI %u",
                       bvi.c_str(), bd_id, vni);
        return SAI_STATUS_FAILURE;
    }
    if (install_decap_bvi_secondary_macs(txn, td, bvi, router_mac) != SAI_STATUS_SUCCESS) {
        return SAI_STATUS_FAILURE;
    }
    // The VRF binding and the addresses go with the BVI, so they need no undo.
    if (set_decap_bvi_table(bvi.c_str(), ip_vrf->m_vrf_id) != 0) {
        SWSS_LOG_ERROR("VXLAN decap term: failed to set VRF %u on BVI %s for VNI %u",
                       ip_vrf->m_vrf_id, bvi.c_str(), vni);
        return SAI_STATUS_FAILURE;
    }

    // Synthetic per-BD addresses L3-enable both families on the BVI so a v4
    // VTEP can still route inner v6 and vice-versa (mirrors decap path).
    uint16_t offset = (uint16_t)((uint16_t)(bd_id - SwitchVpp::dynamic_bd_id_base) + 2);

    bvi_ip_prefix.prefix_len = 32;
    bvi_ip_prefix.prefix_addr.sa_family = AF_INET;
    {
        struct sockaddr_in *sin = &bvi_ip_prefix.prefix_addr.addr.ip4;
        sin->sin_addr.s_addr = htonl(offset);
    }
    if (interface_ip_address_add_del(bvi.c_str(), &bvi_ip_prefix, true) != 0) {
        SWSS_LOG_ERROR("VXLAN decap term: failed to add v4 BVI addr on %s for VNI %u",
                       bvi.c_str(), vni);
        return SAI_STATUS_FAILURE;
    }

    bvi_ip_prefix.prefix_len = 128;
    bvi_ip_prefix.prefix_addr.sa_family = AF_INET6;
    {
        struct sockaddr_in6 *sin6 = &bvi_ip_prefix.prefix_addr.addr.ip6;
        memset(&sin6->sin6_addr, 0, sizeof(struct in6_addr));
        sin6->sin6_addr.s6_addr[14] = (uint8_t)((offset >> 8) & 0xFF);
        sin6->sin6_addr.s6_addr[15] = (uint8_t)(offset & 0xFF);
    }
    if (interface_ip_address_add_del(bvi.c_str(), &bvi_ip_prefix, true) != 0) {
        SWSS_LOG_ERROR("VXLAN decap term: failed to add v6 BVI addr on %s for VNI %u",
                       bvi.c_str(), vni);
        return SAI_STATUS_FAILURE;
    }

    // Create the decap-capable VXLAN tunnel: src = VTEP IP, dst = a
    // placeholder named by the ID. Its add registers the source-independent
    // decap entry (VTEP IP, VNI).
    vpp_vxlan_tunnel_t req;
    memset(&req, 0, sizeof(req));
    td.vxlan_port = m_vxlan_port;
    req.dst_port = td.vxlan_port;
    req.src_port = td.vxlan_port;
    req.instance = ~0;
    req.vni = vni;
    req.decap_next_index = ~0;
    req.decap_any = true;
    sai_ip_address_t vtep_ip_nc = vtep_ip;
    sai_ip_address_t_to_vpp_ip_addr_t(vtep_ip_nc, req.src_address);
    vxlan_decap_term_set_dst(req.src_address, bd_id, req.dst_address);

    // VPP may have created the tunnel if only the reply of the add, or of
    // the delete that undoes it, was lost, so it is deleted by its key once
    // more, after that undo. The key names the ID and no next hop or L2VNI
    // has it; the ID stays out of use if VPP may keep it. What VPP may have
    // made is taken and given back in this request, so the delete notes
    // nothing. A tunnel whose output guard may stay bound is kept.
    auto foreign_tunnel = std::make_shared<bool>(false);
    auto add_may_hold = std::make_shared<bool>(false);
    auto tunnel_undo = std::make_shared<EncapUndoGuard>();
    txn.onRollback("VXLAN decap term tunnel for VNI " + std::to_string(vni),
                   [req, id_free, foreign_tunnel, add_may_hold, tunnel_undo]() mutable
                   {
                       if (*foreign_tunnel || tunnel_undo->keep) {
                           *id_free = false;
                           return 0;
                       }
                       if (!*add_may_hold && !tunnel_undo->delete_failed) {
                           return 0;
                       }
                       uint32_t sw_if_index = ~0u;
                       int ret = vpp_vxlan_tunnel_add_del(&req, 0, &sw_if_index);
                       if (ret == 0 || ret == VPP_VXLAN_NO_SUCH_TUNNEL) {
                           return 0;
                       }
                       *id_free = false;
                       return ret;
                   });
    sai_status_t create_status = create_vpp_vxlan_encap(req, td, /*skip_neighbor=*/true, nullptr,
                                                        nullptr, add_may_hold.get(), tunnel_undo);
    if (create_status == SAI_STATUS_ITEM_ALREADY_EXISTS) {
        // VPP has a tunnel with the placeholder's key that no next hop or
        // L2VNI holds, such as one whose add reply was lost: it is not the
        // term's to delete, and the ID stays out of use while it may be there
        SWSS_LOG_ERROR("VXLAN decap term: VPP has a tunnel with the key of %s for VNI %u",
                       bvi.c_str(), vni);
        *foreign_tunnel = true;
        return SAI_STATUS_ITEM_ALREADY_EXISTS;
    }
    if (create_status != SAI_STATUS_SUCCESS) {
        SWSS_LOG_ERROR("VXLAN decap term: failed to create tunnel for VNI %u", vni);
        return SAI_STATUS_FAILURE;
    }
    const uint32_t tunnel_if_index = td.sw_if_index;
    const std::string tunnel_name = "VXLAN tunnel sw_if " + std::to_string(tunnel_if_index);

    // The term only decapsulates, as on an ASIC. Its BVI can still flood
    // frames (IPv6 ND/MLD, for one) into the BD, and its placeholder dst can
    // resolve through the underlay, so drop everything the BD sends to it.
    {
        uint8_t mask[16] = {0xff};
        uint32_t table_index = ~0u;
        if (vpp_classify_table_create(8, 4 * 1024, 0, 1, ~0u,
                                      0 /* output miss: drop */, mask,
                                      sizeof(mask), &table_index) != 0) {
            SWSS_LOG_ERROR("VXLAN decap term: failed to create output guard for VNI %u", vni);
            return SAI_STATUS_FAILURE;
        }
        txn.onRollback("output guard table " + std::to_string(table_index), [table_index, tunnel_undo]()
                {
                    // not freed under a binding that may stay
                    if (tunnel_undo->keep) {
                        return 0;
                    }
                    return vpp_classify_table_delete(table_index);
                });
        td.l2_output_drop_table_index = table_index;
        const int bind_rv = vpp_classify_set_interface_l2_tables_by_index(
                tunnel_if_index, table_index, table_index,
                table_index, false /* output */);
        // Only a bind that timed out (-99) or ended without its reply
        // (-EAGAIN) may have been applied; one VPP refused, or that was
        // never sent, changed nothing, so its table goes without an unbind.
        // VPP keeps a table bound to a tunnel it keeps, so the ID stays out
        // of use if the unbind fails.
        if (bind_rv == 0 || bind_rv == -99 || bind_rv == -EAGAIN) {
            txn.onRollback("output guard of " + tunnel_name, [tunnel_if_index, id_free, tunnel_undo]()
                    {
                        int ret = vpp_classify_set_interface_l2_tables_by_index(
                            tunnel_if_index, ~0u, ~0u, ~0u, false /* output */);
                        if (ret != 0) {
                            // VPP keeps the table of an interface it deletes
                            // outside a bridge domain, and a later interface
                            // can take its sw_if_index: keep both
                            tunnel_undo->keep = true;
                            *id_free = false;
                        }
                        return ret;
                    });
        }
        if (bind_rv != 0) {
            SWSS_LOG_ERROR("VXLAN decap term: failed (%d) to bind output guard for VNI %u",
                           bind_rv, vni);
            return SAI_STATUS_FAILURE;
        }
    }

    // Bridge the tunnel into the BD so decapped frames reach the BVI.
    if (txn.run("bridge domain " + std::to_string(bd_id) + " of " + tunnel_name,
                [&]() { return set_sw_interface_l2_bridge_by_index(tunnel_if_index, bd_id, true, VPP_API_PORT_TYPE_NORMAL); },
                [tunnel_if_index, bd_id]()
                {
                    return set_sw_interface_l2_bridge_by_index(tunnel_if_index, bd_id, false, VPP_API_PORT_TYPE_NORMAL);
                }) != 0) {
        SWSS_LOG_ERROR("VXLAN decap term: failed to bridge tunnel for VNI %u", vni);
        return SAI_STATUS_FAILURE;
    }

    // A secondary VTEP needs an explicit underlay local-receive route.
    if (!is_local_vtep &&
        txn.run("VRF0 local-receive for VNI " + std::to_string(vni),
                [&]() { return vxlan_secondary_vtep_local_receive(vtep_ip, true) == SAI_STATUS_SUCCESS ? 0 : -1; },
                [this, vtep_ip]()
                {
                    return vxlan_secondary_vtep_local_receive(vtep_ip, false) == SAI_STATUS_SUCCESS ? 0 : -1;
                }) != 0) {
        SWSS_LOG_ERROR("VXLAN decap term: failed to add VRF0 local-receive for VNI %u", vni);
        return SAI_STATUS_FAILURE;
    }
    td.owns_local_receive = !is_local_vtep;

    SWSS_LOG_NOTICE("VXLAN decap term: installed VTEP decap VNI %u bd %u sw_if %u",
                    vni, bd_id, td.sw_if_index);
    tunnel_data = td;
    scope.commit();
    return SAI_STATUS_SUCCESS;
}

/*
 * VPP keeps the L2 output classify tables of an interface it deletes outside
 * a bridge domain, and a later interface can take its sw_if_index. So while
 * the guard may still be bound, the table and the tunnel are both kept: the
 * table is not freed under a binding, and the binding outlives no tunnel.
 */
void
TunnelManager::remove_output_guard_and_tunnel(
        _In_ vpp_vxlan_tunnel_t& req,
        _Inout_ TunnelVPPData& tunnel_data,
        _Out_ bool& tunnel_kept)
{
    SWSS_LOG_ENTER();

    const uint32_t table_index = tunnel_data.l2_output_drop_table_index;

    tunnel_data.l2_output_drop_table_index = ~0u;
    if (table_index != ~0u) {
        if (vpp_classify_set_interface_l2_tables_by_index(
                tunnel_data.sw_if_index, ~0u, ~0u, ~0u, false /* output */) != 0) {
            SWSS_LOG_ERROR("VXLAN decap term: failed to unbind output guard %u from sw_if %u; "
                           "VPP keeps both", table_index, tunnel_data.sw_if_index);
            tunnel_kept = true;
            return;
        }
        vpp_classify_table_delete(table_index);
    }
    tunnel_kept = remove_vpp_vxlan_encap(req, tunnel_data, /*skip_neighbor=*/true) != SAI_STATUS_SUCCESS;
}

sai_status_t
TunnelManager::remove_vxlan_decap_term(_In_ TunnelVPPData& tunnel_data)
{
    SWSS_LOG_ENTER();

    char hw_bvi_ifname[32];

    if (tunnel_data.owns_local_receive) {
        vxlan_secondary_vtep_local_receive(tunnel_data.src_ip, false);
    }

    // Unbridge + delete the decap VXLAN tunnel.
    vpp_vxlan_tunnel_t req;
    memset(&req, 0, sizeof(req));
    // the port the tunnel was created with, which is part of its key
    req.dst_port = tunnel_data.vxlan_port;
    req.src_port = tunnel_data.vxlan_port;
    // for the keys it frees; VPP reads decap_any only on an add
    req.decap_any = true;
    req.instance = ~0;
    req.vni = tunnel_data.vni;
    req.decap_next_index = ~0;
    sai_ip_address_t src_nc = tunnel_data.src_ip;
    sai_ip_address_t_to_vpp_ip_addr_t(src_nc, req.src_address);
    vxlan_decap_term_set_dst(req.src_address, tunnel_data.bd_id, req.dst_address);

    set_sw_interface_l2_bridge_by_index(tunnel_data.sw_if_index, tunnel_data.bd_id,
                                        false, VPP_API_PORT_TYPE_NORMAL);
    // the ID names the tunnel's placeholder, so it stays out of use while
    // VPP may still have the tunnel
    bool tunnel_kept = false;
    remove_output_guard_and_tunnel(req, tunnel_data, tunnel_kept);
    bool gone = !tunnel_kept;

    // Delete the BVI + bridge domain.
    snprintf(hw_bvi_ifname, sizeof(hw_bvi_ifname), "bvi%u", tunnel_data.bd_id);
    m_unbridged_bvis.erase(tunnel_data.bd_id);
    remove_decap_host_path(tunnel_data, hw_bvi_ifname);
    remove_decap_bvi_secondary_macs(tunnel_data, hw_bvi_ifname);
    if (delete_bvi_interface(hw_bvi_ifname) != 0) {
        gone = false;
    }
    refresh_interfaces_list();
    if (vpp_bridge_domain_add_del(tunnel_data.bd_id, false) != 0) {
        gone = false;
    }
    if (gone) {
        m_switch_db->dynamic_bd_id_pool.free(tunnel_data.bd_id);
    } else {
        SWSS_LOG_ERROR("VPP may still have %s, its bridge domain or its tunnel; "
                       "the ID is not used again", hw_bvi_ifname);
    }

    SWSS_LOG_NOTICE("VXLAN decap term: removed VTEP decap VNI %u bd %u",
                    tunnel_data.vni, tunnel_data.bd_id);
    return SAI_STATUS_SUCCESS;
}

TunnelManagerIpIp::TunnelManagerIpIp(SwitchVpp *switch_db) : m_switch_db(switch_db) {}

uint8_t
TunnelManagerIpIp::map_sai_to_vpp_flags(const SaiObject* tunnel_obj)
{
    SWSS_LOG_ENTER();

    uint8_t vpp_flags = 0;
    sai_attribute_t attr;

    // Decap ECN mode
    attr.id = SAI_TUNNEL_ATTR_DECAP_ECN_MODE;
    if (tunnel_obj->get_attr(attr) == SAI_STATUS_SUCCESS) {
        if (attr.value.s32 == SAI_TUNNEL_DECAP_ECN_MODE_COPY_FROM_OUTER) {
            vpp_flags |= 0x10; // TUNNEL_API_ENCAP_DECAP_FLAG_DECAP_COPY_ECN
        }
    }

    // Decap TTL mode (uniform = copy from outer)
    attr.id = SAI_TUNNEL_ATTR_DECAP_TTL_MODE;
    if (tunnel_obj->get_attr(attr) == SAI_STATUS_SUCCESS) {
        if (attr.value.s32 == SAI_TUNNEL_TTL_MODE_UNIFORM_MODEL) {
            vpp_flags |= 0x40; // TUNNEL_API_ENCAP_DECAP_FLAG_ENCAP_COPY_HOP_LIMIT
        }
    }

    // Decap DSCP mode (uniform = copy from outer)
    attr.id = SAI_TUNNEL_ATTR_DECAP_DSCP_MODE;
    if (tunnel_obj->get_attr(attr) == SAI_STATUS_SUCCESS) {
        if (attr.value.s32 == SAI_TUNNEL_DSCP_MODE_UNIFORM_MODEL) {
            vpp_flags |= 0x04; // TUNNEL_API_ENCAP_DECAP_FLAG_ENCAP_COPY_DSCP
        }
    }

    // Encap TTL mode: UNIFORM, the SAI default, copies the inner TTL
    attr.id = SAI_TUNNEL_ATTR_ENCAP_TTL_MODE;
    if (tunnel_obj->get_attr(attr) != SAI_STATUS_SUCCESS ||
        attr.value.s32 == SAI_TUNNEL_TTL_MODE_UNIFORM_MODEL) {
        vpp_flags |= 0x40; // TUNNEL_API_ENCAP_DECAP_FLAG_ENCAP_COPY_HOP_LIMIT
    }

    // Encap DSCP mode (uniform = copy from inner)
    attr.id = SAI_TUNNEL_ATTR_ENCAP_DSCP_MODE;
    if (tunnel_obj->get_attr(attr) == SAI_STATUS_SUCCESS) {
        if (attr.value.s32 == SAI_TUNNEL_DSCP_MODE_UNIFORM_MODEL) {
            vpp_flags |= 0x04; // TUNNEL_API_ENCAP_DECAP_FLAG_ENCAP_COPY_DSCP
        }
    }

    // Encap ECN mode: STANDARD, the SAI default, copies the inner ECN (RFC 6040 4.1)
    attr.id = SAI_TUNNEL_ATTR_ENCAP_ECN_MODE;
    if (tunnel_obj->get_attr(attr) != SAI_STATUS_SUCCESS ||
        attr.value.s32 == SAI_TUNNEL_ENCAP_ECN_MODE_STANDARD) {
        vpp_flags |= 0x08; // TUNNEL_API_ENCAP_DECAP_FLAG_ENCAP_COPY_ECN
    }

    return vpp_flags;
}

uint32_t TunnelManagerIpIp::resolve_vrf_id(_In_ sai_object_id_t vr_oid)
{
    SWSS_LOG_ENTER();

    if (vr_oid == SAI_NULL_OBJECT_ID) {
        return 0;
    }
    auto vrf = m_switch_db->vpp_get_ip_vrf(vr_oid);
    if (vrf) {
        SWSS_LOG_INFO("IpIp: VR %s -> VRF %u",
                      sai_serialize_object_id(vr_oid).c_str(), vrf->m_vrf_id);
        return vrf->m_vrf_id;
    }
    SWSS_LOG_WARN("IpIp: vr %s not found, using default vrf",
                  sai_serialize_object_id(vr_oid).c_str());
    return 0;
}

uint32_t TunnelManagerIpIp::resolve_vrf_from_rif(_In_ sai_object_id_t rif_oid)
{
    SWSS_LOG_ENTER();

    auto rif_obj = m_switch_db->get_sai_object(SAI_OBJECT_TYPE_ROUTER_INTERFACE,
                                               sai_serialize_object_id(rif_oid));
    if (rif_obj) {
        sai_attribute_t rif_attr;
        rif_attr.id = SAI_ROUTER_INTERFACE_ATTR_VIRTUAL_ROUTER_ID;
        if (rif_obj->get_attr(rif_attr) == SAI_STATUS_SUCCESS) {
            return resolve_vrf_id(rif_attr.value.oid);
        }
    }
    SWSS_LOG_WARN("IpIp: could not resolve vrf from rif %s",
                  sai_serialize_object_id(rif_oid).c_str());
    return 0;
}

/*
 * Shared helpers for IPIP tunnel create/remove.
 *
 * create_ipip_vpp_tunnel:
 *   1. vpp_ipip_tunnel_add
 *   2. refresh_interfaces_list + interface_set_state UP
 *   3. set_interface_vrf (overlay VRF assignment)
 *   4. vpp_sw_interface_find_by_ip + sw_interface_set_unnumbered
 *   Cleans up (deletes tunnel) on partial failure.
 *
 * remove_ipip_vpp_tunnel:
 *   1. interface_set_state DOWN
 *   2. vpp_ipip_tunnel_del
 *
 * Both use a refcount map keyed by {src, dst, mode} to avoid creating
 * duplicate VPP tunnels when both decap (tunnel_term) and encap (nexthop)
 * paths request the same tunnel (e.g. MuxTunnel0 P2P).
 */

bool TunnelManagerIpIp::IpIpTunnelKey::operator==(const IpIpTunnelKey &o) const
{
    SWSS_LOG_ENTER();

    return (mode == o.mode &&
            sai_ip_address_equal(src, o.src) &&
            sai_ip_address_equal(dst, o.dst));
}

std::size_t TunnelManagerIpIp::IpIpTunnelKeyHash::operator()(const IpIpTunnelKey &k) const
{
    SWSS_LOG_ENTER();

    std::size_t h = std::hash<uint8_t>()(k.mode);
    uint64_t tmp;
    if (k.src.addr_family == SAI_IP_ADDR_FAMILY_IPV4) {
        h ^= std::hash<uint32_t>()(k.src.addr.ip4) << 1;
    }
    else {
        memcpy(&tmp, k.src.addr.ip6, sizeof(tmp));
        h ^= std::hash<uint64_t>()(tmp) << 1;
    }
    if (k.dst.addr_family == SAI_IP_ADDR_FAMILY_IPV4) {
        h ^= std::hash<uint32_t>()(k.dst.addr.ip4) << 2;
    }
    else {
        memcpy(&tmp, k.dst.addr.ip6, sizeof(tmp));
        h ^= std::hash<uint64_t>()(tmp) << 2;
    }
    return h;
}

sai_status_t TunnelManagerIpIp::create_ipip_vpp_tunnel(
    _Inout_ vpp_ipip_tunnel_t &req,
    _In_ uint32_t vrf_id,
    _Out_ uint32_t &sw_if_index,
    _In_ bool unnumbered)
{
    SWSS_LOG_ENTER();

    sw_if_index = 0;

    // Check if a VPP tunnel with the same {src, dst, mode} already exists
    IpIpTunnelKey key;
    memset(&key, 0, sizeof(key));
    vpp_ip_addr_t_to_sai_ip_address_t(req.src_address, key.src);
    vpp_ip_addr_t_to_sai_ip_address_t(req.dst_address, key.dst);
    key.mode = req.mode;

    auto ref_it = m_ipip_tunnel_refcount.find(key);
    if (ref_it != m_ipip_tunnel_refcount.end()) {
        // Tunnel already exists
        ref_it->second.refcount++;
        sw_if_index = ref_it->second.sw_if_index;
        SWSS_LOG_NOTICE("IpIp: reusing existing vpp ipip tunnel sw_if=%u (refcount=%u)",
                        sw_if_index, ref_it->second.refcount);
        return SAI_STATUS_SUCCESS;
    }

    // Create the IPIP tunnel
    int ret = vpp_ipip_tunnel_add(&req, &sw_if_index);
    if (ret < 0) {
        SWSS_LOG_ERROR("IpIp: vpp_ipip_tunnel_add failed: ret=%d", ret);
        return SAI_STATUS_FAILURE;
    }

    // Set the tunnel interface up
    refresh_interfaces_list();
    const char *ifname = vpp_get_swif_name(sw_if_index);
    if (!ifname) {
        SWSS_LOG_ERROR("IpIp: could not get interface name for sw_if_index=%u", sw_if_index);
        return SAI_STATUS_FAILURE;
    }

    ret = interface_set_state(ifname, true);
    if (ret < 0) {
        SWSS_LOG_ERROR("IpIp: failed to set interface up for %s ret=%d", ifname, ret);
        return SAI_STATUS_FAILURE;
    }
    SWSS_LOG_NOTICE("IpIp: tunnel %s (sw_if=%u) set UP", ifname, sw_if_index);

    // Assign the tunnel interface to the overlay vrf
    bool is_ipv6 = (req.src_address.sa_family == AF_INET6);
    ret = set_interface_vrf(ifname, 0, vrf_id, is_ipv6);
    if (ret < 0) {
        SWSS_LOG_ERROR("IpIp: failed to set interface vrf for %s vrf=%u is_ipv6=%d ret=%d",
                       ifname, vrf_id, is_ipv6, ret);
        return SAI_STATUS_FAILURE;
    }

    // Set unnumbered — borrow IP from the interface that owns req.src_address
    uint32_t owner_sw_if_index = 0;
    if (unnumbered && vpp_sw_interface_find_by_ip(&req.src_address, vrf_id, &owner_sw_if_index) == 0) {
        ret = sw_interface_set_unnumbered(sw_if_index, owner_sw_if_index, true);
        if (ret < 0) {
            SWSS_LOG_ERROR("IpIp: failed to set interface unnumbered sw_if=%u use sw_if=%u ret=%d",
                           sw_if_index, owner_sw_if_index, ret);
            return SAI_STATUS_FAILURE;
        } else {
            const char *owner_ifname = vpp_get_swif_name(owner_sw_if_index);
            SWSS_LOG_NOTICE("IpIp: sw_if=%u set unnumbered using %s (sw_if=%u)",
                            sw_if_index, owner_ifname ? owner_ifname : "?", owner_sw_if_index);
        }
    }
    else if (unnumbered) {
        char ip_str[INET6_ADDRSTRLEN];
        vpp_ip_addr_t_to_string(&req.src_address, ip_str, sizeof(ip_str));
        SWSS_LOG_WARN("IpIp: no interface found for IP %s in vrf %u yet, deferring unnumbered for sw_if=%u",
                      ip_str, vrf_id, sw_if_index);
        PendingUnnumbered pending;
        pending.sw_if_index = sw_if_index;
        pending.src_address = req.src_address;
        pending.vrf_id = vrf_id;
        m_pending_unnumbered.emplace(std::string(ip_str), pending);
    }

    IpIpTunnelRef ref_data;
    ref_data.sw_if_index = sw_if_index;
    ref_data.refcount = 1;
    ref_data.flags = req.flags;
    ref_data.vrf_id = vrf_id;
    m_ipip_tunnel_refcount[key] = ref_data;

    return SAI_STATUS_SUCCESS;
}

sai_status_t TunnelManagerIpIp::remove_ipip_vpp_tunnel(_In_ uint32_t sw_if_index)
{
    SWSS_LOG_ENTER();

    auto it = std::find_if(m_ipip_tunnel_refcount.begin(), m_ipip_tunnel_refcount.end(),
                           [sw_if_index](const auto &entry)
                           { return entry.second.sw_if_index == sw_if_index; });
    if (it != m_ipip_tunnel_refcount.end() && it->second.refcount > 1) {
        it->second.refcount--;
        SWSS_LOG_NOTICE("IpIp: tunnel sw_if=%u still in use (refcount=%u), skipping delete",
                        sw_if_index, it->second.refcount);
        return SAI_STATUS_SUCCESS;
    }

    const char *ifname = vpp_get_swif_name(sw_if_index);
    if (ifname) {
        interface_set_state(ifname, false);
    }

    int ret = vpp_ipip_tunnel_del(sw_if_index);
    if (ret < 0) {
        SWSS_LOG_ERROR("IpIp: vpp_ipip_tunnel_del failed for sw_if=%u: ret=%d", sw_if_index, ret);
        // The tunnel stays with its last user: bring it back up, and keep its
        // reference, pending unnumbered setup, loopback packet action and
        // encap TTL
        if (ifname) {
            interface_set_state(ifname, true);
        }
        return SAI_STATUS_FAILURE;
    }

    if (it != m_ipip_tunnel_refcount.end()) {
        m_ipip_tunnel_refcount.erase(it);
    }

    // Remove any pending unnumbered entries for this tunnel
    for (auto pending_it = m_pending_unnumbered.begin(); pending_it != m_pending_unnumbered.end(); ) {
        if (pending_it->second.sw_if_index == sw_if_index) {
            pending_it = m_pending_unnumbered.erase(pending_it);
        } else {
            ++pending_it;
        }
    }

    // VPP resets the loopback packet action and encap TTL of the tunnel it deletes
    m_ipip_loopback_drop.erase(sw_if_index);
    m_ipip_encap_ttl.erase(sw_if_index);

    return SAI_STATUS_SUCCESS;
}

void TunnelManagerIpIp::retry_pending_unnumbered(_In_ const vpp_ip_addr_t &rif_ip)
{
    SWSS_LOG_ENTER();

    if (m_pending_unnumbered.empty()) {
        return;
    }

    vpp_ip_addr_t *rif_ip_ptr = const_cast<vpp_ip_addr_t *>(&rif_ip);

    char ip_str[INET6_ADDRSTRLEN];
    vpp_ip_addr_t_to_string(rif_ip_ptr, ip_str, sizeof(ip_str));

    auto range = m_pending_unnumbered.equal_range(std::string(ip_str));
    if (range.first == range.second) {
        return;
    }

    SWSS_LOG_NOTICE("IpIp: retrying %zu pending unnumbered for IP %s",
                    (size_t)std::distance(range.first, range.second), ip_str);

    // Find the owner interface for this IP
    uint32_t owner_sw_if_index = 0;
    if (vpp_sw_interface_find_by_ip(rif_ip_ptr, range.first->second.vrf_id, &owner_sw_if_index) != 0) {
        SWSS_LOG_WARN("IpIp: still no owner interface for IP %s", ip_str);
        return;
    }

    const char *owner_ifname = vpp_get_swif_name(owner_sw_if_index);
    for (auto it = range.first; it != range.second; ) {
        int ret = sw_interface_set_unnumbered(it->second.sw_if_index, owner_sw_if_index, true);
        if (ret < 0) {
            SWSS_LOG_ERROR("IpIp: deferred unnumbered failed sw_if=%u use sw_if=%u ret=%d",
                           it->second.sw_if_index, owner_sw_if_index, ret);
            ++it;
            continue;
        }
        SWSS_LOG_NOTICE("IpIp: deferred unnumbered succeeded sw_if=%u using %s (sw_if=%u)",
                        it->second.sw_if_index, owner_ifname ? owner_ifname : "?", owner_sw_if_index);
        it = m_pending_unnumbered.erase(it);
    }
}

sai_status_t TunnelManagerIpIp::create_ipip_tunnel_term(
    _In_ const std::string &serializedObjectId,
    _In_ sai_object_id_t switch_id,
    _In_ uint32_t attr_count,
    _In_ const sai_attribute_t *attr_list)
{
    SWSS_LOG_ENTER();

    sai_object_id_t term_oid;
    sai_deserialize_object_id(serializedObjectId, term_oid);

    // Parse attributes from the tunnel term table entry
    sai_ip_address_t dst_ip;   // our local IP (packet destination = tunnel src)
    sai_ip_address_t src_ip;   // remote peer IP (packet source = tunnel dst)
    sai_object_id_t tunnel_oid = SAI_NULL_OBJECT_ID;
    sai_object_id_t vr_oid = SAI_NULL_OBJECT_ID;
    int32_t term_type = SAI_TUNNEL_TERM_TABLE_ENTRY_TYPE_P2MP;
    bool has_src_ip = false;
    bool has_dst_ip = false;
    sai_ip_address_t dst_mask; // MP2MP only
    sai_ip_address_t src_mask;
    bool has_dst_mask = false;
    bool has_src_mask = false;

    memset(&dst_ip, 0, sizeof(dst_ip));
    memset(&src_ip, 0, sizeof(src_ip));
    memset(&dst_mask, 0, sizeof(dst_mask));
    memset(&src_mask, 0, sizeof(src_mask));

    for (uint32_t i = 0; i < attr_count; i++) {
        switch (attr_list[i].id) {
            case SAI_TUNNEL_TERM_TABLE_ENTRY_ATTR_DST_IP:
                dst_ip = attr_list[i].value.ipaddr;
                has_dst_ip = true;
                break;
            case SAI_TUNNEL_TERM_TABLE_ENTRY_ATTR_SRC_IP:
                src_ip = attr_list[i].value.ipaddr;
                has_src_ip = true;
                break;
            case SAI_TUNNEL_TERM_TABLE_ENTRY_ATTR_DST_IP_MASK:
                dst_mask = attr_list[i].value.ipaddr;
                has_dst_mask = true;
                break;
            case SAI_TUNNEL_TERM_TABLE_ENTRY_ATTR_SRC_IP_MASK:
                src_mask = attr_list[i].value.ipaddr;
                has_src_mask = true;
                break;
            case SAI_TUNNEL_TERM_TABLE_ENTRY_ATTR_ACTION_TUNNEL_ID:
                tunnel_oid = attr_list[i].value.oid;
                break;
            case SAI_TUNNEL_TERM_TABLE_ENTRY_ATTR_TYPE:
                term_type = attr_list[i].value.s32;
                break;
            case SAI_TUNNEL_TERM_TABLE_ENTRY_ATTR_VR_ID:
                vr_oid = attr_list[i].value.oid;
                break;
            default:
                break;
        }
    }

    if (tunnel_oid == SAI_NULL_OBJECT_ID) {
        SWSS_LOG_ERROR("IpIp: missing tunnel id in tunnel term %s", serializedObjectId.c_str());
        return SAI_STATUS_MANDATORY_ATTRIBUTE_MISSING;
    }

    // Look up the referenced tunnel object from SaiObjectDB to read TTL/DSCP/ECN modes
    auto tunnel_db_obj = m_switch_db->get_sai_object(SAI_OBJECT_TYPE_TUNNEL,
                                                     sai_serialize_object_id(tunnel_oid));
    if (!tunnel_db_obj) {
        SWSS_LOG_ERROR("IpIp: tunnel object %s not found in object DB",
                       sai_serialize_object_id(tunnel_oid).c_str());
        return SAI_STATUS_ITEM_NOT_FOUND;
    }

    // Map sai_tunnel_term_table_entry_type_t -> VPP IPIP tunnel mode.
    // SAI P2MP term means "one local endpoint decapsulates traffic from many
    // remote peers" -- this is decap-only and maps to VPP's MP2P mode, which
    // (unlike MP / NBMA) does not require per-peer TEIB next-hops.
    uint8_t vpp_mode = IpIpTunnelVPPData::TUNNEL_API_MODE_MP2P;
    switch (term_type) {
        case SAI_TUNNEL_TERM_TABLE_ENTRY_TYPE_P2P:
            vpp_mode = IpIpTunnelVPPData::TUNNEL_API_MODE_P2P;
            break;
        case SAI_TUNNEL_TERM_TABLE_ENTRY_TYPE_P2MP:
            vpp_mode = IpIpTunnelVPPData::TUNNEL_API_MODE_MP2P;
            break;
        case SAI_TUNNEL_TERM_TABLE_ENTRY_TYPE_MP2MP:
        {
            if (!has_dst_ip || !has_dst_mask || !has_src_ip || !has_src_mask) {
                SWSS_LOG_ERROR("IpIp: MP2MP tunnel term %s needs DST_IP, DST_IP_MASK, SRC_IP and SRC_IP_MASK",
                               serializedObjectId.c_str());
                return SAI_STATUS_MANDATORY_ATTRIBUTE_MISSING;
            }
            sai_ip_prefix_t dst;
            sai_ip_prefix_t src;
            if (!sai_ip_prefix_from_mask(dst_ip, dst_mask, dst) ||
                !sai_ip_prefix_from_mask(src_ip, src_mask, src) ||
                dst.addr_family != src.addr_family) {
                SWSS_LOG_ERROR("IpIp: MP2MP tunnel term %s: its addresses and masks are not of one family",
                               serializedObjectId.c_str());
                return SAI_STATUS_INVALID_PARAMETER;
            }
            return create_ipip_subnet_decap_term(term_oid, serializedObjectId, tunnel_oid,
                                                 tunnel_db_obj.get(), vr_oid, dst, src);
        }
        case SAI_TUNNEL_TERM_TABLE_ENTRY_TYPE_MP2P:
        default:
            SWSS_LOG_ERROR("IpIp Tunnel: Unsupported tunnel term type %d", term_type);
            return SAI_STATUS_NOT_SUPPORTED;
    }

    // Map SAI TTL/DSCP/ECN modes to VPP flags
    uint8_t vpp_flags = map_sai_to_vpp_flags(tunnel_db_obj.get());

    // Build VPP IPIP tunnel request
    // SAI term DST_IP = our local IP = VPP tunnel src
    // SAI term SRC_IP = remote peer = VPP tunnel dst (0.0.0.0 for P2MP)
    vpp_ipip_tunnel_t req;
    memset(&req, 0, sizeof(req));
    req.instance = ~0;
    req.mode = vpp_mode;
    req.flags = vpp_flags;
    // ENCAP_INNER_HASH: hash on inner 5-tuple for ECMP for P2P ipip tunnel
    if (vpp_mode == IpIpTunnelVPPData::TUNNEL_API_MODE_P2P) {
        req.flags |= 0x20;
    }

    sai_ip_address_t_to_vpp_ip_addr_t(dst_ip, req.src_address);
    if (has_src_ip && vpp_mode == IpIpTunnelVPPData::TUNNEL_API_MODE_P2P) {
        sai_ip_address_t_to_vpp_ip_addr_t(src_ip, req.dst_address);
    } else {
        // MP2P (P2MP-style decap): dst = 0.0.0.0 (already zeroed)
        req.dst_address.sa_family = dst_ip.addr_family == SAI_IP_ADDR_FAMILY_IPV4 ? AF_INET : AF_INET6;
    }

    // Resolve overlay VRF for the tunnel interface
    uint32_t overlay_vrf_id = resolve_vrf_id(vr_oid);

    // Create tunnel, assign VRF, bring up, set unnumbered
    uint32_t sw_if_index = 0;
    sai_status_t status = create_ipip_vpp_tunnel(req, overlay_vrf_id, sw_if_index);
    if (status != SAI_STATUS_SUCCESS) {
        SWSS_LOG_ERROR("IpIp: vpp ipip tunnel creation failed for term %s",
                       serializedObjectId.c_str());
        return status;
    }

    // Bookkeeping
    IpIpTunnelVPPData data;
    data.sw_if_index = sw_if_index;
    data.src_ip = dst_ip;        // local endpoint
    data.dst_ip = src_ip;        // remote endpoint
    data.mode = static_cast<IpIpTunnelVPPData::tunnel_mode>(vpp_mode);
    data.flags = vpp_flags;
    data.tunnel_oid = tunnel_oid;
    data.vrf_id = overlay_vrf_id;
    m_ipip_term_map[term_oid] = data;

    if (has_subnet_decap_terms()) {
        auto &txn = VppTransaction::current();
        txn.onRollback("tunnel of " + serializedObjectId,
                       [this, sw_if_index]() { return static_cast<int>(remove_ipip_vpp_tunnel(sw_if_index)); });
        txn.onRollback("bookkeeping of " + serializedObjectId,
                       [this, term_oid]() { m_ipip_term_map.erase(term_oid); return 0; });
        for (const auto &term : m_ipip_term_map) {
            if (term.second.is_subnet_decap) {
                CHECK_STATUS_QUIET(add_subnet_decap_overlap(term_oid, data, term.first, term.second));
            }
        }
    }

    SWSS_LOG_NOTICE("IpIp: created tunnel term %s: sw_if=%u mode=%s",
                    serializedObjectId.c_str(), sw_if_index,
                    vpp_mode == IpIpTunnelVPPData::TUNNEL_API_MODE_P2P ? "P2P" : "MP2P");

    return SAI_STATUS_SUCCESS;
}

sai_status_t TunnelManagerIpIp::remove_ipip_tunnel_term(
    _In_ const std::string &serializedObjectId)
{
    SWSS_LOG_ENTER();

    sai_object_id_t term_oid;
    sai_deserialize_object_id(serializedObjectId, term_oid);

    auto it = m_ipip_term_map.find(term_oid);
    if (it == m_ipip_term_map.end()) {
        SWSS_LOG_WARN("IPIP: tunnel term %s not found in map, skipping",
                        serializedObjectId.c_str());
        return SAI_STATUS_SUCCESS;
    }

    // An overlap entry goes before the terms and tunnel it is made of
    CHECK_STATUS_QUIET(remove_subnet_decap_overlaps(term_oid));

    if (it->second.is_subnet_decap) {
        CHECK_STATUS_QUIET(remove_ipip_subnet_decap_term(serializedObjectId, it->second));
        m_ipip_term_map.erase(it);
        return SAI_STATUS_SUCCESS;
    }

    uint32_t sw_if_index = it->second.sw_if_index;
    sai_status_t status = remove_ipip_vpp_tunnel(sw_if_index);
    if (status != SAI_STATUS_SUCCESS) {
        SWSS_LOG_ERROR("IpIp: remove_ipip_vpp_tunnel failed for term %s sw_if=%u",
                        serializedObjectId.c_str(), sw_if_index);
        return status;
    }

    SWSS_LOG_NOTICE("IpIp: removed IPIP tunnel term %s (sw_if=%u)",
                    serializedObjectId.c_str(), sw_if_index);

    m_ipip_term_map.erase(it);

    return SAI_STATUS_SUCCESS;
}

sai_status_t TunnelManagerIpIp::create_ipip_subnet_decap_term(
    _In_ sai_object_id_t term_oid,
    _In_ const std::string &serializedObjectId,
    _In_ sai_object_id_t tunnel_oid,
    _In_ const SaiObject *tunnel_obj,
    _In_ sai_object_id_t vr_oid,
    _In_ const sai_ip_prefix_t &dst,
    _In_ const sai_ip_prefix_t &src)
{
    SWSS_LOG_ENTER();

    if (!vpp_sonic_ext_subnet_decap_supported()) {
        SWSS_LOG_ERROR("IpIp: MP2MP tunnel term %s not supported: VPP has no sonic_ext subnet decap API",
                       serializedObjectId.c_str());
        return SAI_STATUS_NOT_SUPPORTED;
    }
    // VPP ignores the entries while the feature is off
    bool enabled = false;
    CHECK_STATUS_QUIET(sonicExtFeatureEnabled("subnet-decap", enabled));
    if (!enabled) {
        SWSS_LOG_ERROR("IpIp: MP2MP tunnel term %s not supported: sonic-ext subnet-decap is disabled",
                       serializedObjectId.c_str());
        return SAI_STATUS_NOT_SUPPORTED;
    }

    uint32_t vrf_id = resolve_vrf_id(vr_oid);
    bool is_ipv6 = dst.addr_family == SAI_IP_ADDR_FAMILY_IPV6;
    // Of the tunnel's flags, a decap takes only the ECN copy
    uint8_t flags = map_sai_to_vpp_flags(tunnel_obj) & 0x10; // TUNNEL_API_ENCAP_DECAP_FLAG_DECAP_COPY_ECN

    // The shared decap tunnel of the family sends nothing: its destination
    // is the MP2P wildcard. VPP rejects a source equal to the destination,
    // so the source is 0.0.0.1 or ::1, never a local destination of a packet
    // nor a P2MP term's address: ipip-input never matches the tunnel.
    vpp_ipip_tunnel_t req;
    memset(&req, 0, sizeof(req));
    req.instance = ~0;
    req.mode = IpIpTunnelVPPData::TUNNEL_API_MODE_MP2P;
    req.src_address.sa_family = is_ipv6 ? AF_INET6 : AF_INET;
    req.dst_address.sa_family = req.src_address.sa_family;
    if (is_ipv6) {
        req.src_address.addr.ip6.sin6_addr.s6_addr[15] = 1;
    } else {
        req.src_address.addr.ip4.sin_addr.s_addr = htonl(1);
    }

    IpIpTunnelKey key;
    memset(&key, 0, sizeof(key));
    vpp_ip_addr_t_to_sai_ip_address_t(req.src_address, key.src);
    vpp_ip_addr_t_to_sai_ip_address_t(req.dst_address, key.dst);
    key.mode = req.mode;
    auto ref_it = m_ipip_tunnel_refcount.find(key);
    if (ref_it != m_ipip_tunnel_refcount.end() && ref_it->second.vrf_id != vrf_id) {
        SWSS_LOG_ERROR("IpIp: MP2MP tunnel term %s in vrf %u not supported: the decap tunnel sw_if=%u is in vrf %u",
                       serializedObjectId.c_str(), vrf_id, ref_it->second.sw_if_index, ref_it->second.vrf_id);
        return SAI_STATUS_NOT_SUPPORTED;
    }
    bool is_new = ref_it == m_ipip_tunnel_refcount.end();

    auto &txn = VppTransaction::current();

    uint32_t sw_if_index = 0;
    CHECK_STATUS_QUIET(create_ipip_vpp_tunnel(req, vrf_id, sw_if_index, false));
    txn.onRollback("decap tunnel of " + serializedObjectId,
                   [this, sw_if_index]() { return static_cast<int>(remove_ipip_vpp_tunnel(sw_if_index)); });

    // The inner packet may be of the other family, routed in the same VRF
    if (is_new && vrf_id != 0) {
        const char *ifname = vpp_get_swif_name(sw_if_index);
        if (!ifname || set_interface_vrf(ifname, 0, vrf_id, !is_ipv6) < 0) {
            SWSS_LOG_ERROR("IpIp: failed to set the %s vrf %u of decap tunnel sw_if=%u",
                           is_ipv6 ? "IPv4" : "IPv6", vrf_id, sw_if_index);
            return SAI_STATUS_FAILURE;
        }
    }

    vpp_ip_addr_t dst_addr;
    vpp_ip_addr_t src_addr;
    sai_ip_prefix_to_vpp_ip_addr(dst, dst_addr);
    sai_ip_prefix_to_vpp_ip_addr(src, src_addr);
    uint8_t dst_len = sai_ip_prefix_len(dst);
    uint8_t src_len = sai_ip_prefix_len(src);

    int ret = txn.run("subnet decap entry of " + serializedObjectId,
        [&]() {
            return vpp_sonic_ext_subnet_decap_add_del(true, vrf_id, &dst_addr, dst_len,
                                                      &src_addr, src_len, sw_if_index, flags);
        },
        [vrf_id, dst_addr, dst_len, src_addr, src_len, sw_if_index, flags]() mutable {
            return vpp_sonic_ext_subnet_decap_add_del(false, vrf_id, &dst_addr, dst_len,
                                                      &src_addr, src_len, sw_if_index, flags);
        });
    if (ret != 0) {
        SWSS_LOG_ERROR("IpIp: subnet decap entry of MP2MP tunnel term %s failed: ret=%d",
                       serializedObjectId.c_str(), ret);
        return SAI_STATUS_FAILURE;
    }

    IpIpTunnelVPPData data;
    data.sw_if_index = sw_if_index;
    data.mode = IpIpTunnelVPPData::TUNNEL_API_MODE_MP2P;
    data.flags = flags;
    data.tunnel_oid = tunnel_oid;
    data.vrf_id = vrf_id;
    data.is_subnet_decap = true;
    data.subnet_dst = dst_addr;
    data.subnet_dst_len = dst_len;
    data.subnet_src = src_addr;
    data.subnet_src_len = src_len;
    m_ipip_term_map[term_oid] = data;
    txn.onRollback("bookkeeping of " + serializedObjectId,
                   [this, term_oid]() { m_ipip_term_map.erase(term_oid); return 0; });

    for (const auto &term : m_ipip_term_map) {
        if (!term.second.is_subnet_decap) {
            CHECK_STATUS_QUIET(add_subnet_decap_overlap(term.first, term.second, term_oid, data));
        }
    }

    char dst_str[INET6_ADDRSTRLEN], src_str[INET6_ADDRSTRLEN];
    vpp_ip_addr_t_to_string(&dst_addr, dst_str, sizeof(dst_str));
    vpp_ip_addr_t_to_string(&src_addr, src_str, sizeof(src_str));
    SWSS_LOG_NOTICE("IpIp: created MP2MP tunnel term %s: dst %s/%u src %s/%u vrf %u decap sw_if=%u flags 0x%x",
                    serializedObjectId.c_str(), dst_str, dst_len, src_str, src_len, vrf_id,
                    sw_if_index, flags);

    return SAI_STATUS_SUCCESS;
}

sai_status_t TunnelManagerIpIp::remove_ipip_subnet_decap_term(
    _In_ const std::string &serializedObjectId,
    _In_ const IpIpTunnelVPPData &data)
{
    SWSS_LOG_ENTER();

    vpp_ip_addr_t dst_addr = data.subnet_dst;
    vpp_ip_addr_t src_addr = data.subnet_src;
    uint32_t vrf_id = data.vrf_id;
    uint8_t dst_len = data.subnet_dst_len;
    uint8_t src_len = data.subnet_src_len;
    uint32_t sw_if_index = data.sw_if_index;
    uint8_t flags = data.flags;

    int ret = VppTransaction::current().run("subnet decap entry of " + serializedObjectId,
        [&]() {
            return vpp_sonic_ext_subnet_decap_add_del(false, vrf_id, &dst_addr, dst_len,
                                                      &src_addr, src_len, sw_if_index, flags);
        },
        [vrf_id, dst_addr, dst_len, src_addr, src_len, sw_if_index, flags]() mutable {
            return vpp_sonic_ext_subnet_decap_add_del(true, vrf_id, &dst_addr, dst_len,
                                                      &src_addr, src_len, sw_if_index, flags);
        });
    if (ret != 0) {
        SWSS_LOG_ERROR("IpIp: removing the subnet decap entry of MP2MP tunnel term %s failed: ret=%d",
                       serializedObjectId.c_str(), ret);
        return SAI_STATUS_FAILURE;
    }

    sai_status_t status = remove_ipip_vpp_tunnel(sw_if_index);
    if (status != SAI_STATUS_SUCCESS) {
        SWSS_LOG_ERROR("IpIp: remove_ipip_vpp_tunnel failed for MP2MP term %s sw_if=%u",
                       serializedObjectId.c_str(), sw_if_index);
        return status;
    }

    SWSS_LOG_NOTICE("IpIp: removed MP2MP tunnel term %s (decap sw_if=%u)",
                    serializedObjectId.c_str(), sw_if_index);
    return SAI_STATUS_SUCCESS;
}

sai_status_t TunnelManagerIpIp::add_subnet_decap_overlap(
    _In_ sai_object_id_t exact_oid,
    _In_ const IpIpTunnelVPPData &exact,
    _In_ sai_object_id_t mp2mp_oid,
    _In_ const IpIpTunnelVPPData &mp2mp)
{
    SWSS_LOG_ENTER();

    if (exact.vrf_id != mp2mp.vrf_id) {
        return SAI_STATUS_SUCCESS;
    }
    sai_ip_address_t local_ip = exact.src_ip;
    SubnetDecapOverlap overlap;
    memset(&overlap, 0, sizeof(overlap));
    sai_ip_address_t_to_vpp_ip_addr_t(local_ip, overlap.dst);
    if (!vpp_ip_addr_in_prefix(overlap.dst, mp2mp.subnet_dst, mp2mp.subnet_dst_len)) {
        return SAI_STATUS_SUCCESS;
    }
    uint8_t host_len = overlap.dst.sa_family == AF_INET6 ? 128 : 32;
    overlap.vrf_id = exact.vrf_id;
    overlap.dst_len = host_len;
    if (exact.mode == IpIpTunnelVPPData::TUNNEL_API_MODE_P2P) {
        sai_ip_address_t peer_ip = exact.dst_ip;
        sai_ip_address_t_to_vpp_ip_addr_t(peer_ip, overlap.src);
        if (!vpp_ip_addr_in_prefix(overlap.src, mp2mp.subnet_src, mp2mp.subnet_src_len)) {
            return SAI_STATUS_SUCCESS;
        }
        overlap.src_len = host_len;
    } else {
        overlap.src = mp2mp.subnet_src;
        overlap.src_len = mp2mp.subnet_src_len;
    }
    overlap.sw_if_index = exact.sw_if_index;
    overlap.flags = exact.flags & 0x10; // TUNNEL_API_ENCAP_DECAP_FLAG_DECAP_COPY_ECN

    char dst_str[INET6_ADDRSTRLEN], src_str[INET6_ADDRSTRLEN];
    vpp_ip_addr_t_to_string(&overlap.dst, dst_str, sizeof(dst_str));
    vpp_ip_addr_t_to_string(&overlap.src, src_str, sizeof(src_str));
    std::string key = std::to_string(overlap.vrf_id) + " " + dst_str + "/" + std::to_string(overlap.dst_len) +
                      " " + src_str + "/" + std::to_string(overlap.src_len);

    auto &txn = VppTransaction::current();
    if (m_subnet_decap_overlaps.find(key) == m_subnet_decap_overlaps.end()) {
        int ret = txn.run("subnet decap overlap entry " + key,
            [&]() {
                return vpp_sonic_ext_subnet_decap_add_del(true, overlap.vrf_id, &overlap.dst, overlap.dst_len,
                                                          &overlap.src, overlap.src_len,
                                                          overlap.sw_if_index, overlap.flags);
            },
            [overlap]() mutable {
                return vpp_sonic_ext_subnet_decap_add_del(false, overlap.vrf_id, &overlap.dst, overlap.dst_len,
                                                          &overlap.src, overlap.src_len,
                                                          overlap.sw_if_index, overlap.flags);
            });
        if (ret != 0) {
            SWSS_LOG_ERROR("IpIp: subnet decap overlap entry %s on sw_if=%u failed: ret=%d",
                           key.c_str(), overlap.sw_if_index, ret);
            return SAI_STATUS_FAILURE;
        }
        m_subnet_decap_overlaps[key] = overlap;
        SWSS_LOG_NOTICE("IpIp: added subnet decap overlap entry %s on sw_if=%u",
                        key.c_str(), overlap.sw_if_index);
    }
    m_subnet_decap_overlaps[key].refcount++;
    auto owner = std::make_pair(exact_oid, mp2mp_oid);
    m_subnet_decap_overlap_owners[owner] = key;
    txn.onRollback("bookkeeping of subnet decap overlap entry " + key,
                   [this, owner, key]() {
                       m_subnet_decap_overlap_owners.erase(owner);
                       auto it = m_subnet_decap_overlaps.find(key);
                       if (it != m_subnet_decap_overlaps.end() && --it->second.refcount == 0) {
                           m_subnet_decap_overlaps.erase(it);
                       }
                       return 0;
                   });
    return SAI_STATUS_SUCCESS;
}

sai_status_t TunnelManagerIpIp::remove_subnet_decap_overlaps(_In_ sai_object_id_t term_oid)
{
    SWSS_LOG_ENTER();

    auto &txn = VppTransaction::current();
    auto owner_it = m_subnet_decap_overlap_owners.begin();
    while (owner_it != m_subnet_decap_overlap_owners.end()) {
        if (owner_it->first.first != term_oid && owner_it->first.second != term_oid) {
            owner_it++;
            continue;
        }
        auto owner = owner_it->first;
        std::string key = owner_it->second;
        auto it = m_subnet_decap_overlaps.find(key);
        SubnetDecapOverlap overlap = it->second;
        if (overlap.refcount == 1) {
            int ret = txn.run("subnet decap overlap entry " + key,
                [&]() {
                    return vpp_sonic_ext_subnet_decap_add_del(false, overlap.vrf_id, &overlap.dst, overlap.dst_len,
                                                              &overlap.src, overlap.src_len,
                                                              overlap.sw_if_index, overlap.flags);
                },
                [overlap]() mutable {
                    return vpp_sonic_ext_subnet_decap_add_del(true, overlap.vrf_id, &overlap.dst, overlap.dst_len,
                                                              &overlap.src, overlap.src_len,
                                                              overlap.sw_if_index, overlap.flags);
                });
            if (ret != 0) {
                SWSS_LOG_ERROR("IpIp: removing subnet decap overlap entry %s failed: ret=%d",
                               key.c_str(), ret);
                return SAI_STATUS_FAILURE;
            }
            m_subnet_decap_overlaps.erase(it);
            SWSS_LOG_NOTICE("IpIp: removed subnet decap overlap entry %s", key.c_str());
        } else {
            it->second.refcount--;
        }
        owner_it = m_subnet_decap_overlap_owners.erase(owner_it);
        txn.onRollback("bookkeeping of subnet decap overlap entry " + key,
                       [this, owner, key, overlap]() {
                           m_subnet_decap_overlap_owners[owner] = key;
                           auto overlap_it = m_subnet_decap_overlaps.find(key);
                           if (overlap_it == m_subnet_decap_overlaps.end()) {
                               SubnetDecapOverlap restored = overlap;
                               restored.refcount = 1;
                               m_subnet_decap_overlaps[key] = restored;
                           } else {
                               overlap_it->second.refcount++;
                           }
                           return 0;
                       });
    }
    return SAI_STATUS_SUCCESS;
}

sai_status_t TunnelManagerIpIp::ipip_encap_nexthop_action(
    _In_ const SaiObject *tunnel_nh_obj,
    _In_ const SaiObject *tunnel_obj,
    _In_ Action action)
{
    SWSS_LOG_ENTER();

    sai_object_id_t nh_oid;
    sai_deserialize_object_id(tunnel_nh_obj->get_id(), nh_oid);

    sai_attribute_t attr;

    // Verify the tunnel type is IPINIP
    attr.id = SAI_TUNNEL_ATTR_TYPE;
    CHECK_STATUS_QUIET(tunnel_obj->get_mandatory_attr(attr));
    if (attr.value.s32 != SAI_TUNNEL_TYPE_IPINIP) {
        SWSS_LOG_ERROR("IpIp Encap: tunnel %s type %d is not IPINIP",
                        tunnel_obj->get_id().c_str(), attr.value.s32);
        return SAI_STATUS_NOT_SUPPORTED;
    }

    // Get ENCAP_SRC_IP from the tunnel object (our local endpoint)
    attr.id = SAI_TUNNEL_ATTR_ENCAP_SRC_IP;
    CHECK_STATUS_QUIET(tunnel_obj->get_mandatory_attr(attr));
    sai_ip_address_t src_ip = attr.value.ipaddr;

    // Get the destination IP from the nexthop object (remote peer)
    attr.id = SAI_NEXT_HOP_ATTR_IP;
    CHECK_STATUS_QUIET(tunnel_nh_obj->get_mandatory_attr(attr));
    sai_ip_address_t dst_ip = attr.value.ipaddr;

    // Get the tunnel overlay interface
    attr.id = SAI_TUNNEL_ATTR_OVERLAY_INTERFACE;
    CHECK_STATUS_QUIET(tunnel_obj->get_mandatory_attr(attr));
    sai_object_id_t tunnel_overlay_if_oid = attr.value.oid;

    if (action == Action::CREATE) {
        uint8_t vpp_flags = map_sai_to_vpp_flags(tunnel_obj);

        vpp_ipip_tunnel_t req;
        memset(&req, 0, sizeof(req));
        req.instance = ~0;
        req.mode = IpIpTunnelVPPData::TUNNEL_API_MODE_P2P;
        // ENCAP_INNER_HASH: hash on inner 5-tuple for ECMP for P2P ipip tunnel
        req.flags = vpp_flags | 0x20;

        sai_ip_address_t_to_vpp_ip_addr_t(src_ip, req.src_address);
        sai_ip_address_t_to_vpp_ip_addr_t(dst_ip, req.dst_address);

        uint32_t sw_if_index = 0;
        // Resolve VRF from the overlay RIF's virtual router
        uint32_t vrf_id = resolve_vrf_from_rif(tunnel_overlay_if_oid);
        sai_status_t status = create_ipip_vpp_tunnel(req, vrf_id, sw_if_index);
        if (status != SAI_STATUS_SUCCESS) {
            SWSS_LOG_ERROR("IpIp Encap: create_ipip_vpp_tunnel failed for nexthop %s",
                            tunnel_nh_obj->get_id().c_str());
            return status;
        }

        sai_object_id_t tunnel_oid;
        sai_deserialize_object_id(tunnel_obj->get_id(), tunnel_oid);

        uint8_t encap_ttl = get_encap_ttl(tunnel_oid);
        const char *conflict = nullptr;
        if (has_other_encap_ttl(sw_if_index, tunnel_oid, encap_ttl)) {
            conflict = "has a nexthop of a tunnel with another encap TTL";
        } else if (encap_ttl == 0 &&
                   !(get_vpp_tunnel_flags(sw_if_index) & 0x40)) { // TUNNEL_API_ENCAP_DECAP_FLAG_ENCAP_COPY_HOP_LIMIT
            // VPP takes the flag that copies the inner TTL, the uniform model,
            // when it creates the tunnel: one created for a tunnel in the pipe
            // model keeps the stock outer TTL once its encap nexthops are gone
            conflict = "does not copy the inner TTL, as the uniform model of the nexthop's tunnel needs";
        }
        if (conflict) {
            SWSS_LOG_ERROR("IpIp Encap: nexthop %s not supported: VPP tunnel sw_if=%u %s",
                           tunnel_nh_obj->get_id().c_str(), sw_if_index, conflict);
            // Another SAI object uses the VPP tunnel, so this only drops the
            // reference just taken
            remove_ipip_vpp_tunnel(sw_if_index);
            return SAI_STATUS_NOT_SUPPORTED;
        }

        // Bookkeeping
        IpIpTunnelVPPData data;
        data.sw_if_index = sw_if_index;
        data.src_ip = src_ip;
        data.dst_ip = dst_ip;
        data.mode = IpIpTunnelVPPData::TUNNEL_API_MODE_P2P;
        data.flags = vpp_flags;
        data.vrf_id = vrf_id;
        data.tunnel_oid = tunnel_oid;

        m_ipip_encap_nh_map[nh_oid] = data;

        char src_str[INET6_ADDRSTRLEN], dst_str[INET6_ADDRSTRLEN];
        vpp_ip_addr_t_to_string(&req.src_address, src_str, sizeof(src_str));
        vpp_ip_addr_t_to_string(&req.dst_address, dst_str, sizeof(dst_str));
        SWSS_LOG_NOTICE("IpIp Encap: created P2P tunnel nexthop %s: src=%s dst=%s sw_if=%u",
                        tunnel_nh_obj->get_id().c_str(), src_str, dst_str, sw_if_index);

        // Best effort: if they fail, the tunnel forwards as without the action
        // and with the stock outer TTL
        sync_loopback_action(sw_if_index);
        sync_encap_ttl(sw_if_index);

    } else if (action == Action::DELETE) {
        auto it = m_ipip_encap_nh_map.find(nh_oid);
        if (it == m_ipip_encap_nh_map.end()) {
            SWSS_LOG_WARN("IpIp Encap: ipip tunnel encap nexthop %s not found, skipping",
                          tunnel_nh_obj->get_id().c_str());
            return SAI_STATUS_SUCCESS;
        }

        uint32_t sw_if_index = it->second.sw_if_index;
        sai_status_t status = remove_ipip_vpp_tunnel(sw_if_index);
        if (status != SAI_STATUS_SUCCESS) {
            SWSS_LOG_ERROR("IpIp Encap: remove_ipip_vpp_tunnel failed for nexthop %s sw_if=%u",
                            tunnel_nh_obj->get_id().c_str(), sw_if_index);
            return status;
        }

        SWSS_LOG_NOTICE("IpIp Encap: removed ipip tunnel encap nexthop %s (sw_if=%u)",
                        tunnel_nh_obj->get_id().c_str(), sw_if_index);

        m_ipip_encap_nh_map.erase(it);

        // A VPP tunnel a decap term or another nexthop still uses takes the
        // action and encap TTL of the encap nexthops left on it. Best effort,
        // as on create: the nexthop is removed either way, and as the VPP
        // tunnel keeps its tracked state, its next sync tries again.
        sync_loopback_action(sw_if_index);
        sync_encap_ttl(sw_if_index);
    }

    return SAI_STATUS_SUCCESS;
}

int32_t TunnelManagerIpIp::get_loopback_action(_In_ sai_object_id_t tunnel_oid)
{
    SWSS_LOG_ENTER();

    auto tunnel_obj = m_switch_db->get_sai_object(SAI_OBJECT_TYPE_TUNNEL,
                                                  sai_serialize_object_id(tunnel_oid));

    sai_attribute_t attr;
    attr.id = SAI_TUNNEL_ATTR_LOOPBACK_PACKET_ACTION;

    if (!tunnel_obj || tunnel_obj->get_attr(attr) != SAI_STATUS_SUCCESS) {
        return SAI_PACKET_ACTION_FORWARD;
    }

    return attr.value.s32;
}

sai_status_t TunnelManagerIpIp::sync_loopback_action(_In_ uint32_t sw_if_index)
{
    SWSS_LOG_ENTER();

    bool exists = std::any_of(m_ipip_tunnel_refcount.begin(), m_ipip_tunnel_refcount.end(),
                              [sw_if_index](const auto &entry)
                              { return entry.second.sw_if_index == sw_if_index; });
    if (!exists) {
        return SAI_STATUS_SUCCESS;
    }

    bool drop = std::any_of(m_ipip_encap_nh_map.begin(), m_ipip_encap_nh_map.end(),
                            [this, sw_if_index](const auto &entry)
                            { return entry.second.sw_if_index == sw_if_index &&
                                     get_loopback_action(entry.second.tunnel_oid) == SAI_PACKET_ACTION_DROP; });

    if (drop == (m_ipip_loopback_drop.count(sw_if_index) != 0)) {
        return SAI_STATUS_SUCCESS;
    }

    const char *ifname = vpp_get_swif_name(sw_if_index);
    if (!ifname) {
        SWSS_LOG_ERROR("IpIp: could not get interface name for sw_if_index=%u", sw_if_index);
        return SAI_STATUS_FAILURE;
    }

    sai_status_t status = SwitchVpp::vpp_apply_loopback_action(
        ifname, drop ? SAI_PACKET_ACTION_DROP : SAI_PACKET_ACTION_FORWARD);
    if (status != SAI_STATUS_SUCCESS) {
        SWSS_LOG_WARN("IpIp: loopback packet action %s not applied on %s (sw_if=%u): %s",
                      drop ? "DROP" : "FORWARD", ifname, sw_if_index,
                      sai_serialize_status(status).c_str());
        return status;
    }

    if (drop) {
        m_ipip_loopback_drop.insert(sw_if_index);
    } else {
        m_ipip_loopback_drop.erase(sw_if_index);
    }

    SWSS_LOG_NOTICE("IpIp: loopback packet action %s on %s (sw_if=%u)",
                    drop ? "DROP" : "FORWARD", ifname, sw_if_index);

    return SAI_STATUS_SUCCESS;
}

sai_status_t TunnelManagerIpIp::update_tunnel_loopback_action(_In_ sai_object_id_t tunnel_oid)
{
    SWSS_LOG_ENTER();

    sai_status_t result = SAI_STATUS_SUCCESS;
    for (uint32_t sw_if_index : get_encap_vpp_tunnels(tunnel_oid)) {
        sai_status_t status = sync_loopback_action(sw_if_index);
        if (result == SAI_STATUS_SUCCESS) {
            result = status;
        }
    }

    return result;
}

std::set<uint32_t> TunnelManagerIpIp::get_encap_vpp_tunnels(_In_ sai_object_id_t tunnel_oid) const
{
    SWSS_LOG_ENTER();

    std::set<uint32_t> vpp_tunnels;
    for (const auto &entry : m_ipip_encap_nh_map) {
        if (entry.second.tunnel_oid == tunnel_oid) {
            vpp_tunnels.insert(entry.second.sw_if_index);
        }
    }

    return vpp_tunnels;
}

uint8_t TunnelManagerIpIp::get_encap_ttl(_In_ sai_object_id_t tunnel_oid)
{
    SWSS_LOG_ENTER();

    auto tunnel_obj = m_switch_db->get_sai_object(SAI_OBJECT_TYPE_TUNNEL,
                                                  sai_serialize_object_id(tunnel_oid));
    if (!tunnel_obj) {
        return 0;
    }

    sai_attribute_t attr;
    attr.id = SAI_TUNNEL_ATTR_ENCAP_TTL_MODE;
    if (tunnel_obj->get_attr(attr) != SAI_STATUS_SUCCESS ||
        attr.value.s32 != SAI_TUNNEL_TTL_MODE_PIPE_MODEL) {
        return 0;
    }

    attr.id = SAI_TUNNEL_ATTR_ENCAP_TTL_VAL;
    if (tunnel_obj->get_attr(attr) != SAI_STATUS_SUCCESS) {
        return 255;
    }

    return attr.value.u8;
}

uint8_t TunnelManagerIpIp::get_vpp_tunnel_flags(_In_ uint32_t sw_if_index) const
{
    SWSS_LOG_ENTER();

    auto it = std::find_if(m_ipip_tunnel_refcount.begin(), m_ipip_tunnel_refcount.end(),
                           [sw_if_index](const auto &entry)
                           { return entry.second.sw_if_index == sw_if_index; });

    return it == m_ipip_tunnel_refcount.end() ? 0 : it->second.flags;
}

bool TunnelManagerIpIp::has_other_encap_ttl(
    _In_ uint32_t sw_if_index,
    _In_ sai_object_id_t tunnel_oid,
    _In_ uint8_t ttl)
{
    SWSS_LOG_ENTER();

    return std::any_of(m_ipip_encap_nh_map.begin(), m_ipip_encap_nh_map.end(),
                       [this, sw_if_index, tunnel_oid, ttl](const auto &entry)
                       { return entry.second.sw_if_index == sw_if_index &&
                                entry.second.tunnel_oid != tunnel_oid &&
                                get_encap_ttl(entry.second.tunnel_oid) != ttl; });
}

sai_status_t TunnelManagerIpIp::validate_encap_ttl_val(
    _In_ sai_object_id_t tunnel_oid,
    _In_ uint8_t ttl_val)
{
    SWSS_LOG_ENTER();

    // In the uniform model a tunnel has no encap TTL, whatever the value
    uint8_t ttl = get_encap_ttl(tunnel_oid) == 0 ? 0 : ttl_val;

    for (uint32_t sw_if_index : get_encap_vpp_tunnels(tunnel_oid)) {
        if (has_other_encap_ttl(sw_if_index, tunnel_oid, ttl)) {
            SWSS_LOG_ERROR("IpIp: encap TTL %u of tunnel %s not supported: its VPP tunnel sw_if=%u has a nexthop of a tunnel with another encap TTL",
                           ttl_val, sai_serialize_object_id(tunnel_oid).c_str(), sw_if_index);
            return SAI_STATUS_NOT_SUPPORTED;
        }
    }

    return SAI_STATUS_SUCCESS;
}

sai_status_t TunnelManagerIpIp::sync_encap_ttl(_In_ uint32_t sw_if_index)
{
    SWSS_LOG_ENTER();

    bool exists = std::any_of(m_ipip_tunnel_refcount.begin(), m_ipip_tunnel_refcount.end(),
                              [sw_if_index](const auto &entry)
                              { return entry.second.sw_if_index == sw_if_index; });
    if (!exists) {
        return SAI_STATUS_SUCCESS;
    }

    // The encap nexthops on the VPP tunnel agree on the TTL (has_other_encap_ttl())
    uint8_t ttl = 0;
    for (const auto &entry : m_ipip_encap_nh_map) {
        if (entry.second.sw_if_index == sw_if_index) {
            ttl = get_encap_ttl(entry.second.tunnel_oid);
            break;
        }
    }

    auto applied = m_ipip_encap_ttl.find(sw_if_index);
    if (ttl == (applied == m_ipip_encap_ttl.end() ? 0 : applied->second)) {
        return SAI_STATUS_SUCCESS;
    }

    if (ttl != 0) {
        bool enabled = false;
        CHECK_STATUS(sonicExtFeatureEnabled("tunnel-encap-ttl", enabled));
        if (!enabled) {
            SWSS_LOG_WARN("IpIp: sonic-ext tunnel-encap-ttl is disabled, sw_if=%u keeps the stock outer TTL, not %u",
                          sw_if_index, ttl);
            return SAI_STATUS_SUCCESS;
        }
    }

    int ret = vpp_sonic_ext_tunnel_encap_ttl_set(sw_if_index, ttl);
    if (ret != 0) {
        SWSS_LOG_WARN("IpIp: encap TTL %u not applied on sw_if=%u: ret=%d", ttl, sw_if_index, ret);
        return SAI_STATUS_FAILURE;
    }

    if (ttl != 0) {
        m_ipip_encap_ttl[sw_if_index] = ttl;
        SWSS_LOG_NOTICE("IpIp: encap TTL %u set on sw_if=%u", ttl, sw_if_index);
    } else {
        m_ipip_encap_ttl.erase(sw_if_index);
        SWSS_LOG_NOTICE("IpIp: encap TTL removed from sw_if=%u", sw_if_index);
    }

    return SAI_STATUS_SUCCESS;
}

sai_status_t TunnelManagerIpIp::update_tunnel_encap_ttl(_In_ sai_object_id_t tunnel_oid)
{
    SWSS_LOG_ENTER();

    sai_status_t result = SAI_STATUS_SUCCESS;
    for (uint32_t sw_if_index : get_encap_vpp_tunnels(tunnel_oid)) {
        sai_status_t status = sync_encap_ttl(sw_if_index);
        if (result == SAI_STATUS_SUCCESS) {
            result = status;
        }
    }

    return result;
}
