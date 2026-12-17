/*
 * CoPP: SAI_OBJECT_TYPE_HOSTIF_TRAP_GROUP / SAI_OBJECT_TYPE_HOSTIF_TRAP
 * bookkeeping and VPP classify/punt binding.
 */

#include "SwitchVpp.h"
#include "SwitchVppUtils.h"
#include "SwitchVppHostifTrap.h"

#include "meta/sai_serialize.h"

#include "swss/logger.h"
#include "swss/exec.h"

#include <sstream>
#include <cstdio>
#include <cstring>
#include <array>
#include <vector>
#include <tuple>

using namespace saivs;

namespace
{
    // Builds the 16-byte (mask_n_vectors=1 in VPP's u32x4 classify unit)
    // hex match key for a given trap_type's ethertype, matched at byte
    // offset 12-13 of the Ethernet frame (dst_mac[6]+src_mac[6] then
    // ethertype/length). Returns false if this trap_type has no
    // match-key mapping yet (caller should fall back to the logged
    // no-op).
    bool buildClassifyMatchForTrapType(
            _In_ sai_hostif_trap_type_t trap_type,
            _Out_ std::array<uint8_t, 16> &match)
    {
        SWSS_LOG_ENTER();

        match.fill(0);

        uint16_t ethertype;

        switch (trap_type)
        {
            case SAI_HOSTIF_TRAP_TYPE_ARP_REQUEST:
            case SAI_HOSTIF_TRAP_TYPE_ARP_RESPONSE:
                ethertype = 0x0806;
                break;

            case SAI_HOSTIF_TRAP_TYPE_LACP:
                ethertype = 0x8809;
                break;

            case SAI_HOSTIF_TRAP_TYPE_LLDP:
                ethertype = 0x88cc;
                break;

            case SAI_HOSTIF_TRAP_TYPE_UDLD:
                ethertype = 0x0067;
                break;

            case SAI_HOSTIF_TRAP_TYPE_TTL_ERROR:
                // DefaultTest sends a plain TCP/IP packet with ip_ttl=1
                // over ethertype 0x0800 (IPv4)
                ethertype = 0x0800;
                break;

            default:
                return false;
        }


        match[12] = (uint8_t)(ethertype >> 8);
        match[13] = (uint8_t)(ethertype & 0xFF);

        return true;
    }

    bool isIp4TtlExpiringTrap(sai_hostif_trap_type_t trap_type)
    {
        SWSS_LOG_ENTER();

        return trap_type == SAI_HOSTIF_TRAP_TYPE_TTL_ERROR;
    }

    bool isBgpTrap(sai_hostif_trap_type_t trap_type)
    {
        SWSS_LOG_ENTER();

        return trap_type == SAI_HOSTIF_TRAP_TYPE_BGP || trap_type == SAI_HOSTIF_TRAP_TYPE_BGPV6;
    }

    bool isDhcpTrap(sai_hostif_trap_type_t trap_type)
    {
        SWSS_LOG_ENTER();

        return trap_type == SAI_HOSTIF_TRAP_TYPE_DHCP ||
            trap_type == SAI_HOSTIF_TRAP_TYPE_DHCPV6;
    }

    bool isOspfTrap(sai_hostif_trap_type_t trap_type)
    {
        SWSS_LOG_ENTER();

        return trap_type == SAI_HOSTIF_TRAP_TYPE_OSPF ||
            trap_type == SAI_HOSTIF_TRAP_TYPE_OSPFV6;
    }

    bool isSemanticTrap(sai_hostif_trap_type_t trap_type)
    {
        SWSS_LOG_ENTER();

        return isDhcpTrap(trap_type) ||
            trap_type == SAI_HOSTIF_TRAP_TYPE_NEIGHBOR_MISS;
    }

    bool isActiveTrap(const vpp_trap_entry_t &trap)
    {
        SWSS_LOG_ENTER();

        return trap.packet_action == SAI_PACKET_ACTION_TRAP ||
            trap.packet_action == SAI_PACKET_ACTION_COPY;
    }

}

/*
 * NEIGHBOR_MISS and each DHCP family have one semantic provider row rather
 * than an ethertype-keyed row. Re-derive that singleton from the installed
 * SAI owners so replacement create/remove ordering cannot tear down a row
 * still needed by another owner. An empty policer name is deliberately a
 * present, active-but-unpoliced row; is_bind=false means the trap is absent.
 */
sai_status_t SwitchVpp::applySemanticTrapBinding(
        _In_ sai_hostif_trap_type_t trap_type,
        _In_ sai_object_id_t owner_oid,
        _In_ sai_object_id_t policer_oid,
        _In_ bool active)
{
    SWSS_LOG_ENTER();

    bool copp_enabled = false;
    CHECK_STATUS(sonicExtFeatureEnabled("copp", copp_enabled));

    if (!copp_enabled)
    {
        SWSS_LOG_NOTICE("CoPP is disabled; skipping %s of semantic trap %d for SAI trap 0x%lx",
                active ? "bind" : "unbind", (int)trap_type,
                (unsigned long)owner_oid);
        return SAI_STATUS_SUCCESS;
    }

    char policer_name[64] = {};
    if (policer_oid != SAI_NULL_OBJECT_ID)
    {
        snprintf(policer_name, sizeof(policer_name), "copp-policer-0x%lx",
                (unsigned long)policer_oid);
    }

    int ret;
    if (isDhcpTrap(trap_type))
    {
        ret = vpp_sonic_ext_copp_dhcp_bind(
                policer_name,
                trap_type == SAI_HOSTIF_TRAP_TYPE_DHCPV6,
                active);
    }
    else
    {
        ret = vpp_sonic_ext_copp_neighbor_miss_bind(policer_name, active);
    }

    if (ret != 0)
    {
        SWSS_LOG_ERROR("failed to %s semantic trap %d for SAI trap 0x%lx: ret %d",
                active ? "bind" : "unbind", (int)trap_type,
                (unsigned long)owner_oid, ret);
        return SAI_STATUS_FAILURE;
    }

    SWSS_LOG_NOTICE("%s semantic trap %d for SAI trap 0x%lx%s%s",
            active ? "bound" : "unbound", (int)trap_type,
            (unsigned long)owner_oid,
            active ? " with policer " : "",
            active ? (policer_name[0] ? policer_name : "none") : "");

    return SAI_STATUS_SUCCESS;
}

sai_object_id_t SwitchVpp::semanticTrapBindingOwner(
        _In_ sai_hostif_trap_type_t trap_type)
{
    SWSS_LOG_ENTER();

    std::lock_guard<std::mutex> lock(m_copp_state_mutex);
    auto owner = m_semantic_trap_binding_owner.find(trap_type);
    return owner == m_semantic_trap_binding_owner.end() ?
        SAI_NULL_OBJECT_ID : owner->second;
}

sai_status_t SwitchVpp::restoreSemanticTrapBinding(
        _In_ sai_hostif_trap_type_t trap_type,
        _In_ sai_object_id_t owner_oid)
{
    SWSS_LOG_ENTER();

    sai_object_id_t policer_oid = SAI_NULL_OBJECT_ID;

    if (owner_oid != SAI_NULL_OBJECT_ID)
    {
        std::lock_guard<std::mutex> lock(m_copp_state_mutex);
        auto owner = m_trap_map.find(owner_oid);
        if (owner == m_trap_map.end() || owner->second.trap_type != trap_type ||
                !owner->second.classify_installed || !isActiveTrap(owner->second))
        {
            SWSS_LOG_ERROR("Cannot restore semantic trap %d owner 0x%lx",
                    (int)trap_type, (unsigned long)owner_oid);
            return SAI_STATUS_FAILURE;
        }

        auto group = m_trap_group_map.find(owner->second.trap_group_oid);
        if (group != m_trap_group_map.end())
        {
            policer_oid = group->second.policer_oid;
        }
    }

    CHECK_STATUS(applySemanticTrapBinding(
            trap_type, owner_oid, policer_oid, owner_oid != SAI_NULL_OBJECT_ID));

    {
        std::lock_guard<std::mutex> lock(m_copp_state_mutex);
        if (owner_oid == SAI_NULL_OBJECT_ID)
        {
            m_semantic_trap_binding_owner.erase(trap_type);
        }
        else
        {
            m_semantic_trap_binding_owner[trap_type] = owner_oid;
        }
    }

    return SAI_STATUS_SUCCESS;
}

