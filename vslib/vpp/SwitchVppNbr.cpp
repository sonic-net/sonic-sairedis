#include "SwitchVpp.h"

#include "meta/sai_serialize.h"
#include "meta/NotificationPortStateChange.h"

#include "swss/logger.h"
#include "swss/exec.h"
#include "swss/converter.h"

#include <sys/types.h>
#include <sys/stat.h>
#include <fcntl.h>
#include <sys/socket.h>
#include <net/if.h>
#include <netinet/in.h>

#include "vppxlate/SaiVppXlate.h"
#include "SwitchVppNexthop.h"

using namespace saivs;

void create_route_prefix_entry(sai_route_entry_t *route_entry, vpp_ip_route_t *ip_route);
void create_vpp_nexthop_entry(nexthop_grp_member_t *nxt_grp_member, const char *hwif_name,
        vpp_nexthop_type_e type, vpp_ip_nexthop_t *vpp_nexthop);

#define CHECK_STATUS_QUIET(status) {                        \
    sai_status_t _status = (status);                        \
    if (_status != SAI_STATUS_SUCCESS) { return _status; } }

static sai_ip_prefix_t make_neighbor_host_prefix(const sai_ip_address_t &addr)
{
    SWSS_LOG_ENTER();

    sai_ip_prefix_t prefix;

    prefix.addr_family = addr.addr_family;
    prefix.addr = addr.addr;

    if (addr.addr_family == SAI_IP_ADDR_FAMILY_IPV4)
    {
        memset(&prefix.mask.ip4, 0xFF, sizeof(prefix.mask.ip4));
    }
    else
    {
        memset(prefix.mask.ip6, 0xFF, sizeof(prefix.mask.ip6));
    }

    return prefix;
}

static bool neighbor_no_host_route(
        SwitchVpp *switch_db,
        _In_ const std::string &serializedObjectId,
        _In_ uint32_t attr_count,
        _In_ const sai_attribute_t *attr_list,
        _In_ bool is_add)
{
    SWSS_LOG_ENTER();

    sai_attribute_t attr;
    attr.id = SAI_NEIGHBOR_ENTRY_ATTR_NO_HOST_ROUTE;

    if (attr_count > 0)
    {
        SaiCachedObject nbr_obj(switch_db, SAI_OBJECT_TYPE_NEIGHBOR_ENTRY, serializedObjectId, attr_count, attr_list);

        if (nbr_obj.get_attr(attr) == SAI_STATUS_SUCCESS)
        {
            return attr.value.booldata;
        }
    }
    else if (!is_add)
    {
        auto nbr_obj = switch_db->get_sai_object(SAI_OBJECT_TYPE_NEIGHBOR_ENTRY, serializedObjectId);

        if (nbr_obj != nullptr && nbr_obj->get_attr(attr) == SAI_STATUS_SUCCESS)
        {
            return attr.value.booldata;
        }
    }

    return false;
}

static bool neighbor_dst_mac_is_broadcast(
        SwitchVpp *switch_db,
        _In_ const std::string &serializedObjectId,
        _In_ uint32_t attr_count,
        _In_ const sai_attribute_t *attr_list,
        _In_ bool is_add)
{
    SWSS_LOG_ENTER();

    sai_attribute_t attr;
    attr.id = SAI_NEIGHBOR_ENTRY_ATTR_DST_MAC_ADDRESS;

    if (is_add || attr_count > 0)
    {
        SaiCachedObject nbr_obj(switch_db, SAI_OBJECT_TYPE_NEIGHBOR_ENTRY, serializedObjectId, attr_count, attr_list);

        if (nbr_obj.get_attr(attr) != SAI_STATUS_SUCCESS)
        {
            return false;
        }
    }
    else
    {
        auto nbr_obj = switch_db->get_sai_object(SAI_OBJECT_TYPE_NEIGHBOR_ENTRY, serializedObjectId);

        if (nbr_obj == nullptr || nbr_obj->get_attr(attr) != SAI_STATUS_SUCCESS)
        {
            return false;
        }
    }

    for (size_t i = 0; i < sizeof(sai_mac_t); i++)
    {
        if (attr.value.mac[i] != 0xFF)
        {
            return false;
        }
    }

    return true;
}

