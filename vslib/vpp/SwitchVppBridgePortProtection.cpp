#include "SwitchVpp.h"
#include "SwitchVppUtils.h"

#include "meta/sai_serialize.h"

#include "swss/logger.h"

#include "vppxlate/SaiVppXlate.h"

#include <algorithm>
#include <cerrno>
#include <cstring>

using namespace saivs;

namespace
{
    // the passes of woken syncs at the end of a cleanup
    constexpr int BRIDGE_PORT_PROTECTION_WAKE_PASSES = 4;

    bool isProtectionPathAttr(
            _In_ sai_attr_id_t id)
    {
        SWSS_LOG_ENTER();

        return id == SAI_BRIDGE_PORT_ATTR_BRIDGE_PORT_PROTECTION_NEXT_HOP_GROUP_ID ||
            id == SAI_BRIDGE_PORT_ATTR_BRIDGE_PORT_PROTECTION_ADMIN_MODE ||
            id == SAI_BRIDGE_PORT_ATTR_BRIDGE_PORT_SET_SWITCHOVER;
    }

    // what a sync fails with again the same way, before any push, until SAI
    // changes, which syncs anyway
    bool failsUntilSaiChanges(
            _In_ sai_status_t status)
    {
        SWSS_LOG_ENTER();

        return status == SAI_STATUS_NOT_SUPPORTED ||
            status == SAI_STATUS_INVALID_PARAMETER ||
            status == SAI_STATUS_INSUFFICIENT_RESOURCES;
    }
}

sai_status_t SwitchVpp::setBridgePort(
        _In_ sai_object_id_t bridgePortId,
        _In_ const sai_attribute_t* attr)
{
    SWSS_LOG_ENTER();

    if (attr == nullptr || !isProtectionPathAttr(attr->id))
    {
        return SwitchStateBase::setBridgePort(bridgePortId, attr);
    }

    auto sid = sai_serialize_object_id(bridgePortId);

    auto& bridgePorts = m_objectHash.at(SAI_OBJECT_TYPE_BRIDGE_PORT);

    auto it = bridgePorts.find(sid);

    if (it == bridgePorts.end())
    {
        return SwitchStateBase::setBridgePort(bridgePortId, attr);
    }

    // the attribute and the committed path go back if VPP can't follow
    auto saved = it->second;

    CHECK_STATUS(SwitchStateBase::setBridgePort(bridgePortId, attr));

    // a group set brings all its members: one its tunnel can't take refuses it
    std::set<sai_object_id_t> strict;

    if (attr->id == SAI_BRIDGE_PORT_ATTR_BRIDGE_PORT_PROTECTION_NEXT_HOP_GROUP_ID)
    {
        strict = bridgePortProtectionNexthops(attr->value.oid);
    }

    sai_status_t status = syncBridgePortProtection(bridgePortId, false, strict);

    if (status != SAI_STATUS_SUCCESS)
    {
        bridgePorts[sid] = saved;

        syncPutBackBridgePortProtection(bridgePortId);
    }

    return status;
}

sai_status_t SwitchVpp::syncPutBackBridgePortProtection(
        _In_ sai_object_id_t bridgePortId)
{
    SWSS_LOG_ENTER();

    // VPP may hold the path refused, or the entry kept pushed without its
    // members: sync the one put back, which pushes nothing if unchanged, and
    // again after the request while that fails
    if (m_bp_protection.find(bridgePortId) == m_bp_protection.end())
    {
        return SAI_STATUS_SUCCESS;
    }

    sai_status_t back = syncBridgePortProtection(bridgePortId);

    auto entry = m_bp_protection.find(bridgePortId);

    // the path put back may not build any more, as with no room for its
    // members now: that fails before any push, and waits for a SAI change.
    // Out of step, VPP may hold the refused path, so a forced sync pushes the
    // entry kept instead, retried until it goes
    if (back != SAI_STATUS_SUCCESS && entry != m_bp_protection.end() &&
            !entry->second.synced && failsUntilSaiChanges(back))
    {
        back = syncBridgePortProtection(bridgePortId, true);
    }

    if (back != SAI_STATUS_SUCCESS)
    {
        SWSS_LOG_ERROR("bridge port %s: failed to push the protection path put back: %s",
                sai_serialize_object_id(bridgePortId).c_str(), sai_serialize_status(back).c_str());

        // the failed sync left the entry out of step if VPP may hold another,
        // so its retry pushes what it must
        auto kept = m_bp_protection.find(bridgePortId);

        if (kept != m_bp_protection.end())
        {
            queueBridgePortProtectionResync(kept->second.nhg_oid, back,
                    kept->second.force_pending);
        }
    }

    return back;
}

void SwitchVpp::resyncPutBackBridgePortProtections(
        _In_ sai_object_id_t nhgId)
{
    SWSS_LOG_ENTER();

    std::vector<sai_object_id_t> bridgePorts;

    for (const auto& kv: m_bp_protection)
    {
        if (kv.second.nhg_oid == nhgId)
        {
            bridgePorts.push_back(kv.first);
        }
    }

    for (auto bridgePortId: bridgePorts)
    {
        syncPutBackBridgePortProtection(bridgePortId);
    }
}

sai_status_t SwitchVpp::bridgePortProtectionVrfs(
        _In_ sai_object_id_t bridgePortId,
        _Out_ std::set<sai_object_id_t>& vrs)
{
    SWSS_LOG_ENTER();

    vrs.clear();

    bool unrouted = false;

    for (const auto& member: m_objectHash.at(SAI_OBJECT_TYPE_VLAN_MEMBER))
    {
        auto bp = stored_attr(SAI_OBJECT_TYPE_VLAN_MEMBER, member.first, SAI_VLAN_MEMBER_ATTR_BRIDGE_PORT_ID);
        auto vlan = stored_attr(SAI_OBJECT_TYPE_VLAN_MEMBER, member.first, SAI_VLAN_MEMBER_ATTR_VLAN_ID);

        if (bp == nullptr || bp->value.oid != bridgePortId || vlan == nullptr)
        {
            continue;
        }

        bool routed = false;

        for (const auto& rif: m_objectHash.at(SAI_OBJECT_TYPE_ROUTER_INTERFACE))
        {
            auto type = stored_attr(SAI_OBJECT_TYPE_ROUTER_INTERFACE, rif.first, SAI_ROUTER_INTERFACE_ATTR_TYPE);
            auto rif_vlan = stored_attr(SAI_OBJECT_TYPE_ROUTER_INTERFACE, rif.first, SAI_ROUTER_INTERFACE_ATTR_VLAN_ID);
            auto rif_vr = stored_attr(SAI_OBJECT_TYPE_ROUTER_INTERFACE, rif.first, SAI_ROUTER_INTERFACE_ATTR_VIRTUAL_ROUTER_ID);

            if (type == nullptr || type->value.s32 != SAI_ROUTER_INTERFACE_TYPE_VLAN ||
                    rif_vlan == nullptr || rif_vlan->value.oid != vlan->value.oid ||
                    rif_vr == nullptr || rif_vr->value.oid == SAI_NULL_OBJECT_ID)
            {
                continue;
            }

            routed = true;

            vrs.insert(rif_vr->value.oid);
        }

        unrouted = unrouted || !routed;
    }

    if (!vrs.empty() && !unrouted)
    {
        return SAI_STATUS_SUCCESS;
    }

    // VPP takes table 0 for a bridge domain with no BVI, as for a VLAN with
    // no SVI; a port in no VLAN counts as in the default VRF too
    sai_attribute_t attr;
    attr.id = SAI_SWITCH_ATTR_DEFAULT_VIRTUAL_ROUTER_ID;

    sai_status_t status = get(SAI_OBJECT_TYPE_SWITCH, m_switch_id, 1, &attr);

    if (status != SAI_STATUS_SUCCESS)
    {
        SWSS_LOG_ERROR("bridge port %s: failed to get the default virtual router",
                sai_serialize_object_id(bridgePortId).c_str());

        return status;
    }

    vrs.insert(attr.value.oid);

    return SAI_STATUS_SUCCESS;
}

