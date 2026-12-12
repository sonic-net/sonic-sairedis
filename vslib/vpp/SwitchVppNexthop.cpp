#include "SwitchVpp.h"
#include "SwitchVppNexthop.h"
#include "SwitchVppUtils.h"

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

#include <list>
#include <set>

using namespace saivs;

#define CHECK_STATUS_QUIET(status) {                        \
    sai_status_t _status = (status);                        \
    if (_status != SAI_STATUS_SUCCESS) { return _status; } }

sai_status_t SwitchVpp::IpRouteNexthopGroupEntry(
    _In_ sai_object_id_t next_hop_grp_oid,
    _Out_ nexthop_grp_config_t **nxthop_group)
{
    SWSS_LOG_ENTER();

    sai_attribute_t attr;
    int32_t group_type;
    auto nhg_soid = sai_serialize_object_id(next_hop_grp_oid);

    attr.id = SAI_NEXT_HOP_GROUP_ATTR_TYPE;
    auto nhg_obj = get_sai_object(SAI_OBJECT_TYPE_NEXT_HOP_GROUP, nhg_soid);
    if (!nhg_obj) {
        SWSS_LOG_ERROR("Failed to find SAI_OBJECT_TYPE_NEXT_HOP_GROUP SaiObject: %s", nhg_soid.c_str());
        return SAI_STATUS_FAILURE;
    }

    CHECK_STATUS_QUIET(nhg_obj->get_mandatory_attr(attr));
    if (attr.value.s32 != SAI_NEXT_HOP_GROUP_TYPE_DYNAMIC_UNORDERED_ECMP &&
        attr.value.s32 != SAI_NEXT_HOP_GROUP_TYPE_DYNAMIC_ORDERED_ECMP) {
        SWSS_LOG_ERROR("Unsupported type (%d) in nexthop group %s", attr.value.s32, nhg_soid.c_str());
            return SAI_STATUS_NOT_IMPLEMENTED;
    }

    group_type = attr.value.s32;
    auto member_map = nhg_obj->get_child_objs(SAI_OBJECT_TYPE_NEXT_HOP_GROUP_MEMBER);
    if (member_map == nullptr || member_map->size() == 0) {
        SWSS_LOG_INFO("Empty nexthop_group. OID %s",
            nhg_soid.c_str());
        return SAI_STATUS_FAILURE;
    }

    uint32_t next_hop_sequence = 0;
    std::map<uint32_t, nexthop_grp_member_t> nh_member_map;
    for (auto pair : *member_map) {
        auto member_obj = pair.second;
        sai_object_id_t next_hop_oid;
        uint32_t next_hop_weight = 1;
        nexthop_grp_member_t mbr;

        attr.id = SAI_NEXT_HOP_GROUP_MEMBER_ATTR_NEXT_HOP_ID;
        CHECK_STATUS_QUIET(member_obj->get_mandatory_attr(attr));
        next_hop_oid = attr.value.oid;

        attr.id = SAI_NEXT_HOP_GROUP_MEMBER_ATTR_WEIGHT;
        member_obj->get_attr(attr);
        if (member_obj->get_attr(attr) == SAI_STATUS_SUCCESS)
        {
            next_hop_weight = attr.value.u32;
        }

        if (group_type == SAI_NEXT_HOP_GROUP_TYPE_DYNAMIC_ORDERED_ECMP) {
            attr.id = SAI_NEXT_HOP_GROUP_MEMBER_ATTR_SEQUENCE_ID;
            CHECK_STATUS_QUIET(member_obj->get_mandatory_attr(attr));
            next_hop_sequence = attr.value.u32;
        }
        else {
            // sequence_id will not be set if it is not ordered_ecmp. Then just use the order of the member.
            next_hop_sequence++;
        }

        if(fillNHGrpMember(&mbr, next_hop_oid, next_hop_weight, next_hop_sequence) != SAI_STATUS_SUCCESS) {
            return SAI_STATUS_FAILURE;
        }
        nh_member_map[next_hop_sequence] = mbr;
    }
    nexthop_grp_config_t *nxthop_grp_cfg;

    size_t grp_size = sizeof(nexthop_grp_config_t) + (nh_member_map.size() * sizeof(nexthop_grp_member_t));

    nxthop_grp_cfg = (nexthop_grp_config_t *) calloc(1, grp_size);
    if (nxthop_grp_cfg == NULL) {
        SWSS_LOG_ERROR("Failed to allocate memory for nxthop_grp_cfg. member size %zu", nh_member_map.size());
        return SAI_STATUS_FAILURE;
    }
    nexthop_grp_member_t *nxt_grp_member;
    nxt_grp_member = nxthop_grp_cfg->grp_members;
    for (auto pair : nh_member_map) {
        *nxt_grp_member = pair.second;
        nxt_grp_member++;
    }
    nxthop_grp_cfg->grp_type = group_type;
    nxthop_grp_cfg->nmembers = (uint32_t) nh_member_map.size();

    *nxthop_group = nxthop_grp_cfg;

    return SAI_STATUS_SUCCESS;
}