sai_status_t SwitchVpp::programSemanticTrapBinding(
        _In_ sai_object_id_t trap_oid,
        _In_ const vpp_trap_entry_t &trap,
        _In_ bool include_trap)
{
    SWSS_LOG_ENTER();

    if (!isSemanticTrap(trap.trap_type))
    {
        return SAI_STATUS_NOT_SUPPORTED;
    }

    bool active = false;
    vpp_trap_entry_t selected{};
    sai_object_id_t selected_oid = SAI_NULL_OBJECT_ID;
    bool have_selected = false;
    sai_object_id_t policer_oid = SAI_NULL_OBJECT_ID;

    {
        std::lock_guard<std::mutex> lock(m_copp_state_mutex);

        auto consider = [&](sai_object_id_t candidate_oid, const vpp_trap_entry_t &candidate) {
            if (candidate.trap_type != trap.trap_type || !isActiveTrap(candidate))
            {
                return;
            }

            active = true;
            if (!have_selected)
            {
                selected = candidate;
                selected_oid = candidate_oid;
                have_selected = true;
            }
        };

        for (const auto &kv : m_trap_map)
        {
            if (kv.first != trap_oid && kv.second.classify_installed)
            {
                consider(kv.first, kv.second);
            }
        }

        if (include_trap && isActiveTrap(trap))
        {
            consider(trap_oid, trap);
            // A create or explicit update owns the resulting physical row.
            selected = trap;
            selected_oid = trap_oid;
            have_selected = true;
        }

        if (have_selected)
        {
            auto group = m_trap_group_map.find(selected.trap_group_oid);
            if (group != m_trap_group_map.end())
            {
                policer_oid = group->second.policer_oid;
            }
        }
        else
        {
            // Owner-qualified DHCP unbinds cannot accidentally remove a
            // replacement programmed after this trap's last bind.
            auto group = m_trap_group_map.find(trap.trap_group_oid);
            if (group != m_trap_group_map.end())
            {
                policer_oid = group->second.policer_oid;
            }
        }
    }

    CHECK_STATUS(applySemanticTrapBinding(
            trap.trap_type, active ? selected_oid : trap_oid, policer_oid, active));

    {
        std::lock_guard<std::mutex> lock(m_copp_state_mutex);
        if (active)
        {
            m_semantic_trap_binding_owner[trap.trap_type] = selected_oid;
        }
        else
        {
            m_semantic_trap_binding_owner.erase(trap.trap_type);
        }
    }

    return SAI_STATUS_SUCCESS;
}


/*
 * Install (or update) the VPP-native punt-path policer binding for `trap`
 */
sai_status_t SwitchVpp::installTrapClassify(
        _In_ sai_object_id_t trap_oid,
        _In_ const vpp_trap_entry_t &trap,
        _In_ uint32_t vpp_policer_index)
{
    SWSS_LOG_ENTER();

    return installTrapClassifyNow(trap_oid, trap, vpp_policer_index);
}

sai_status_t SwitchVpp::installTrapClassifyNow(
        _In_ sai_object_id_t trap_oid,
        _In_ const vpp_trap_entry_t &trap,
        _In_ uint32_t vpp_policer_index)
{
    SWSS_LOG_ENTER();

    if (isSemanticTrap(trap.trap_type))
    {
        return programSemanticTrapBinding(trap_oid, trap, true);
    }

    if (vpp_policer_index == (uint32_t)~0)
    {
        SWSS_LOG_NOTICE("no VPP policer resolved for trap 0x%lx (trap_type %d); skipping classify install",
                (unsigned long)trap_oid, (int)trap.trap_type);

        return SAI_STATUS_SUCCESS;
    }

    if (isBgpTrap(trap.trap_type))
    {
        // BGP/BGPV6: independent policer slot, matched by TCP dst port 179
        sai_object_id_t policer_oid = SAI_NULL_OBJECT_ID;
        {
            std::lock_guard<std::mutex> lock(m_copp_state_mutex);
            auto git = m_trap_group_map.find(trap.trap_group_oid);
            policer_oid = (git != m_trap_group_map.end()) ? git->second.policer_oid : SAI_NULL_OBJECT_ID;
        }

        if (policer_oid != SAI_NULL_OBJECT_ID)
        {
            char policer_name[64];
            snprintf(policer_name, sizeof(policer_name), "copp-policer-0x%lx", (unsigned long)policer_oid);

            int pret = vpp_sonic_ext_copp_ip2me_bind_condition(policer_name, 179, true);

            if (pret != 0)
            {
                SWSS_LOG_ERROR("failed to bind BGP policer %s: ret %d", policer_name, pret);
                return SAI_STATUS_FAILURE;
            }
            else
            {
                SWSS_LOG_NOTICE("bound BGP policer %s for trap 0x%lx", policer_name, (unsigned long)trap_oid);
            }
        }

        return SAI_STATUS_SUCCESS;
    }

    if (trap.trap_type == SAI_HOSTIF_TRAP_TYPE_IP2ME)
    {
        // IP2ME identifies traffic by destination IP after routing, not by L2 ethertype before it.
        sai_object_id_t policer_oid = SAI_NULL_OBJECT_ID;
        {
            std::lock_guard<std::mutex> lock(m_copp_state_mutex);
            auto git = m_trap_group_map.find(trap.trap_group_oid);
            policer_oid = (git != m_trap_group_map.end()) ? git->second.policer_oid : SAI_NULL_OBJECT_ID;
        }

        if (policer_oid != SAI_NULL_OBJECT_ID)
        {
            char policer_name[64];
            snprintf(policer_name, sizeof(policer_name), "copp-policer-0x%lx", (unsigned long)policer_oid);

            int pret = vpp_sonic_ext_copp_ip2me_bind(policer_name, true);

            if (pret != 0)
            {
                SWSS_LOG_ERROR("failed to bind IP2ME policer %s: ret %d", policer_name, pret);
                return SAI_STATUS_FAILURE;
            }
            else
            {
                SWSS_LOG_NOTICE("bound IP2ME policer %s for trap 0x%lx", policer_name, (unsigned long)trap_oid);
            }
        }

        return SAI_STATUS_SUCCESS;
    }

    std::array<uint8_t, 16> match{};
    bool have_match_key = buildClassifyMatchForTrapType(trap.trap_type, match);

    if (!have_match_key)
    {
        SWSS_LOG_NOTICE("(no match-key mapping yet) would install punt+policer binding for "
                "SAI trap 0x%lx: trap_type %d, packet_action %d, vpp_policer_index %u",
                (unsigned long)trap_oid, (int)trap.trap_type, (int)trap.packet_action, vpp_policer_index);

        return SAI_STATUS_SUCCESS;
    }

    // interface-output-arc feature bind by policer name
    {
        uint16_t ethertype = (uint16_t)((match[12] << 8) | match[13]);

        sai_object_id_t policer_oid = SAI_NULL_OBJECT_ID;
        {
            std::lock_guard<std::mutex> lock(m_copp_state_mutex);
            auto git = m_trap_group_map.find(trap.trap_group_oid);
            policer_oid = (git != m_trap_group_map.end()) ? git->second.policer_oid : SAI_NULL_OBJECT_ID;
        }

        if (policer_oid != SAI_NULL_OBJECT_ID)
        {
            char policer_name[64];
            snprintf(policer_name, sizeof(policer_name), "copp-policer-0x%lx", (unsigned long)policer_oid);

            int pret = vpp_sonic_ext_copp_ifout_bind(ethertype, policer_name, true,
                    isIp4TtlExpiringTrap(trap.trap_type));

            if (pret != 0)
            {
                SWSS_LOG_ERROR("failed to bind copp-ifout policer for trap 0x%lx (trap_type %d, "
                        "ethertype 0x%04x, policer %s): ret %d",
                        (unsigned long)trap_oid, (int)trap.trap_type, ethertype, policer_name, pret);
                return SAI_STATUS_FAILURE;
            }
            else
            {
                SWSS_LOG_NOTICE("bound copp-ifout policer for trap 0x%lx: trap_type %d, ethertype 0x%04x, "
                        "policer %s", (unsigned long)trap_oid, (int)trap.trap_type, ethertype, policer_name);
            }

            // TTL_ERROR additionally needs the punt-to-host path enabled: without
            // this, genuinely-transiting TTL-expired packets never reach
            // copp-ifout at all (they dead-end in VPP's stock ip4-icmp-error path,
            // which never punts anywhere).
            if (isIp4TtlExpiringTrap(trap.trap_type))
            {
                int tret = vpp_sonic_ext_copp_ttl_punt_bind(true);

                if (tret != 0)
                {
                    SWSS_LOG_ERROR("failed to enable TTL_ERROR punt-to-host for trap 0x%lx: ret %d",
                            (unsigned long)trap_oid, tret);
                    return SAI_STATUS_FAILURE;
                }
                else
                {
                    SWSS_LOG_NOTICE("enabled TTL_ERROR punt-to-host for trap 0x%lx", (unsigned long)trap_oid);
                }
            }
        }
    }

    return SAI_STATUS_SUCCESS;
}


