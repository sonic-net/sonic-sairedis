/*
 * CoPP: SAI_OBJECT_TYPE_POLICER <-> VPP native policer (vnet/policer).
 */

#include "SwitchVpp.h"
#include "SwitchVppUtils.h"
#include "SwitchVppPolicer.h"

#include "meta/sai_serialize.h"

#include "swss/logger.h"

#include "vppxlate/SaiVppXlate.h"

using namespace saivs;

static vpp_policer_rate_type_e vpp_policer_meter_type_from_sai(sai_meter_type_t meter_type)
{
    SWSS_LOG_ENTER();

    return (meter_type == SAI_METER_TYPE_PACKETS) ? VPP_POLICER_RATE_PPS : VPP_POLICER_RATE_KBPS;
}

static vpp_policer_type_e vpp_policer_mode_from_sai(sai_policer_mode_t mode, bool has_pir, bool has_pbs)
{
    SWSS_LOG_ENTER();

    switch (mode)
    {
        case SAI_POLICER_MODE_TR_TCM:
            // Two-rate three-color (RFC 2698) needs a PIR/PBS; without one
            // (colorless single-rate config), fall back to 1R2C.
            return has_pir ? VPP_POLICER_TYPE_2R3C_RFC2698 : VPP_POLICER_TYPE_1R2C;

        case SAI_POLICER_MODE_SR_TCM:
            // Single-rate three-color (RFC 2697) discriminates on PBS (the
            // second bucket), not PIR -- PIR/EIR belongs to the two-rate
            // (TR_TCM) modes above. Falls back to plain 1R2C if no PBS is
            // present.
            return has_pbs ? VPP_POLICER_TYPE_1R3C_RFC2697 : VPP_POLICER_TYPE_1R2C;

        case SAI_POLICER_MODE_STORM_CONTROL:
        default:
            // VPP has no native storm-control policer mode; approximate
            // with 1R2C (single conform/violate).
            return VPP_POLICER_TYPE_1R2C;
    }
}

static vpp_policer_action_e vpp_policer_action_from_sai(sai_packet_action_t action)
{
    SWSS_LOG_ENTER();

    switch (action)
    {
        case SAI_PACKET_ACTION_FORWARD:
        case SAI_PACKET_ACTION_COPY:
        case SAI_PACKET_ACTION_LOG:
        case SAI_PACKET_ACTION_TRANSIT:
            return VPP_POLICER_ACTION_TRANSMIT;

        case SAI_PACKET_ACTION_DENY:
        case SAI_PACKET_ACTION_DROP:
        default:
            return VPP_POLICER_ACTION_DROP;
    }
}

sai_status_t SwitchVpp::createPolicer(
        _In_ sai_object_id_t object_id,
        _In_ sai_object_id_t switch_id,
        _In_ uint32_t attr_count,
        _In_ const sai_attribute_t *attr_list)
{
    SWSS_LOG_ENTER();

    auto sid = sai_serialize_object_id(object_id);

    CHECK_STATUS(programPolicer(object_id, attr_count, attr_list, false /* is_replace */));

    uint32_t vpp_policer_index;
    {
        std::lock_guard<std::mutex> lock(m_copp_state_mutex);
        vpp_policer_index = m_policer_map.at(object_id).vpp_policer_index;
    }

    VppTransaction::current().onRollback("policer " + sid,
            [this, object_id, vpp_policer_index]()
            {
                int ret = vpp_policer_del(vpp_policer_index);
                if (ret == 0)
                {
                    std::lock_guard<std::mutex> lock(m_copp_state_mutex);
                    m_policer_map.erase(object_id);
                }
                return ret;
            });

    return create_internal(SAI_OBJECT_TYPE_POLICER, sid, switch_id, attr_count, attr_list);
}