int SwitchVpp::pushBridgePortProtection(
        _In_ sai_object_id_t bridgePortId,
        _In_ const std::string& sid,
        _In_ const BridgePortProtection& entry)
{
    SWSS_LOG_ENTER();

    std::vector<vpp_l2_protection_member_t> members(entry.members.size());

    for (size_t i = 0; i < entry.members.size(); i++)
    {
        members[i].tunnel_sw_if_index = entry.members[i].tunnel_sw_if_index;
        memcpy(members[i].dst_mac, entry.members[i].dst_mac.data(), sizeof(members[i].dst_mac));
        members[i].table_id = entry.members[i].table_id;
        memcpy(members[i].src_mac, entry.members[i].src_mac.data(), sizeof(members[i].src_mac));
    }

    int rc = vpp_sonic_ext_l2_protection_set(entry.sw_if_index, entry.active,
            members.data(), static_cast<uint32_t>(members.size()));

    // a set VPP takes replaces the entry; one that fails may be applied
    auto& holders = m_bp_protection_holders[entry.sw_if_index];

    if (rc == 0)
    {
        holders.clear();
    }

    holders.insert(bridgePortId);

    if (rc != 0)
    {
        SWSS_LOG_ERROR("bridge port %s: VPP l2-protection set on sw_if_index %u failed: %d",
                sid.c_str(), entry.sw_if_index, rc);
    }

    return rc;
}

void SwitchVpp::bridgePortProtectionDeleted(
        _In_ uint32_t sw_if_index,
        _In_ int rc)
{
    SWSS_LOG_ENTER();

    if (rc == 0 || rc == VPP_L2_PROTECTION_NO_SUCH_ENTRY || rc == -ENOTSUP)
    {
        m_bp_protection_holders.erase(sw_if_index);
    }
}

bool SwitchVpp::bridgePortProtectionMayBeHeld(
        _In_ uint32_t sw_if_index,
        _In_ sai_object_id_t bridgePortId) const
{
    SWSS_LOG_ENTER();

    auto holders = m_bp_protection_holders.find(sw_if_index);

    return holders == m_bp_protection_holders.end() || holders->second.count(bridgePortId) != 0;
}

bool SwitchVpp::bridgePortProtectionLeft(
        _In_ sai_object_id_t bridgePortId)
{
    SWSS_LOG_ENTER();

    auto sid = sai_serialize_object_id(bridgePortId);
    auto bridgePorts = m_objectHash.find(SAI_OBJECT_TYPE_BRIDGE_PORT);

    if (bridgePorts == m_objectHash.end() || bridgePorts->second.find(sid) == bridgePorts->second.end())
    {
        return true;
    }

    auto group = stored_attr(SAI_OBJECT_TYPE_BRIDGE_PORT, sid,
            SAI_BRIDGE_PORT_ATTR_BRIDGE_PORT_PROTECTION_NEXT_HOP_GROUP_ID);

    return group == nullptr || group->value.oid == SAI_NULL_OBJECT_ID;
}

std::vector<sai_object_id_t> SwitchVpp::bridgePortProtectionsLeft()
{
    SWSS_LOG_ENTER();

    std::vector<sai_object_id_t> left;

    for (const auto& kv: m_bp_protection)
    {
        if (bridgePortProtectionLeft(kv.first))
        {
            left.push_back(kv.first);
        }
    }

    return left;
}

sai_status_t SwitchVpp::checkBridgePortProtectionLeftForVlan(
        _In_ sai_object_id_t bridgePortId,
        _In_ sai_object_id_t vlanId)
{
    SWSS_LOG_ENTER();

    auto left = bridgePortProtectionsLeft();

    if (left.empty())
    {
        return SAI_STATUS_SUCCESS;
    }

    sai_object_id_t port_id;

    if (!bridge_port_to_port_id(bridgePortId, port_id))
    {
        return SAI_STATUS_SUCCESS;
    }

    auto hwif = m_ifaceRegistry.resolveHwIfName(port_id, 0);
    uint32_t sw_if_index = hwif.empty() ? ~0u : vpp_get_swif_idx_by_name(hwif.c_str());

    for (auto bp: left)
    {
        // its entry's interface, or another VPP may hold a push of it on
        if (sw_if_index != ~0u && bridgePortProtectionMayBeHeld(sw_if_index, bp) &&
                (m_bp_protection.at(bp).sw_if_index == sw_if_index ||
                 m_bp_protection_holders.count(sw_if_index)))
        {
            SWSS_LOG_ERROR("bridge port %s: VPP may still hold the protection entry bridge port %s left on sw_if_index %u, refusing a member of VLAN %s for now",
                    sai_serialize_object_id(bridgePortId).c_str(), sai_serialize_object_id(bp).c_str(),
                    sw_if_index, sai_serialize_object_id(vlanId).c_str());

            // retried by orchagent, after a cleanup that may remove it
            return SAI_STATUS_INSUFFICIENT_RESOURCES;
        }
    }

    return SAI_STATUS_SUCCESS;
}