sai_status_t SwitchVpp::IpRouteNexthopEntry(
        _In_ sai_object_id_t next_hop_oid,
        _Out_ nexthop_grp_config_t **nxthop_group_cfg)
{
    SWSS_LOG_ENTER();

    sai_status_t                 status;
    nexthop_grp_config_t        *nxthop_group;

    nxthop_group = (nexthop_grp_config_t *)
      calloc(1, sizeof(nexthop_grp_config_t) + (1 * sizeof(nexthop_grp_member_t)));
    if (!nxthop_group) {
        SWSS_LOG_ERROR("Failed to allocate memory for nxthop_grp_cfg. member size 1");
        return SAI_STATUS_FAILURE;
    }
    nxthop_group->nmembers = 1;

    nexthop_grp_member_t *nxt_grp_member = nxthop_group->grp_members;

    status = fillNHGrpMember(nxt_grp_member, next_hop_oid, 1, 0);

    if (status != SAI_STATUS_SUCCESS) {
        free(nxthop_group);
        return status;
    }

    *nxthop_group_cfg = nxthop_group;
    return SAI_STATUS_SUCCESS;
}

// This function is responsible for filling the nexthop group member structure
// with the necessary information such as the next hop IP address, weight, sequence,
// and router interface or tunnel interface information.
// It takes the next hop object ID, next hop weight, and next hop sequence as input
// and retrieves the required attributes from the next hop object.
// The function returns SAI_STATUS_SUCCESS if the member is filled successfully,
// otherwise it returns an appropriate error status.
sai_status_t
SwitchVpp::fillNHGrpMember(nexthop_grp_member_t *nxt_grp_member, sai_object_id_t next_hop_oid, uint32_t next_hop_weight, uint32_t next_hop_sequence)
{
    SWSS_LOG_ENTER();

    *nxt_grp_member = {};
    sai_attribute_t attr;
    auto nh_soid = sai_serialize_object_id(next_hop_oid);

    if (SAI_OBJECT_TYPE_NEXT_HOP != RealObjectIdManager::objectTypeQuery(next_hop_oid)) {
        SWSS_LOG_ERROR("Not a SAI_OBJECT_TYPE_NEXT_HOP: %s", nh_soid.c_str());
        return SAI_STATUS_FAILURE;
    }

    auto nh_obj = get_sai_object(SAI_OBJECT_TYPE_NEXT_HOP, nh_soid);
    if (!nh_obj) {
        SWSS_LOG_ERROR("Failed to find SAI_OBJECT_TYPE_NEXT_HOP SaiObject: %s", nh_soid.c_str());
        return SAI_STATUS_FAILURE;
    }

    attr.id = SAI_NEXT_HOP_ATTR_TYPE;
    CHECK_STATUS_QUIET(nh_obj->get_mandatory_attr(attr));
    int32_t next_hop_type = attr.value.s32;
    if (next_hop_type != SAI_NEXT_HOP_TYPE_IP && next_hop_type != SAI_NEXT_HOP_TYPE_TUNNEL_ENCAP &&
        next_hop_type != SAI_NEXT_HOP_TYPE_MPLS) {
        return SAI_STATUS_NOT_IMPLEMENTED;
    }

    attr.id = SAI_NEXT_HOP_ATTR_IP;
    sai_ip_address_t ip_address;
    CHECK_STATUS_QUIET(nh_obj->get_mandatory_attr(attr));
    ip_address = attr.value.ipaddr;

    nxt_grp_member->addr = ip_address;
    nxt_grp_member->weight = next_hop_weight;
    nxt_grp_member->seq_id = next_hop_sequence;
    nxt_grp_member->sw_if_index = ~0;
    nxt_grp_member->n_labels = 0;

    std::shared_ptr<SaiDBObject> rif_obj;

    switch (next_hop_type) {
    case SAI_NEXT_HOP_TYPE_MPLS:
    case SAI_NEXT_HOP_TYPE_IP:
        rif_obj = nh_obj->get_linked_object(SAI_OBJECT_TYPE_ROUTER_INTERFACE,
                                            SAI_NEXT_HOP_ATTR_ROUTER_INTERFACE_ID);
        if (rif_obj) {
            attr.id = SAI_NEXT_HOP_ATTR_ROUTER_INTERFACE_ID;
            if (nh_obj->get_attr(attr) == SAI_STATUS_SUCCESS) {
                nxt_grp_member->rif_oid = attr.value.oid;
            }
        }
        if (next_hop_type == SAI_NEXT_HOP_TYPE_MPLS) {
            /*
             * Read the imposed (push) label stack. LABELSTACK is a list
             * attribute, so the output buffer must be supplied before the get.
             */
            uint32_t lbuf[VPP_MPLS_MAX_LABELS];
            attr.id = SAI_NEXT_HOP_ATTR_LABELSTACK;
            attr.value.u32list.count = VPP_MPLS_MAX_LABELS;
            attr.value.u32list.list = lbuf;

            sai_status_t label_status = get(SAI_OBJECT_TYPE_NEXT_HOP, next_hop_oid, 1, &attr);

            /*
             * A stack deeper than the buffer yields SAI_STATUS_BUFFER_OVERFLOW
             * with count set to the required size and nothing copied. Fail
             * explicitly rather than programming a bare IP nexthop, which would
             * silently drop the imposed labels.
             */
            if (label_status == SAI_STATUS_BUFFER_OVERFLOW) {
                SWSS_LOG_ERROR("MPLS out-label stack of %u labels exceeds maximum %u",
                        attr.value.u32list.count, VPP_MPLS_MAX_LABELS);
                return SAI_STATUS_NOT_SUPPORTED;
            }

            if (label_status == SAI_STATUS_SUCCESS && attr.value.u32list.count > 0) {
                uint32_t cnt = attr.value.u32list.count;

                getOutsegTtl(nh_obj.get(), &nxt_grp_member->out_ttl,
                             &nxt_grp_member->out_exp,
                             &nxt_grp_member->out_is_uniform);

                nxt_grp_member->n_labels = (uint8_t)cnt;
                for (uint32_t li = 0; li < cnt; li++) {
                    nxt_grp_member->label_stack[li] = attr.value.u32list.list[li];
                }
            }
            /*
             * Program an attached path (resolve the router interface to its VPP
             * egress hwif) so VPP actually imposes the label; a recursive
             * labelled path is dropped at the MPLS DROP DPO.
             */
            std::string mpls_hwif;
            sai_attribute_t port_attr;
            port_attr.id = SAI_ROUTER_INTERFACE_ATTR_PORT_ID;
            if (rif_obj &&
                rif_obj->get_attr(port_attr) == SAI_STATUS_SUCCESS) {
                mpls_hwif = m_ifaceRegistry.resolveHwIfName(port_attr.value.oid, 0);
            }
            if (!mpls_hwif.empty()) {
                int idx = get_sw_if_idx(mpls_hwif.c_str());
                if (idx >= 0) {
                    nxt_grp_member->sw_if_index = (uint32_t)idx;
                }
            }
        }
        break;
    case SAI_NEXT_HOP_TYPE_TUNNEL_ENCAP: {
        // The mapped VXLAN VNI is selected by the route's VRF, which is not
        // available while building a reusable next-hop group member.
        nxt_grp_member->tunnel_nh_oid = next_hop_oid;
        break;
    }
    default:
        break;
    }

    return SAI_STATUS_SUCCESS;
}