// Shared VPP-side programming for createPolicer() and setPolicer()
sai_status_t SwitchVpp::programPolicer(
        _In_ sai_object_id_t object_id,
        _In_ uint32_t attr_count,
        _In_ const sai_attribute_t *attr_list,
        _In_ bool is_replace)
{
    SWSS_LOG_ENTER();

    vpp_policer_t vpp_policer;
    memset(&vpp_policer, 0, sizeof(vpp_policer));

    // Defaults matching SAI_POLICER_ATTR_* defaults (see SAI/inc/saipolicer.h):
    // METER_TYPE default is PACKETS, MODE default is SR_TCM, actions default
    // GREEN=FORWARD/YELLOW=FORWARD/RED=DROP.
    vpp_policer.rate_type = VPP_POLICER_RATE_PPS;
    vpp_policer.round_type = VPP_POLICER_ROUND_CLOSEST;
    vpp_policer.conform_action = VPP_POLICER_ACTION_TRANSMIT;
    vpp_policer.exceed_action = VPP_POLICER_ACTION_TRANSMIT;
    vpp_policer.violate_action = VPP_POLICER_ACTION_DROP;

    bool has_pir = false;
    bool has_pbs = false;
    bool has_cbs = false;
    sai_policer_mode_t mode = SAI_POLICER_MODE_SR_TCM;

    // SAI_POLICER_ATTR_CBS/PBS are packet counts when METER_TYPE is PACKETS
    // (see SAI/inc/saipolicer.h), but VPP's PPS-mode cb/eb fields are a
    // *millisecond* burst window, not a packet count (see the
    // vpp-policer-burst-unit-audit skill / platform-vpp's xlate.h: "if pps,
    // then burst is in ms"). attr_list order is not guaranteed, so the raw
    // packet-count values are captured here and converted to cb/eb only
    // after the loop, once the corresponding CIR/PIR rate is known.
    uint64_t cbs_packets = 0;
    uint64_t pbs_packets = 0;

    for (uint32_t i = 0; i < attr_count; i++)
    {
        const sai_attribute_t &attr = attr_list[i];

        switch (attr.id)
        {
            case SAI_POLICER_ATTR_METER_TYPE:
                vpp_policer.rate_type = vpp_policer_meter_type_from_sai((sai_meter_type_t)attr.value.s32);
                break;

            case SAI_POLICER_ATTR_MODE:
                mode = (sai_policer_mode_t)attr.value.s32;
                break;

            case SAI_POLICER_ATTR_CIR:
                vpp_policer.cir = attr.value.u64 > UINT32_MAX ? UINT32_MAX : (uint32_t)attr.value.u64;
                break;

            case SAI_POLICER_ATTR_CBS:
                cbs_packets = attr.value.u64;
                has_cbs = true;
                break;

            case SAI_POLICER_ATTR_PIR:
                vpp_policer.eir = attr.value.u64 > UINT32_MAX ? UINT32_MAX : (uint32_t)attr.value.u64;
                has_pir = true;
                break;

            case SAI_POLICER_ATTR_PBS:
                pbs_packets = attr.value.u64;
                has_pbs = true;
                break;

            case SAI_POLICER_ATTR_GREEN_PACKET_ACTION:
                vpp_policer.conform_action = vpp_policer_action_from_sai((sai_packet_action_t)attr.value.s32);
                break;

            case SAI_POLICER_ATTR_YELLOW_PACKET_ACTION:
                vpp_policer.exceed_action = vpp_policer_action_from_sai((sai_packet_action_t)attr.value.s32);
                break;

            case SAI_POLICER_ATTR_RED_PACKET_ACTION:
                vpp_policer.violate_action = vpp_policer_action_from_sai((sai_packet_action_t)attr.value.s32);
                break;

            default:
                break;
        }
    }

    vpp_policer.type = vpp_policer_mode_from_sai(mode, has_pir, has_pbs);

    if (vpp_policer.rate_type == VPP_POLICER_RATE_PPS)
    {
        // Inverse of platform-vpp's qos_convert_burst_ms_to_bytes(): given a
        // packet-count burst and its rate in pps, recover the millisecond
        // burst window VPP's PPS-mode cb/eb actually expect.
        // cir/rate == 0 (no rate configured, e.g. tests probing defaults) has
        // no meaningful burst window; leave cb/eb at 0 rather than divide by
        // zero.
        if (has_cbs)
        {
            vpp_policer.cb = (vpp_policer.cir != 0)
                ? (cbs_packets * 1000ull + vpp_policer.cir / 2) / vpp_policer.cir
                : 0;
        }

        if (has_pbs)
        {
            // RFC2697 (SR_TCM/1R3C) PBS: VPP derives its excess-burst window
            // as cb_bytes + eb_bytes for this mode (see platform-vpp's
            // pol_convert_cfg_burst_to_hw()), so eb must be converted at the
            // *same* CIR-based ms/packet ratio as cb, not PIR -- there is no
            // separate PBS rate for this mode (SAI_POLICER_ATTR_PIR is
            // validonly for TR_TCM). Two-rate modes (TR_TCM) use PIR's own
            // rate for their excess bucket instead.
            uint32_t pbs_rate = (vpp_policer.type == VPP_POLICER_TYPE_1R3C_RFC2697)
                ? vpp_policer.cir
                : vpp_policer.eir;

            vpp_policer.eb = (pbs_rate != 0)
                ? (pbs_packets * 1000ull + pbs_rate / 2) / pbs_rate
                : 0;
        }
    }
    else
    {
        // KBPS mode: SAI CBS/PBS are already bytes, matching VPP's cb/eb
        // semantics directly -- no conversion needed.
        if (has_cbs)
        {
            vpp_policer.cb = cbs_packets;
        }

        if (has_pbs)
        {
            vpp_policer.eb = pbs_packets;
        }
    }

    // VPP policer names are unique keys in its policer table
    snprintf(vpp_policer.name, sizeof(vpp_policer.name), "copp-policer-0x%lx",
            (unsigned long)object_id);

    return programPolicerNow(object_id, vpp_policer, is_replace);
}