void SwitchVpp::retryBridgePortProtectionCleanup(
        _In_ bool releases)
{
    SWSS_LOG_ENTER();

    // a request made inside another leaves it to the outer one
    if (VppTransaction::current().active())
    {
        return;
    }

    // The groups of the entries that left a member out for a tunnel whose
    // protection decap a release has taken away since this was last asked.
    // An entry keeps the key while its sync fails, so a later release of it
    // wakes the entry again; a failed sync's give-back of what it made itself
    // wakes nothing (see releaseBridgePortProtectionTunnels). Also those of
    // the entries whose sync had no room, once a member's tunnel would now be
    // left out: what a failed sync or a request undid is not there to see,
    // and a sync that is woken builds without what woke it. Each wake for
    // room is used up, and the sync that follows it records the members
    // again if it still has no room.
    auto woken = [this]() {
        SWSS_LOG_ENTER();

        std::set<sai_object_id_t> groups;

        auto freed = std::move(m_bp_protection_decaps_freed);

        m_bp_protection_decaps_freed.clear();

        for (auto& kv: m_bp_protection)
        {
            bool wake = std::any_of(kv.second.left_out.begin(), kv.second.left_out.end(),
                    [&freed](const TunnelManager::SharedEncapKey& key) { return freed.count(key) != 0; });

            if (std::any_of(kv.second.no_room.begin(), kv.second.no_room.end(),
                    [this](const std::pair<const TunnelManager::SharedEncapKey, sai_object_id_t>& t) {
                        return m_tunnel_mgr.protection_decap_refused(t.first, t.second);
                    }))
            {
                kv.second.no_room.clear();

                wake = true;
            }

            if (wake)
            {
                groups.insert(kv.second.nhg_oid);
            }
        }

        return groups;
    };

    for (auto nhg: woken())
    {
        m_bp_protection_resync_pending.insert(nhg);
    }

    // a resync queues what still fails, and what it leaves for later
    auto pending = std::move(m_bp_protection_resync_pending);

    m_bp_protection_resync_pending.clear();

    if (pending.count(SAI_NULL_OBJECT_ID))
    {
        pending = { SAI_NULL_OBJECT_ID };
    }

    for (auto nhg: pending)
    {
        resyncBridgePortProtections(nhg);
    }

    if (m_bp_protection.empty() && (!releases || m_bp_protection_unreleased.empty()))
    {
        return;
    }

    auto left = bridgePortProtectionsLeft();

    // a removal that gets to the tunnels retries the failed releases too
    bool released = false;

    // without releases, those of the removals wait for after the request
    struct DeferReleases
    {
        bool& defer;

        ~DeferReleases() { defer = false; }
    } deferReleases{m_bp_protection_defer_releases};

    m_bp_protection_defer_releases = !releases;

    for (auto bp: left)
    {
        if (removeBridgePortProtection(bp) == SAI_STATUS_SUCCESS)
        {
            released = releases;
        }
        else
        {
            SWSS_LOG_ERROR("bridge port %s is gone or has no protection group; its protection entry is kept to remove later",
                    sai_serialize_object_id(bp).c_str());
        }
    }

    if (releases && !released && !m_bp_protection_unreleased.empty())
    {
        releaseBridgePortProtectionTunnels({});
    }

    // what the releases above took away may let a member left out in, and
    // what those syncs take may leave room for another; what still wakes
    // after a few passes waits for the next request
    for (int pass = 0; pass < BRIDGE_PORT_PROTECTION_WAKE_PASSES; pass++)
    {
        auto groups = woken();

        if (groups.empty())
        {
            break;
        }

        for (auto nhg: groups)
        {
            resyncBridgePortProtections(nhg);
        }
    }
}