sai_status_t
SwitchVpp::createNexthop(
                _In_ const std::string& serializedObjectId,
                _In_ sai_object_id_t switch_id,
                _In_ uint32_t attr_count,
                _In_ const sai_attribute_t *attr_list)
{
    SWSS_LOG_ENTER();

    const sai_attribute_value_t     *next_hop_type;
    uint32_t                        attr_index;

    CHECK_STATUS(find_attrib_in_list(attr_count, attr_list, SAI_NEXT_HOP_ATTR_TYPE,
                                 &next_hop_type, &attr_index));
    if (next_hop_type->s32 == SAI_NEXT_HOP_TYPE_TUNNEL_ENCAP) {
        //Deligate the creation of tunnel encap nexthop to tunnel manager
        CHECK_STATUS(m_tunnel_mgr.create_tunnel_encap_nexthop(serializedObjectId, switch_id, attr_count, attr_list));
    }
    return create_internal(SAI_OBJECT_TYPE_NEXT_HOP, serializedObjectId, switch_id, attr_count, attr_list);
}

sai_status_t SwitchVpp::removeNexthop(
        _In_ const std::string &serializedObjectId)
{
    SWSS_LOG_ENTER();

    sai_attribute_t                 attr;
    sai_status_t                    status;

    auto nh_obj = get_sai_object(SAI_OBJECT_TYPE_NEXT_HOP, serializedObjectId);
    bool had_decap = false;

    if (!nh_obj) {
        SWSS_LOG_ERROR("Failed to find SAI_OBJECT_TYPE_NEXT_HOP SaiObject: %s", serializedObjectId.c_str());
    } else {
        attr.id = SAI_NEXT_HOP_ATTR_TYPE;
        status = nh_obj->get_attr(attr);
        if(status != SAI_STATUS_SUCCESS) {
            SWSS_LOG_ERROR("Missing SAI_NEXT_HOP_ATTR_TYPE in %s", serializedObjectId.c_str());
        }
        else if (attr.value.s32 == SAI_NEXT_HOP_TYPE_TUNNEL_ENCAP) {
            sai_object_id_t nh_oid = SAI_NULL_OBJECT_ID;
            sai_deserialize_object_id(serializedObjectId, nh_oid);
            had_decap = m_tunnel_mgr.nexthop_has_vxlan_decap(nh_oid);
            status = m_tunnel_mgr.remove_tunnel_encap_nexthop(serializedObjectId);
            if (had_decap) {
                // A protection path kept out of the tunnel's decap into
                // another VRF can have it now, even if a later entry of the
                // next hop failed to go. No group member uses the next hop.
                resyncBridgePortProtections();
            }
            CHECK_STATUS(status);
        }
    }

    return remove_internal(SAI_OBJECT_TYPE_NEXT_HOP, serializedObjectId);
}