sai_status_t SwitchVpp::uninstallTrapClassify(
        _In_ sai_object_id_t trap_oid,
        _In_ const vpp_trap_entry_t &trap)
{
    SWSS_LOG_ENTER();

    return uninstallTrapClassifyNow(trap_oid, trap);
}

sai_status_t SwitchVpp::uninstallTrapClassifyNow(
        _In_ sai_object_id_t trap_oid,
        _In_ const vpp_trap_entry_t &trap)
{
    SWSS_LOG_ENTER();

    if (isSemanticTrap(trap.trap_type))
    {
        return programSemanticTrapBinding(trap_oid, trap, false);
    }

    if (isBgpTrap(trap.trap_type))
    {
        // BGP/BGPV6: unbind ONLY this trap's own TCP-dst-port-179 slot
        sai_object_id_t policer_oid = SAI_NULL_OBJECT_ID;
        {
            std::lock_guard<std::mutex> lock(m_copp_state_mutex);
            auto git = m_trap_group_map.find(trap.trap_group_oid);
            policer_oid = (git != m_trap_group_map.end()) ? git->second.policer_oid : SAI_NULL_OBJECT_ID;
        }

        if (policer_oid != SAI_NULL_OBJECT_ID)
        {
            char policer_name[64];
            snprintf(policer_name, sizeof(policer_name), "copp-policer-0x%lx", (unsigned long)policer_oid);

            int pret = vpp_sonic_ext_copp_ip2me_bind_condition(policer_name, 179, false);

            if (pret != 0)
            {
                SWSS_LOG_ERROR("failed to unbind BGP policer %s for trap 0x%lx: ret %d",
                        policer_name, (unsigned long)trap_oid, pret);
                return SAI_STATUS_FAILURE;
            }
        }

        return SAI_STATUS_SUCCESS;
    }

    if (trap.trap_type == SAI_HOSTIF_TRAP_TYPE_IP2ME)
    {
        sai_object_id_t policer_oid = SAI_NULL_OBJECT_ID;
        {
            std::lock_guard<std::mutex> lock(m_copp_state_mutex);
            auto git = m_trap_group_map.find(trap.trap_group_oid);
            policer_oid = (git != m_trap_group_map.end()) ? git->second.policer_oid : SAI_NULL_OBJECT_ID;
        }

        int pret = SAI_STATUS_SUCCESS;

        if (policer_oid != SAI_NULL_OBJECT_ID)
        {
            char policer_name[64];
            snprintf(policer_name, sizeof(policer_name), "copp-policer-0x%lx", (unsigned long)policer_oid);

            pret = vpp_sonic_ext_copp_ip2me_bind(policer_name, false);
        }

        if (pret != 0)
        {
            SWSS_LOG_ERROR("failed to unbind IP2ME policer for trap 0x%lx: ret %d",
                    (unsigned long)trap_oid, pret);
            return SAI_STATUS_FAILURE;
        }

        return SAI_STATUS_SUCCESS;
    }

    std::array<uint8_t, 16> match{};
    bool have_match_key = buildClassifyMatchForTrapType(trap.trap_type, match);

    if (have_match_key)
    {
        uint16_t ethertype = (uint16_t)((match[12] << 8) | match[13]);

        // Multiple trap_types can share an ethertype, but sonic-ext-copp-ifout's
        // bind table is keyed by ethertype with a single slot -- unbinding
        // unconditionally here would also silently unpolice any other still-installed
        // trap on the same ethertype. Unbind once no other trap still needs this ethertype.
        bool still_needed = false;
        {
            std::lock_guard<std::mutex> lock(m_copp_state_mutex);
            for (auto &kv : m_trap_map)
            {
                if (kv.first == trap_oid || !kv.second.classify_installed)
                {
                    continue;
                }

                std::array<uint8_t, 16> other_match{};

                if (buildClassifyMatchForTrapType(kv.second.trap_type, other_match) &&
                        other_match[12] == match[12] && other_match[13] == match[13])
                {
                    still_needed = true;
                    break;
                }
            }
        }

        if (!still_needed)
        {
            int pret = vpp_sonic_ext_copp_ifout_bind(ethertype, "", false,
                    isIp4TtlExpiringTrap(trap.trap_type));

            if (pret != 0)
            {
                SWSS_LOG_ERROR("failed to unbind copp-ifout policer for trap 0x%lx "
                        "(ethertype 0x%04x): ret %d",
                        (unsigned long)trap_oid, ethertype, pret);
                return SAI_STATUS_FAILURE;
            }

            // Disable the punt-to-host toggle alongside the copp-ifout unbind
            // above. A stale enable here would leave ip4-rewrite redirecting
	    // transit TTL-expired traffic to a policer that's just been unbound.
            if (isIp4TtlExpiringTrap(trap.trap_type))
            {
                int tret = vpp_sonic_ext_copp_ttl_punt_bind(false);

                if (tret != 0)
                {
                    SWSS_LOG_ERROR("failed to disable TTL_ERROR punt-to-host for trap 0x%lx: ret %d",
                            (unsigned long)trap_oid, tret);
                    return SAI_STATUS_FAILURE;
                }
            }
        }
        else
        {
            SWSS_LOG_NOTICE("ethertype 0x%04x still needed by another installed trap; "
                        "leaving copp-ifout binding in place for SAI trap 0x%lx",
                        ethertype, (unsigned long)trap_oid);
        }
    }

    SWSS_LOG_NOTICE("unbound policer for SAI trap 0x%lx: trap_type %d",
            (unsigned long)trap_oid, (int)trap.trap_type);

    return SAI_STATUS_SUCCESS;
}