sai_status_t SwitchVpp::programPolicerNow(
        _In_ sai_object_id_t object_id,
        _In_ const vpp_policer_t &vpp_policer_in,
        _In_ bool is_replace)
{
    SWSS_LOG_ENTER();

    auto sid = sai_serialize_object_id(object_id);

    vpp_policer_t vpp_policer = vpp_policer_in;

    // On replace, pass in the existing VPP policer_index
    uint32_t vpp_policer_index = (uint32_t)~0;

    if (is_replace)
    {
        std::lock_guard<std::mutex> lock(m_copp_state_mutex);
        auto existing = m_policer_map.find(object_id);
        if (existing != m_policer_map.end())
        {
            vpp_policer_index = existing->second.vpp_policer_index;
        }
    }

    int ret = vpp_policer_add_replace(&vpp_policer, &vpp_policer_index, is_replace);

    if (ret != 0)
    {
        SWSS_LOG_ERROR("failed to %s VPP policer for %s (name %s): ret %d",
                is_replace ? "replace" : "create", sid.c_str(), vpp_policer.name, ret);

        return SAI_STATUS_FAILURE;
    }

    vpp_policer_entry_t entry;
    memset(&entry, 0, sizeof(entry));
    {
        size_t name_len = strnlen(vpp_policer.name, sizeof(entry.vpp_name) - 1);
        memcpy(entry.vpp_name, vpp_policer.name, name_len);
        entry.vpp_name[name_len] = '\0';
    }
    entry.vpp_policer_index = vpp_policer_index;

    {
        std::lock_guard<std::mutex> lock(m_copp_state_mutex);
        m_policer_map[object_id] = entry;
    }

    SWSS_LOG_NOTICE("%s VPP policer %s (index %u) for SAI policer %s",
            is_replace ? "replaced" : "created", vpp_policer.name, vpp_policer_index, sid.c_str());

    return SAI_STATUS_SUCCESS;
}

sai_status_t SwitchVpp::removePolicer(
        _In_ const std::string &serializedObjectId)
{
    SWSS_LOG_ENTER();

    sai_object_id_t object_id;
    sai_deserialize_object_id(serializedObjectId, object_id);

    uint32_t vpp_policer_index = (uint32_t)~0;

    {
        std::lock_guard<std::mutex> lock(m_copp_state_mutex);
        auto it = m_policer_map.find(object_id);
        if (it != m_policer_map.end())
        {
            vpp_policer_index = it->second.vpp_policer_index;
        }
    }

    if (vpp_policer_index != (uint32_t)~0)
    {
        // No undo: remove_internal, the only step after the delete, can't fail
        int ret = vpp_policer_del(vpp_policer_index);

        if (ret != 0)
        {
            SWSS_LOG_ERROR("failed to delete VPP policer index %u for %s: ret %d",
                    vpp_policer_index, serializedObjectId.c_str(), ret);
            return SAI_STATUS_FAILURE;
        }

        std::lock_guard<std::mutex> lock(m_copp_state_mutex);
        m_policer_map.erase(object_id);
    }

    return remove_internal(SAI_OBJECT_TYPE_POLICER, serializedObjectId);
}