sai_status_t SwitchVpp::syncBridgePortProtection(
        _In_ sai_object_id_t bridgePortId,
        _In_ bool force,
        _In_ const std::set<sai_object_id_t>& strict)
{
    SWSS_LOG_ENTER();

    auto sid = sai_serialize_object_id(bridgePortId);

    auto& bridgePorts = m_objectHash.at(SAI_OBJECT_TYPE_BRIDGE_PORT);

    const sai_attribute_t* group = nullptr;

    if (bridgePorts.find(sid) != bridgePorts.end())
    {
        group = stored_attr(SAI_OBJECT_TYPE_BRIDGE_PORT, sid,
                SAI_BRIDGE_PORT_ATTR_BRIDGE_PORT_PROTECTION_NEXT_HOP_GROUP_ID);
    }

    if (group == nullptr || group->value.oid == SAI_NULL_OBJECT_ID)
    {
        return removeBridgePortProtection(bridgePortId);
    }

    auto type = stored_attr(SAI_OBJECT_TYPE_BRIDGE_PORT, sid, SAI_BRIDGE_PORT_ATTR_TYPE);

    if (type == nullptr || type->value.s32 != SAI_BRIDGE_PORT_TYPE_PORT)
    {
        SWSS_LOG_ERROR("bridge port %s: protection is supported on a bridge port of type PORT only",
                sid.c_str());

        return SAI_STATUS_NOT_SUPPORTED;
    }

    bool supported = false;

    if (bridgePortProtectionSupported(supported) != SAI_STATUS_SUCCESS)
    {
        SWSS_LOG_ERROR("bridge port %s: the sonic-ext l2-protection feature query failed", sid.c_str());

        return SAI_STATUS_FAILURE;
    }

    if (!supported)
    {
        SWSS_LOG_ERROR("bridge port %s: VPP has no sonic-ext l2-protection node, or it is off",
                sid.c_str());

        return SAI_STATUS_NOT_SUPPORTED;
    }

    BridgePortProtection next;

    next.nhg_oid = group->value.oid;

    auto cur = m_bp_protection.find(bridgePortId);

    force = force || (cur != m_bp_protection.end() && cur->second.force_pending);

    auto push = [this, bridgePortId, &sid](const BridgePortProtection& entry) {
        SWSS_LOG_ENTER();

        return pushBridgePortProtection(bridgePortId, sid, entry);
    };

    // VPP can apply a set it reports as failed, such as one whose reply
    // timed out, so after a push it may hold the new entry or the old one
    bool pushed = false;

    // the key of each member's tunnel, with the VRF it decapsulates into
    std::map<TunnelManager::SharedEncapKey, sai_object_id_t> taken;

    // Undo the new references, unless VPP may hold the new entry: then the
    // entry kept here holds them too, so that no tunnel VPP may use goes, and
    // the next sync pushes it even if unchanged. A caller that puts SAI back
    // syncs again to push what it put back. A forced sync is the one that
    // turns the node back on after a bridge domain change, so it pushes what
    // VPP has again. Each member carries its own VRF's frames only, so the
    // entry kept never takes a frame into another VRF, whatever VLANs the
    // port is in now. A push of the entry kept doesn't put an entry out of
    // step back in step: VPP may still hold an entry on another interface
    // that uses its tunnels. The undone references free only decaps this sync
    // made, so they wake no entry that left a member out. The entry kept
    // after a sync without room for its members syncs again once one of
    // them is left out.
    auto fail = [&](sai_status_t status) {
        SWSS_LOG_ENTER();

        bool vppMayHoldNext = pushed;

        if (cur != m_bp_protection.end())
        {
            if (status == SAI_STATUS_INSUFFICIENT_RESOURCES)
            {
                cur->second.no_room = taken;
            }
            else
            {
                cur->second.no_room.clear();
            }

            bool repushed = false;

            if (force)
            {
                repushed = push(cur->second) == 0;

                cur->second.force_pending = !repushed;

                if (!repushed)
                {
                    cur->second.synced = false;
                }
            }

            if (pushed && cur->second.sw_if_index != next.sw_if_index)
            {
                // on an interface the entry kept doesn't use, so delete it
                int rc = vpp_sonic_ext_l2_protection_del(next.sw_if_index);

                bridgePortProtectionDeleted(next.sw_if_index, rc);

                vppMayHoldNext = rc != 0 && rc != VPP_L2_PROTECTION_NO_SUCH_ENTRY;

                if (vppMayHoldNext)
                {
                    SWSS_LOG_ERROR("bridge port %s: failed to delete the protection VPP may hold on sw_if_index %u: %d",
                            sid.c_str(), next.sw_if_index, rc);
                }
            }
            else if (repushed)
            {
                // the push of the entry kept replaced it
                vppMayHoldNext = false;
            }

            if (vppMayHoldNext)
            {
                cur->second.synced = false;

                // one reference to each tunnel either entry uses is enough,
                // so pushes that keep failing don't pile them up
                std::vector<std::pair<sai_object_id_t, TunnelManager::SharedEncapKey>> extra;

                for (const auto& h: next.held)
                {
                    auto& held = cur->second.held;

                    bool kept = std::find(held.begin(), held.end(), h) != held.end();

                    if (kept)
                    {
                        extra.push_back(h);
                    }
                    else
                    {
                        held.push_back(h);
                    }
                }

                releaseBridgePortProtectionTunnels(extra, false);
            }
            else
            {
                releaseBridgePortProtectionTunnels(next.held, false);
            }
        }
        else if (pushed)
        {
            // an entry for the next sync to delete or replace
            BridgePortProtection placeholder;

            placeholder.nhg_oid = next.nhg_oid;
            placeholder.sw_if_index = next.sw_if_index;
            placeholder.held = std::move(next.held);
            placeholder.synced = false;

            m_bp_protection.emplace(bridgePortId, std::move(placeholder));
        }
        else
        {
            releaseBridgePortProtectionTunnels(next.held, false);
        }

        return status;
    };

    sai_object_id_t port_id;

    if (!bridge_port_to_port_id(bridgePortId, port_id))
    {
        return fail(SAI_STATUS_FAILURE);
    }

    // the port or bond; the VPP node covers its VLAN sub-interfaces itself
    auto hwif = m_ifaceRegistry.resolveHwIfName(port_id, 0);

    next.sw_if_index = hwif.empty() ? ~0u : vpp_get_swif_idx_by_name(hwif.c_str());

    if (next.sw_if_index == ~0u)
    {
        SWSS_LOG_ERROR("bridge port %s: no VPP interface for port %s",
                sid.c_str(), sai_serialize_object_id(port_id).c_str());

        return fail(SAI_STATUS_FAILURE);
    }

    std::set<sai_object_id_t> vrs;

    sai_status_t status = bridgePortProtectionVrfs(bridgePortId, vrs);

    if (status != SAI_STATUS_SUCCESS)
    {
        return fail(status);
    }

    status = refresh_bridge_port_protection_state(bridgePortId);

    if (status != SAI_STATUS_SUCCESS)
    {
        return fail(status);
    }

    auto state = stored_attr(SAI_OBJECT_TYPE_BRIDGE_PORT, sid,
            SAI_BRIDGE_PORT_ATTR_BRIDGE_PORT_PROTECTION_STATE);

    next.active = state && state->value.s32 == SAI_BRIDGE_PORT_PROTECTION_STATE_PROTECTION;

    // members in creation (OID) order, so the push doesn't depend on hash order
    std::vector<std::pair<sai_object_id_t, sai_object_id_t>> nexthops;

    auto nhg = get_sai_object(SAI_OBJECT_TYPE_NEXT_HOP_GROUP, sai_serialize_object_id(next.nhg_oid));
    auto children = nhg ? nhg->get_child_objs(SAI_OBJECT_TYPE_NEXT_HOP_GROUP_MEMBER) : nullptr;

    if (children)
    {
        for (const auto& child: *children)
        {
            auto nh = stored_attr(SAI_OBJECT_TYPE_NEXT_HOP_GROUP_MEMBER, child.first,
                    SAI_NEXT_HOP_GROUP_MEMBER_ATTR_NEXT_HOP_ID);

            if (nh == nullptr)
            {
                continue;
            }

            sai_object_id_t member_oid;
            sai_deserialize_object_id(child.first, member_oid);

            nexthops.emplace_back(member_oid, nh->value.oid);
        }
    }

    std::sort(nexthops.begin(), nexthops.end());

    // Members for each VRF of the port's VLANs, over that VRF's L3VNI: VPP
    // takes a frame's from the table of its bridge domain, and drops it on
    // the protection path when there are none. A VLAN member or router
    // interface change syncs again.
    for (auto vr: vrs)
    {
        std::array<uint8_t, 6> src_mac;

        status = m_tunnel_mgr.get_vxlan_inner_src_mac(vr, src_mac);

        if (status != SAI_STATUS_SUCCESS)
        {
            return fail(status);
        }

        for (const auto& nh: nexthops)
        {
            TunnelManager::ProtectionTunnel tunnel;

            status = m_tunnel_mgr.acquire_protection_vxlan_tunnel(nh.second, vr, tunnel);

            if (status == SAI_STATUS_ITEM_NOT_FOUND)
            {
                // added when the L3VNI maps or the VRF are complete
                SWSS_LOG_NOTICE("bridge port %s: protection next hop %s not usable in VRF %s yet",
                        sid.c_str(), sai_serialize_object_id(nh.second).c_str(),
                        sai_serialize_object_id(vr).c_str());
                continue;
            }

            if (status == SAI_STATUS_ITEM_ALREADY_EXISTS)
            {
                // held back on its own until the tunnel holding its key
                // goes, which syncs again: the other members, and the
                // removal of any, still reach VPP
                SWSS_LOG_NOTICE("bridge port %s: protection next hop %s waits in VRF %s for a VXLAN key another tunnel holds",
                        sid.c_str(), sai_serialize_object_id(nh.second).c_str(),
                        sai_serialize_object_id(vr).c_str());
                continue;
            }

            if (status == SAI_STATUS_OBJECT_IN_USE)
            {
                if (strict.count(nh.second))
                {
                    return fail(SAI_STATUS_FAILURE);
                }

                // A change elsewhere since the request that brought it: left
                // out on its own, as retrying can't help until SAI changes,
                // which syncs again, or a protection decap goes
                SWSS_LOG_WARN("bridge port %s: protection next hop %s left out in VRF %s: its tunnel decapsulates into another VRF or is an L2VNI's",
                        sid.c_str(), sai_serialize_object_id(nh.second).c_str(),
                        sai_serialize_object_id(vr).c_str());

                next.left_out.insert(tunnel.key);
                continue;
            }

            if (status != SAI_STATUS_SUCCESS)
            {
                return fail(status);
            }

            BridgePortProtectionMember member;

            member.tunnel_sw_if_index = tunnel.sw_if_index;
            member.dst_mac = tunnel.dst_mac;
            member.table_id = tunnel.table_id;
            member.src_mac = src_mac;

            next.held.emplace_back(nh.second, tunnel.key);
            next.members.push_back(member);

            taken.emplace(tunnel.key, vr);

            // Stop at the first member over the limit rather than take a
            // tunnel for every next hop in every VRF. Only one of the members
            // taken can make room by being left out, as no later one can
            // bring them under the limit.
            if (next.members.size() > static_cast<size_t>(VPP_L2_PROTECTION_MAX_MEMBERS))
            {
                SWSS_LOG_ERROR("bridge port %s: more than %d protection members over its VRFs",
                        sid.c_str(), VPP_L2_PROTECTION_MAX_MEMBERS);

                return fail(SAI_STATUS_INSUFFICIENT_RESOURCES);
            }
        }
    }

    bool unchanged = cur != m_bp_protection.end() &&
        cur->second.synced &&
        cur->second.sw_if_index == next.sw_if_index &&
        cur->second.active == next.active &&
        cur->second.members == next.members;

    if (force || !unchanged)
    {
        int rc = push(next);

        if (rc != 0)
        {
            // a VPP with no node to take it has applied nothing
            pushed = rc != -ENOTSUP;

            return fail(pushed ? SAI_STATUS_FAILURE : SAI_STATUS_NOT_SUPPORTED);
        }

        SWSS_LOG_NOTICE("bridge port %s: protection on sw_if_index %u %s, %zu members",
                sid.c_str(), next.sw_if_index, next.active ? "active" : "standby",
                next.members.size());
    }

    if (cur != m_bp_protection.end())
    {
        // the interfaces besides this one VPP may still hold a push of the
        // bridge port on: the one it moves from, and those of a move whose
        // delete failed before
        std::set<uint32_t> left;

        if (cur->second.sw_if_index != next.sw_if_index)
        {
            left.insert(cur->second.sw_if_index);
        }

        for (const auto& h: m_bp_protection_holders)
        {
            if (h.first != next.sw_if_index && h.second.count(bridgePortId))
            {
                left.insert(h.first);
            }
        }

        bool stillHeld = false;

        for (auto sw_if_index: left)
        {
            if (!bridgePortProtectionMayBeHeld(sw_if_index, bridgePortId))
            {
                continue;
            }

            int rc = vpp_sonic_ext_l2_protection_del(sw_if_index);

            bridgePortProtectionDeleted(sw_if_index, rc);

            if (rc != 0 && rc != VPP_L2_PROTECTION_NO_SUCH_ENTRY)
            {
                SWSS_LOG_ERROR("bridge port %s: failed to delete protection from old sw_if_index %u: %d",
                        sid.c_str(), sw_if_index, rc);

                stillHeld = true;
            }
        }

        if (stillHeld)
        {
            // The entry VPP may still hold there can use any tunnel this one
            // held: one reference to each stays until a sync deletes it
            std::vector<std::pair<sai_object_id_t, TunnelManager::SharedEncapKey>> extra;

            for (const auto& h: cur->second.held)
            {
                bool kept = std::find(next.held.begin(), next.held.end(), h) != next.held.end();

                (kept ? extra : next.held).push_back(h);
            }

            releaseBridgePortProtectionTunnels(extra);

            queueBridgePortProtectionResync(next.nhg_oid, SAI_STATUS_FAILURE);
        }
        else
        {
            // after the new references, so a tunnel still in use stays
            releaseBridgePortProtectionTunnels(cur->second.held);
        }
    }

    m_bp_protection[bridgePortId] = std::move(next);

    return SAI_STATUS_SUCCESS;
}