sai_status_t SwitchVpp::createHostifTrapGroup(
        _In_ sai_object_id_t object_id,
        _In_ sai_object_id_t switch_id,
        _In_ uint32_t attr_count,
        _In_ const sai_attribute_t *attr_list)
{
    SWSS_LOG_ENTER();

    auto sid = sai_serialize_object_id(object_id);

    CHECK_STATUS(create_internal(SAI_OBJECT_TYPE_HOSTIF_TRAP_GROUP, sid, switch_id, attr_count, attr_list));

    vpp_trap_group_entry_t entry;
    memset(&entry, 0, sizeof(entry));
    entry.admin_state = true; // SAI default for ADMIN_STATE is true

    for (uint32_t i = 0; i < attr_count; i++)
    {
        const sai_attribute_t &attr = attr_list[i];

        switch (attr.id)
        {
            case SAI_HOSTIF_TRAP_GROUP_ATTR_ADMIN_STATE:
                entry.admin_state = attr.value.booldata;
                break;

            case SAI_HOSTIF_TRAP_GROUP_ATTR_QUEUE:
                entry.queue = attr.value.u32;
                break;

            case SAI_HOSTIF_TRAP_GROUP_ATTR_POLICER:
                entry.policer_oid = attr.value.oid;
                break;

            default:
                break;
        }
    }

    {
        std::lock_guard<std::mutex> lock(m_copp_state_mutex);
        m_trap_group_map[object_id] = entry;
    }

    SWSS_LOG_NOTICE("created hostif trap group %s: admin_state %d, queue %u, policer 0x%lx",
            sid.c_str(), entry.admin_state, entry.queue, (unsigned long)entry.policer_oid);

    return SAI_STATUS_SUCCESS;
}

sai_status_t SwitchVpp::removeHostifTrapGroup(
        _In_ const std::string &serializedObjectId)
{
    SWSS_LOG_ENTER();

    sai_object_id_t object_id;
    sai_deserialize_object_id(serializedObjectId, object_id);

    {
        std::lock_guard<std::mutex> lock(m_copp_state_mutex);
        m_trap_group_map.erase(object_id);
    }

    return remove_internal(SAI_OBJECT_TYPE_HOSTIF_TRAP_GROUP, serializedObjectId);
}

sai_status_t SwitchVpp::setHostifTrapGroup(
        _In_ const std::string &serializedObjectId,
        _In_ const sai_attribute_t *attr)
{
    SWSS_LOG_ENTER();

    sai_object_id_t object_id;
    sai_deserialize_object_id(serializedObjectId, object_id);

    CHECK_STATUS(set_internal(SAI_OBJECT_TYPE_HOSTIF_TRAP_GROUP, serializedObjectId, attr));

    // Snapshot each affected trap while holding the state lock, then perform
    // the synchronous VPP RPCs after releasing it.
    std::vector<std::tuple<sai_object_id_t, vpp_trap_entry_t, uint32_t>> to_reinstall;

    {
        std::lock_guard<std::mutex> lock(m_copp_state_mutex);

        auto it = m_trap_group_map.find(object_id);

        if (it == m_trap_group_map.end())
        {
            vpp_trap_group_entry_t entry;
            memset(&entry, 0, sizeof(entry));
            entry.admin_state = true; // SAI default for ADMIN_STATE is true

            it = m_trap_group_map.emplace(object_id, entry).first;

            SWSS_LOG_NOTICE("lazily adopted untracked (switch-discovered) hostif trap group 0x%lx "
                    "into m_trap_group_map", (unsigned long)object_id);
        }

        switch (attr->id)
        {
            case SAI_HOSTIF_TRAP_GROUP_ATTR_ADMIN_STATE:
                it->second.admin_state = attr->value.booldata;
                break;

            case SAI_HOSTIF_TRAP_GROUP_ATTR_QUEUE:
                it->second.queue = attr->value.u32;
                break;

            case SAI_HOSTIF_TRAP_GROUP_ATTR_POLICER:
                it->second.policer_oid = attr->value.oid;
                break;

            default:
                break;
        }

        // Trap group attribute changes (particularly a POLICER rebind) affect
        // every trap currently bound to this group; re-resolve their classify
        // bindings against the (possibly new) policer.
        for (auto &kv : m_trap_map)
        {
            if (kv.second.trap_group_oid == object_id)
            {
                uint32_t vpp_policer_index = (uint32_t)~0;
                auto pit = m_policer_map.find(it->second.policer_oid);
                if (pit != m_policer_map.end())
                {
                    vpp_policer_index = pit->second.vpp_policer_index;
                }

                to_reinstall.emplace_back(kv.first, kv.second, vpp_policer_index);
            }
        }
    }

    for (auto &t : to_reinstall)
    {
        sai_status_t status = installTrapClassify(
                std::get<0>(t), std::get<1>(t), std::get<2>(t));

        if (status != SAI_STATUS_SUCCESS)
        {
            return status;
        }
    }

    return SAI_STATUS_SUCCESS;
}

sai_status_t SwitchVpp::createHostifTrap(
        _In_ sai_object_id_t object_id,
        _In_ sai_object_id_t switch_id,
        _In_ uint32_t attr_count,
        _In_ const sai_attribute_t *attr_list)
{
    SWSS_LOG_ENTER();

    auto sid = sai_serialize_object_id(object_id);

    CHECK_STATUS(create_internal(SAI_OBJECT_TYPE_HOSTIF_TRAP, sid, switch_id, attr_count, attr_list));

    vpp_trap_entry_t entry;
    memset(&entry, 0, sizeof(entry));
    entry.packet_action = SAI_PACKET_ACTION_DROP; // SAI default

    for (uint32_t i = 0; i < attr_count; i++)
    {
        const sai_attribute_t &attr = attr_list[i];

        switch (attr.id)
        {
            case SAI_HOSTIF_TRAP_ATTR_TRAP_TYPE:
                entry.trap_type = (sai_hostif_trap_type_t)attr.value.s32;
                break;

            case SAI_HOSTIF_TRAP_ATTR_PACKET_ACTION:
                entry.packet_action = (sai_packet_action_t)attr.value.s32;
                break;

            case SAI_HOSTIF_TRAP_ATTR_TRAP_GROUP:
                entry.trap_group_oid = attr.value.oid;
                break;

            default:
                break;
        }
    }

    uint32_t vpp_policer_index = (uint32_t)~0;
    sai_object_id_t previous_semantic_owner = isSemanticTrap(entry.trap_type) ?
        semanticTrapBindingOwner(entry.trap_type) : SAI_NULL_OBJECT_ID;

    {
        std::lock_guard<std::mutex> lock(m_copp_state_mutex);

        auto git = m_trap_group_map.find(entry.trap_group_oid);
        if (git != m_trap_group_map.end())
        {
            auto pit = m_policer_map.find(git->second.policer_oid);
            if (pit != m_policer_map.end())
            {
                vpp_policer_index = pit->second.vpp_policer_index;
            }
        }
    }

    if (entry.packet_action == SAI_PACKET_ACTION_TRAP || entry.packet_action == SAI_PACKET_ACTION_COPY)
    {
        sai_status_t install_status = installTrapClassify(object_id, entry, vpp_policer_index);
        if (install_status != SAI_STATUS_SUCCESS)
        {
            remove_internal(SAI_OBJECT_TYPE_HOSTIF_TRAP, sid);
            return install_status;
        }
        entry.classify_installed = true;
    }

    {
        std::lock_guard<std::mutex> lock(m_copp_state_mutex);
        m_trap_map[object_id] = entry;
    }

    SWSS_LOG_NOTICE("created hostif trap %s: trap_type %d, packet_action %d, trap_group 0x%lx",
            sid.c_str(), (int)entry.trap_type, (int)entry.packet_action, (unsigned long)entry.trap_group_oid);

    sai_status_t update_status = SAI_STATUS_SUCCESS;
    if (entry.trap_type == SAI_HOSTIF_TRAP_TYPE_DHCP)
    {
        update_status = vpp_update_dhcp_trap_action();
    }
    else if (entry.trap_type == SAI_HOSTIF_TRAP_TYPE_DHCPV6)
    {
        update_status = vpp_update_dhcp6_trap_action();
    }
    else if (isOspfTrap(entry.trap_type))
    {
        update_status = vpp_update_ospf_trap_action(
                entry.trap_type == SAI_HOSTIF_TRAP_TYPE_OSPFV6);
    }

    if (update_status != SAI_STATUS_SUCCESS)
    {
        {
            std::lock_guard<std::mutex> lock(m_copp_state_mutex);
            m_trap_map.erase(object_id);
        }
        if (entry.classify_installed)
        {
            sai_status_t restore_status = isSemanticTrap(entry.trap_type) ?
                restoreSemanticTrapBinding(entry.trap_type, previous_semantic_owner) :
                uninstallTrapClassify(object_id, entry);
            if (restore_status != SAI_STATUS_SUCCESS)
            {
                SWSS_LOG_ERROR("Failed to roll back classify binding for trap %s",
                               sid.c_str());
            }
        }
        remove_internal(SAI_OBJECT_TYPE_HOSTIF_TRAP, sid);
        return update_status;
    }

    return SAI_STATUS_SUCCESS;
}