// The stored attributes the neighbor's adjacency is programmed from
static sai_status_t get_neighbor_adjacency_attrs(
        SwitchVpp *switch_db,
        _In_ const std::string &serializedObjectId,
        _Out_ std::vector<sai_attribute_t> &attrs)
{
    SWSS_LOG_ENTER();

    attrs.assign(2, sai_attribute_t());

    attrs[0].id = SAI_NEIGHBOR_ENTRY_ATTR_DST_MAC_ADDRESS;
    CHECK_STATUS(switch_db->get(SAI_OBJECT_TYPE_NEIGHBOR_ENTRY, serializedObjectId, 1, &attrs[0]));

    attrs[1].id = SAI_NEIGHBOR_ENTRY_ATTR_NO_HOST_ROUTE;
    if (switch_db->get(SAI_OBJECT_TYPE_NEIGHBOR_ENTRY, serializedObjectId, 1, &attrs[1]) != SAI_STATUS_SUCCESS)
    {
        attrs[1].value.booldata = false;
    }

    return SAI_STATUS_SUCCESS;
}

sai_status_t SwitchVpp::updateDirectedBroadcast(
        _In_ const std::string &hwif_name,
        _In_ bool is_add)
{
    SWSS_LOG_ENTER();

    auto it = m_directed_bcast_hwif.find(hwif_name);
    uint32_t count = (it == m_directed_bcast_hwif.end()) ? 0 : it->second;

    if (!is_add && count == 0)
    {
        return SAI_STATUS_SUCCESS;
    }

    uint32_t new_count = is_add ? count + 1 : count - 1;

    if (count != 0 && new_count != 0)
    {
        // Broadcast neighbors on this interface both before and after the
        // change, so the flag keeps its value and only the count moves.
        it->second = new_count;

        return SAI_STATUS_SUCCESS;
    }

    init_vpp_client();

    int ret = sw_interface_set_ip_directed_broadcast(hwif_name.c_str(), is_add);

    SWSS_LOG_NOTICE("%s ip directed broadcast on %s status %d",
                    (is_add ? "Enable" : "Disable"), hwif_name.c_str(), ret);

    if (ret != 0)
    {
        // The flag did not change, so neither does the count: a later add
        // retries the enable, and a later remove does not disable an interface
        // whose flag is still off.
        return SAI_STATUS_FAILURE;
    }

    if (new_count == 0)
    {
        m_directed_bcast_hwif.erase(it);
    }
    else
    {
        m_directed_bcast_hwif[hwif_name] = new_count;
    }

    return SAI_STATUS_SUCCESS;
}