sai_status_t SwitchVpp::dropBridgePortProtectionOn(
        _In_ sai_object_id_t bridgePortId,
        _In_ uint32_t sw_if_index)
{
    SWSS_LOG_ENTER();

    auto bpsid = sai_serialize_object_id(bridgePortId);

    // VPP can't hold this entry when another bridge port's push replaced
    // it, as after a failed create left it: the entry VPP holds is theirs
    bool replaced = !bridgePortProtectionMayBeHeld(sw_if_index, bridgePortId);

    // A delete would leave another bridge port protected on the interface
    // without its entry, with nothing to push it again, so sync that one
    // instead: its push replaces VPP's entry. The sync builds its entry again
    // from SAI, as the one recorded may be out of step, and pushes one in
    // step again. If VPP may still hold this entry after it, this entry
    // stays for the next try, unless VPP has no node to hold one.
    if (!replaced)
    {
        auto bridgePorts = m_objectHash.find(SAI_OBJECT_TYPE_BRIDGE_PORT);
        sai_object_id_t other = SAI_NULL_OBJECT_ID;

        // its entry is on the interface, or, out of step after a failed
        // move, VPP may hold the push of it there it still needs; one in
        // step on another interface no longer uses a push there
        auto onInterface = [this, sw_if_index](sai_object_id_t bp)
        {
            auto e = m_bp_protection.find(bp);

            if (e == m_bp_protection.end())
            {
                return false;
            }

            auto h = m_bp_protection_holders.find(sw_if_index);

            return e->second.sw_if_index == sw_if_index || (!e->second.synced &&
                h != m_bp_protection_holders.end() && h->second.count(bp));
        };

        for (const auto& kv: m_bp_protection)
        {
            if (kv.first == bridgePortId || !onInterface(kv.first) ||
                    bridgePorts == m_objectHash.end())
            {
                continue;
            }

            auto osid = sai_serialize_object_id(kv.first);

            if (bridgePorts->second.find(osid) == bridgePorts->second.end())
            {
                continue;
            }

            auto group = stored_attr(SAI_OBJECT_TYPE_BRIDGE_PORT, osid,
                    SAI_BRIDGE_PORT_ATTR_BRIDGE_PORT_PROTECTION_NEXT_HOP_GROUP_ID);

            if (group != nullptr && group->value.oid != SAI_NULL_OBJECT_ID)
            {
                other = kv.first;
                break;
            }
        }

        if (other != SAI_NULL_OBJECT_ID)
        {
            // neither removes an entry, so the caller's entry stays valid
            sai_status_t status = syncBridgePortProtection(other, m_bp_protection.at(other).synced);

            replaced = !bridgePortProtectionMayBeHeld(sw_if_index, bridgePortId);

            if (!replaced && status != SAI_STATUS_NOT_SUPPORTED && onInterface(other))
            {
                SWSS_LOG_ERROR("bridge port %s: kept, as the sync of bridge port %s on sw_if_index %u in its place failed: %s",
                        bpsid.c_str(), sai_serialize_object_id(other).c_str(), sw_if_index,
                        sai_serialize_status(status).c_str());

                return SAI_STATUS_FAILURE;
            }
        }
    }

    int rc = replaced ? 0 : vpp_sonic_ext_l2_protection_del(sw_if_index);

    if (!replaced)
    {
        bridgePortProtectionDeleted(sw_if_index, rc);
    }

    if (replaced)
    {
        SWSS_LOG_NOTICE("bridge port %s: VPP's l2-protection entry on sw_if_index %u is another bridge port's",
                bpsid.c_str(), sw_if_index);
    }
    // VPP has no entry, as after a push it failed, or has no node to hold one
    else if (rc == VPP_L2_PROTECTION_NO_SUCH_ENTRY || rc == -ENOTSUP)
    {
        SWSS_LOG_NOTICE("bridge port %s: VPP has no l2-protection entry on sw_if_index %u: %d",
                bpsid.c_str(), sw_if_index, rc);
    }
    else if (rc != 0)
    {
        SWSS_LOG_ERROR("bridge port %s: VPP l2-protection del on sw_if_index %u failed: %d",
                bpsid.c_str(), sw_if_index, rc);

        // VPP may have deleted it all the same
        return SAI_STATUS_FAILURE;
    }

    return SAI_STATUS_SUCCESS;
}