sai_status_t SwitchVpp::removeHostifTrap(
        _In_ const std::string &serializedObjectId)
{
    SWSS_LOG_ENTER();

    sai_object_id_t object_id;
    sai_deserialize_object_id(serializedObjectId, object_id);

    bool need_uninstall = false;
    bool have_trap = false;
    bool is_dhcp = false;
    bool is_dhcp6 = false;
    bool is_ospf = false;
    bool is_ospf6 = false;
    vpp_trap_entry_t trap_copy;
    memset(&trap_copy, 0, sizeof(trap_copy));

    {
        std::lock_guard<std::mutex> lock(m_copp_state_mutex);

        auto it = m_trap_map.find(object_id);

        if (it != m_trap_map.end())
        {
            have_trap = true;
            trap_copy = it->second;
            is_dhcp = it->second.trap_type == SAI_HOSTIF_TRAP_TYPE_DHCP;
            is_dhcp6 = it->second.trap_type == SAI_HOSTIF_TRAP_TYPE_DHCPV6;
            is_ospf = it->second.trap_type == SAI_HOSTIF_TRAP_TYPE_OSPF;
            is_ospf6 = it->second.trap_type == SAI_HOSTIF_TRAP_TYPE_OSPFV6;
            need_uninstall = it->second.classify_installed;
        }
    }

    sai_object_id_t previous_semantic_owner =
        have_trap && isSemanticTrap(trap_copy.trap_type) ?
        semanticTrapBindingOwner(trap_copy.trap_type) : SAI_NULL_OBJECT_ID;

    if (need_uninstall)
    {
        CHECK_STATUS(uninstallTrapClassify(object_id, trap_copy));
    }

    {
        std::lock_guard<std::mutex> lock(m_copp_state_mutex);
        m_trap_map.erase(object_id);
    }

    sai_status_t update_status = SAI_STATUS_SUCCESS;
    if (is_dhcp)
    {
        update_status = vpp_update_dhcp_trap_action();
    }
    else if (is_dhcp6)
    {
        update_status = vpp_update_dhcp6_trap_action();
    }
    else if (is_ospf || is_ospf6)
    {
        update_status = vpp_update_ospf_trap_action(is_ospf6);
    }

    if (update_status != SAI_STATUS_SUCCESS)
    {
        if (have_trap)
        {
            std::lock_guard<std::mutex> lock(m_copp_state_mutex);
            m_trap_map[object_id] = trap_copy;
        }
        if (need_uninstall)
        {
            sai_status_t restore_status = isSemanticTrap(trap_copy.trap_type) ?
                restoreSemanticTrapBinding(trap_copy.trap_type, previous_semantic_owner) :
                installTrapClassify(object_id, trap_copy, (uint32_t)~0);
            if (restore_status != SAI_STATUS_SUCCESS)
            {
                SWSS_LOG_ERROR("Failed to restore classify binding for trap %s",
                               serializedObjectId.c_str());
            }
        }
        return update_status;
    }

    sai_status_t remove_status = remove_internal(SAI_OBJECT_TYPE_HOSTIF_TRAP, serializedObjectId);
    if (remove_status != SAI_STATUS_SUCCESS &&
            (is_dhcp || is_dhcp6 || is_ospf || is_ospf6) && have_trap)
    {
        {
            std::lock_guard<std::mutex> lock(m_copp_state_mutex);
            m_trap_map[object_id] = trap_copy;
        }
        if (need_uninstall)
        {
            sai_status_t restore_status = isSemanticTrap(trap_copy.trap_type) ?
                restoreSemanticTrapBinding(trap_copy.trap_type, previous_semantic_owner) :
                installTrapClassify(object_id, trap_copy, (uint32_t)~0);
            if (restore_status != SAI_STATUS_SUCCESS)
            {
                SWSS_LOG_ERROR("Failed to restore classify binding after remove failure for trap %s",
                               serializedObjectId.c_str());
            }
        }
        if (is_dhcp)
        {
            vpp_update_dhcp_trap_action();
        }
        else if (is_dhcp6)
        {
            vpp_update_dhcp6_trap_action();
        }
        else
        {
            vpp_update_ospf_trap_action(is_ospf6);
        }
    }

    return remove_status;
}