sai_status_t
SwitchVpp::createNexthopGroupMember(
                _In_ const std::string& serializedObjectId,
                _In_ sai_object_id_t switch_id,
                _In_ uint32_t attr_count,
                _In_ const sai_attribute_t *attr_list)
{
    SWSS_LOG_ENTER();

    sai_status_t        status;
    sai_attribute_t     attr;

    SaiCachedObject nhg_mbr_obj(this, SAI_OBJECT_TYPE_NEXT_HOP_GROUP_MEMBER, serializedObjectId, attr_count, attr_list);
    attr.id = SAI_NEXT_HOP_GROUP_MEMBER_ATTR_NEXT_HOP_GROUP_ID;
    CHECK_STATUS_QUIET(nhg_mbr_obj.get_mandatory_attr(attr));
    SWSS_LOG_INFO("Creating NHG member %s in nhg %s", serializedObjectId.c_str(), sai_serialize_object_id(attr.value.oid).c_str());
    auto nhg_obj = nhg_mbr_obj.get_linked_object(SAI_OBJECT_TYPE_NEXT_HOP_GROUP, SAI_NEXT_HOP_GROUP_MEMBER_ATTR_NEXT_HOP_GROUP_ID);
    if (nhg_obj == nullptr) {
        SWSS_LOG_ERROR("Failed to find SAI_OBJECT_TYPE_NEXT_HOP_GROUP from %s", serializedObjectId.c_str());
        return SAI_STATUS_FAILURE;
    }

    //call create_internal to update the mapping from NHG to NHG_MBRs, which is used to update the routes
    status = create_internal(SAI_OBJECT_TYPE_NEXT_HOP_GROUP_MEMBER, serializedObjectId, switch_id, attr_count, attr_list);
    if (status == SAI_STATUS_ITEM_ALREADY_EXISTS) {
        SWSS_LOG_NOTICE("NHG member %s already exists; continuing path update", serializedObjectId.c_str());
    } else if (status != SAI_STATUS_SUCCESS) {
        return status;
    }

    auto routes = nhg_obj->get_child_objs(SAI_OBJECT_TYPE_ROUTE_ENTRY);
    if (routes == nullptr) {
        return SAI_STATUS_SUCCESS;
    }

    // Fill the nexthop group member info
    nexthop_grp_member_t member;
    status = buildNhgMember(nhg_mbr_obj, member);
    if (status != SAI_STATUS_SUCCESS) {
        SWSS_LOG_ERROR("Failed to fill NHG member info for %s", serializedObjectId.c_str());
        return status;
    }

    // Add the specific path to each route using this NHG
    updateRoutesForNhgMember(*routes, member, true);
    return SAI_STATUS_SUCCESS;
}