sai_status_t SwitchVpp::removeBridgePortProtection(
        _In_ sai_object_id_t bridgePortId)
{
    SWSS_LOG_ENTER();

    auto it = m_bp_protection.find(bridgePortId);

    if (it == m_bp_protection.end())
    {
        return SAI_STATUS_SUCCESS;
    }

    // and the interfaces VPP may still hold a push of it on, as after a
    // failed move whose delete failed too
    std::vector<uint32_t> interfaces = { it->second.sw_if_index };

    for (const auto& h: m_bp_protection_holders)
    {
        if (h.first != it->second.sw_if_index && h.second.count(bridgePortId))
        {
            interfaces.push_back(h.first);
        }
    }

    for (auto sw_if_index: interfaces)
    {
        if (dropBridgePortProtectionOn(bridgePortId, sw_if_index) != SAI_STATUS_SUCCESS)
        {
            it->second.synced = false;

            return SAI_STATUS_FAILURE;
        }
    }

    releaseBridgePortProtectionTunnels(it->second.held);

    m_bp_protection.erase(it);

    for (auto h = m_bp_protection_holders.begin(); h != m_bp_protection_holders.end();)
    {
        h->second.erase(bridgePortId);

        h = h->second.empty() ? m_bp_protection_holders.erase(h) : std::next(h);
    }

    SWSS_LOG_NOTICE("bridge port %s: protection removed",
            sai_serialize_object_id(bridgePortId).c_str());

    return SAI_STATUS_SUCCESS;
}

sai_status_t SwitchVpp::resyncBridgePortProtections(
        _In_ sai_object_id_t nhgId,
        _In_ const std::set<sai_object_id_t>& strict)
{
    SWSS_LOG_ENTER();

    // Inside a request, a resync of every group waits for the request to
    // end: the protection keeps its tunnel references apart from the
    // request, so they must not rely on what its rollback may undo
    if (nhgId == SAI_NULL_OBJECT_ID && VppTransaction::current().active())
    {
        m_bp_protection_resync_pending.insert(SAI_NULL_OBJECT_ID);

        return SAI_STATUS_SUCCESS;
    }

    sai_status_t result = SAI_STATUS_SUCCESS;

    std::vector<std::pair<sai_object_id_t, sai_object_id_t>> bridgePorts;

    for (const auto& kv: m_bp_protection)
    {
        if (nhgId == SAI_NULL_OBJECT_ID || kv.second.nhg_oid == nhgId)
        {
            bridgePorts.emplace_back(kv.first, kv.second.nhg_oid);
        }
    }

    for (const auto& bp: bridgePorts)
    {
        sai_status_t status = syncBridgePortProtection(bp.first, false, strict);

        if (status != SAI_STATUS_SUCCESS)
        {
            SWSS_LOG_ERROR("bridge port %s: protection resync failed: %s",
                    sai_serialize_object_id(bp.first).c_str(),
                    sai_serialize_status(status).c_str());

            auto entry = m_bp_protection.find(bp.first);

            queueBridgePortProtectionResync(bp.second, status,
                    entry != m_bp_protection.end() && entry->second.force_pending);

            if (result == SAI_STATUS_SUCCESS ||
                    (failsUntilSaiChanges(result) && !failsUntilSaiChanges(status)))
            {
                result = status;
            }
        }
    }

    return result;
}

void SwitchVpp::queueBridgePortProtectionResync(
        _In_ sai_object_id_t nhgId,
        _In_ sai_status_t status,
        _In_ bool always)
{
    SWSS_LOG_ENTER();

    if (!always && failsUntilSaiChanges(status))
    {
        return;
    }

    m_bp_protection_resync_pending.insert(nhgId);
}

void SwitchVpp::queueBridgePortProtectionRepush(
        _In_ sai_object_id_t bridgePortId,
        _In_ sai_status_t status)
{
    SWSS_LOG_ENTER();

    auto it = m_bp_protection.find(bridgePortId);

    if (it == m_bp_protection.end())
    {
        return;
    }

    // a sync pushes even an unchanged entry again, turning the node back on
    it->second.synced = false;

    queueBridgePortProtectionResync(it->second.nhg_oid, status, it->second.force_pending);
}

std::set<sai_object_id_t> SwitchVpp::bridgePortProtectionNexthops(
        _In_ sai_object_id_t nhgId)
{
    SWSS_LOG_ENTER();

    std::set<sai_object_id_t> nexthops;

    if (nhgId == SAI_NULL_OBJECT_ID)
    {
        return nexthops;
    }

    auto nhg = get_sai_object(SAI_OBJECT_TYPE_NEXT_HOP_GROUP, sai_serialize_object_id(nhgId));
    auto children = nhg ? nhg->get_child_objs(SAI_OBJECT_TYPE_NEXT_HOP_GROUP_MEMBER) : nullptr;

    if (children)
    {
        for (const auto& child: *children)
        {
            auto nh = stored_attr(SAI_OBJECT_TYPE_NEXT_HOP_GROUP_MEMBER, child.first,
                    SAI_NEXT_HOP_GROUP_MEMBER_ATTR_NEXT_HOP_ID);

            if (nh != nullptr)
            {
                nexthops.insert(nh->value.oid);
            }
        }
    }

    return nexthops;
}

bool SwitchVpp::isBridgePortProtectionGroup(
        _In_ sai_object_id_t nhgId)
{
    SWSS_LOG_ENTER();

    if (nhgId == SAI_NULL_OBJECT_ID)
    {
        return false;
    }

    auto type = stored_attr(SAI_OBJECT_TYPE_NEXT_HOP_GROUP, sai_serialize_object_id(nhgId),
            SAI_NEXT_HOP_GROUP_ATTR_TYPE);

    return type != nullptr && type->value.s32 == SAI_NEXT_HOP_GROUP_TYPE_BRIDGE_PORT;
}