sai_status_t SwitchVpp::setHostifTrap(
        _In_ const std::string &serializedObjectId,
        _In_ const sai_attribute_t *attr)
{
    SWSS_LOG_ENTER();

    sai_object_id_t object_id;
    sai_deserialize_object_id(serializedObjectId, object_id);

    bool need_install = false;
    bool need_uninstall = false;
    uint32_t new_policer_index = (uint32_t)~0;
    uint32_t old_policer_index = (uint32_t)~0;
    vpp_trap_entry_t old_trap{};
    vpp_trap_entry_t new_trap{};

    {
        std::lock_guard<std::mutex> lock(m_copp_state_mutex);

        auto it = m_trap_map.find(object_id);

        if (it == m_trap_map.end())
        {
            SWSS_LOG_ERROR("hostif trap 0x%lx not tracked in m_trap_map", (unsigned long)object_id);
            return set_internal(SAI_OBJECT_TYPE_HOSTIF_TRAP, serializedObjectId, attr);
        }

        old_trap = it->second;
        new_trap = old_trap;

        switch (attr->id)
        {
            case SAI_HOSTIF_TRAP_ATTR_PACKET_ACTION:
                new_trap.packet_action = (sai_packet_action_t)attr->value.s32;
                break;

            case SAI_HOSTIF_TRAP_ATTR_TRAP_GROUP:
                new_trap.trap_group_oid = attr->value.oid;
                break;

            default:
                break;
        }

        bool should_be_installed =
            (new_trap.packet_action == SAI_PACKET_ACTION_TRAP ||
             new_trap.packet_action == SAI_PACKET_ACTION_COPY);

        need_install = should_be_installed &&
            (!old_trap.classify_installed || attr->id == SAI_HOSTIF_TRAP_ATTR_TRAP_GROUP);
        need_uninstall = !should_be_installed && old_trap.classify_installed;
        new_trap.classify_installed = should_be_installed;

        auto resolvePolicer = [this](const vpp_trap_entry_t &trap) {
            uint32_t index = (uint32_t)~0;
            auto git = m_trap_group_map.find(trap.trap_group_oid);
            if (git != m_trap_group_map.end())
            {
                auto pit = m_policer_map.find(git->second.policer_oid);
                if (pit != m_policer_map.end())
                {
                    index = pit->second.vpp_policer_index;
                }
            }
            return index;
        };

        new_policer_index = resolvePolicer(new_trap);
        old_policer_index = resolvePolicer(old_trap);
    }

    sai_object_id_t previous_semantic_owner = isSemanticTrap(old_trap.trap_type) ?
        semanticTrapBindingOwner(old_trap.trap_type) : SAI_NULL_OBJECT_ID;

    if (need_install)
    {
        CHECK_STATUS(installTrapClassify(object_id, new_trap, new_policer_index));
    }
    else if (need_uninstall)
    {
        CHECK_STATUS(uninstallTrapClassify(object_id, new_trap));
    }

    {
        std::lock_guard<std::mutex> lock(m_copp_state_mutex);
        m_trap_map[object_id] = new_trap;
    }

    auto restoreTrap = [&]() {
        {
            std::lock_guard<std::mutex> lock(m_copp_state_mutex);
            m_trap_map[object_id] = old_trap;
        }

        sai_status_t restore_status = SAI_STATUS_SUCCESS;
        if ((need_install || need_uninstall) && isSemanticTrap(old_trap.trap_type))
        {
            restore_status = restoreSemanticTrapBinding(
                    old_trap.trap_type, previous_semantic_owner);
        }
        else if (need_install)
        {
            restore_status = old_trap.classify_installed ?
                installTrapClassify(object_id, old_trap, old_policer_index) :
                uninstallTrapClassify(object_id, new_trap);
        }
        else if (need_uninstall)
        {
            restore_status = installTrapClassify(object_id, old_trap, old_policer_index);
        }

        if (restore_status != SAI_STATUS_SUCCESS)
        {
            SWSS_LOG_ERROR("Failed to restore classify state for hostif trap %s",
                           serializedObjectId.c_str());
        }
    };

    bool update_delivery = attr->id == SAI_HOSTIF_TRAP_ATTR_PACKET_ACTION &&
        (new_trap.trap_type == SAI_HOSTIF_TRAP_TYPE_DHCP ||
         new_trap.trap_type == SAI_HOSTIF_TRAP_TYPE_DHCPV6 ||
         isOspfTrap(new_trap.trap_type));
    sai_status_t update_status = SAI_STATUS_SUCCESS;

    if (update_delivery)
    {
        if (new_trap.trap_type == SAI_HOSTIF_TRAP_TYPE_DHCP)
        {
            update_status = vpp_update_dhcp_trap_action();
        }
        else if (new_trap.trap_type == SAI_HOSTIF_TRAP_TYPE_DHCPV6)
        {
            update_status = vpp_update_dhcp6_trap_action();
        }
        else
        {
            update_status = vpp_update_ospf_trap_action(
                    new_trap.trap_type == SAI_HOSTIF_TRAP_TYPE_OSPFV6);
        }
        if (update_status != SAI_STATUS_SUCCESS)
        {
            restoreTrap();
            return update_status;
        }
    }

    sai_status_t persist_status = set_internal(
            SAI_OBJECT_TYPE_HOSTIF_TRAP, serializedObjectId, attr);
    if (persist_status != SAI_STATUS_SUCCESS)
    {
        restoreTrap();
        if (update_delivery)
        {
            sai_status_t restore_status;
            if (old_trap.trap_type == SAI_HOSTIF_TRAP_TYPE_DHCP)
            {
                restore_status = vpp_update_dhcp_trap_action();
            }
            else if (old_trap.trap_type == SAI_HOSTIF_TRAP_TYPE_DHCPV6)
            {
                restore_status = vpp_update_dhcp6_trap_action();
            }
            else
            {
                restore_status = vpp_update_ospf_trap_action(
                        old_trap.trap_type == SAI_HOSTIF_TRAP_TYPE_OSPFV6);
            }
            if (restore_status != SAI_STATUS_SUCCESS)
            {
                SWSS_LOG_ERROR("Failed to restore delivery state for trap %s",
                               serializedObjectId.c_str());
            }
        }
        return persist_status;
    }

    return SAI_STATUS_SUCCESS;
}

/*
 * DHCPv4 client broadcasts are flooded and copied only while every DHCP
 * trap asks for COPY. orchagent may create a trap's replacement before it
 * removes the old one, so a lone COPY trap does not win over a TRAP one
 * still present.
 */
sai_status_t SwitchVpp::vpp_update_dhcp_trap_action()
{
    SWSS_LOG_ENTER();

    bool active = false;
    bool all_copy = true;

    {
        std::lock_guard<std::mutex> lock(m_copp_state_mutex);

        for (auto &kv : m_trap_map)
        {
            if (kv.second.trap_type != SAI_HOSTIF_TRAP_TYPE_DHCP ||
                    !kv.second.classify_installed)
            {
                continue;
            }

            active = true;

            if (kv.second.packet_action != SAI_PACKET_ACTION_COPY)
            {
                all_copy = false;
            }
        }
    }

    return vpp_set_dhcp_trap_state(active, active && all_copy);
}

/*
 * The DHCPv6 counterpart of vpp_update_dhcp_trap_action(): DHCPv6 client
 * multicast is flooded and copied only while every DHCPv6 trap asks for COPY.
 */
sai_status_t SwitchVpp::vpp_update_dhcp6_trap_action()
{
    SWSS_LOG_ENTER();

    bool active = false;
    bool all_copy = true;

    {
        std::lock_guard<std::mutex> lock(m_copp_state_mutex);

        for (auto &kv : m_trap_map)
        {
            if (kv.second.trap_type != SAI_HOSTIF_TRAP_TYPE_DHCPV6)
            {
                continue;
            }

            if (!kv.second.classify_installed)
            {
                continue;
            }

            active = true;

            if (kv.second.packet_action != SAI_PACKET_ACTION_COPY)
            {
                all_copy = false;
            }
        }
    }

    return vpp_set_dhcp6_trap_state(active, active && all_copy);
}

/*
 * OSPFv2 and OSPFv3 need their link-local multicast groups delivered to
 * Linux for both TRAP and COPY. Replacement traps can overlap, so each
 * family stays active until its last installed SAI owner is gone.
 */
sai_status_t SwitchVpp::vpp_update_ospf_trap_action(
        _In_ bool is_ipv6)
{
    SWSS_LOG_ENTER();

    const sai_hostif_trap_type_t trap_type = is_ipv6 ?
        SAI_HOSTIF_TRAP_TYPE_OSPFV6 : SAI_HOSTIF_TRAP_TYPE_OSPF;
    bool active = false;

    {
        std::lock_guard<std::mutex> lock(m_copp_state_mutex);

        for (const auto &kv : m_trap_map)
        {
            if (kv.second.trap_type == trap_type &&
                    kv.second.classify_installed && isActiveTrap(kv.second))
            {
                active = true;
                break;
            }
        }
    }

    return vpp_set_ospf_trap_state(is_ipv6, active);
}