sai_status_t
SwitchVpp::removeNexthopGroupMember(
        _In_ const std::string &serializedObjectId)
{
    SWSS_LOG_ENTER();

    sai_status_t        status;
    sai_attribute_t     attr;

    auto nhg_mbr_obj = get_sai_object(SAI_OBJECT_TYPE_NEXT_HOP_GROUP_MEMBER, serializedObjectId);
    if (!nhg_mbr_obj) {
        SWSS_LOG_NOTICE("NHG member %s already absent; treating remove as success", serializedObjectId.c_str());
        return SAI_STATUS_SUCCESS;
    }
    attr.id = SAI_NEXT_HOP_GROUP_MEMBER_ATTR_NEXT_HOP_GROUP_ID;
    CHECK_STATUS_QUIET(nhg_mbr_obj->get_mandatory_attr(attr));
    SWSS_LOG_INFO("Deleting NHG member %s from nhg %s", serializedObjectId.c_str(), sai_serialize_object_id(attr.value.oid).c_str());

    auto nhg_obj = nhg_mbr_obj->get_linked_object(SAI_OBJECT_TYPE_NEXT_HOP_GROUP, SAI_NEXT_HOP_GROUP_MEMBER_ATTR_NEXT_HOP_GROUP_ID);
    if (nhg_obj == nullptr) {
        SWSS_LOG_ERROR("Failed to find SAI_OBJECT_TYPE_NEXT_HOP_GROUP from %s", serializedObjectId.c_str());
        return SAI_STATUS_FAILURE;
    }

    auto routes = nhg_obj->get_child_objs(SAI_OBJECT_TYPE_ROUTE_ENTRY);

    // Fill the nexthop group member info before removing from internal DB.
    // Only routes need it: a member of a group no route uses, such as a
    // bridge-port protection group, may have a next hop routes can't take.
    nexthop_grp_member_t member;
    if (routes != nullptr) {
        status = buildNhgMember(*nhg_mbr_obj, member);
        if (status != SAI_STATUS_SUCCESS) {
            SWSS_LOG_ERROR("Failed to fill NHG member info for %s", serializedObjectId.c_str());
            return status;
        }
    }

    //call remove_internal to update the mapping from NHG to NHG_MBRs
    status = remove_internal(SAI_OBJECT_TYPE_NEXT_HOP_GROUP_MEMBER, serializedObjectId);
    if (status == SAI_STATUS_ITEM_NOT_FOUND) {
        SWSS_LOG_NOTICE("NHG member %s already removed from DB; treating as success", serializedObjectId.c_str());
        return SAI_STATUS_SUCCESS;
    }
    if (status != SAI_STATUS_SUCCESS) {
        return status;
    }

    if (routes == nullptr) {
        return SAI_STATUS_SUCCESS;
    }

    // Remove the specific path from each route using this NHG
    // VPP will handle the case of removing the last path
    updateRoutesForNhgMember(*routes, member, false);
    return SAI_STATUS_SUCCESS;
}