sai_status_t SwitchVpp::addRemoveIpNbr(
        _In_ const std::string &serializedObjectId,
        _In_ uint32_t attr_count,
        _In_ const sai_attribute_t *attr_list,
        _In_ bool is_add,
        _In_ bool program_adjacency,
        _In_ bool program_host_route)
{
    SWSS_LOG_ENTER();

    if (program_adjacency == false && program_host_route == false)
    {
        return SAI_STATUS_SUCCESS;
    }

    sai_attribute_t attr;
    sai_neighbor_entry_t nbr_entry;

    sai_deserialize_neighbor_entry(serializedObjectId, nbr_entry);

    attr.id = SAI_ROUTER_INTERFACE_ATTR_TYPE;
    CHECK_STATUS(get(SAI_OBJECT_TYPE_ROUTER_INTERFACE, nbr_entry.rif_id, 1, &attr));

    int32_t rif_type = attr.value.s32;

    std::string hwif_name;
    sai_object_id_t port_oid = SAI_NULL_OBJECT_ID;

    // SONiC owns the neighbor lifecycle for a VLAN/BVI RIF, so program a static
    // adjacency that VPP will not age out while the host is quiet. PORT/LAG
    // neighbors keep their existing dynamic behavior.
    bool is_static = (rif_type == SAI_ROUTER_INTERFACE_TYPE_VLAN);

    if (rif_type == SAI_ROUTER_INTERFACE_TYPE_VLAN)
    {
        attr.id = SAI_ROUTER_INTERFACE_ATTR_VLAN_ID;

        CHECK_STATUS(get(SAI_OBJECT_TYPE_ROUTER_INTERFACE, nbr_entry.rif_id, 1, &attr));

        sai_object_id_t vlan_oid = attr.value.oid;

        if (objectTypeQuery(vlan_oid) != SAI_OBJECT_TYPE_VLAN)
        {
            SWSS_LOG_ERROR("SAI_ROUTER_INTERFACE_ATTR_VLAN_ID=%s is not a VLAN object",
                           sai_serialize_object_id(vlan_oid).c_str());
            return SAI_STATUS_FAILURE;
        }

        attr.id = SAI_VLAN_ATTR_VLAN_ID;
        CHECK_STATUS(get(SAI_OBJECT_TYPE_VLAN, vlan_oid, 1, &attr));
        uint16_t vlan_id = attr.value.u16;

        if (vlan_id == 0)
        {
            SWSS_LOG_ERROR("unable to resolve VLAN id for router interface %s",
                           sai_serialize_object_id(nbr_entry.rif_id).c_str());
            return SAI_STATUS_FAILURE;
        }

        hwif_name = std::string("bvi") + std::to_string(vlan_id);
    }
    else if (rif_type == SAI_ROUTER_INTERFACE_TYPE_PORT ||
             rif_type == SAI_ROUTER_INTERFACE_TYPE_SUB_PORT)
    {
        attr.id = SAI_ROUTER_INTERFACE_ATTR_PORT_ID;

        CHECK_STATUS(get(SAI_OBJECT_TYPE_ROUTER_INTERFACE, nbr_entry.rif_id, 1, &attr));

        auto port_obj_type = objectTypeQuery(attr.value.oid);
        if (port_obj_type != SAI_OBJECT_TYPE_PORT && port_obj_type != SAI_OBJECT_TYPE_LAG)
        {
            return SAI_STATUS_SUCCESS;
        }
        port_oid = attr.value.oid;

        uint16_t vlan_id = 0;
        if (rif_type == SAI_ROUTER_INTERFACE_TYPE_SUB_PORT)
        {
            attr.id = SAI_ROUTER_INTERFACE_ATTR_OUTER_VLAN_ID;

            CHECK_STATUS(get(SAI_OBJECT_TYPE_ROUTER_INTERFACE, nbr_entry.rif_id, 1, &attr));
            vlan_id = attr.value.u16;
        }

        hwif_name = m_ifaceRegistry.resolveHwIfName(port_oid, vlan_id);

        if (hwif_name.empty())
        {
            SWSS_LOG_ERROR("hw interface for port/lag id %s not found", serializedObjectId.c_str());
            return SAI_STATUS_FAILURE;
        }
    }
    else
    {
        SWSS_LOG_NOTICE("Skipping neighbor VPP programming for RIF type %d", rif_type);
        return SAI_STATUS_SUCCESS;
    }

    // IntfsOrch::addDirectedBroadcast() programs the subnet broadcast address as a
    // neighbor with an all-ones MAC. VPP owns that /32 itself: when the interface
    // address is configured ip4_add_subnet_bcast_route() installs the prefix from
    // FIB_SOURCE_INTERFACE, which outranks both FIB_SOURCE_API (the host route below)
    // and FIB_SOURCE_ADJ (the neighbor adjacency), so anything programmed here loses
    // and the entry stays dpo-drop. The per-interface directed-broadcast flag is the
    // only knob that makes VPP replace that drop with a path out of the interface
    // using the broadcast adjacency, so toggle it instead.
    //
    // The flag is per interface, not per prefix: enabling it forwards the directed
    // broadcast of every IPv4 subnet on the hwif, not only the one this neighbor
    // belongs to. That matches SONiC, which programs a broadcast neighbor for every
    // subnet it configures on the interface, so the extra subnets would be enabled
    // by their own neighbors anyway.
    if (nbr_entry.ip_address.addr_family == SAI_IP_ADDR_FAMILY_IPV4 &&
        neighbor_dst_mac_is_broadcast(this, serializedObjectId, attr_count, attr_list, is_add))
    {
        // addIpNbr()/removeIpNbr() call this twice per neighbor; act only on the
        // host route pass so the flag is refcounted once per neighbor.
        if (program_host_route)
        {
            return updateDirectedBroadcast(hwif_name, is_add);
        }

        return SAI_STATUS_SUCCESS;
    }

    if (program_host_route)
    {
        if (neighbor_no_host_route(this, serializedObjectId, attr_count, attr_list, is_add))
        {
            return SAI_STATUS_SUCCESS;
        }

        attr.id = SAI_ROUTER_INTERFACE_ATTR_VIRTUAL_ROUTER_ID;
        CHECK_STATUS_QUIET(get(SAI_OBJECT_TYPE_ROUTER_INTERFACE, nbr_entry.rif_id, 1, &attr));

        sai_object_id_t vr_id = attr.value.oid;

        std::shared_ptr<IpVrfInfo> vrf = vpp_get_ip_vrf(vr_id);
        uint32_t vrf_id = (vrf == nullptr) ? 0 : vrf->m_vrf_id;

        sai_route_entry_t route_entry;
        route_entry.switch_id = nbr_entry.switch_id;
        route_entry.vr_id = vr_id;
        route_entry.destination = make_neighbor_host_prefix(nbr_entry.ip_address);

        vpp_ip_route_t *ip_route = (vpp_ip_route_t *)
            calloc(1, sizeof(vpp_ip_route_t) + sizeof(vpp_ip_nexthop_t));

        if (!ip_route)
        {
            return SAI_STATUS_FAILURE;
        }

        create_route_prefix_entry(&route_entry, ip_route);
        ip_route->vrf_id = vrf_id;
        // The neighbor host route (<ip>/32 or /128 via the BVI) can share its VPP
        // FIB prefix with a dual-ToR tunnel-encap route that MuxOrch installs for the
        // same server IP. VPP's ip_route_add_del() deletes the ENTIRE prefix (all
        // paths) when is_multipath=0 on remove, so removing the neighbor with
        // is_multipath=false clobbers a coexisting tunnel route.
        // MuxOrch always adds the new contributor before removing the old one, so:
        //   add    -> is_multipath=false: authoritatively (re)install this single
        //             attached path, replacing whatever occupied the prefix.
        //   remove -> is_multipath=true : retract only the neighbor's own path; if a
        //             tunnel route has already replaced it the remove is a harmless
        //             no-op, so the tunnel route is preserved.
        ip_route->is_multipath = !is_add;
        ip_route->nexthop_cnt = 1;

        nexthop_grp_member_t member;
        memset(&member, 0, sizeof(member));
        member.addr = nbr_entry.ip_address;
        member.rif_oid = nbr_entry.rif_id;
        member.weight = 1;
        // Force ip_route_add_del() to resolve the egress interface from hwif_name.
        // sw_if_index 0 is VPP's local0: leaving it 0 (from memset) makes the host
        // route's path point at local0 and the packet is dropped, even though the
        // neighbor adjacency over the real interface exists. ~0 selects the
        // hwif_name lookup branch (same convention as fillNHGrpMember()).
        member.sw_if_index = (uint32_t) ~0;

        create_vpp_nexthop_entry(&member, hwif_name.c_str(), VPP_NEXTHOP_NORMAL, &ip_route->nexthop[0]);

        init_vpp_client();
        int ret = ip_route_add_del(ip_route, is_add);

        SWSS_LOG_NOTICE("%s neighbor host route %s status %d vrf %u hwif %s",
                        (is_add ? "Add" : "Remove"), serializedObjectId.c_str(), ret, vrf_id, hwif_name.c_str());

        free(ip_route);

        if (ret != 0)
        {
            return SAI_STATUS_FAILURE;
        }
    }

    if (program_adjacency)
    {
        sai_mac_t nbr_mac;
        bool no_mac = true;

        for (uint32_t i = 0; i < attr_count; i++)
        {
            switch (attr_list[i].id)
            {
            case SAI_NEIGHBOR_ENTRY_ATTR_DST_MAC_ADDRESS:
                memcpy(nbr_mac, attr_list[i].value.mac, sizeof(sai_mac_t));
                no_mac = false;
                break;

            default:
                break;
            }
        }

        if (no_mac && !is_add)
        {
            attr.id = SAI_NEIGHBOR_ENTRY_ATTR_DST_MAC_ADDRESS;

            if (get(SAI_OBJECT_TYPE_NEIGHBOR_ENTRY, serializedObjectId, 1, &attr) == SAI_STATUS_SUCCESS)
            {
                memcpy(nbr_mac, attr.value.mac, sizeof(sai_mac_t));
                no_mac = false;
            }
        }

        if (no_mac == true)
        {
            SWSS_LOG_ERROR("No mac address passed for neighbor %s", serializedObjectId.c_str());
            return SAI_STATUS_FAILURE;
        }

        const char *vpp_ifname = hwif_name.c_str();
        init_vpp_client();

        // VPP installs an adjacency-sourced /32 (/128) for every neighbor unless it
        // is flagged no-fib-entry. Honor NO_HOST_ROUTE so the address is reachable
        // only through an explicit route, e.g. the dual-ToR mux prefix route.
        bool no_fib_entry = is_add && neighbor_no_host_route(this, serializedObjectId, attr_count, attr_list, is_add);

        int ret = 0;

        switch (nbr_entry.ip_address.addr_family) {
        case SAI_IP_ADDR_FAMILY_IPV4:
            struct sockaddr_in sin;

            sin.sin_family = AF_INET;
            sin.sin_addr.s_addr = nbr_entry.ip_address.addr.ip4;

            ret = ip4_nbr_add_del(vpp_ifname, ~0, &sin, is_static, no_fib_entry, nbr_mac, is_add);

            break;

        case SAI_IP_ADDR_FAMILY_IPV6:
            struct sockaddr_in6 sin6;

            sin6.sin6_family = AF_INET6;
            memcpy(sin6.sin6_addr.s6_addr, nbr_entry.ip_address.addr.ip6, sizeof(sin6.sin6_addr.s6_addr));

            ret = ip6_nbr_add_del(vpp_ifname, ~0, &sin6, is_static, no_fib_entry, nbr_mac, is_add);

            break;
        }

        if (ret != 0)
        {
            SWSS_LOG_ERROR("%s neighbor %s on %s failed: %d",
                           (is_add ? "Add" : "Remove"), serializedObjectId.c_str(), vpp_ifname, ret);
            return SAI_STATUS_FAILURE;
        }

        // Index used to resolve an ERSPAN monitor port's nexthop IP from its DST_MAC.
        // Only PORT/LAG RIFs carry a port oid, and only those can be a monitor port.
        if (port_oid != SAI_NULL_OBJECT_ID)
        {
            auto nbrIpStr = sai_serialize_ip_address(nbr_entry.ip_address);
            if (is_add)
            {
                m_port_neighbor_mac[port_oid][nbrIpStr] = sai_serialize_mac(nbr_mac);
            }
            else
            {
                auto pit = m_port_neighbor_mac.find(port_oid);
                if (pit != m_port_neighbor_mac.end())
                {
                    pit->second.erase(nbrIpStr);
                    if (pit->second.empty())
                    {
                        m_port_neighbor_mac.erase(pit);
                    }
                }
            }
        }
    }

    return SAI_STATUS_SUCCESS;
}