sai_status_t SwitchVpp::checkBridgePortProtectionGroupSize(
        _In_ sai_object_id_t nhgId,
        _In_ const std::string& memberId)
{
    SWSS_LOG_ENTER();

    if (!isBridgePortProtectionGroup(nhgId))
    {
        return SAI_STATUS_SUCCESS;
    }

    auto nhg = get_sai_object(SAI_OBJECT_TYPE_NEXT_HOP_GROUP, sai_serialize_object_id(nhgId));
    auto children = nhg ? nhg->get_child_objs(SAI_OBJECT_TYPE_NEXT_HOP_GROUP_MEMBER) : nullptr;

    if (children == nullptr || children->count(memberId) ||
            children->size() < static_cast<size_t>(VPP_L2_PROTECTION_MAX_MEMBERS))
    {
        return SAI_STATUS_SUCCESS;
    }

    SWSS_LOG_ERROR("next hop group %s has %zu members, at most %d are supported",
            sai_serialize_object_id(nhgId).c_str(), children->size(), VPP_L2_PROTECTION_MAX_MEMBERS);

    return SAI_STATUS_INSUFFICIENT_RESOURCES;
}

sai_status_t SwitchVpp::createNextHopGroupMemberWithProtection(
        _In_ const std::string& serializedObjectId,
        _In_ sai_object_id_t switch_id,
        _In_ uint32_t attr_count,
        _In_ const sai_attribute_t *attr_list)
{
    SWSS_LOG_ENTER();

    auto group = sai_metadata_get_attr_by_id(
            SAI_NEXT_HOP_GROUP_MEMBER_ATTR_NEXT_HOP_GROUP_ID, attr_count, attr_list);

    sai_object_id_t nhgId = group ? group->value.oid : SAI_NULL_OBJECT_ID;

    CHECK_STATUS(checkBridgePortProtectionGroupSize(nhgId, serializedObjectId));

    bool existed = get_sai_object(SAI_OBJECT_TYPE_NEXT_HOP_GROUP_MEMBER, serializedObjectId) != nullptr;

    // a next hop the group has already, through another member, is not new
    std::set<sai_object_id_t> had;

    if (isBridgePortProtectionGroup(nhgId))
    {
        had = bridgePortProtectionNexthops(nhgId);
    }

    CHECK_STATUS(createNexthopGroupMember(serializedObjectId, switch_id, attr_count, attr_list));

    auto nh = sai_metadata_get_attr_by_id(
            SAI_NEXT_HOP_GROUP_MEMBER_ATTR_NEXT_HOP_ID, attr_count, attr_list);

    std::set<sai_object_id_t> strict;

    if (nh != nullptr && !existed && had.count(nh->value.oid) == 0)
    {
        strict.insert(nh->value.oid);
    }

    sai_status_t status = (nhgId == SAI_NULL_OBJECT_ID)
        ? SAI_STATUS_SUCCESS
        : resyncBridgePortProtections(nhgId, strict);

    if (status != SAI_STATUS_SUCCESS && !existed)
    {
        SWSS_LOG_ERROR("next hop group member %s: the protection of group %s can't take it: %s",
                serializedObjectId.c_str(), sai_serialize_object_id(nhgId).c_str(),
                sai_serialize_status(status).c_str());

        if (removeNexthopGroupMember(serializedObjectId) == SAI_STATUS_SUCCESS)
        {
            resyncPutBackBridgePortProtections(nhgId);

            return status;
        }

        // the member is in SAI and in the group's routes; only its group's
        // protection lags, synced again after every later request
        SWSS_LOG_ERROR("next hop group member %s: failed to remove it again; keeping it, "
                "and syncing the protection of group %s again later",
                serializedObjectId.c_str(), sai_serialize_object_id(nhgId).c_str());

        m_bp_protection_resync_pending.insert(nhgId);
    }

    m_crmTracker.onNhgMemberCreated();

    return SAI_STATUS_SUCCESS;
}

sai_status_t SwitchVpp::setNextHopGroupMemberWithProtection(
        _In_ const std::string& serializedObjectId,
        _In_ const sai_attribute_t* attr)
{
    SWSS_LOG_ENTER();

    auto group = stored_attr(SAI_OBJECT_TYPE_NEXT_HOP_GROUP_MEMBER, serializedObjectId,
            SAI_NEXT_HOP_GROUP_MEMBER_ATTR_NEXT_HOP_GROUP_ID);
    auto nh = stored_attr(SAI_OBJECT_TYPE_NEXT_HOP_GROUP_MEMBER, serializedObjectId,
            SAI_NEXT_HOP_GROUP_MEMBER_ATTR_NEXT_HOP_ID);

    if (group == nullptr || nh == nullptr || !isBridgePortProtectionGroup(group->value.oid))
    {
        return set_internal(SAI_OBJECT_TYPE_NEXT_HOP_GROUP_MEMBER, serializedObjectId, attr);
    }

    sai_object_id_t nhgId = group->value.oid;

    sai_attribute_t saved = *nh;

    // a next hop the group has already, through another member, is not new
    auto had = bridgePortProtectionNexthops(nhgId);

    CHECK_STATUS(set_internal(SAI_OBJECT_TYPE_NEXT_HOP_GROUP_MEMBER, serializedObjectId, attr));

    std::set<sai_object_id_t> strict;

    if (attr->id == SAI_NEXT_HOP_GROUP_MEMBER_ATTR_NEXT_HOP_ID && had.count(attr->value.oid) == 0)
    {
        strict.insert(attr->value.oid);
    }

    sai_status_t status = resyncBridgePortProtections(nhgId, strict);

    if (status != SAI_STATUS_SUCCESS)
    {
        if (set_internal(SAI_OBJECT_TYPE_NEXT_HOP_GROUP_MEMBER, serializedObjectId, &saved) != SAI_STATUS_SUCCESS)
        {
            SWSS_LOG_ERROR("next hop group member %s: failed to restore its next hop",
                    serializedObjectId.c_str());
        }

        resyncPutBackBridgePortProtections(nhgId);
    }

    return status;
}