void
SwitchVpp::updateRoutesForNhgMember(
        _In_ const std::unordered_map<std::string, std::shared_ptr<SaiObject>>& routes,
        _Inout_ nexthop_grp_member_t& member,
        _In_ bool isAdd)
{
    SWSS_LOG_ENTER();

    for (auto route : routes) {
        uint32_t stats_index = UINT32_MAX;
        sai_object_id_t counter_oid = getRouteBoundCounter(route.first);
        std::map<sai_stat_id_t, uint64_t> old_counter_stats;
        bool has_old_counter_stats = false;
        if (counter_oid != SAI_NULL_OBJECT_ID) {
            sai_status_t status = getRouteCounterStats(counter_oid, old_counter_stats);
            if (status == SAI_STATUS_SUCCESS) {
                has_old_counter_stats = true;
            } else {
                SWSS_LOG_WARN("Failed to read route counter stats before %s route %s, status %d",
                        isAdd ? "adding path to" : "removing path from", route.first.c_str(), status);
            }
        }

        SWSS_LOG_INFO("NHG member %s. %s route %s",
                isAdd ? "added" : "removed",
                isAdd ? "Adding path to" : "Removing path from",
                route.first.c_str());
        sai_status_t status = IpRoutePathAddRemove(route.second.get(), &member, isAdd, &stats_index);
        if (status != SAI_STATUS_SUCCESS) {
            SWSS_LOG_ERROR("Failed to %s route %s, status %d",
                    isAdd ? "add path to" : "remove path from", route.first.c_str(), status);
            // Continue with other routes
        } else {
            recordRouteStatsIndexAndResetBase(route.first, stats_index, has_old_counter_stats, old_counter_stats);
        }
    }
}

void
SwitchVpp::recordRouteStatsIndexAndResetBase(
        _In_ const std::string& route,
        _In_ uint32_t stats_index,
        _In_ bool has_old_counter_stats,
        _In_ const std::map<sai_stat_id_t, uint64_t>& old_counter_stats)
{
    SWSS_LOG_ENTER();

    if (stats_index == UINT32_MAX) {
        return;
    }

    m_routeStatsIndexMap[route] = stats_index;

    sai_object_id_t counter_oid = getRouteBoundCounter(route);
    if (counter_oid == SAI_NULL_OBJECT_ID) {
        return;
    }

    std::map<sai_stat_id_t, uint64_t> new_counter_base;
    sai_status_t status = getRouteCounterStats(counter_oid, new_counter_base);
    if (has_old_counter_stats) {
        carryRouteCounterStatsDelta(counter_oid, old_counter_stats);
    }
    if (status != SAI_STATUS_SUCCESS) {
        SWSS_LOG_ERROR("Failed to reset route counter base for route %s, status %d", route.c_str(), status);
        m_routeCounterStatsBaseMap.erase(counter_oid);
    } else {
        m_routeCounterStatsBaseMap[counter_oid] = new_counter_base;
    }
}