sai_status_t SwitchVpp::setPolicer(
        _In_ const std::string &serializedObjectId,
        _In_ const sai_attribute_t *attr)
{
    SWSS_LOG_ENTER();

    sai_object_id_t object_id;
    sai_deserialize_object_id(serializedObjectId, object_id);

    // VPP's policer_add has no true in-place update: replace it with the
    // stored attributes, the one being set taking the place of its old value
    auto ait = m_objectHash.at(SAI_OBJECT_TYPE_POLICER).find(serializedObjectId);

    if (ait == m_objectHash.at(SAI_OBJECT_TYPE_POLICER).end())
    {
        SWSS_LOG_ERROR("policer %s not found", serializedObjectId.c_str());
        return SAI_STATUS_ITEM_NOT_FOUND;
    }

    std::vector<sai_attribute_t> all_attrs;

    for (auto &kv : ait->second)
    {
        if (kv.second->getAttr()->id != attr->id)
        {
            all_attrs.push_back(*kv.second->getAttr());
        }
    }

    all_attrs.push_back(*attr);

    // No undo: set_internal, the only step after the replace, can't fail
    CHECK_STATUS(programPolicer(object_id, (uint32_t)all_attrs.size(), all_attrs.data(), true /* is_replace */));

    return set_internal(SAI_OBJECT_TYPE_POLICER, serializedObjectId, attr);
}

sai_status_t SwitchVpp::getPolicerStats(
        _In_ sai_object_id_t object_id,
        _In_ uint32_t number_of_counters,
        _In_ const sai_stat_id_t *counter_ids,
        _Out_ uint64_t *counters)
{
    SWSS_LOG_ENTER();

    uint32_t vpp_policer_index = (uint32_t)~0;

    {
        std::lock_guard<std::mutex> lock(m_copp_state_mutex);
        auto it = m_policer_map.find(object_id);
        if (it != m_policer_map.end())
        {
            vpp_policer_index = it->second.vpp_policer_index;
        }
    }

    if (vpp_policer_index == (uint32_t)~0)
    {
        SWSS_LOG_WARN("no VPP policer mapped for SAI policer 0x%lx; returning zero stats",
                (unsigned long)object_id);

        for (uint32_t i = 0; i < number_of_counters; i++)
        {
            counters[i] = 0;
        }

        return SAI_STATUS_SUCCESS;
    }

    vpp_policer_counters_t vpp_counters;

    int ret = vpp_policer_get_counters(vpp_policer_index, &vpp_counters);

    if (ret != 0)
    {
        SWSS_LOG_ERROR("failed to read VPP policer counters for index %u: ret %d",
                vpp_policer_index, ret);
        return SAI_STATUS_FAILURE;
    }

    for (uint32_t i = 0; i < number_of_counters; i++)
    {
        switch (counter_ids[i])
        {
            case SAI_POLICER_STAT_GREEN_PACKETS:
                counters[i] = vpp_counters.green_packets;
                break;
            case SAI_POLICER_STAT_GREEN_BYTES:
                counters[i] = vpp_counters.green_bytes;
                break;
            case SAI_POLICER_STAT_YELLOW_PACKETS:
                counters[i] = vpp_counters.yellow_packets;
                break;
            case SAI_POLICER_STAT_YELLOW_BYTES:
                counters[i] = vpp_counters.yellow_bytes;
                break;
            case SAI_POLICER_STAT_RED_PACKETS:
                counters[i] = vpp_counters.red_packets;
                break;
            case SAI_POLICER_STAT_RED_BYTES:
                counters[i] = vpp_counters.red_bytes;
                break;
            default:
                counters[i] = 0;
                break;
        }
    }

    return SAI_STATUS_SUCCESS;
}