sai_status_t SwitchVpp::removeNextHopGroupMemberWithProtection(
        _In_ const std::string& serializedObjectId)
{
    SWSS_LOG_ENTER();

    auto group = stored_attr(SAI_OBJECT_TYPE_NEXT_HOP_GROUP_MEMBER, serializedObjectId,
            SAI_NEXT_HOP_GROUP_MEMBER_ATTR_NEXT_HOP_GROUP_ID);

    sai_object_id_t nhgId = group ? group->value.oid : SAI_NULL_OBJECT_ID;

    // the member's attributes, to create it again if VPP can't follow
    AttrHash saved;

    if (isBridgePortProtectionGroup(nhgId))
    {
        auto& members = m_objectHash.at(SAI_OBJECT_TYPE_NEXT_HOP_GROUP_MEMBER);

        auto it = members.find(serializedObjectId);

        if (it != members.end())
        {
            saved = it->second;
        }
    }

    CHECK_STATUS(removeNexthopGroupMember(serializedObjectId));

    sai_status_t status = (nhgId == SAI_NULL_OBJECT_ID)
        ? SAI_STATUS_SUCCESS
        : resyncBridgePortProtections(nhgId);

    // A failure that waits for a SAI change came before any push, as it did
    // before the removal, which only takes members away: the removal goes,
    // as one that makes room must
    if (status != SAI_STATUS_SUCCESS && !saved.empty() && !failsUntilSaiChanges(status))
    {
        SWSS_LOG_ERROR("next hop group member %s: the protection of group %s can't drop it: %s",
                serializedObjectId.c_str(), sai_serialize_object_id(nhgId).c_str(),
                sai_serialize_status(status).c_str());

        std::vector<sai_attribute_t> attrs;

        for (const auto& kv: saved)
        {
            attrs.push_back(*kv.second->getAttr());
        }

        if (createNexthopGroupMember(serializedObjectId, m_switch_id,
                    static_cast<uint32_t>(attrs.size()), attrs.data()) == SAI_STATUS_SUCCESS)
        {
            resyncPutBackBridgePortProtections(nhgId);

            return status;
        }

        // the member is gone from SAI; only its group's protection lags,
        // synced again after every later request
        SWSS_LOG_ERROR("next hop group member %s: failed to create it again; it is removed, "
                "and the protection of group %s syncs again later",
                serializedObjectId.c_str(), sai_serialize_object_id(nhgId).c_str());

        m_bp_protection_resync_pending.insert(nhgId);
    }
    else if (status != SAI_STATUS_SUCCESS)
    {
        SWSS_LOG_ERROR("next hop group %s: protection resync after removing member %s failed: %s",
                sai_serialize_object_id(nhgId).c_str(), serializedObjectId.c_str(),
                sai_serialize_status(status).c_str());
    }

    m_crmTracker.onNhgMemberRemoved();

    return SAI_STATUS_SUCCESS;
}

sai_status_t SwitchVpp::setTunnelMacWithProtection(
        _In_ const std::string& serializedObjectId,
        _In_ const sai_attribute_t* attr)
{
    SWSS_LOG_ENTER();

    sai_object_id_t tunnelId = SAI_NULL_OBJECT_ID;
    sai_deserialize_object_id(serializedObjectId, tunnelId);

    // only the groups with a member through the tunnel: the failure of
    // another bridge port is not this set's
    std::set<sai_object_id_t> groups;

    for (const auto& kv: m_bp_protection)
    {
        const sai_object_id_t nhgId = kv.second.nhg_oid;

        if (groups.count(nhgId))
        {
            continue;
        }

        auto nhg = get_sai_object(SAI_OBJECT_TYPE_NEXT_HOP_GROUP, sai_serialize_object_id(nhgId));
        auto children = nhg ? nhg->get_child_objs(SAI_OBJECT_TYPE_NEXT_HOP_GROUP_MEMBER) : nullptr;

        if (children == nullptr)
        {
            continue;
        }

        for (const auto& child: *children)
        {
            auto nh = stored_attr(SAI_OBJECT_TYPE_NEXT_HOP_GROUP_MEMBER, child.first,
                    SAI_NEXT_HOP_GROUP_MEMBER_ATTR_NEXT_HOP_ID);
            auto tunnel = nh ? stored_attr(SAI_OBJECT_TYPE_NEXT_HOP, sai_serialize_object_id(nh->value.oid),
                    SAI_NEXT_HOP_ATTR_TUNNEL_ID) : nullptr;

            if (tunnel && tunnel->value.oid == tunnelId)
            {
                groups.insert(nhgId);
                break;
            }
        }
    }

    SaiAttrBackup backup;

    CHECK_STATUS(backupAttr(SAI_OBJECT_TYPE_TUNNEL, serializedObjectId, attr->id, backup));

    CHECK_STATUS(set_internal(SAI_OBJECT_TYPE_TUNNEL, serializedObjectId, attr));

    sai_status_t status = SAI_STATUS_SUCCESS;

    for (auto nhgId: groups)
    {
        sai_status_t s = resyncBridgePortProtections(nhgId);

        if (s != SAI_STATUS_SUCCESS && status == SAI_STATUS_SUCCESS)
        {
            status = s;
        }
    }

    if (status != SAI_STATUS_SUCCESS)
    {
        SWSS_LOG_ERROR("tunnel %s: protection can't take its new VXLAN tunnel MAC: %s",
                serializedObjectId.c_str(), sai_serialize_status(status).c_str());

        if (restoreAttr(backup) != SAI_STATUS_SUCCESS)
        {
            SWSS_LOG_ERROR("tunnel %s: failed to restore its VXLAN tunnel MAC",
                    serializedObjectId.c_str());
        }

        for (auto nhgId: groups)
        {
            resyncPutBackBridgePortProtections(nhgId);
        }
    }

    return status;
}

sai_status_t SwitchVpp::bridgePortProtectionSupported(
        _Out_ bool& supported)
{
    SWSS_LOG_ENTER();

    supported = false;

    if (!vpp_sonic_ext_l2_protection_supported())
    {
        return SAI_STATUS_SUCCESS;
    }

    // A failed query is not an answer: the caller fails, and is asked again
    return sonicExtFeatureEnabled("l2-protection", supported);
}

void SwitchVpp::releaseBridgePortProtectionTunnels(
        _In_ const std::vector<std::pair<sai_object_id_t, TunnelManager::SharedEncapKey>>& held,
        _In_ bool wake)
{
    SWSS_LOG_ENTER();

    // a deferred release goes after other syncs may have seen its tunnels,
    // so it wakes those that left them out, whoever gives them back
    if (m_bp_protection_defer_releases)
    {
        m_bp_protection_unreleased.insert(m_bp_protection_unreleased.end(), held.begin(), held.end());

        return;
    }

    auto pending = std::move(m_bp_protection_unreleased);

    m_bp_protection_unreleased.clear();

    auto release = [this](const std::pair<sai_object_id_t, TunnelManager::SharedEncapKey>& h, bool wakes) {
        SWSS_LOG_ENTER();

        bool decapFreed = false;

        sai_status_t status = m_tunnel_mgr.release_protection_vxlan_tunnel(h.first, h.second, &decapFreed);

        if (decapFreed && wakes)
        {
            m_bp_protection_decaps_freed.insert(h.second);
        }

        if (status != SAI_STATUS_SUCCESS)
        {
            SWSS_LOG_ERROR("failed to release the protection tunnel of next hop %s, will retry",
                    sai_serialize_object_id(h.first).c_str());

            m_bp_protection_unreleased.push_back(h);
        }
    };

    // held first: a reference taken before the caller's sync, which a
    // pending one is, then makes the last release of any decap it shares,
    // and wakes those that left it out
    for (const auto& h: held)
    {
        release(h, wake);
    }

    for (const auto& h: pending)
    {
        release(h, true);
    }
}