sai_status_t
SwitchVpp::buildNhgMember(
        _In_ const SaiObject& nhg_mbr_obj,
        _Out_ nexthop_grp_member_t& member)
{
    SWSS_LOG_ENTER();

    sai_attribute_t attr;

    // Get the nexthop OID from the member
    attr.id = SAI_NEXT_HOP_GROUP_MEMBER_ATTR_NEXT_HOP_ID;
    CHECK_STATUS_QUIET(nhg_mbr_obj.get_mandatory_attr(attr));
    sai_object_id_t next_hop_oid = attr.value.oid;

    // Get weight if available
    uint32_t weight = 1;
    attr.id = SAI_NEXT_HOP_GROUP_MEMBER_ATTR_WEIGHT;
    if (nhg_mbr_obj.get_attr(attr) == SAI_STATUS_SUCCESS) {
        weight = attr.value.u32;
    }

    return fillNHGrpMember(&member, next_hop_oid, weight, 0);
}

void
SwitchVpp::detachRoutesForNexthops(
        _In_ const std::vector<sai_object_id_t>& nh_oids,
        _Out_ DetachedNexthopRoutes& state)
{
    SWSS_LOG_ENTER();

    state.direct_routes.clear();
    state.nhg_members.clear();
    state.counter_stats.clear();

    if (!is_ip_nbr_active()) {
        return;
    }

    auto is_forward_route = [](const SaiObject* route_obj) -> bool {
        SWSS_LOG_ENTER();

        sai_attribute_t attr;
        attr.id = SAI_ROUTE_ENTRY_ATTR_PACKET_ACTION;
        if (route_obj->get_attr(attr) == SAI_STATUS_SUCCESS &&
            attr.value.s32 != SAI_PACKET_ACTION_FORWARD) {
            return false;
        }
        return true;
    };

    auto snapshot_counter = [this, &state](const std::string& route_id) {
        SWSS_LOG_ENTER();

        if (state.counter_stats.count(route_id) != 0) {
            return;
        }
        DetachedNexthopRoutes::SavedCounterStats saved;
        sai_object_id_t counter_oid = getRouteBoundCounter(route_id);
        if (counter_oid != SAI_NULL_OBJECT_ID) {
            if (getRouteCounterStats(counter_oid, saved.old_stats) == SAI_STATUS_SUCCESS) {
                saved.has_old_stats = true;
            } else {
                SWSS_LOG_WARN("Failed to read route counter stats before detaching route %s",
                              route_id.c_str());
            }
        }
        state.counter_stats.emplace(route_id, std::move(saved));
    };

    std::set<std::string> seen_direct_routes;
    std::set<std::string> seen_nhg_members;

    for (sai_object_id_t nh_oid : nh_oids) {
        auto nh_obj = m_object_db.get(SAI_OBJECT_TYPE_NEXT_HOP,
                                      sai_serialize_object_id(nh_oid));
        if (!nh_obj) {
            continue;
        }

        if (auto routes = nh_obj->get_child_objs(SAI_OBJECT_TYPE_ROUTE_ENTRY)) {
            for (const auto& pair : *routes) {
                if (!pair.second || !is_forward_route(pair.second.get()) ||
                    !seen_direct_routes.insert(pair.first).second) {
                    continue;
                }
                snapshot_counter(pair.first);
                if (IpRouteAddRemove(pair.second.get(), false, nullptr) == SAI_STATUS_SUCCESS) {
                    m_routeStatsIndexMap.erase(pair.first);
                    state.direct_routes.push_back(pair.second);
                } else {
                    SWSS_LOG_ERROR("Failed to detach direct route %s from next hop %s",
                                   pair.first.c_str(), nh_obj->get_id().c_str());
                }
            }
        }

        if (auto members = nh_obj->get_child_objs(SAI_OBJECT_TYPE_NEXT_HOP_GROUP_MEMBER)) {
            for (const auto& pair : *members) {
                if (!pair.second || !seen_nhg_members.insert(pair.first).second) {
                    continue;
                }
                auto nhg_obj = pair.second->get_linked_object(
                    SAI_OBJECT_TYPE_NEXT_HOP_GROUP,
                    SAI_NEXT_HOP_GROUP_MEMBER_ATTR_NEXT_HOP_GROUP_ID);
                if (!nhg_obj) {
                    continue;
                }
                auto routes = nhg_obj->get_child_objs(SAI_OBJECT_TYPE_ROUTE_ENTRY);
                if (!routes || routes->empty()) {
                    continue;
                }
                nexthop_grp_member_t member;
                if (buildNhgMember(*pair.second, member) != SAI_STATUS_SUCCESS) {
                    SWSS_LOG_ERROR("Failed to build NHG member %s while detaching next hop %s",
                                   pair.first.c_str(), nh_obj->get_id().c_str());
                    continue;
                }
                for (const auto& rpair : *routes) {
                    if (!rpair.second || !is_forward_route(rpair.second.get())) {
                        continue;
                    }
                    snapshot_counter(rpair.first);
                    if (IpRoutePathAddRemove(rpair.second.get(), &member, false, nullptr) !=
                        SAI_STATUS_SUCCESS) {
                        SWSS_LOG_ERROR("Failed to detach NHG member %s path from route %s",
                                       pair.first.c_str(), rpair.first.c_str());
                    }
                }
                state.nhg_members.emplace_back(pair.second, nhg_obj);
            }
        }
    }
}