void SwitchVpp::recordIpNbrUndo(
        _In_ const std::string &desc,
        _In_ const std::string &serializedObjectId,
        _In_ const std::vector<sai_attribute_t> &attrs,
        _In_ bool is_add,
        _In_ bool program_adjacency,
        _In_ bool program_host_route)
{
    SWSS_LOG_ENTER();

    VppTransaction::current().onRollback(desc + " of neighbor " + serializedObjectId,
            [this, id = serializedObjectId, attrs, is_add, program_adjacency, program_host_route]()
            {
                sai_status_t status = addRemoveIpNbr(id, static_cast<uint32_t>(attrs.size()), attrs.data(),
                        is_add, program_adjacency, program_host_route);
                return status == SAI_STATUS_SUCCESS ? 0 : -1;
            });
}

bool SwitchVpp::is_ip_nbr_active()
{
    SWSS_LOG_ENTER();

    if (nbr_env_read == false)
    {
        const char *val;

        val = getenv("NO_LINUX_NL");
        if (val && (*val == 'n' || *val == 'N')) {
            nbr_active = false;
        }
        nbr_env_read = true;
    }
    return nbr_active;
}

sai_status_t SwitchVpp::addIpNbr(
        _In_ const std::string &serializedObjectId,
        _In_ sai_object_id_t switch_id,
        _In_ uint32_t attr_count,
        _In_ const sai_attribute_t *attr_list)
{
    SWSS_LOG_ENTER();

    if (is_ip_nbr_active() == true) {
        SWSS_LOG_NOTICE("Add neighbor in VS %s", serializedObjectId.c_str());

        // The undos get the neighbor's attributes, as it is not stored yet
        std::vector<sai_attribute_t> nbr_attrs(attr_list, attr_list + attr_count);

        CHECK_STATUS(addRemoveIpNbr(serializedObjectId, attr_count, attr_list, true, true, false));
        recordIpNbrUndo("adjacency", serializedObjectId, nbr_attrs, false, true, false);

        CHECK_STATUS(addRemoveIpNbr(serializedObjectId, attr_count, attr_list, true, false, true));
        recordIpNbrUndo("host route", serializedObjectId, nbr_attrs, false, false, true);
    }

    return create_internal(SAI_OBJECT_TYPE_NEIGHBOR_ENTRY, serializedObjectId, switch_id, attr_count, attr_list);
}