sai_status_t SwitchVpp::vpp_set_ospf_trap_state(
        _In_ bool is_ipv6,
        _In_ bool active)
{
    SWSS_LOG_ENTER();

    CHECK_STATUS(vpp_reconcile_ospf_pending_state(is_ipv6));

    std::map<std::string, uint32_t> desired;

    if (active)
    {
        auto rifs = m_objectHash.find(SAI_OBJECT_TYPE_ROUTER_INTERFACE);

        if (rifs != m_objectHash.end())
        {
            for (const auto &kv : rifs->second)
            {
                auto type = stored_attr(SAI_OBJECT_TYPE_ROUTER_INTERFACE, kv.first,
                        SAI_ROUTER_INTERFACE_ATTR_TYPE);
                if (type == nullptr)
                {
                    SWSS_LOG_WARN("No type stored for RIF %s; skipping OSPF paths",
                            kv.first.c_str());
                    continue;
                }

                const bool realized =
                    type->value.s32 == SAI_ROUTER_INTERFACE_TYPE_PORT ||
                    type->value.s32 == SAI_ROUTER_INTERFACE_TYPE_SUB_PORT ||
                    type->value.s32 == SAI_ROUTER_INTERFACE_TYPE_VLAN;

                if (!realized)
                {
                    SWSS_LOG_DEBUG("RIF %s type %d has no VPP OSPF path",
                            kv.first.c_str(), type->value.s32);
                    continue;
                }

                auto vr = stored_attr(SAI_OBJECT_TYPE_ROUTER_INTERFACE, kv.first,
                        SAI_ROUTER_INTERFACE_ATTR_VIRTUAL_ROUTER_ID);
                if (vr == nullptr)
                {
                    SWSS_LOG_ERROR("No virtual router stored for realized RIF %s",
                            kv.first.c_str());
                    return SAI_STATUS_FAILURE;
                }

                auto table = vrf_objMap.find(vr->value.oid);
                if (table == vrf_objMap.end() || table->second == nullptr)
                {
                    SWSS_LOG_ERROR("No VPP table mapping for VRF(%s) of realized RIF %s",
                            sai_serialize_object_id(vr->value.oid).c_str(),
                            kv.first.c_str());
                    return SAI_STATUS_FAILURE;
                }

                sai_object_id_t rif_oid = SAI_NULL_OBJECT_ID;
                sai_deserialize_object_id(kv.first, rif_oid);
                std::string hwif = m_ifaceRegistry.resolveHwIfByRifOid(rif_oid);

                if (hwif.empty())
                {
                    SWSS_LOG_ERROR("No VPP interface resolved for realized RIF %s",
                            kv.first.c_str());
                    return SAI_STATUS_FAILURE;
                }

                auto admin = stored_attr(SAI_OBJECT_TYPE_ROUTER_INTERFACE, kv.first,
                        is_ipv6 ? SAI_ROUTER_INTERFACE_ATTR_ADMIN_V6_STATE :
                                  SAI_ROUTER_INTERFACE_ATTR_ADMIN_V4_STATE);
                if (admin != nullptr && !admin->value.booldata)
                {
                    continue;
                }

                auto inserted = desired.emplace(hwif, table->second->m_vrf_id);
                if (!inserted.second && inserted.first->second != table->second->m_vrf_id)
                {
                    SWSS_LOG_ERROR("RIFs resolve %s to conflicting VPP tables %u and %u",
                            hwif.c_str(), inserted.first->second, table->second->m_vrf_id);
                    return SAI_STATUS_FAILURE;
                }
            }
        }
    }

    auto &owners = is_ipv6 ? m_ospf6_mroute_ifaces : m_ospf4_mroute_ifaces;
    std::map<std::string, uint32_t> current;

    for (const auto &table : owners)
    {
        for (const auto &hwif : table.second)
        {
            auto inserted = current.emplace(hwif, table.first);
            if (!inserted.second)
            {
                SWSS_LOG_ERROR("OSPF route owner %s is recorded in tables %u and %u",
                        hwif.c_str(), inserted.first->second, table.first);
                return SAI_STATUS_FAILURE;
            }
        }
    }

    struct Transition
    {
        std::string hwif;
        uint32_t old_table;
        uint32_t new_table;
        bool old_receive;
        bool new_receive;
    };

    std::vector<Transition> transitions;

    // Establish all newly required paths before removing stale paths.
    for (const auto &entry : desired)
    {
        auto old = current.find(entry.first);
        if (old == current.end())
        {
            transitions.push_back({entry.first, 0, entry.second, false, true});
        }
        else if (old->second != entry.second)
        {
            SWSS_LOG_ERROR("OSPF route owner %s moved from table %u to %u",
                    entry.first.c_str(), old->second, entry.second);
            return SAI_STATUS_FAILURE;
        }
    }
    for (const auto &entry : current)
    {
        if (desired.count(entry.first) == 0)
        {
            transitions.push_back({entry.first, entry.second, 0, true, false});
        }
    }

    std::vector<Transition> applied;
    for (const auto &transition : transitions)
    {
        uint32_t table_id = transition.new_receive ?
            transition.new_table : transition.old_table;
        sai_status_t status = vpp_set_ospf_rif_state(
                transition.hwif, table_id, is_ipv6, transition.new_receive);

        if (status != SAI_STATUS_SUCCESS)
        {
            for (auto it = applied.rbegin(); it != applied.rend(); ++it)
            {
                uint32_t restore_table = it->old_receive ?
                    it->old_table : it->new_table;
                if (vpp_set_ospf_rif_state(it->hwif, restore_table,
                        is_ipv6, it->old_receive) != SAI_STATUS_SUCCESS)
                {
                    SWSS_LOG_ERROR("Failed to restore OSPFv%d receive state on %s",
                            is_ipv6 ? 3 : 2, it->hwif.c_str());
                }
            }
            return status;
        }
        applied.push_back(transition);
    }

    if (is_ipv6)
    {
        m_ospf6_trap_active = active;
    }
    else
    {
        m_ospf4_trap_active = active;
    }

    SWSS_LOG_NOTICE("OSPFv%d multicast receive paths %s",
            is_ipv6 ? 3 : 2, active ? "enabled" : "disabled");

    return SAI_STATUS_SUCCESS;
}

sai_status_t SwitchVpp::vpp_set_ospf_rif_state(
        _In_ const std::string &hwif,
        _In_ uint32_t table_id,
        _In_ bool is_ipv6,
        _In_ bool receive)
{
    SWSS_LOG_ENTER();

    CHECK_STATUS(vpp_reconcile_ospf_pending_state(is_ipv6));

    auto &owners = is_ipv6 ? m_ospf6_mroute_ifaces : m_ospf4_mroute_ifaces;
    auto &dirty = is_ipv6 ? m_ospf6_dirty_groups : m_ospf4_dirty_groups;
    auto owner = owners.end();

    for (auto it = owners.begin(); it != owners.end(); ++it)
    {
        if (it->second.count(hwif) != 0)
        {
            owner = it;
            break;
        }
    }

    bool present = owner != owners.end();

    if (present == receive)
    {
        if (!present || owner->first == table_id)
        {
            return SAI_STATUS_SUCCESS;
        }
        SWSS_LOG_ERROR("OSPFv%d path on %s is in table %u, not %u",
                is_ipv6 ? 3 : 2, hwif.c_str(), owner->first, table_id);
        return SAI_STATUS_FAILURE;
    }

    uint32_t operation_table = receive ? table_id : owner->first;
    auto target = owners.find(table_id);
    size_t owner_count = receive ?
        (target == owners.end() ? 0 : target->second.size()) : owner->second.size();
    bool with_local_path = receive ? owner_count == 0 : owner_count == 1;
    std::vector<size_t> changed;

    for (size_t group_index = 0; group_index < 2; ++group_index)
    {
        if (vpp_ospf_mroute(hwif.c_str(), operation_table, is_ipv6,
                group_index, with_local_path, receive) != 0)
        {
            for (auto it = changed.rbegin(); it != changed.rend(); ++it)
            {
                if (vpp_ospf_mroute(hwif.c_str(), operation_table, is_ipv6,
                        *it, with_local_path, !receive) != 0)
                {
                    SWSS_LOG_ERROR("Failed to roll back OSPFv%d group %zu on %s",
                            is_ipv6 ? 3 : 2, *it, hwif.c_str());
                    dirty[{operation_table, hwif}].insert(*it);
                }
            }
            return SAI_STATUS_FAILURE;
        }
        changed.push_back(group_index);
    }

    if (receive)
    {
        owners[table_id].insert(hwif);
    }
    else
    {
        owner->second.erase(hwif);
        if (owner->second.empty())
        {
            owners.erase(owner);
        }
    }

    return SAI_STATUS_SUCCESS;
}