void
SwitchVpp::reattachRoutesForNexthops(
        _In_ const DetachedNexthopRoutes& state)
{
    SWSS_LOG_ENTER();

    auto is_forward_route = [](const SaiObject* route_obj) -> bool {
        SWSS_LOG_ENTER();

        sai_attribute_t attr;
        attr.id = SAI_ROUTE_ENTRY_ATTR_PACKET_ACTION;
        if (route_obj->get_attr(attr) == SAI_STATUS_SUCCESS &&
            attr.value.s32 != SAI_PACKET_ACTION_FORWARD) {
            return false;
        }
        return true;
    };

    const std::map<sai_stat_id_t, uint64_t> empty_stats;

    for (const auto& route_obj : state.direct_routes) {
        uint32_t stats_index = UINT32_MAX;
        const std::string route_id = route_obj->get_id();
        if (IpRouteAddRemove(route_obj.get(), true, &stats_index) != SAI_STATUS_SUCCESS) {
            SWSS_LOG_ERROR("Failed to reattach direct route %s", route_id.c_str());
            continue;
        }
        auto it = state.counter_stats.find(route_id);
        bool has_old = (it != state.counter_stats.end() && it->second.has_old_stats);
        recordRouteStatsIndexAndResetBase(
            route_id, stats_index, has_old, has_old ? it->second.old_stats : empty_stats);
    }

    std::map<std::string, uint32_t> nhg_route_stats_index;
    for (const auto& entry : state.nhg_members) {
        const auto& mbr_obj = entry.first;
        const auto& nhg_obj = entry.second;
        auto routes = nhg_obj->get_child_objs(SAI_OBJECT_TYPE_ROUTE_ENTRY);
        if (!routes) {
            continue;
        }
        nexthop_grp_member_t member;
        if (buildNhgMember(*mbr_obj, member) != SAI_STATUS_SUCCESS) {
            SWSS_LOG_ERROR("Failed to build NHG member %s while reattaching",
                           mbr_obj->get_id().c_str());
            continue;
        }
        for (const auto& rpair : *routes) {
            if (!rpair.second || !is_forward_route(rpair.second.get())) {
                continue;
            }
            uint32_t stats_index = UINT32_MAX;
            if (IpRoutePathAddRemove(rpair.second.get(), &member, true, &stats_index) !=
                SAI_STATUS_SUCCESS) {
                SWSS_LOG_ERROR("Failed to reattach NHG member %s path to route %s",
                               mbr_obj->get_id().c_str(), rpair.first.c_str());
                continue;
            }
            nhg_route_stats_index[rpair.first] = stats_index;
        }
    }

    for (const auto& pair : nhg_route_stats_index) {
        auto it = state.counter_stats.find(pair.first);
        bool has_old = (it != state.counter_stats.end() && it->second.has_old_stats);
        recordRouteStatsIndexAndResetBase(
            pair.first, pair.second, has_old, has_old ? it->second.old_stats : empty_stats);
    }
}