sai_status_t SwitchVpp::removeIpNbr(
        _In_ const std::string &serializedObjectId)
{
    SWSS_LOG_ENTER();

    if (is_ip_nbr_active() == true) {
        SWSS_LOG_NOTICE("Remove neighbor in VS %s", serializedObjectId.c_str());

        std::vector<sai_attribute_t> nbr_attrs;
        CHECK_STATUS(get_neighbor_adjacency_attrs(this, serializedObjectId, nbr_attrs));

        CHECK_STATUS(addRemoveIpNbr(serializedObjectId, 0, NULL, false, true, false));
        recordIpNbrUndo("removal of adjacency", serializedObjectId, nbr_attrs, true, true, false);

        // No undo, so it goes last: when a tunnel route has replaced the
        // neighbor's path, this removal does nothing, and adding the path back
        // would replace that route.
        CHECK_STATUS(addRemoveIpNbr(serializedObjectId, 0, NULL, false, false, true));
    }

    CHECK_STATUS(remove_internal(SAI_OBJECT_TYPE_NEIGHBOR_ENTRY, serializedObjectId));

    return SAI_STATUS_SUCCESS;
}

sai_status_t SwitchVpp::setIpNbr(
        _In_ const std::string &serializedObjectId,
        _In_ const sai_attribute_t *attr)
{
    SWSS_LOG_ENTER();

    if (is_ip_nbr_active() == false)
    {
        return set_internal(SAI_OBJECT_TYPE_NEIGHBOR_ENTRY, serializedObjectId, attr);
    }

    // MAC and NO_HOST_ROUTE as stored, for the undos
    std::vector<sai_attribute_t> cur_attrs;
    CHECK_STATUS(get_neighbor_adjacency_attrs(this, serializedObjectId, cur_attrs));

    bool cur_no_host_route = cur_attrs[1].value.booldata;

    if (attr->id == SAI_NEIGHBOR_ENTRY_ATTR_DST_MAC_ADDRESS)
    {
        SWSS_LOG_NOTICE("Update neighbor MAC in VS %s", serializedObjectId.c_str());

        // VPP updates an existing neighbor in place, so re-adding it rewrites the
        // adjacency with the new MAC. NO_HOST_ROUTE is passed along so the
        // no-fib-entry flag stays consistent.
        //
        // Only the adjacency pass runs here, so a MAC changing to or from the
        // all-ones subnet broadcast MAC would not move the interface's
        // directed-broadcast refcount. IntfsOrch creates and removes the subnet
        // broadcast neighbor with its interface address, never setting a new MAC
        // on one, so that transition does not occur; handling it would mean
        // refcounting against the previous MAC as well.
        sai_attribute_t attrs[2];
        attrs[0] = *attr;
        attrs[1].id = SAI_NEIGHBOR_ENTRY_ATTR_NO_HOST_ROUTE;
        attrs[1].value.booldata = cur_no_host_route;

        CHECK_STATUS(addRemoveIpNbr(serializedObjectId, 2, attrs, true, true, false));
        recordIpNbrUndo("MAC", serializedObjectId, cur_attrs, true, true, false);
    }
    else if (attr->id == SAI_NEIGHBOR_ENTRY_ATTR_NO_HOST_ROUTE &&
             attr->value.booldata != cur_no_host_route)
    {
        SWSS_LOG_NOTICE("Update neighbor NO_HOST_ROUTE to %s in VS %s",
                        attr->value.booldata ? "true" : "false", serializedObjectId.c_str());

        if (attr->value.booldata)
        {
            // VPP does not change the flags of an existing neighbor, so recreate it
            // with no-fib-entry to drop its adjacency-sourced host prefix too. Routes
            // to the address are programmed separately and are kept.
            std::vector<sai_attribute_t> new_attrs = { cur_attrs[0], *attr };

            CHECK_STATUS(addRemoveIpNbr(serializedObjectId, 0, NULL, false, true, false));
            recordIpNbrUndo("removal of adjacency", serializedObjectId, cur_attrs, true, true, false);

            CHECK_STATUS(addRemoveIpNbr(serializedObjectId, 2, new_attrs.data(), true, true, false));
            // runs before the undo above, which then adds the adjacency back
            // with its old flags
            recordIpNbrUndo("no-fib-entry adjacency", serializedObjectId, new_attrs, false, true, false);

            // Retracts only the neighbor's own path, so a dual-ToR prefix or
            // tunnel route sharing the prefix is kept. No undo, as in
            // removeIpNbr(), so it goes last.
            CHECK_STATUS(addRemoveIpNbr(serializedObjectId, 0, NULL, false, false, true));
        }
        else
        {
            // The explicit host route is enough to reach the address, so the
            // adjacency keeps the no-fib-entry flag it was created with.
            CHECK_STATUS(addRemoveIpNbr(serializedObjectId, 1, attr, true, false, true));
            recordIpNbrUndo("host route", serializedObjectId, { *attr }, false, false, true);
        }
    }

    return set_internal(SAI_OBJECT_TYPE_NEIGHBOR_ENTRY, serializedObjectId, attr);
}