sai_status_t SwitchVpp::vpp_repair_ospf_dirty_state(
        _In_ bool is_ipv6)
{
    SWSS_LOG_ENTER();

    auto &owners = is_ipv6 ? m_ospf6_mroute_ifaces : m_ospf4_mroute_ifaces;
    auto &dirty = is_ipv6 ? m_ospf6_dirty_groups : m_ospf4_dirty_groups;

    for (auto entry = dirty.begin(); entry != dirty.end();)
    {
        const uint32_t table_id = entry->first.first;
        const std::string &hwif = entry->first.second;
        auto owner = owners.end();

        for (auto it = owners.begin(); it != owners.end(); ++it)
        {
            if (it->second.count(hwif) == 0)
            {
                continue;
            }
            if (owner != owners.end())
            {
                SWSS_LOG_ERROR("Dirty OSPF route owner %s is recorded in conflicting tables",
                        hwif.c_str());
                return SAI_STATUS_FAILURE;
            }
            owner = it;
        }

        const bool receive = owner != owners.end();
        if (receive && owner->first != table_id)
        {
            SWSS_LOG_ERROR("Dirty OSPFv%d state on %s belongs to table %u, not %u",
                    is_ipv6 ? 3 : 2, hwif.c_str(), table_id, owner->first);
            return SAI_STATUS_FAILURE;
        }

        auto table = owners.find(table_id);
        const size_t owner_count = table == owners.end() ? 0 : table->second.size();
        const bool with_local_path = receive ? owner_count == 1 : owner_count == 0;

        for (auto group = entry->second.begin(); group != entry->second.end();)
        {
            if (vpp_ospf_mroute(hwif.c_str(), table_id, is_ipv6,
                    *group, with_local_path, receive) != 0)
            {
                SWSS_LOG_ERROR("Failed to repair OSPFv%d group %zu on %s",
                        is_ipv6 ? 3 : 2, *group, hwif.c_str());
                return SAI_STATUS_FAILURE;
            }
            group = entry->second.erase(group);
        }

        entry = dirty.erase(entry);
    }

    return SAI_STATUS_SUCCESS;
}

sai_status_t SwitchVpp::vpp_cleanup_ospf_pending_local_paths(
        _In_ bool is_ipv6)
{
    SWSS_LOG_ENTER();

    auto &pending = is_ipv6 ?
        m_ospf6_pending_local_groups : m_ospf4_pending_local_groups;

    for (auto table = pending.begin(); table != pending.end();)
    {
        for (auto group = table->second.begin(); group != table->second.end();)
        {
            if (vpp_ospf_mroute(nullptr, table->first, is_ipv6,
                    *group, true, false) != 0)
            {
                SWSS_LOG_ERROR("Failed to clean pending OSPFv%d local group %zu in table %u",
                        is_ipv6 ? 3 : 2, *group, table->first);
                return SAI_STATUS_FAILURE;
            }
            group = table->second.erase(group);
        }

        table = pending.erase(table);
    }

    return SAI_STATUS_SUCCESS;
}

sai_status_t SwitchVpp::vpp_cleanup_ospf_pending_accept_paths(
        _In_ bool is_ipv6)
{
    SWSS_LOG_ENTER();

    auto &pending = is_ipv6 ?
        m_ospf6_pending_accept_groups : m_ospf4_pending_accept_groups;

    for (auto path = pending.begin(); path != pending.end();)
    {
        const uint32_t table_id = path->first.first;
        const uint32_t sw_if_index = path->first.second;

        for (auto group = path->second.begin(); group != path->second.end();)
        {
            if (vpp_ospf_mroute(nullptr, table_id, is_ipv6,
                    *group, false, false, sw_if_index) != 0)
            {
                SWSS_LOG_ERROR("Failed to clean pending OSPFv%d Accept group %zu "
                        "on sw_if_index %u in table %u",
                        is_ipv6 ? 3 : 2, *group, sw_if_index, table_id);
                return SAI_STATUS_FAILURE;
            }
            group = path->second.erase(group);
        }

        path = pending.erase(path);
    }

    return SAI_STATUS_SUCCESS;
}

sai_status_t SwitchVpp::vpp_reconcile_ospf_pending_state(
        _In_ bool is_ipv6)
{
    SWSS_LOG_ENTER();

    CHECK_STATUS(vpp_cleanup_ospf_pending_accept_paths(is_ipv6));
    CHECK_STATUS(vpp_cleanup_ospf_pending_local_paths(is_ipv6));
    CHECK_STATUS(vpp_repair_ospf_dirty_state(is_ipv6));

    return SAI_STATUS_SUCCESS;
}

int SwitchVpp::vpp_ospf_mroute(
        _In_ const char *accept_hwif,
        _In_ uint32_t table_id,
        _In_ bool is_ipv6,
        _In_ size_t group_index,
        _In_ bool with_local_path,
        _In_ bool is_add,
        _In_ uint32_t accept_sw_if_index)
{
    SWSS_LOG_ENTER();

    static const uint8_t ospf4_groups[2][4] = {
        {224, 0, 0, 5},
        {224, 0, 0, 6},
    };
    static const uint8_t ospf6_groups[2][16] = {
        {0xff, 0x02, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 5},
        {0xff, 0x02, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 6},
    };
    static const char *group_names[2][2] = {
        {"224.0.0.5", "224.0.0.6"},
        {"ff02::5", "ff02::6"},
    };

    if (group_index >= 2)
    {
        return -1;
    }

    const bool by_index = accept_hwif == nullptr && accept_sw_if_index != ~0u;
    int ret = is_ipv6 ?
        (by_index ?
            ip6_mroute_local_add_del_by_index(table_id, ospf6_groups[group_index], 128,
                    accept_sw_if_index, with_local_path, is_add) :
            ip6_mroute_local_add_del(table_id, ospf6_groups[group_index], 128,
                    accept_hwif, with_local_path, is_add)) :
        (by_index ?
            ip4_mroute_local_add_del_by_index(table_id, ospf4_groups[group_index], 32,
                    accept_sw_if_index, with_local_path, is_add) :
            ip4_mroute_local_add_del(table_id, ospf4_groups[group_index], 32,
                    accept_hwif, with_local_path, is_add));

    if (ret != 0)
    {
        const std::string target = by_index ?
            "sw_if_index " + std::to_string(accept_sw_if_index) :
            (accept_hwif == nullptr ? "local path" : accept_hwif);
        SWSS_LOG_ERROR("Failed to %s %s on %s in IPv%d table %u (ret %d)",
                is_add ? "add" : "remove",
                group_names[is_ipv6 ? 1 : 0][group_index],
                target.c_str(),
                is_ipv6 ? 6 : 4, table_id, ret);
        return ret;
    }

    return 0;
}
